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
#include "cap_lua.h"          /* S18：官方 display 模块的退出清理垫片 */
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_rom_md5.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "middleware/periph/fs_service.h"
#include "middleware/audio/audio_service.h"
#include "miniapp_screen.h"
#include "miniapp_store.h"
#include "mi_modules.h"
#include "page_manager.h"
#include "ui/page_miniapp.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "esp_timer.h"
#include "platform/task_ext.h"

#define TAG "MINIAPP_RT"

#define MI_MAX_SRC        65536
#define MI_LUA_BUDGET     (256 * 1024)
#define MI_LUA_BUDGET_CLAW (512 * 1024)  /* 生态包：sprite 常驻 + 多脚本，256K 不够 */
#define MI_TASK_STACK     (12 * 1024)  /* ★ 2026-12-17：必须与 TASK_INT_STATIC(s_mi, 12*1024)
                                        *   的实际栈尺寸一致！2026-12-10 把静态池加到 12 KB 时漏改了
                                        *   这个宏，任务实际仍只按 8 KB 创建；简单应用（计时器）能跑，
                                        *   稍复杂的生成应用（接糖果 2.3 KB 源码）在 Lua 解析阶段就
                                        *   Stack protection fault（实测栈边界 8056 B）。
                                        *   仍为内部 RAM（littlefs 读会关 cache，不能放 PSRAM）。 */
#define MI_TICK_MS        20
#define MI_MAX_TICK_ERR   3
#define MI_FIRST_DRAW_MS  2000    /* 首帧屏障上限（例程 wait_frame 同值） */
#define MI_URL_MAX        512     /* 云端下发的是网关短链，512 足够（曾用 2048，
                                     * 导致 mi_req_t 在 ai_action 的 7KB 栈上溢出） */

/* Lua 计数钩子（定义在 s_stop_req 声明之后，见下） */
static void lua_tick_yield(lua_State *L, lua_Debug *ar);

typedef struct {
    char id[65];
    char version[33];
    char name[65];
    char url[MI_URL_MAX];         /* v1：单文件 URL；v2：包根 URL（base_url） */
    char hash[33];                /* v1：整文件 MD5；v2：可空 */
    int size;                     /* v1：文件字节数；v2：manifest total_size（0=未知） */
    bool from_store;              /* true = 不走网络，直接从仓库读源码 */
    bool pkg;                     /* true = v2 目录包安装（清单 + 逐文件） */
    bool no_ack;                  /* true = 异步请求，处理完不回 s_done（避免残留信号） */
} mi_req_t;

static lua_State *s_L;
static char s_cur_id[65];
static char s_cur_ver[33];
static char s_cur_name[65];

static SemaphoreHandle_t s_mtx;      /* 保护 s_L 与 on_tick */
static QueueHandle_t s_req_q;
static SemaphoreHandle_t s_done;
static TaskHandle_t s_task;
/* ★ 2026-12-10：任务改成"静态创建 + 栈放 .bss"，把 8 KB 从堆里挪到链接期
 *   （读 littlefs 会关 cache，栈在 PSRAM 上必断言，所以只能内部）。
 *   2026-12-10 晚（S18 真机验收）：官方 display 后端上线后实测 used=6652 B，
 *   栈报告给出 need=10240 —— 官方 display 的 DFN1 字库解析 + span 光栅器比旧
 *   facade 更深，8 KB 只剩 ~1.5 KB 余量。放到 10240。
 *   2026-12-10 深夜（复验）：8 KB 版实测峰值 8700 B，即旧尺寸**会溢出 508 B**；
 *   10240 版峰值仍是 8700（余 15%），报表 ×1.5 口径要给到 13312。
 *   取 12288（12 KB）：峰值 + 41% 余量，比报表口径省 1 KB 内部 RAM —— 内部 RAM
 *   是这块板子的稀缺资源（启动完成时只剩 ~17 KB），这里不为凑整多占。 */
TASK_INT_STATIC(s_mi, 12 * 1024);
static bool         s_stack_psram;
static mi_req_t s_req;               /* 队列只允许一条，复用同一块内存 */
static mi_req_t s_install_req;       /* 安装参数暂存（留在 .bss，别占 ai_action 栈） */
static mi_req_t s_launch_req;        /* 本地启动参数（只带 id，源码从 store 读） */
static char s_verdict[256];
static size_t s_lua_bytes;
static size_t s_budget = MI_LUA_BUDGET;
static bool s_claw_mode;              /* 当前/最近一次应用是否为生态自持主循环 */
static bool s_claw_launched;          /* 本次 vm_build 已在原地跑完 claw 循环 */
static char s_cur_dir[256];           /* 当前应用目录（SD 可执行根） */
static volatile int s_tick_err;
static volatile int s_present_cnt;
static volatile bool s_stop_req;      /* 宿主页面已关 → 下一轮 tick 前回收 VM */

