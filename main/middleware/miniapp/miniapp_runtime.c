/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_runtime.c
 * @brief S12 M1：Lua 小应用运行时（下载 → 校验 → 候选 VM → 20ms 节拍）
 */

#include "miniapp_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_rom_md5.h"
#include "middleware/periph/fs_service.h"
#include "middleware/audio/audio_service.h"
#include "miniapp_screen.h"
#include "miniapp_store.h"
#include "page_manager.h"
#include "ui/page_miniapp.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "esp_timer.h"

#define TAG "MINIAPP_RT"

#define MI_MAX_SRC        65536
#define MI_LUA_BUDGET     (256 * 1024)
#define MI_TASK_STACK     (8 * 1024)   /* ★ 必须内部 RAM：本任务会 fopen/fwrite
                                         *   落盘 littlefs（SPI flash 操作），PSRAM 栈会命中
                                         *   assert(esp_task_stack_is_sane_cache_disabled())。
                                         *   12KB 在 AFE/WiFi 起来后常常拿不到连续 internal，
                                         *   会 task create failed 导致所有小应用都打不开 */
#define MI_TICK_MS        20
#define MI_MAX_TICK_ERR   3
#define MI_FIRST_DRAW_MS  2000    /* 首帧屏障上限（例程 wait_frame 同值） */
#define MI_URL_MAX        512     /* 云端下发的是网关短链，512 足够（曾用 2048，
                                     * 导致 mi_req_t 在 ai_action 的 7KB 栈上溢出） */

typedef struct {
    char id[65];
    char version[33];
    char name[33];
    char url[MI_URL_MAX];
    char hash[33];
    int size;
    bool from_store;      /* true = 不走网络，直接从 littlefs 仓库读源码 */
    bool no_ack;          /* true = 异步请求，处理完不回 s_done（避免残留信号） */
} mi_req_t;

static lua_State *s_L;
static char s_cur_id[65];
static char s_cur_ver[33];
static char s_cur_name[33];

static SemaphoreHandle_t s_mtx;      /* 保护 s_L 与 on_tick */
static QueueHandle_t s_req_q;
static SemaphoreHandle_t s_done;
static TaskHandle_t s_task;
static mi_req_t s_req;               /* 队列只允许一条，复用同一块内存 */
static mi_req_t s_install_req;       /* 安装参数暂存（留在 .bss，别占 ai_action 栈） */
static mi_req_t s_launch_req;        /* 本地启动参数（只带 id，源码从 store 读） */
static char s_verdict[256];
static size_t s_lua_bytes;
static volatile int s_tick_err;
static volatile int s_present_cnt;
static volatile bool s_stop_req;      /* 宿主页面已关 → 下一轮 tick 前回收 VM */

/* ---- 按键输入环形缓冲（单生产者=iot_button 任务，单消费者=miniapp 任务） ----
 * 存成 id | evt<<8，长度 16 足够：应用每 tick（20ms）都能取干净。 */
#define MI_INPUT_RING 16
static volatile int s_in_buf[MI_INPUT_RING];
static volatile int s_in_head;
static volatile int s_in_tail;

/* ---- 触摸环形缓冲（生产者=LVGL 线程，消费者=miniapp 任务） ---- */
#define MI_TOUCH_RING 32
static volatile int s_t_x[MI_TOUCH_RING];
static volatile int s_t_y[MI_TOUCH_RING];
static volatile int s_t_e[MI_TOUCH_RING];
static volatile int s_t_head;
static volatile int s_t_tail;
static volatile int s_t_down;          /* 当前是否有手指按下 */

static volatile int s_stat_keys;
static volatile int s_stat_touches;
static void (*volatile s_exit_cb)(void);
static volatile int s_snd_ok;
static volatile int s_snd_fail;

void miniapp_runtime_set_exit_cb(void (*cb)(void))
{
    s_exit_cb = cb;
}

void miniapp_sound_stats(int *ok, int *fail)
{
    if (ok) { *ok = s_snd_ok; }
    if (fail) { *fail = s_snd_fail; }
}

/* ============================================================
 *  音效：Lua sound.beep(freq, ms)
 *  - 走 audio_service 的流式租借（16k/mono/16bit），每次响完立刻归还，
 *    不长期占着扬声器（小智/TTS 随时能抢回去）。
 *  - 独立低优先级任务 + 队列：渲染线程/Lua 线程只投递，不阻塞在 I2S 上。
 * ============================================================ */
typedef struct {
    uint16_t freq;
    uint16_t ms;
} mi_beep_t;

static QueueHandle_t s_snd_q;
static TaskHandle_t  s_snd_task;
static uint32_t      s_snd_last_us;

static int16_t s_sine[64];
static bool s_sine_ready;

static void sine_init(void)
{
    for (int i = 0; i < 64; i++) {
        /* 半个周期正弦表（0..π），另一半取负；够 16k 音频听感用 */
        float v = 0.0f;
        /* 用抛物线近似正弦，免 libm 依赖：y = 4x(1-x) 在 [0,1] */
        float x = (float)i / 64.0f;
        v = 4.0f * x * (1.0f - x);
        s_sine[i] = (int16_t)(v * 9000.0f);
    }
    s_sine_ready = true;
}

static void sound_task(void *arg)
{
    (void)arg;
    mi_beep_t b;
    int16_t buf[320];          /* 20ms @16k */
    while (true) {
        if (xQueueReceive(s_snd_q, &b, pdMS_TO_TICKS(3000)) != pdTRUE) {
            /* 3 秒没新音效：自删，把 3KB internal 还给应用/网络 */
            s_snd_task = NULL;
            vTaskDelete(NULL);
        }
        if (!s_sine_ready) {
            sine_init();
        }
        if (b.freq < 60) {
            b.freq = 60;
        }
        if (b.freq > 4000) {
            b.freq = 4000;
        }
        if (b.ms == 0) {
            b.ms = 40;
        }
        if (b.ms > 120) {
            b.ms = 120;          /* 音效只做"短提示"，长音会拖住 DMA 并影响跟手 */
        }
        audio_ext_fmt_t fmt = { .sample_rate = 16000, .channels = 1, .bits = 16 };
        esp_err_t err_any = ESP_OK;
        bool duplex = audio_service_ext_is_exclusive();
        bool claimed = false;
        if (!duplex) {
            claimed = (audio_service_ext_claim(&fmt) == ESP_OK);
            if (!claimed) {
                continue;      /* 正在放 TTS/音乐：这一声静默丢弃，别打断会话 */
            }
        }
        uint32_t phase = 0;
        uint32_t step = (uint32_t)(((uint64_t)b.freq << 32) / 16000);
        int remain = (16000 * (int)b.ms) / 1000;
        int total = remain;
        while (remain > 0) {
            int n = remain > (int)(sizeof(buf) / sizeof(buf[0])) ? (int)(sizeof(buf) / sizeof(buf[0])
) : remain;
            for (int i = 0; i < n; i++) {
                phase += step;
                uint32_t idx = (phase >> 26) & 0x3F;       /* 64 格 */
                int16_t s = s_sine[idx];
                /* 上半周期正、下半周期负 —— 用 phase 最高位判半周期 */
                if (phase & 0x80000000u) {
                    s = (int16_t)-s;
                }
                /* 首尾 10ms 淡入淡出，避免爆音 */
                int done = total - remain + i;
                int fade = total / 8;
                if (fade > 0 && (done < fade || done > total - fade)) {
                    s = (int16_t)((int32_t)s * (done < fade ? done : (total - done)) / fade);
                }
                buf[i] = s;
            }
            esp_err_t werr = duplex
                ? audio_service_ext_write_mono_duplex(buf, (size_t)n * 2)
                : audio_service_ext_write(buf, (size_t)n * 2);
            if (werr != ESP_OK) {
                err_any = werr;
            }
            remain -= n;
        }
        if (claimed) {
            audio_service_ext_release();
        }
        if (err_any == ESP_OK) {
            s_snd_ok++;
        } else {
            s_snd_fail++;
            if (s_snd_fail <= 3) {
                ESP_LOGW(TAG, "beep write failed: %s", esp_err_to_name(err_any));
            }
        }
    }
}

static void sound_beep(uint16_t freq, uint16_t ms)
{
    if (s_snd_q == NULL) {
        s_snd_q = xQueueCreate(8, sizeof(mi_beep_t));
        if (s_snd_q == NULL) {
            return;
        }
    }
    /* ★ 音效必须低于 LVGL / 音频任务，且不跑在 LVGL 所在核：
     *   之前 prio=4 与 taskLVGL 同级、同核，连续 beep 时把 LVGL 挤到看门狗报警
     *   （串口 task_wdt: CPU 0 taskLVGL + UI_PET lvgl lag 183ms）。 */
    if (s_snd_task == NULL) {
        if (xTaskCreatePinnedToCore(sound_task, "mi_snd", 3072, NULL, 1, &s_snd_task, 1) != pdPASS) {
            s_snd_task = NULL;
            return;
        }
    }
    /* 合并 + 限流：两次音效至少隔 50ms，避免连击时排队几十声反而更卡 */
    uint32_t now = (uint32_t)esp_timer_get_time();
    if (s_snd_last_us != 0 && (uint32_t)(now - s_snd_last_us) < 50000u) {
        return;
    }
    s_snd_last_us = now;
    mi_beep_t b = { .freq = freq, .ms = ms };
    xQueueSend(s_snd_q, &b, 0);   /* 满了就丢，绝不阻塞游戏循环 */
}