/* Lua 计数钩子：平时只让出 CPU，不改脚本语义。
 * 生态包（snake_game / neon_strike 等）在自己 while 主循环里长期占住 runtime 任务，
 * 没有让出点会饿死 IDLE0 → task_wdt 复位。 */
static void lua_tick_yield(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    /* ★ 2026-12-10 深夜（真机验收）：宿主页已关（用户按 MODE / PageManager_Back）时，
     *   runtime 的 for(;;) 顶部那句 s_stop_req 检查根本没机会执行 —— 因为脚本自己的
     *   while 主循环还卡在 lua_pcall 里没返回。neon_strike 这类不自查 app.exit() 的包
     *   会一直画、一直提交（提交侧此时已被静默丢弃），CPU 白烧，实测把 IDLE0 饿到
     *   task_wdt 触发、后续 launch 全部 "runtime busy"。
     *   原来的"停止"其实是靠 present 失败抛 Lua 错误误打误撞实现的 —— 把那条错误
     *   静默掉之后这个副作用就没了，所以在这里显式 abort：带 "stopped" 字样的错误
     *   会被 claw 分支识别为正常停止（不打 ERROR、不算 bad_source）。 */
    if (s_stop_req) {
        luaL_error(L, "stopped by host");
    }
    vTaskDelay(1);
}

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
static volatile int s_snap_down;       /* display:touch() 快照：按下中 */
static volatile int s_snap_x, s_snap_y;

static volatile int s_stat_keys;
static volatile int s_stat_touches;
static void (*volatile s_exit_cb)(void);
static volatile int s_snd_ok;
static volatile int s_snd_fail;

void miniapp_runtime_set_exit_cb(void (*cb)(void))
{
    s_exit_cb = cb;
}