void miniapp_sound_test(int freq, int ms)
{
    if (ms <= 0) { ms = 80; }
    if (ms > 1000) { ms = 1000; }
    sound_beep((uint16_t)freq, (uint16_t)ms);
}

static int l_sound_beep(lua_State *L)
{
    int freq = (int)luaL_optinteger(L, 1, 880);
    int ms = (int)luaL_optinteger(L, 2, 80);
    if (ms < 0) {
        ms = 0;
    }
    if (ms > 1000) {
        ms = 1000;
    }
    sound_beep((uint16_t)freq, (uint16_t)ms);
    return 0;
}

static const luaL_Reg s_sound_lib[] = {
    { "beep", l_sound_beep },
    { NULL, NULL },
};


void miniapp_touch_push(int x, int y, int evt)
{
    int next = (s_t_head + 1) % MI_TOUCH_RING;
    if (next == s_t_tail) {
        s_t_tail = (s_t_tail + 1) % MI_TOUCH_RING;
    }
    s_t_x[s_t_head] = x;
    s_t_y[s_t_head] = y;
    s_t_e[s_t_head] = evt;
    s_t_head = next;
    s_t_down = (evt == MI_TOUCH_UP) ? 0 : 1;
    s_stat_touches++;
}

void miniapp_touch_flush(void)
{
    s_t_tail = s_t_head;
    s_t_down = 0;
}

int miniapp_touch_count(void)
{
    int h = s_t_head;
    int t = s_t_tail;
    return (h >= t) ? (h - t) : (MI_TOUCH_RING - t + h);
}

static bool touch_pop(int *x, int *y, int *evt)
{
    if (s_t_tail == s_t_head) {
        return false;
    }
    *x = s_t_x[s_t_tail];
    *y = s_t_y[s_t_tail];
    *evt = s_t_e[s_t_tail];
    s_t_tail = (s_t_tail + 1) % MI_TOUCH_RING;
    return true;
}

void miniapp_input_stats(int *keys, int *touches)
{
    if (keys != NULL) {
        *keys = s_stat_keys;
    }
    if (touches != NULL) {
        *touches = s_stat_touches;
    }
}

void miniapp_input_push(int id, int evt)
{
    int next = (s_in_head + 1) % MI_INPUT_RING;
    if (next == s_in_tail) {
        s_in_tail = (s_in_tail + 1) % MI_INPUT_RING;   /* 满了丢最旧，绝不阻塞按键任务 */
    }
    s_in_buf[s_in_head] = (id & 0xFF) | ((evt & 0xFF) << 8);
    s_in_head = next;
    s_stat_keys++;
}

void miniapp_input_flush(void)
{
    s_in_tail = s_in_head;
}

int miniapp_input_count(void)
{
    int h = s_in_head;
    int t = s_in_tail;
    return (h >= t) ? (h - t) : (MI_INPUT_RING - t + h);
}

static bool input_pop(int *packed)
{
    if (s_in_tail == s_in_head) {
        return false;
    }
    *packed = s_in_buf[s_in_tail];
    s_in_tail = (s_in_tail + 1) % MI_INPUT_RING;
    return true;
}

/* ============================================================
 *  Lua 分配器：PSRAM + 256KB 预算
 *  ★ union 只为保证 8 字节对齐（double 在 RISC-V 上要求对齐）
 * ============================================================ */

typedef union {
    size_t sz;
    double align;
} mi_hdr_t;

static void *mi_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    (void)ud;
    (void)osize;
    if (nsize == 0) {
        if (ptr != NULL) {
            mi_hdr_t *h = ((mi_hdr_t *)ptr) - 1;
            s_lua_bytes -= h->sz;
            heap_caps_free(h);
        }
        return NULL;
    }
    if (ptr == NULL) {
        if (s_lua_bytes + nsize > MI_LUA_BUDGET) {
            return NULL;
        }
        mi_hdr_t *h = heap_caps_malloc(nsize + sizeof(mi_hdr_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (h == NULL) {
            return NULL;
        }
        h->sz = nsize;
        s_lua_bytes += nsize;
        return (void *)(h + 1);
    }
    mi_hdr_t *h = ((mi_hdr_t *)ptr) - 1;
    size_t old = h->sz;
    if (s_lua_bytes - old + nsize > MI_LUA_BUDGET) {
        return NULL;
    }
    mi_hdr_t *nh = heap_caps_realloc(h, nsize + sizeof(mi_hdr_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nh == NULL) {
        return NULL;
    }
    nh->sz = nsize;
    s_lua_bytes = s_lua_bytes - old + nsize;
    return (void *)(nh + 1);
}

/* ============================================================
 *  screen.* 绑定
 * ============================================================ */

static uint32_t arg_color(lua_State *L, int idx)
{
    return (uint32_t)luaL_checkinteger(L, idx) & 0xFFFFFFu;
}

static int l_scr_begin(lua_State *L)
{
    (void)L;
    miniapp_screen_begin();
    return 0;
}

static int l_scr_rect(lua_State *L)
{
    miniapp_screen_rect((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2),
                        (int)luaL_checkinteger(L, 3), (int)luaL_checkinteger(L, 4),
                        arg_color(L, 5));
    return 0;
}

static int l_scr_circle(lua_State *L)
{
    miniapp_screen_circle((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2),
                          (int)luaL_checkinteger(L, 3), arg_color(L, 4));
    return 0;
}

static int l_scr_line(lua_State *L)
{
    int w = (int)luaL_optinteger(L, 6, 1);
    miniapp_screen_line((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2),
                        (int)luaL_checkinteger(L, 3), (int)luaL_checkinteger(L, 4),
                        arg_color(L, 5), w);
    return 0;
}

static int l_scr_arc(lua_State *L)
{
    int w = (int)luaL_optinteger(L, 7, 1);
    miniapp_screen_arc((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2),
                       (int)luaL_checkinteger(L, 3), (int)luaL_checkinteger(L, 4),
                       (int)luaL_checkinteger(L, 5), arg_color(L, 6), w);
    return 0;
}

static int l_scr_text(lua_State *L)
{
    int n = miniapp_screen_text((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2),
                                luaL_checkstring(L, 3), (int)luaL_optinteger(L, 4, 14),
                                arg_color(L, 5));
    lua_pushinteger(L, n);
    return 1;
}

static int l_scr_present(lua_State *L)
{
    bool ok = miniapp_screen_present();
    if (ok) {
        s_present_cnt++;
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static const luaL_Reg s_screen_lib[] = {
    { "begin", l_scr_begin },
    { "rect", l_scr_rect },
    { "circle", l_scr_circle },
    { "line", l_scr_line },
    { "arc", l_scr_arc },
    { "text", l_scr_text },
    { "present", l_scr_present },
    { NULL, NULL },
};

/* ---- input.* 绑定 ----
 * input.pop()   → 返回 key, evt；没事件返回 nil
 * input.count() → 队列里还剩多少事件
 * key：0=SET 1=MODE 2=VOL- 3=VOL+
 * evt：0=按下 1=抬起 2=单击 3=双击 4=长按结束
 */
static int l_in_pop(lua_State *L)
{
    int packed = 0;
    if (!input_pop(&packed)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, packed & 0xFF);
    lua_pushinteger(L, (packed >> 8) & 0xFF);
    return 2;
}

static int l_in_count(lua_State *L)
{
    lua_pushinteger(L, miniapp_input_count());
    return 1;
}

static const luaL_Reg s_input_lib[] = {
    { "pop", l_in_pop },
    { "count", l_in_count },
    { NULL, NULL },
};

/* ---- touch.* 绑定 ----
 * touch.pop()   → 返回 x, y, evt；没事件返回 nil
 *                evt：0=按下 1=移动 2=抬起
 * touch.count() → 队列里还剩多少触点
 * touch.down()  → 当前是否有手指按在屏上（true/false）
 */
static int l_touch_pop(lua_State *L)
{
    int x = 0, y = 0, e = 0;
    if (!touch_pop(&x, &y, &e)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, x);
    lua_pushinteger(L, y);
    lua_pushinteger(L, e);
    return 3;
}

static int l_touch_count(lua_State *L)
{
    lua_pushinteger(L, miniapp_touch_count());
    return 1;
}

static int l_touch_down(lua_State *L)
{
    lua_pushboolean(L, s_t_down != 0);
    return 1;
}

static const luaL_Reg s_touch_lib[] = {
    { "pop", l_touch_pop },
    { "count", l_touch_count },
    { "down", l_touch_down },
    { NULL, NULL },
};

/* ---- app.exit()：让宿主页退出当前小应用（MODE 键 / 触摸按钮都可用） ---- */
static int l_app_exit(lua_State *L)
{
    (void)L;
    void (*cb)(void) = s_exit_cb;
    if (cb != NULL) {
        cb();
    }
    return 0;
}

static const luaL_Reg s_app_lib[] = {
    { "exit", l_app_exit },
    { NULL, NULL },
};

/* 受控开库：base/table/string/math/utf8，禁 io/os/package/debug/coroutine */
static void open_controlled_libs(lua_State *L)
{
    luaL_requiref(L, "_G", luaopen_base, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
    lua_pop(L, 1);

    /* base 里带进来的文件/字节码入口必须摘掉，否则沙箱形同虚设 */
    static const char *const banned[] = { "dofile", "loadfile", "load", "require", NULL };
    for (int i = 0; banned[i] != NULL; i++) {
        lua_pushnil(L);
        lua_setglobal(L, banned[i]);
    }

    lua_newtable(L);
    luaL_setfuncs(L, s_screen_lib, 0);
    lua_setglobal(L, "screen");

    lua_newtable(L);
    luaL_setfuncs(L, s_input_lib, 0);
    lua_setglobal(L, "input");

    lua_newtable(L);
    luaL_setfuncs(L, s_touch_lib, 0);
    lua_setglobal(L, "touch");

    lua_newtable(L);
    luaL_setfuncs(L, s_app_lib, 0);
    lua_setglobal(L, "app");

    lua_newtable(L);
    luaL_setfuncs(L, s_sound_lib, 0);
    lua_setglobal(L, "sound");

    miniapp_input_flush();     /* 新 VM 不吃旧应用的残按键 */
    miniapp_touch_flush();
}

/* ============================================================
 *  下载 + 校验
 * ============================================================ */

static const char *download_source(const mi_req_t *r, uint8_t **out_buf, int *out_len)
{
    *out_buf = NULL;
    *out_len = 0;

    uint8_t *buf = heap_caps_malloc((size_t)r->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return "oom";
    }

    esp_http_client_config_t cfg = {
        .url = r->url,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        heap_caps_free(buf);
        return "http_fail";
    }

    const char *reason = NULL;
    int got = 0;
    if (esp_http_client_open(cli, 0) != ESP_OK) {
        reason = "http_fail";
        goto out;
    }
    int clen = esp_http_client_fetch_headers(cli);
    if (esp_http_client_get_status_code(cli) != 200) {
        ESP_LOGW(TAG, "download HTTP %d", esp_http_client_get_status_code(cli));
        reason = "http_fail";
        goto out;
    }
    if (clen > 0 && clen != r->size) {
        ESP_LOGW(TAG, "content-length %d != size %d", clen, r->size);
        reason = "bad_size";
        goto out;
    }
    while (got < r->size) {
        int n = esp_http_client_read(cli, (char *)buf + got, r->size - got);
        if (n < 0) {
            reason = "http_fail";
            goto out;
        }
        if (n == 0) {
            break;  /* EOF 提前 */
        }
        got += n;
    }
    if (got != r->size) {
        ESP_LOGW(TAG, "got %d B, want %d B", got, r->size);
        reason = "bad_size";
        goto out;
    }

out:
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (reason != NULL) {
        heap_caps_free(buf);
        return reason;
    }
    *out_buf = buf;
    *out_len = got;
    return NULL;
}

static bool md5_matches(const uint8_t *buf, int len, const char *want)
{
    if (want == NULL || want[0] == '\0') {
        return true; /* 没给 hash 就不校验 */
    }
    uint8_t digest[ESP_ROM_MD5_DIGEST_LEN];
    md5_context_t ctx;
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, buf, (uint32_t)len);
    esp_rom_md5_final(digest, &ctx);

    char hex[33];
    for (int i = 0; i < 16; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    return strcmp(hex, want) == 0;
}

/* ============================================================
 *  源码落盘 → M2-1 起交给 miniapp_store（目录化 + 原子写入）
 * ============================================================ */

/* ============================================================
 *  VM 生命周期
 * ============================================================ */

static void vm_teardown_locked(void)
{
    if (s_L != NULL) {
        lua_close(s_L);
        s_L = NULL;
    }
    s_cur_id[0] = '\0';
    s_cur_ver[0] = '\0';
    s_cur_name[0] = '\0';
    miniapp_screen_hide();
}

static const char *vm_build(const mi_req_t *r, const uint8_t *src, int len)
{
    lua_State *L = lua_newstate(mi_alloc, NULL);
    if (L == NULL) {
        return "oom";
    }
    open_controlled_libs(L);

    /* ★ UTF-8 BOM 会让 Lua 第 1 行就报 `unexpected symbol near '<\239>'`，
     *   云端/编辑器产出的源码很可能带 BOM，编译前统一跳过。 */
    if (len >= 3 && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF) {
        src += 3;
        len -= 3;
    }

    if (luaL_loadbufferx(L, (const char *)src, (size_t)len, "@miniapp", "t") != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        ESP_LOGE(TAG, "load failed: %s", msg != NULL ? msg : "?");
        lua_close(L);
        return "bad_source";
    }

    s_present_cnt = 0;
    s_tick_err = 0;

    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {   /* 顶层执行（只定义函数） */
        const char *msg = lua_tostring(L, -1);
        ESP_LOGE(TAG, "toplevel failed: %s", msg != NULL ? msg : "?");
        lua_close(L);
        return "bad_source";
    }

    lua_getglobal(L, "on_tick");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        ESP_LOGE(TAG, "on_tick missing");
        lua_close(L);
        return "bad_source";
    }
    lua_pop(L, 1);

    lua_getglobal(L, "on_start");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            const char *msg = lua_tostring(L, -1);
            ESP_LOGE(TAG, "on_start failed: %s", msg != NULL ? msg : "?");
            lua_close(L);
            return "bad_source";
        }
    } else {
        lua_pop(L, 1);
    }

    /* 首帧：必须真的提交成功，否则屏幕全黑却回执"装好了" */
    lua_getglobal(L, "on_tick");
    lua_pushinteger(L, MI_TICK_MS);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        ESP_LOGE(TAG, "first tick failed: %s", msg != NULL ? msg : "?");
        lua_close(L);
        return "bad_source";
    }
    if (s_present_cnt == 0) {
        ESP_LOGE(TAG, "no screen.present() in first tick");
        lua_close(L);
        return "no_frame";
    }

    /* 候选全部通过 → 原子切换 */
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    lua_State *old = s_L;
    s_L = L;
    snprintf(s_cur_id, sizeof(s_cur_id), "%s", r->id);
    snprintf(s_cur_ver, sizeof(s_cur_ver), "%s", r->version);
    snprintf(s_cur_name, sizeof(s_cur_name), "%s", r->name);
    xSemaphoreGive(s_mtx);

    if (old != NULL) {
        lua_close(old);      /* mtx 已保证 tick 任务碰不到旧 VM */
    }
    return NULL;
}

/* ============================================================
 *  安装（在 miniapp_task 里执行）
 * ============================================================ */

/**
 * 首帧屏障：等 LVGL 真的画出一帧（miniapp_screen_render 会递增计数）。
 * 本任务只是让出 CPU，绘制在 LVGL 线程里完成，所以这里必须轮询而不能阻塞。
 */
static bool mi_wait_first_draw(uint32_t timeout_ms)
{
    uint32_t base = miniapp_screen_draw_count();
    TickType_t t0 = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(timeout_ms);

    while (xTaskGetTickCount() - t0 < limit) {
        if (miniapp_screen_draw_count() != base) {
            ESP_LOGI(TAG, "first frame drawn (base=%u)", base);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "first draw timeout (base=%u)", base);
    return false;
}

static void do_install(const mi_req_t *r)
{
    uint8_t *src = NULL;
    int len = 0;

    ESP_LOGI(TAG, "%s %s %s (%d B)",
             r->from_store ? "launch(local)" : "install(net)", r->id, r->version, r->size);

    if (!miniapp_screen_init()) {
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"no_display\",\"app\":\"%s\"}", r->id);
        return;
    }

    const char *reason = NULL;
    if (r->from_store) {
        /* ★ M2-1：离线启动 —— 源码就在 littlefs 仓库里，不碰网络 */
        if (!mi_store_load(r->id, &src, &len)) {
            snprintf(s_verdict, sizeof(s_verdict),
                     "{\"ok\":false,\"reason\":\"not_found\",\"app\":\"%s\"}", r->id);
            return;
        }
        ESP_LOGI(TAG, "loaded %s from store (%d B)", r->id, len);
    } else {
        reason = download_source(r, &src, &len);
        if (reason != NULL) {
            snprintf(s_verdict, sizeof(s_verdict),
                     "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
            return;
        }
        if (!md5_matches(src, len, r->hash)) {
            heap_caps_free(src);
            snprintf(s_verdict, sizeof(s_verdict),
                     "{\"ok\":false,\"reason\":\"bad_hash\",\"app\":\"%s\"}", r->id);
            return;
        }
    }

    reason = vm_build(r, src, len);
    if (reason != NULL) {
        heap_caps_free(src);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
        return;
    }

    if (!r->from_store) {
        /* 只在编译通过后才落盘（候选 VM 语义：坏源码不进仓库） */
        mi_store_save(r->id, r->version, r->name, r->hash, src, len);
    }
    heap_caps_free(src);

    ESP_LOGI(TAG, "installed %s (%s) lua_bytes=%u", r->id, r->name,
             (unsigned)s_lua_bytes);

    /* ★ A 阶段单应用独占：装好就进宿主页面（已在页内就别重复压栈） */
    if (PageManager_GetCurrent() != &Page_Miniapp) {
        ESP_LOGI(TAG, "open miniapp page for %s", r->id);
        PageManager_Load(&Page_Miniapp);
    }

    /*
     * ★ 首帧屏障（对齐例程 miniapp_ui_wait_frame）：
     * 例程要"页面已 open 且首帧已 apply"才回成功，否则报
     * failed to show miniapp frame。这里等价地等 draw_count 增长，
     * 证明 DRAW_MAIN 真把这一帧画到屏上 —— 否则 ok:true 只代表"压栈了"，
     * 屏幕可能还是黑的（之前就吃过这个假回执）。
     */
    if (!mi_wait_first_draw(MI_FIRST_DRAW_MS)) {
        ESP_LOGE(TAG, "page drew no frame in %d ms", MI_FIRST_DRAW_MS);
        if (PageManager_GetCurrent() == &Page_Miniapp) {
            PageManager_Back();      /* 撤掉画不出东西的空页 */
        }
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"no_frame\",\"app\":\"%s\"}", r->id);
        return;
    }

    snprintf(s_verdict, sizeof(s_verdict),
             "{\"ok\":true,\"app\":\"%s\",\"version\":\"%s\",\"name\":\"%s\",\"size\":%d}",
             r->id, r->version, r->name, len);
}

/* ============================================================
 *  任务：安装 / 20ms tick 串行
 * ============================================================ */

/* ★ 2026-11-29：兼容"老式"回调 on_button_click(name)。
 * 云端模型写出来的应用大量用 on_button_click，而固件原本只给 input.pop()。
 * 两种风格并存：定义了 on_button_click 就由这里派发（消费掉单击事件）；
 * 没定义就把事件留在环里，应用自己 input.pop() 取。 */
static void dispatch_button_click(lua_State *L)
{
    lua_getglobal(L, "on_button_click");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;                       /* 让 input.pop 自己取，别抢 */
    }
    lua_pop(L, 1);

    static const char *const names[] = { "set", "mode", "vol_down", "vol_up" };
    int packed = 0;
    while (input_pop(&packed)) {
        int id = packed & 0xFF;
        int evt = (packed >> 8) & 0xFF;
        if (evt != 2 || id < 0 || id >= 4) {
            continue;                 /* 只派发单击，按下/抬起不打扰应用 */
        }
        lua_getglobal(L, "on_button_click");
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return;
        }
        lua_pushstring(L, names[id]);
        if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
            const char *msg = lua_tostring(L, -1);
            ESP_LOGE(TAG, "on_button_click error: %s", msg != NULL ? msg : "?");
            lua_pop(L, 1);
        }
    }
}