void miniapp_runtime_request_exit(void)
{
    void (*cb)(void) = s_exit_cb;
    if (cb != NULL) {
        cb();                   /* 宿主页：置 s_exit_req，下一拍 PageManager_Back */
        return;
    }
    s_stop_req = true;          /* 没有宿主页：下一轮 tick 直接回收 VM */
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
        /* 音效任务只走 I2S 写，不碰 flash 写 ⇒ 栈放 PSRAM（3 KB 让给内部） */
        s_snd_task = task_ext_create(sound_task, "mi_snd", 3072, NULL, 1, 1);
        if (s_snd_task == NULL) {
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
    if (evt == MI_TOUCH_UP) {
        s_snap_down = 0;
    } else {
        s_snap_down = 1;
        s_snap_x = x;
        s_snap_y = y;
    }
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

bool miniapp_runtime_is_claw_mode(void) { return s_claw_mode; }
bool miniapp_runtime_stop_requested(void) { return s_stop_req; }
const char *miniapp_runtime_app_dir(void)
{
    return s_cur_dir[0] != '\0' ? s_cur_dir : NULL;
}
int miniapp_runtime_touch_snapshot(int ids[], int xs[], int ys[], int max)
{
    if (max <= 0 || !s_snap_down) {
        return 0;
    }
    ids[0] = 0;
    xs[0] = s_snap_x;
    ys[0] = s_snap_y;
    return 1;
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
        if (s_lua_bytes + nsize > s_budget) {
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
    if (s_lua_bytes - old + nsize > s_budget) {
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

/* ★ 2026-12-17：screen.* 的坐标/半径/线宽/字号接受任意 Lua 数字并四舍五入成整数。
 *   原因：生成的游戏常用 float 计算位置（c.y = c.y + vy * dt_ms），Lua 5.4 的
 *   luaL_checkinteger 遇到 12.34 会直接抛 "number has no integer representation"，
 *   应用连续 3 个 tick 报错被 teardown，屏幕就停在第一帧（看似卡死/残留）。
 *   这里改成容错取整，既兼容整数也不再把小数挡在门外。 */
static int arg_int(lua_State *L, int idx)
{
    lua_Number v = luaL_checknumber(L, idx);
    return (int)(v >= 0 ? v + 0.5 : v - 0.5);
}

static int arg_optint(lua_State *L, int idx, int def)
{
    if (lua_isnoneornil(L, idx)) {
        return def;
    }
    lua_Number v = luaL_checknumber(L, idx);
    return (int)(v >= 0 ? v + 0.5 : v - 0.5);
}

static uint32_t arg_color(lua_State *L, int idx)
{
    return (uint32_t)arg_int(L, idx) & 0xFFFFFFu;
}

static int l_scr_begin(lua_State *L)
{
    (void)L;
    miniapp_screen_begin(true);   /* legacy API：每帧清屏，应用自己重画全部 */
    return 0;
}

static int l_scr_rect(lua_State *L)
{
    miniapp_screen_rect(arg_int(L, 1), arg_int(L, 2),
                        arg_int(L, 3), arg_int(L, 4),
                        arg_color(L, 5));
    return 0;
}

static int l_scr_circle(lua_State *L)
{
    miniapp_screen_circle(arg_int(L, 1), arg_int(L, 2),
                          arg_int(L, 3), arg_color(L, 4));
    return 0;
}

static int l_scr_line(lua_State *L)
{
    int w = arg_optint(L, 6, 1);
    miniapp_screen_line(arg_int(L, 1), arg_int(L, 2),
                        arg_int(L, 3), arg_int(L, 4),
                        arg_color(L, 5), w);
    return 0;
}

static int l_scr_arc(lua_State *L)
{
    int w = arg_optint(L, 7, 1);
    miniapp_screen_arc(arg_int(L, 1), arg_int(L, 2),
                       arg_int(L, 3), arg_int(L, 4),
                       arg_int(L, 5), arg_color(L, 6), w);
    return 0;
}

static int l_scr_text(lua_State *L)
{
    int n = miniapp_screen_text(arg_int(L, 1), arg_int(L, 2),
                                luaL_checkstring(L, 3), arg_optint(L, 4, 14),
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

    /* S17：生态包契约（require/loadfile/io/debug/storage/json/system/delay + display） */
    mi_modules_install(L);

    miniapp_input_flush();     /* 新 VM 不吃旧应用的残按键 */
    miniapp_touch_flush();
}

/* ============================================================
 *  args 注入（launcher.json 的 args 对象 → 全局 args 表）
 * ============================================================ */

static void push_json_value(lua_State *L, const cJSON *v)
{
    if (v == NULL) {
        lua_pushnil(L);
    } else if (cJSON_IsObject(v)) {
        lua_newtable(L);
        for (const cJSON *c = v->child; c != NULL; c = c->next) {
            push_json_value(L, c);
            lua_setfield(L, -2, (c->string != NULL) ? c->string : "");
        }
    } else if (cJSON_IsArray(v)) {
        lua_newtable(L);
        int i = 1;
        for (const cJSON *c = v->child; c != NULL; c = c->next) {
            push_json_value(L, c);
            lua_rawseti(L, -2, i++);
        }
    } else if (cJSON_IsString(v)) {
        lua_pushstring(L, v->valuestring != NULL ? v->valuestring : "");
    } else if (cJSON_IsBool(v)) {
        lua_pushboolean(L, cJSON_IsTrue(v));
    } else if (cJSON_IsNumber(v)) {
        lua_pushnumber(L, v->valuedouble);
    } else {
        lua_pushnil(L);
    }
}

static void inject_args(lua_State *L, const char *args_json)
{
    lua_newtable(L);
    if (args_json != NULL && args_json[0] != '\0') {
        cJSON *a = cJSON_Parse(args_json);
        if (cJSON_IsObject(a)) {
            lua_pop(L, 1);              /* 丢掉空表，换成真实 args */
            push_json_value(L, a);
        }
        cJSON_Delete(a);
    }
    lua_setglobal(L, "args");
}

/* ============================================================
 *  下载 + 校验
 * ============================================================ */

/**
 * 通用 HTTP GET（明文/HTTPS 均可）。max=0 表示只按 Content-Length 分配。
 * 成功时 *out 为 PSRAM 缓冲，调用方 heap_caps_free。
 * @return NULL 成功，否则返回 reason 字符串（http_fail/oom/bad_size/no_len）
 */
static const char *http_get(const char *url, int max, uint8_t **out, int *out_len)
{
    *out = NULL;
    *out_len = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .keep_alive_enable = false,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return "http_fail";
    }

    const char *reason = NULL;
    uint8_t *buf = NULL;
    int cap = max;
    int got = 0;

    if (esp_http_client_open(cli, 0) != ESP_OK) {
        reason = "http_fail";
        goto out;
    }
    int clen = esp_http_client_fetch_headers(cli);
    if (esp_http_client_get_status_code(cli) != 200) {
        ESP_LOGW(TAG, "GET %s -> HTTP %d", url, esp_http_client_get_status_code(cli));
        reason = "http_fail";
        goto out;
    }
    if (cap <= 0) {
        if (clen < 0) {
            reason = "no_len";
            goto out;
        }
        cap = clen;
    } else if (clen > 0 && clen > cap) {
        ESP_LOGW(TAG, "content-length %d > cap %d", clen, cap);
        reason = "bad_size";
        goto out;
    }
    if (cap <= 0 || cap > MI_MAX_SRC) {
        reason = "bad_size";
        goto out;
    }

    buf = heap_caps_malloc((size_t)cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        reason = "oom";
        goto out;
    }
    while (got < cap) {
        int n = esp_http_client_read(cli, (char *)buf + got, cap - got);
        if (n < 0) {
            reason = "http_fail";
            goto out;
        }
        if (n == 0) {
            break;                     /* EOF */
        }
        got += n;
    }
    if (got <= 0) {
        reason = "bad_size";
        goto out;
    }

out:
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (reason != NULL) {
        if (buf != NULL) {
            heap_caps_free(buf);
        }
        return reason;
    }
    *out = buf;
    *out_len = got;
    return NULL;
}

static const char *download_source(const mi_req_t *r, uint8_t **out_buf, int *out_len)
{
    const char *reason = http_get(r->url, r->size, out_buf, out_len);
    if (reason != NULL) {
        return reason;
    }
    if (*out_len != r->size) {
        ESP_LOGW(TAG, "got %d B, want %d B", *out_len, r->size);
        heap_caps_free(*out_buf);
        *out_buf = NULL;
        *out_len = 0;
        return "bad_size";
    }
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
        /* ★ S18：官方 display 模块的 `<close>`/会话不靠 GC 兜底 ——
         *   先跑它注册的退出清理（release screen → 解除 RAW 冻结），
         *   再 lua_close。否则下次进应用会撞 `display already open`、
         *   主 UI 也可能卡在 LVGL 冻结态。 */
        mi_cap_lua_run_exit_cleanup(s_L);
        lua_close(s_L);
        s_L = NULL;
    }
    s_cur_id[0] = '\0';
    s_cur_ver[0] = '\0';
    s_cur_name[0] = '\0';
    miniapp_screen_hide();
}

static const char *vm_build_ex(const mi_req_t *r, const uint8_t *src, int len,
                               const char *args_json, bool probe)
{
    s_cur_dir[0] = '\0';
    (void)mi_store_dir(r->id, s_cur_dir, sizeof(s_cur_dir));

    lua_State *L = lua_newstate(mi_alloc, NULL);
    if (L == NULL) {
        return "oom";
    }
    open_controlled_libs(L);

    /* ★ 官方语义：清单里的 args 作为全局 args 表注入 */
    inject_args(L, args_json);

    /* ★ UTF-8 BOM 会让 Lua 第 1 行就报 `unexpected symbol near '<\239>'`，
     *   云端/编辑器产出的源码很可能带 BOM，编译前统一跳过。 */
    if (len >= 3 && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF) {
        src += 3;
        len -= 3;
    }

    /* ★ 2026-12-09：chunkname 必须是**真实脚本路径**（@/sdcard/apps/<id>/scripts/main.lua）。
     *   生态包普遍用 debug.getinfo 的 source 字段反推自身目录（匹配以 @ 开头的路径），
     *   再拼 package.path；写死 "@miniapp" 会让它们直接 assert "cannot resolve XXX path"。 */
    char chunk[320];
    {
        mi_app_info_t info;
        const char *entry = "scripts/main.lua";
        if (mi_store_info(r->id, &info) && info.entry[0]) {
            entry = info.entry;
        }
        snprintf(chunk, sizeof(chunk), "@%s/%s",
                 s_cur_dir[0] ? s_cur_dir : "/littlefs/apps", entry);
    }

    if (luaL_loadbufferx(L, (const char *)src, (size_t)len, chunk, "t") != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        ESP_LOGE(TAG, "load failed: %s", msg != NULL ? msg : "?");
        lua_close(L);
        return "bad_source";
    }

    /* ★ 2026-12-09：安装期只验证语法，绝不能执行顶层代码。
     *   生态包顶层就是 while 主循环，probe 真跑会永久占住 runtime 任务。 */
    if (probe) {
        lua_close(L);
        return NULL;
    }

    s_verdict[0] = '\0';
    s_present_cnt = 0;
    s_tick_err = 0;
    s_claw_launched = false;

    /* 生态包从 SD/littlefs 启动：sprite 常驻，给更大的预算 */
    s_budget = r->from_store ? MI_LUA_BUDGET_CLAW : MI_LUA_BUDGET;

    /* 应用目录已在上电时填好（见函数开头），这里不再重复设置 */

    /* ★ 关键顺序：生态包（snake_game 等）顶层自带 while 主循环，
     *   下面的 lua_pcall 会一直跑到应用退出才返回。若等到 pcall 之后再开
     *   Page_Miniapp，页面永远起不来，屏幕就一直停在 APPS 列表（用户说的
     *   “双击进去卡死”）。所以必须在 pcall 之前把页和当前 id 准备好。 */
    if (PageManager_GetCurrent() != &Page_Miniapp) {
        ESP_LOGI(TAG, "open miniapp page for %s (pre-run)", r->id);
        PageManager_Load(&Page_Miniapp);
    }
    snprintf(s_cur_id, sizeof(s_cur_id), "%s", r->id);
    snprintf(s_cur_ver, sizeof(s_cur_ver), "%s", r->version);
    snprintf(s_cur_name, sizeof(s_cur_name), "%s", r->name);

    /* ★ 2026-12-09：生态包的顶层就是 `while true do ... end` 主循环，
     *   pcall 在应用整个生命周期里都不返回 —— runtime 任务（CPU0）没有让出点，
     *   会把 IDLE0 饿到 5 s 超时，task_wdt 直接复位（现象：进游戏几秒就"卡死重启"）。
     *   装一个计数钩子，每 5 万条 Lua 指令让出 1 tick：不改语义、不抛错，
     *   开销在 0.1 ms 量级，但能保证 IDLE/看门狗/LVGL 都有机会跑。 */
    lua_sethook(L, lua_tick_yield, LUA_MASKCOUNT, 50000);

    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {   /* 顶层执行（只定义函数） */
        const char *msg = lua_tostring(L, -1);
        ESP_LOGE(TAG, "toplevel failed: %s", msg != NULL ? msg : "?");
        lua_close(L);
        return "bad_source";
    }

    /* ---- 双模式：on_tick = legacy 帧回调；无 on_tick = 生态自持主循环 ---- */
    lua_getglobal(L, "on_tick");
    bool legacy = lua_isfunction(L, -1);
    lua_pop(L, 1);

    if (legacy) {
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
        s_claw_mode = false;
    } else {
        /* ---- 生态包：入口自己 while not exit do ... end ---- */
        s_claw_mode = true;
        lua_getglobal(L, "on_start");
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            lua_getglobal(L, "main");
            if (!lua_isfunction(L, -1)) {
                lua_pop(L, 1);
                lua_close(L);
                s_claw_mode = false;
                return "no_entry";
            }
        }

        if (probe) {
            lua_pop(L, 1);          /* 安装期只验证“能编译”，不真的跑游戏 */
            lua_close(L);
            s_claw_mode = false;
            return NULL;
        }

        /* 先把页开出来，Lua 循环里的 present 才有地方落 */
        if (PageManager_GetCurrent() != &Page_Miniapp) {
            PageManager_Load(&Page_Miniapp);
        }
        snprintf(s_cur_id, sizeof(s_cur_id), "%s", r->id);
        snprintf(s_cur_ver, sizeof(s_cur_ver), "%s", r->version);
        snprintf(s_cur_name, sizeof(s_cur_name), "%s", r->name);

        bool stopped = false;
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            const char *msg = lua_tostring(L, -1);
            stopped = (msg != NULL && strstr(msg, "stopped") != NULL);
            if (!stopped) {
                ESP_LOGE(TAG, "claw loop failed: %s", msg != NULL ? msg : "?");
            }
        }
        /* ★ S18：生态包退出时先把 display 会话收掉（解除 RAW 冻结 + 归还面板 fb），
         *   否则主 UI 会一直停在冻结态 / 下次进应用报 display already open。 */
        mi_cap_lua_run_exit_cleanup(L);
        lua_close(L);
        s_claw_mode = false;
        s_cur_id[0] = '\0';

        if (!stopped) {
            return "bad_source";
        }
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":true,\"app\":\"%s\",\"version\":\"%s\",\"name\":\"%s\","
                 "\"entry\":\"%s\",\"pkg\":false,\"claw\":true}",
                 r->id, r->version, r->name, "launcher.json");
        s_claw_launched = true;
        return NULL;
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

/* 包内相对路径校验（与 miniapp_store.c 的 rel_ok 同规则，用于拼 URL 前拦截） */
static bool rel_path_ok(const char *rel)
{
    if (rel == NULL || rel[0] == '\0' || rel[0] == '/' || strlen(rel) >= MI_APP_PATH_MAX) {
        return false;
    }
    if (strstr(rel, "..") != NULL || strchr(rel, '\\') != NULL || strstr(rel, "//") != NULL) {
        return false;
    }
    int segs = 1;
    for (const char *p = rel; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20) {
            return false;
        }
        if (c == '/') {
            if (p[1] == '\0' || p[1] == '/') {
                return false;
            }
            if (++segs > 4) {
                return false;
            }
            continue;
        }
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/** 编译通过之后：开页 + 首帧屏障 + 回执。返回 false 表示已写 no_frame 并回退。 */
static bool after_build_show(const mi_req_t *r, const char *entry, int size, bool pkg)
{
    ESP_LOGI(TAG, "%s %s (%s) lua_bytes=%u", pkg ? "installed(pkg)" : "installed",
             r->id, r->name, (unsigned)s_lua_bytes);

    if (PageManager_GetCurrent() != &Page_Miniapp) {
        ESP_LOGI(TAG, "open miniapp page for %s", r->id);
        PageManager_Load(&Page_Miniapp);
    }

    if (!mi_wait_first_draw(MI_FIRST_DRAW_MS)) {
        ESP_LOGE(TAG, "page drew no frame in %d ms", MI_FIRST_DRAW_MS);
        if (PageManager_GetCurrent() == &Page_Miniapp) {
            PageManager_Back();      /* 撤掉画不出东西的空页 */
        }
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"no_frame\",\"app\":\"%s\"}", r->id);
        return false;
    }

    snprintf(s_verdict, sizeof(s_verdict),
             "{\"ok\":true,\"app\":\"%s\",\"version\":\"%s\",\"name\":\"%s\","
             "\"size\":%d,\"entry\":\"%s\",\"pkg\":%s}",
             r->id, r->version, r->name, size,
             entry != NULL ? entry : "scripts/main.lua", pkg ? "true" : "false");
    return true;
}

static void do_install(const mi_req_t *r);

/**
 * v2 目录包安装：_metadata.json → 逐文件 → 校验 → 候选 VM → 原子切换 → 开页。
 * 与官方商店 store_worker.lua 的流程一致（清单驱动、staging、rename、publish）。
 */
static void install_pkg(const mi_req_t *r)
{
    static mi_req_t s_pkg_req;         /* 不占 8KB 任务栈：清单里的 name/version 回填用 */

    char meta_url[MI_URL_MAX + 18];
    snprintf(meta_url, sizeof(meta_url), "%s/_metadata.json", r->url);

    uint8_t *meta = NULL;
    int meta_len = 0;
    const char *reason = http_get(meta_url, MI_APP_MANIFEST_MAX, &meta, &meta_len);
    if (reason != NULL) {
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
        return;
    }

    cJSON *root = cJSON_Parse((const char *)meta);
    heap_caps_free(meta);
    meta = NULL;
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"bad_manifest\",\"app\":\"%s\"}", r->id);
        return;
    }

    cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "files");
    cJSON *jname = cJSON_GetObjectItemCaseSensitive(root, "name");
    cJSON *jmeta = cJSON_GetObjectItemCaseSensitive(root, "file_meta");
    cJSON *jtotal = cJSON_GetObjectItemCaseSensitive(root, "total_size");

    bool ok = cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0 &&
              cJSON_GetArraySize(files) <= MI_APP_MAX_FILES;
    if (ok && cJSON_IsString(jname) && jname->valuestring != NULL) {
        ok = (strcmp(jname->valuestring, r->id) == 0);
    }
    if (ok && jmeta != NULL) {
        ok = cJSON_IsObject(jmeta);
    }
    if (ok && jtotal != NULL) {
        ok = cJSON_IsNumber(jtotal) && jtotal->valueint > 0 &&
             jtotal->valueint <= MI_APP_MAX_PKG_BYTES;
    }
    if (!ok || !mi_pkg_begin(r->id)) {
        cJSON_Delete(root);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"bad_manifest\",\"app\":\"%s\"}", r->id);
        return;
    }

    bool saw_launcher = false;
    int total = 0;
    for (int i = 0; ok && i < cJSON_GetArraySize(files); i++) {
        cJSON *it = cJSON_GetArrayItem(files, i);
        if (!cJSON_IsString(it) || it->valuestring == NULL ||
            !rel_path_ok(it->valuestring)) {
            ok = false;
            reason = "bad_files";
            break;
        }
        const char *rel = it->valuestring;
        if (strcmp(rel, "launcher.json") == 0) {
            saw_launcher = true;
        }

        char url[MI_URL_MAX + MI_APP_PATH_MAX + 4];
        snprintf(url, sizeof(url), "%s/%s", r->url, rel);

        uint8_t *buf = NULL;
        int len = 0;
        reason = http_get(url, MI_APP_MAX_BYTES, &buf, &len);
        if (reason != NULL) {
            break;
        }

        /* file_meta 扩展：逐文件 size/md5 校验（官方包没有，退化为只看下载成功） */
        cJSON *fm = cJSON_GetObjectItemCaseSensitive(jmeta, rel);
        if (cJSON_IsObject(fm)) {
            cJSON *fsz = cJSON_GetObjectItemCaseSensitive(fm, "size");
            cJSON *fmd = cJSON_GetObjectItemCaseSensitive(fm, "md5");
            if (cJSON_IsNumber(fsz) && fsz->valueint != len) {
                ESP_LOGW(TAG, "%s size %d != meta %d", rel, len, fsz->valueint);
                heap_caps_free(buf);
                reason = "bad_size";
                break;
            }
            if (cJSON_IsString(fmd) && fmd->valuestring != NULL &&
                !md5_matches(buf, len, fmd->valuestring)) {
                ESP_LOGW(TAG, "%s md5 mismatch", rel);
                heap_caps_free(buf);
                reason = "bad_hash";
                break;
            }
        }

        if (!mi_pkg_write(r->id, rel, buf, len)) {
            heap_caps_free(buf);
            reason = "pkg_write";
            break;
        }
        total += len;
        heap_caps_free(buf);

        if (total > MI_APP_MAX_PKG_BYTES) {
            reason = "pkg_too_large";
            break;
        }
    }
    cJSON_Delete(root);

    if (ok && reason == NULL && !saw_launcher) {
        reason = "no_manifest";
    }
    if (reason != NULL) {
        mi_pkg_abort(r->id);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
        return;
    }

    /* 复检清单 + 取 entry（官方在这里校验 entry ∈ files、id==目录名） */
    char entry[MI_APP_PATH_MAX] = {0};
    char dname[MI_APP_NAME_MAX] = {0};
    char ver[MI_APP_VER_MAX] = {0};
    char args_json[512] = {0};
    char err[32] = {0};
    uint8_t *src = NULL;
    int slen = 0;
    if (!mi_pkg_entry(r->id, entry, sizeof(entry), &src, &slen,
                      dname, sizeof(dname), ver, sizeof(ver),
                      args_json, sizeof(args_json), err, sizeof(err))) {
        mi_pkg_abort(r->id);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", err, r->id);
        return;
    }

    /* ★ 能力预检（A）：生态包常 require("lvgl"/"storage"/"json"…)，本机没有。
       在装机阶段就拒绝并给出 unsupported_module:xxx，别等装上再报 bad_source。 */
    char merr[64] = {0};
    if (!mi_pkg_check_modules(r->id, merr, sizeof(merr))) {
        mi_pkg_abort(r->id);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}",
                 merr[0] ? merr : "bad_pkg", r->id);
        return;
    }

    memset(&s_pkg_req, 0, sizeof(s_pkg_req));
    s_pkg_req = *r;
    snprintf(s_pkg_req.name, sizeof(s_pkg_req.name), "%s", dname[0] ? dname : r->id);
    snprintf(s_pkg_req.version, sizeof(s_pkg_req.version), "%s", ver[0] ? ver : r->version);

    /* 候选 VM：坏包不进仓库，port/收尾都与单文件安装一致 */
    reason = vm_build_ex(&s_pkg_req, src, slen, args_json, true);
    heap_caps_free(src);
    if (reason != NULL) {
        mi_pkg_abort(r->id);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
        return;
    }

    if (!mi_pkg_commit(r->id, err, sizeof(err))) {
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"commit_%s\",\"app\":\"%s\"}", err, r->id);
        return;
    }

    /* 装好即启动：走 store 路径（SD 就地跑 / littlefs 拷贝），生态包在这里才真正开跑 */
    mi_req_t local = *r;
    local.from_store = true;
    local.pkg = false;
    local.url[0] = '\0';
    local.hash[0] = '\0';
    local.size = 0;
    do_install(&local);
}