/* ★ 触点回调 on_touch(x, y, evt)：定义了就把环里的触点派发过去，
 *   没定义则留在环里由应用 num 的 touch.pop() 自己取。 */
static void dispatch_touch(lua_State *L)
{
    lua_getglobal(L, "on_touch");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pop(L, 1);

    int x = 0, y = 0, e = 0;
    while (touch_pop(&x, &y, &e)) {
        lua_getglobal(L, "on_touch");
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return;
        }
        lua_pushinteger(L, x);
        lua_pushinteger(L, y);
        lua_pushinteger(L, e);
        if (lua_pcall(L, 3, 0, 0) != LUA_OK) {
            const char *msg = lua_tostring(L, -1);
            ESP_LOGE(TAG, "on_touch error: %s", msg != NULL ? msg : "?");
            lua_pop(L, 1);
        }
    }
}

static void tick_once(void)
{
    if (!xSemaphoreTake(s_mtx, 0)) {
        return;
    }
    if (s_L != NULL) {
        dispatch_button_click(s_L);
        dispatch_touch(s_L);        lua_getglobal(s_L, "on_tick");
        if (lua_isfunction(s_L, -1)) {
            lua_pushinteger(s_L, MI_TICK_MS);
            if (lua_pcall(s_L, 1, 0, 0) != LUA_OK) {
                const char *msg = lua_tostring(s_L, -1);
                ESP_LOGE(TAG, "on_tick error: %s", msg != NULL ? msg : "?");
                lua_pop(s_L, 1);
                if (++s_tick_err >= MI_MAX_TICK_ERR) {
                    ESP_LOGE(TAG, "too many tick errors, teardown");
                    vm_teardown_locked();
                }
            } else {
                s_tick_err = 0;
            }
        } else {
            lua_pop(s_L, 1);
        }
    }
    xSemaphoreGive(s_mtx);
}

static void miniapp_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "runtime task up (tick %dms, lua budget %dKB)",
             MI_TICK_MS, MI_LUA_BUDGET / 1024);

    for (;;) {
        if (s_stop_req) {
            s_stop_req = false;
            if (xSemaphoreTake(s_mtx, portMAX_DELAY)) {
                if (s_L != NULL) {
                    ESP_LOGI(TAG, "teardown %s (page closed)", s_cur_id);
                }
                vm_teardown_locked();
                xSemaphoreGive(s_mtx);
            }
            continue;
        }
        if (xQueueReceive(s_req_q, &s_req, 0) == pdPASS) {
            do_install(&s_req);
            if (!s_req.no_ack) {
                xSemaphoreGive(s_done);   /* 异步请求不回信号，免得下次同步调用吃残值 */
            }
            continue;
        }
        tick_once();
        vTaskDelay(pdMS_TO_TICKS(MI_TICK_MS));
    }
}

/* ============================================================
 *  对外
 * ============================================================ */

esp_err_t miniapp_runtime_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
    }
    if (s_req_q == NULL) {
        s_req_q = xQueueCreate(1, sizeof(mi_req_t));
    }
    if (s_done == NULL) {
        s_done = xSemaphoreCreateBinary();
    }
    if (s_mtx == NULL || s_req_q == NULL || s_done == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* ★ 内部 RAM 栈（不是 PSRAM）：落盘走 flash，PSRAM 栈会触发
     *   cache_disable 的栈合理性断言。8 KB 实测够用；12 KB 在 AFE 起来后
     *   经常连一块连续 internal 都拿不到（task create failed → 应用再也打不开）。 */
    if (xTaskCreate(miniapp_task, "miniapp", MI_TASK_STACK, NULL, 4,
                    &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed (%d B internal)", MI_TASK_STACK);
        s_task = NULL;
        /* 关键：队列留着会永远"满"，后续 launch 一律 busy —— 收掉重来 */
        vQueueDelete(s_req_q);
        s_req_q = NULL;
        vSemaphoreDelete(s_done);
        s_done = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t miniapp_runtime_install(const char *id, const char *version,
                                  const char *name, const char *url,
                                  int size, const char *hash,
                                  char *verdict, size_t verdict_cap,
                                  uint32_t timeout_ms)
{
    if (id == NULL || url == NULL || hash == NULL || verdict == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (size <= 0 || size > MI_MAX_SRC || strlen(url) >= MI_URL_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (miniapp_runtime_start() != ESP_OK) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"oom\"}");
        return ESP_FAIL;
    }

    /* ★ 栈预算：本函数由 ai_action（7168 B 内部栈）同步调用，mi_req_t 即使
     *   收窄后也有 ~600 B，叠上引擎帧就危险 —— 用静态缓冲，不占调用方栈。
     *   并发由队列深度 1 + 引擎单线程 tools/call 保证，无需额外锁。 */
    mi_req_t *req = &s_install_req;
    memset(req, 0, sizeof(*req));
    snprintf(req->id, sizeof(req->id), "%s", id);
    snprintf(req->version, sizeof(req->version), "%s", version != NULL ? version : "1");
    snprintf(req->name, sizeof(req->name), "%s", name != NULL ? name : "小应用");
    snprintf(req->url, sizeof(req->url), "%s", url);
    snprintf(req->hash, sizeof(req->hash), "%s", hash);
    req->size = size;

    /* 队列只允许一条：忙就直接回 busy，别把引擎线程排死 */
    if (xQueueSend(s_req_q, req, 0) != pdPASS) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"busy\"}");
        return ESP_ERR_INVALID_STATE;
    }

    if (timeout_ms == 0) {
        timeout_ms = 15000;
    }
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"timeout\"}");
        return ESP_ERR_TIMEOUT;
    }

    snprintf(verdict, verdict_cap, "%s", s_verdict);
    return ESP_OK;
}