static void do_install(const mi_req_t *r)
{
    uint8_t *src = NULL;
    int len = 0;

    s_stop_req = false;     /* 新启动：清掉上一页留下的退出请求 */

    ESP_LOGI(TAG, "%s %s %s (%d B)",
             r->from_store ? "launch(local)" : (r->pkg ? "install(pkg)" : "install(net)"),
             r->id, r->version, r->size);

    if (!r->from_store && r->pkg) {
        if (!miniapp_screen_init()) {
            snprintf(s_verdict, sizeof(s_verdict),
                     "{\"ok\":false,\"reason\":\"no_display\",\"app\":\"%s\"}", r->id);
            return;
        }
        install_pkg(r);
        return;
    }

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

    char args_json[512] = "{}";
    if (r->from_store) {
        (void)mi_store_args(r->id, args_json, sizeof(args_json));
    }

    /* 单文件安装（旧 /miniapp/deploy 链路）也做同一套预检 */
    if (!r->from_store) {
        char merr[64] = {0};
        if (mi_src_check_require((const char *)src, len, merr, sizeof(merr)) != NULL) {
            heap_caps_free(src);
            snprintf(s_verdict, sizeof(s_verdict),
                     "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}",
                     merr[0] ? merr : "unsupported_module", r->id);
            return;
        }
    }

    reason = vm_build_ex(r, src, len, args_json, false);
    if (reason != NULL) {
        heap_caps_free(src);
        snprintf(s_verdict, sizeof(s_verdict),
                 "{\"ok\":false,\"reason\":\"%s\",\"app\":\"%s\"}", reason, r->id);
        return;
    }
    if (s_claw_launched) {
        heap_caps_free(src);
        return;         /* claw 包已在原地跑完，回执由 vm_build 写好了 */
    }

    if (!r->from_store) {
        /* 只在编译通过后才落盘（候选 VM 语义：坏源码不进仓库） */
        mi_store_save(r->id, r->version, r->name, r->hash, src, len);
    }
    heap_caps_free(src);

    (void)after_build_show(r, "app.lua", len, false);
}