esp_err_t miniapp_runtime_launch_async(const char *id)
{
    if (id == NULL || !mi_store_exists(id)) {
        return ESP_ERR_NOT_FOUND;
    }
    if (miniapp_runtime_start() != ESP_OK) {
        return ESP_FAIL;
    }
    mi_req_t *req = &s_launch_req;
    memset(req, 0, sizeof(*req));
    snprintf(req->id, sizeof(req->id), "%s", id);
    snprintf(req->version, sizeof(req->version), "1");
    snprintf(req->name, sizeof(req->name), "%s", id);
    req->from_store = true;
    req->no_ack = true;
    if (xQueueSend(s_req_q, req, 0) != pdPASS) {
        return ESP_ERR_INVALID_STATE;      /* busy */
    }
    return ESP_OK;
}

bool miniapp_runtime_is_active(void)
{
    return s_L != NULL;
}

esp_err_t miniapp_runtime_launch(const char *id, char *verdict, size_t verdict_cap,
                                 uint32_t timeout_ms)
{
    if (id == NULL || verdict == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mi_store_exists(id)) {
        snprintf(verdict, verdict_cap,
                 "{\"ok\":false,\"reason\":\"not_found\",\"app\":\"%s\"}", id);
        return ESP_ERR_NOT_FOUND;
    }
    if (miniapp_runtime_start() != ESP_OK) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"oom\"}");
        return ESP_FAIL;
    }

    mi_req_t *req = &s_launch_req;
    memset(req, 0, sizeof(*req));
    snprintf(req->id, sizeof(req->id), "%s", id);
    snprintf(req->version, sizeof(req->version), "1");
    snprintf(req->name, sizeof(req->name), "%s", id);
    req->from_store = true;

    if (xQueueSend(s_req_q, req, 0) != pdPASS) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"busy\"}");
        return ESP_ERR_INVALID_STATE;
    }
    if (timeout_ms == 0) {
        timeout_ms = 15000;
    }
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"timeout\"}");
        return ESP_ERR_TIMEOUT;
    }
    snprintf(verdict, verdict_cap, "%s", s_verdict);
    return ESP_OK;
}

const char *miniapp_runtime_current_id(void)
{
    return s_cur_id;
}

void miniapp_runtime_page_closed(void)
{
    s_stop_req = true;
}