/* ============================================================
 *  任务：安装 / 20ms tick 串行
 * ============================================================ */

/* ★ 2026-11-29：兼容"老式"回调 on_button_click(name)。
 * 2026-12-01：新增官方风格 on_button(k, e)，k=0 SET / 1 MODE / 2 VOL- / 3 VOL+。
 *   · 定义了 on_button 就只走新接口（应用自己决定怎么用 e）；
 *   · 只定义 on_button_click 的老应用行为不变（收字符串名）；
 *   · 两者都没定义就把事件留在环里，应用自己 input.pop() 取。 */
static void dispatch_button_click(lua_State *L)
{
    lua_getglobal(L, "on_button");
    bool has_v2 = lua_isfunction(L, -1);
    lua_pop(L, 1);

    if (!has_v2) {
        lua_getglobal(L, "on_button_click");
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return;                       /* 让 input.pop 自己取，别抢 */
        }
        lua_pop(L, 1);
    }

    static const char *const names[] = { "set", "mode", "vol_down", "vol_up" };
    int packed = 0;
    while (input_pop(&packed)) {
        int id = packed & 0xFF;
        int evt = (packed >> 8) & 0xFF;
        if (evt != 2 || id < 0 || id >= 4) {
            continue;                 /* 只派发单击，按下/抬起不打扰应用 */
        }
        if (has_v2) {
            lua_getglobal(L, "on_button");
            if (!lua_isfunction(L, -1)) {
                lua_pop(L, 1);
                return;
            }
            lua_pushinteger(L, id);
            lua_pushinteger(L, evt);
            if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
                const char *msg = lua_tostring(L, -1);
                ESP_LOGE(TAG, "on_button error: %s", msg != NULL ? msg : "?");
                lua_pop(L, 1);
            }
        } else {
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
        /* 5 KB 栈是"能塞进 largest 洞"的最大值，必须盯水位：低于 512 B 就是快溢出了 */
        static uint32_t wm_n;
        if ((++wm_n % 500u) == 0u) {
            ESP_LOGI(TAG, "[stack] miniapp hwm=%u B",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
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
    /* ★★ 2026-12-10 定稿：**静态创建 + 栈放 .bss（内部 RAM）**。
     *   上一版把栈放 PSRAM，开机确实活下来了，但一 `launch` 小应用就复现硬断言：
     *     assert: spi_flash_disable_interrupts_caches_and_other_cpu
     *             cache_utils.c:114 (esp_task_stack_is_sane_cache_disabled())
     *   原因是禁区比"不写 flash"更大：**读也炸**。littlefs 的 launcher/脚本/字库
     *   走 esp_partition_read，同样要关 cache —— 关 cache 那一刻 IDF 会检查
     *   "当前任务栈是否在内部 RAM"，在 PSRAM 上直接 assert。
     *   ⇒ 本任务必须内部栈；改用 .bss 静态栈，仍然零 heap 分配、不切碎堆。
     *   代价：.bss 里固定 8 KB（总量与以前动态分配一样，只是提前到链接期）。 */
    memset(s_mi_stack, 0, MI_TASK_STACK);
    s_stack_psram = false;
    s_task = xTaskCreateStaticPinnedToCore(miniapp_task, "miniapp",
                                           MI_TASK_STACK / sizeof(StackType_t),
                                           NULL, 4, s_mi_stack, &s_mi_tcb,
                                           tskNO_AFFINITY);
    if (s_task == NULL) {
        ESP_LOGE(TAG, "task create failed (%d B)", MI_TASK_STACK);
        vQueueDelete(s_req_q);
        s_req_q = NULL;
        vSemaphoreDelete(s_done);
        s_done = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "task up: %d B stack in BSS (internal, flash-safe)", MI_TASK_STACK);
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
    /* ★ 2026-12-09：栈在 PSRAM 时禁止走安装 —— 安装必然 fwrite 落盘 littlefs，
     *   flash 擦写窗口内 PSRAM 栈不可访问 → cache_disable 断言/复位。
     *   明确回 no_support，让上层（Web/MCP）看到原因而不是崩掉。
     *   TODO：主线稳定后把落盘交给"内部栈写盘任务"再放开安装。 */
    if (s_stack_psram) {
        if (verdict != NULL && verdict_cap > 0) {
            snprintf(verdict, verdict_cap,
                     "{\"ok\":false,\"reason\":\"no_support:miniapp_stack_in_psram\"}");
        }
        ESP_LOGW(TAG, "install rejected: runtime stack lives in PSRAM");
        return ESP_ERR_NOT_SUPPORTED;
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

static bool mi_id_ok(const char *id)
{
    if (id == NULL || id[0] == '\0' || strlen(id) >= 64) {
        return false;
    }
    for (const char *p = id; *p; p++) {
        bool ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '_' || *p == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

esp_err_t miniapp_runtime_install_pkg(const char *id, const char *version,
                                      const char *name, const char *base_url,
                                      int total_size,
                                      char *verdict, size_t verdict_cap,
                                      uint32_t timeout_ms)
{
    if (id == NULL || base_url == NULL || verdict == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mi_id_ok(id) || strlen(base_url) >= MI_URL_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (total_size > MI_APP_MAX_PKG_BYTES || total_size < 0) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"too_large\"}");
        return ESP_ERR_INVALID_SIZE;
    }
    if (miniapp_runtime_start() != ESP_OK) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"oom\"}");
        return ESP_FAIL;
    }

    mi_req_t *req = &s_install_req;
    memset(req, 0, sizeof(*req));
    snprintf(req->id, sizeof(req->id), "%s", id);
    snprintf(req->version, sizeof(req->version), "%s", version != NULL ? version : "1");
    snprintf(req->name, sizeof(req->name), "%s", name != NULL ? name : id);
    snprintf(req->url, sizeof(req->url), "%s", base_url);
    req->size = total_size;
    req->pkg = true;

    if (xQueueSend(s_req_q, req, 0) != pdPASS) {
        snprintf(verdict, verdict_cap, "{\"ok\":false,\"reason\":\"busy\"}");
        return ESP_ERR_INVALID_STATE;
    }

    if (timeout_ms == 0) {
        timeout_ms = 25000;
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
