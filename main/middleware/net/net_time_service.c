/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file net_time_service.c
 * @brief 中间层：SNTP 校时 + 和风天气 7 天（esp_http_client + esp_crt_bundle + cJSON）
 *
 * 数据流：
 *   WiFi 拿到 IP → net_time_service_start() 建常驻任务
 *     └─ 任务循环：等"立即刷新"通知 → SNTP 校时 → 拉天气 → 写快照（加锁）
 *                → 等 QWEATHER_REFRESH_SEC 秒（期间可被新通知提前唤醒）
 *
 * 线程模型：
 *   - 快照读写由 s_lock（xSemaphoreCreateMutex）保护：服务任务写，LVGL task 读；
 *   - 本文件是 middleware 层，禁止 include lvgl.h、禁止调用任何 lv_* API。
 */

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_netif_sntp.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "platform/port_time.h"   /* 可信时间向下沉淀（唯一入口） */
#include "cJSON.h"
#include "zlib.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "net_time_service.h"
#include "middleware/mem_diag.h"

static const char *TAG = "NET_TIME";

/* ★★ 2026-12-09：网络动作前必须确认 STA netif 真的 up。
 *   SNTP/TLS 在 "Wi-Fi 已连上但 netif 未就绪" 的窗口里跑，会卡住协议栈并
 *   触发硬看门狗复位（实机证据：sntp synced 之后立刻 HP_SYS_HP_WDT1_RESET）。
 *   这个判断同时用于：任务唤醒后是否动手、循环里是否重试。 */
static bool net_time_link_up(void)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    return (n != NULL) && esp_netif_is_netif_up(n);
}

/* ★ 2026-11-01 8192 -> 6144：本任务只做 SNTP + 和风 HTTPS 取 JSON，
 *   历史峰值 used=4296 B（含 TLS 握手，见 app/main.c 栈表注释），
 *   6144 仍留 1.8 KB 余量；省下的 2 KB 内部 RAM 让给 BT host。
 *   ★★ 2026-12-09 实机回退教训：6144 在"SNTP + 和风 TLS 握手"同时跑到最深时
 *      不够用 —— 表现为唤醒后立刻 `HP_SYS_HP_WDT1_RESET`（硬看门狗），连
 *      "sntp synced" 之后的天气请求都活不过去。栈提回 10240（任务仍建在开机
 *      早期，那时内部 RAM 还有 90 KB 连续块，拿得起）。 */
#define NET_TIME_TASK_STACK   10240
#define NET_TIME_TASK_PRIO    2   /* ★ 低于 LVGL(4)：SNTP/TLS 卡一下也不许抢 UI */
#define NET_TIME_TASK_CORE    1   /* ★ 挪到 core1：TLS 握手是纯 CPU，放 core0 会把 LVGL 冻几秒 */

/* HTTP 一次读取 1KB；和风 7 天 JSON 约 1.5~2KB，缓冲留足 */
#define NET_TIME_HTTP_BUF     8192
#define NET_TIME_JSON_MAX     4096

static SemaphoreHandle_t s_lock;         /* 保护 s_weather，服务任务写 / LVGL task 读 */
static TaskHandle_t      s_task;
static volatile bool     s_ip_seen;      /* 已经拿到过 IP：允许立刻唤醒校时任务 */
static bool              s_time_valid;   /* SNTP 已校时 */
static weather_data_t    s_weather;

/* ★★ 2026-12-09：任务用"静态创建 + PSRAM 栈"，把 10 KB 内部 RAM 让给 Wi‑Fi/显示。
 *
 * 为什么必须这么做（实测数据）：今天把本任务从"GOT_IP 再建"改成"开机早期建"、
 * 栈 6144→10240 之后，内部 RAM 在 wifi_manager_init 之后只剩 72 551 B（基线
 * 88 715 B，差 16 164 B = 主任务栈 +4 608 + 本任务 +10 436）。内部一紧，
 * SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y 就把 Wi‑Fi 大块缓冲甩进 PSRAM，和 RGB 面板
 * 的 GDMA（800x480x2 @18 MHz ≈ 36 MB/s）抢同一条 PSRAM 总线 ⇒ 面板欠载
 * （`lcd.rgb: LCD underrun`）⇒ S31 没有欠载自愈 ⇒ 永久错位 ⇒ 中断里刷屏 ⇒ 看门狗复位。
 *
 * 为什么栈可以放 PSRAM：本任务只跑 SNTP/HTTPS，不参与 DMA、不进中断、不碰 flash
 * 擦写窗口（工程已开 CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y）。
 * 降级：PSRAM 拿不到就退回内部 RAM（宁可少 10 KB 内部，也不能让校时/天气消失）。 */
static StaticTask_t      s_task_tcb;     /* TCB 留内部 .bss（调度器高频访问） */
static StackType_t      *s_task_stack;   /* 栈：优先 PSRAM */
static bool              s_task_stack_in_psram;

/* ★ P2-2：HTTP 响应累积缓冲 8 KB，从 .bss（内部 RAM）挪到 PSRAM。
 *
 * 为什么可以放 PSRAM：这个缓冲**不参与任何 DMA**。esp_http_client 自己的收发
 * 缓冲由 cfg.buffer_size=1024 在**堆上**单独分配（lwIP 收到的字节先落那里），
 * 我们在 HTTP_EVENT_ON_DATA 里 memcpy / inflate 出来写这块；cJSON 也只在 CPU 侧读它。
 * （对照：RGB 屏被 GDMA 扫的帧缓冲 / I2S DMA / esp-dl 张量那种才必须内部或专用区域。）
 *
 * 生命周期：net_time_service_start() 里一次性分配、永不释放（常驻服务，一次就够）。
 * 降级：PSRAM 拿不到就退回内部 RAM —— 宁可少 8 KB 内部，也不让天气功能整个消失；
 *       两处都拿不到才拒绝启动任务（并明说原因）。
 * 用法约束：**长度一律写 NET_TIME_HTTP_BUF，不许再写 sizeof(s_http_buf)**
 *          （它现在是指针，sizeof 会变成 4/8，静默算错长度）。
 * ★ 类型必须是 char：内容就是 JSON 文本，要直接喂 cJSON_Parse(const char *)；
 *   写成 uint8_t* 会触发 -Werror=pointer-sign。zlib 那侧本就有显式 (Bytef*) 转换。 */
static char             *s_http_buf;

/* ==================== 和风天气状况 → 英文 ==================== */

/* Montserrat 字体不含中文字形，天气状况必须映射为英文再上屏 */
typedef struct {
    int         code;       /* 和风 icon 主码 */
    const char *en;
} wx_code_map_t;

static const wx_code_map_t s_wx_map[] = {
    {100, "Sunny"}, {101, "Cloudy"}, {102, "Few Clouds"}, {103, "Partly Cloudy"},
    {104, "Overcast"},
    {150, "Clear Night"}, {151, "Cloudy Night"}, {152, "Few Clouds Night"},
    {153, "Partly Cloudy Night"},
    {300, "Shower"}, {301, "Heavy Shower"},
    {302, "Thunderstorm"}, {303, "Heavy T-Storm"}, {304, "Heavy Hailstorm"},
    {305, "Light Rain"}, {306, "Rain"}, {307, "Heavy Rain"}, {308, "Extreme Rain"},
    {309, "Drizzle"}, {310, "Storm"}, {311, "Heavy Storm"}, {312, "Severe Storm"},
    {313, "Freezing Rain"}, {314, "Light Freezing Rain"}, {315, "Heavy Freezing Rain"},
    {316, "Rainstorm"}, {317, "Downpour"}, {318, "Rainstorm"},
    {350, "Sleet"}, {351, "Heavy Sleet"},
    {399, "Rain"},
    {400, "Light Snow"}, {401, "Snow"}, {402, "Heavy Snow"}, {403, "Blizzard"},
    {404, "Sleet"}, {405, "Heavy Sleet"}, {406, "Rain & Snow"}, {407, "Snow Shower"},
    {408, "Light Snow"}, {409, "Heavy Snow"}, {410, "Snowstorm"},
    {456, "Snow Shower"}, {457, "Snow Shower"},
    {499, "Snow"},
    {500, "Mist"}, {501, "Fog"}, {502, "Haze"}, {503, "Sandstorm"},
    {504, "Dust"}, {507, "Duststorm"}, {508, "Duststorm"}, {509, "Fog"},
    {510, "Light Fog"}, {511, "Haze"}, {512, "Heavy Haze"}, {513, "Severe Haze"},
    {514, "Heavy Fog"}, {515, "Extra Heavy Fog"},
    {900, "Hot"}, {901, "Cold"}, {999, "Unknown"},
};

/**
 * @brief 和风天气状况文本 → 英文短名
 * @note  cJSON 解析出来的 text 是中文；优先按 icon 主码查表，
 *        查不到则回退到中文关键字匹配，最后回退到 "N/A"。
 *
 * ★★ 2026-09-25 标注：**当前无人调用**（连同它专用的 s_wx_map[]）。
 *    原因不是漏做，而是**时过境迁**：天气卡已经改用中文 bin 字体
 *    （`overlay_wallpaper.c:276` 用 `&lv_font_cn_30`），直接显示 API 返回的中文
 *    （`overlay_wallpaper.c:390` 取 `wx.now_text`，为空才回退 `text_en`）
 *    ⇒ 不再需要"把中文转成英文"这一步。当年用 Montserrat（无 CJK 字形）时才需要。
 *
 *    ⇒ 这里**只做"消除 -Wunused-function 警告"，不改行为**：
 *       加 `unused` 属性 + 保留代码，因为它是"英文 UI"这条可选路线现成的资产，
 *       删掉等于把那张 icon→英文映射表也一起丢掉。
 *    ⚠ 若确定不要再做英文天气文案，**可以整块删除**（本函数 + s_wx_map[]）——
 *       这是产品决定，不替用户拍板。
 */
__attribute__((unused))
static const char *wx_text_to_en(const char *icon, const char *text)
{
    if (icon && icon[0]) {
        int code = atoi(icon);
        for (size_t i = 0; i < sizeof(s_wx_map) / sizeof(s_wx_map[0]); i++) {
            if (s_wx_map[i].code == code) {
                return s_wx_map[i].en;
            }
        }
    }
    if (text) {
        if (strstr(text, "雷")) return "Thunderstorm";
        if (strstr(text, "雪")) return "Snow";
        if (strstr(text, "雨")) return "Rain";
        if (strstr(text, "雾")) return "Fog";
        if (strstr(text, "霾")) return "Haze";
        if (strstr(text, "沙") || strstr(text, "尘")) return "Dust";
        if (strstr(text, "阴")) return "Overcast";
        if (strstr(text, "多云")) return "Cloudy";
        if (strstr(text, "晴")) return "Sunny";
    }
    return "N/A";
}

/** 安全取 cJSON 子项字符串，缺失返回空串 */
static const char *json_str(const cJSON *obj, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        return item->valuestring;
    }
    return "";
}

/** "25" → 25；非法/缺省返回 INT8_MIN 以便 UI 判空 */
static int8_t json_int8(const cJSON *obj, const char *key, int8_t fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        return (int8_t)atoi(item->valuestring);
    }
    if (cJSON_IsNumber(item)) {
        return (int8_t)item->valuedouble;
    }
    return fallback;
}

/* ==================== 天气请求与解析 ==================== */

/* ==================== 和风返回 gzip 的流式解压 ==================== */

/*
 * 和风 API 会**无视 Accept-Encoding 一律返回 gzip**（实测 identity/gzip/缺省
 * 三种请求头都回 Content-Encoding: gzip，字节头 0x1f 0x8b）。
 * esp_http_client 自身不带解压层，若把压缩数据直接交给 cJSON 会 Parse 失败，
 * 因此这里用 zlib 做**流式 inflate**：边收边解压写进 s_http_buf。
 */
typedef struct {
    z_stream  zs;
    bool      inited;      /* inflateInit2 成功 */
    bool      gz;          /* 本次响应是否为 gzip */
    size_t    out_used;    /* 已解压字节数 */
    bool      overflow;    /* 解压结果超出缓冲 */
} gz_ctx_t;

static gz_ctx_t s_gz;

static esp_err_t http_evt_cb(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {

    case HTTP_EVENT_ON_HEADER: {
        /* gzip / x-gzip 都需要解压（zlib 的 15+16 窗口位自动识别 gzip 头） */
        if (evt->header_key && evt->header_value &&
            strcasecmp(evt->header_key, "Content-Encoding") == 0) {
            s_gz.gz = (strcasecmp(evt->header_value, "gzip") == 0 ||
                       strcasecmp(evt->header_value, "x-gzip") == 0);
            /* inflateInit2: 15=最大窗口, +32=自动识别 gzip/zlib 头 */
            if (s_gz.gz && !s_gz.inited) {
                memset(&s_gz.zs, 0, sizeof(s_gz.zs));
                if (inflateInit2(&s_gz.zs, 15 + 32) == Z_OK) {
                    s_gz.inited = true;
                } else {
                    ESP_LOGE(TAG, "inflateInit2 failed");
                    s_gz.gz = false;   /* 退回：按明文处理 */
                }
            }
        }
        break;
    }

    case HTTP_EVENT_ON_DATA: {
        if (!s_gz.gz) {
            /* 非压缩：直接拷进输出缓冲 */
            if (s_gz.out_used + (size_t)evt->data_len < NET_TIME_HTTP_BUF) {
                memcpy(s_http_buf + s_gz.out_used, evt->data, evt->data_len);
                s_gz.out_used += (size_t)evt->data_len;
            } else {
                s_gz.overflow = true;
            }
            break;
        }

        /* 压缩：流式 inflate，一次调用处理完这段输入 */
        s_gz.zs.next_in  = (Bytef *)evt->data;
        s_gz.zs.avail_in = (uInt)evt->data_len;

        while (s_gz.zs.avail_in > 0) {
            s_gz.zs.next_out  = (Bytef *)(s_http_buf + s_gz.out_used);
            s_gz.zs.avail_out = (uInt)(NET_TIME_HTTP_BUF - 1 - s_gz.out_used);

            int rc = inflate(&s_gz.zs, Z_NO_FLUSH);
            s_gz.out_used = NET_TIME_HTTP_BUF - 1 - s_gz.zs.avail_out;

            if (rc == Z_STREAM_END) {
                break;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                ESP_LOGE(TAG, "inflate failed rc=%d", rc);
                return ESP_OK;
            }
            if (s_gz.zs.avail_out == 0) {
                s_gz.overflow = true;
                break;
            }
            if (rc == Z_BUF_ERROR && s_gz.zs.avail_in == 0) {
                break;   /* 本段输入消化完，等下一段 */
            }
        }
        break;
    }

    case HTTP_EVENT_ON_FINISH: {
        if (s_gz.inited) {
            inflateEnd(&s_gz.zs);
            s_gz.inited = false;
        }
        s_http_buf[s_gz.out_used < NET_TIME_HTTP_BUF ? s_gz.out_used : NET_TIME_HTTP_BUF - 1] = '\0';
        break;
    }

    case HTTP_EVENT_DISCONNECTED:
    case HTTP_EVENT_ERROR: {
        if (s_gz.inited) {
            inflateEnd(&s_gz.zs);
            s_gz.inited = false;
        }
        break;
    }

    default:
        break;
    }
    return ESP_OK;
}

/** 通用 GET：url → 解压后 JSON 字符串（写进 s_http_buf），成功返回 true */
static bool http_get_json(const char *url)
{
    if (!s_http_buf) {          /* ★ P2-2：缓冲没分配成功就不该走到这里 */
        ESP_LOGE(TAG, "http buf not allocated");
        return false;
    }
    memset(s_http_buf, 0, NET_TIME_HTTP_BUF);
    memset(&s_gz, 0, sizeof(s_gz));

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_evt_cb,
        .user_data = s_http_buf,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 1024,
        .user_agent = "esp32-display/1.0",
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    bool ok = false;
    esp_err_t err = esp_http_client_perform(client);
    /* ★ P0-1 补盲区：TLS 握手 + 收 body 是上电期最大的一笔**瞬时**内部占用，
     *   前后各一刀才能把它与"常驻"区分开（实测 free 会回涨 ~21KB，largest 不涨）。 */
    MEM_STAGE(TAG, "http_get: post (TLS+body done)");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "http perform failed: %s", esp_err_to_name(err));
        goto out;
    }
    if (esp_http_client_get_status_code(client) != 200) {
        ESP_LOGE(TAG, "http status=%d url=%s",
                 esp_http_client_get_status_code(client), url);
        goto out;
    }
    ok = true;
out:
    esp_http_client_cleanup(client);
    return ok;
}

/** 解析和风 7 天 JSON 到 out（不加锁，由调用方加锁写入 s_weather） */
static bool parse_weather_json(const char *json, weather_data_t *out)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGE(TAG, "cJSON_Parse failed");
        return false;
    }

    const char *code = json_str(root, "code");
    if (strcmp(code, "200") != 0) {
        ESP_LOGE(TAG, "qweather api code=%s (expect 200)", code[0] ? code : "?");
        cJSON_Delete(root);
        return false;
    }

    weather_data_t tmp;
    memset(&tmp, 0, sizeof(tmp));

    const cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
    if (!cJSON_IsArray(daily)) {
        ESP_LOGE(TAG, "no \"daily\" array in response");
        cJSON_Delete(root);
        return false;
    }

    const cJSON *day = NULL;
    cJSON_ArrayForEach(day, daily) {
        if (tmp.day_count >= WEATHER_DAYS_MAX) {
            break;
        }
        weather_day_t *d = &tmp.days[tmp.day_count];
        d->t_max = json_int8(day, "tempMax", 0);
        d->t_min = json_int8(day, "tempMin", 0);
        snprintf(d->date, sizeof(d->date), "%s", json_str(day, "fxDate"));
        snprintf(d->text_en, sizeof(d->text_en), "%s",
                 json_str(day, "textDay"));
        tmp.day_count++;
    }

    cJSON_Delete(root);

    if (tmp.day_count == 0) {
        ESP_LOGE(TAG, "daily array empty");
        return false;
    }

    tmp.ready = true;
    tmp.updated_s = (uint32_t)time(NULL);
    snprintf(tmp.city, sizeof(tmp.city), "%s", "Guangzhou");

    *out = tmp;
    return true;
}

/** 解析 /v7/weather/now：填 now_temp/now_text(中文)/humidity/wind_dir(中文)/wind_scale */
static void parse_weather_now(weather_data_t *out)
{
    cJSON *root = cJSON_Parse(s_http_buf);
    if (!root) return;
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "now");
    if (now) {
        out->now_temp = json_int8(now, "temp", 0);
        /* UI 要中文，直接存和风返回的中文 text（如 "晴"/"多云"） */
        snprintf(out->now_text, sizeof(out->now_text), "%s", json_str(now, "text"));
        out->humidity = (uint8_t)json_int8(now, "humidity", 0);
        snprintf(out->wind_dir, sizeof(out->wind_dir), "%s", json_str(now, "windDir"));
        out->wind_scale = (uint8_t)json_int8(now, "windScale", 0);
    }
    cJSON_Delete(root);
}

/**
 * @brief 解析 /v7/air/now：填 aqi/aqi_cat
 *
 * ★★ 2026-09-25 标注：**当前无人调用**，且 `weather_data_t.aqi / aqi_cat`
 *    在 UI 侧也**完全没被读过**（`grep -rn "aqi" main/ui/` 为空）。
 *    ⇒ 加 `unused` 属性消除 -Wunused-function 警告，**不改行为**：
 *      不擅自去拉 /v7/air/now（那会多一次 HTTP 请求 + 多一份 cJSON 解析开销）。
 *    ⚠ 若要在天气卡上显示 AQI，需两步：① 在天气刷新流程里真的请求 air/now 并调用本函数；
 *      ② UI 加上对应 label。这是新功能，不替用户拍板。
 */
__attribute__((unused))
static void parse_air_now(weather_data_t *out)
{
    cJSON *root = cJSON_Parse(s_http_buf);
    if (!root) return;
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "now");
    if (now) {
        out->aqi = json_int8(now, "aqi", 0);
        snprintf(out->aqi_cat, sizeof(out->aqi_cat), "%s", json_str(now, "category"));
    }
    cJSON_Delete(root);
}

/** Parse /v7/astronomy/sun: fill sunrise/sunset (HH:MM only) */
static void parse_sun(weather_data_t *out)
{
    cJSON *root = cJSON_Parse(s_http_buf);
    if (!root) {
        ESP_LOGW(TAG, "sun: cJSON parse failed, body: %.200s", s_http_buf);
        return;
    }
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (code) {
        ESP_LOGI(TAG, "sun raw body: %.300s", s_http_buf);
    }
    const cJSON *sr = cJSON_GetObjectItemCaseSensitive(root, "sunrise");
    const cJSON *ss = cJSON_GetObjectItemCaseSensitive(root, "sunset");
    if (cJSON_IsString(sr) && sr->valuestring) {
        const char *p = sr->valuestring;
        const char *t = strchr(p, 'T');
        snprintf(out->sunrise, sizeof(out->sunrise), "%.5s", t ? t + 1 : p);
    }
    if (cJSON_IsString(ss) && ss->valuestring) {
        const char *p = ss->valuestring;
        const char *t = strchr(p, 'T');
        snprintf(out->sunset, sizeof(out->sunset), "%.5s", t ? t + 1 : p);
    }
    ESP_LOGI(TAG, "sun: sunrise=%s sunset=%s", out->sunrise, out->sunset);
    cJSON_Delete(root);
}

/**
 * @brief 拉取一次和风天气（7d + now + air + sun）并写入快照
 * @return true 表示成功刷新
 */
static bool fetch_weather_once(void)
{
    if (strcmp(QWEATHER_KEY, "YOUR_QWEATHER_KEY") == 0) {
        ESP_LOGW(TAG, "QWEATHER_KEY not configured, skip weather (fill it and rebuild)");
        return false;
    }

    char url[320];
    weather_data_t tmp;
    bool ok = false;

    /* 1) 7d 预报（必须成功） */
    snprintf(url, sizeof(url),
             "https://%s/v7/weather/7d?location=%s&key=%s&lang=zh",
             QWEATHER_API_HOST, QWEATHER_LOC_ID, QWEATHER_KEY);
    if (!http_get_json(url) || !parse_weather_json(s_http_buf, &tmp)) {
        ESP_LOGE(TAG, "7d failed");
        return false;
    }

    /* 2) now 实时 */
    snprintf(url, sizeof(url),
             "https://%s/v7/weather/now?location=%s&key=%s&lang=zh",
             QWEATHER_API_HOST, QWEATHER_LOC_ID, QWEATHER_KEY);
    if (http_get_json(url)) parse_weather_now(&tmp);

    /* 3) air/now skipped (free plan, 403) */
    tmp.aqi = 0; tmp.aqi_cat[0] = 0;




    /* 4) 日出日落 */
    time_t now_t = time(NULL);
    struct tm tmv = {0};
    localtime_r(&now_t, &tmv);
    char date[16];
    strftime(date, sizeof(date), "%Y%m%d", &tmv);
    ESP_LOGI(TAG, "sun req date=%s now_t=%ld", date, (long)now_t);
    snprintf(url, sizeof(url),
             "https://%s/v7/astronomy/sun?location=%s&date=%s&key=%s&lang=zh",
             QWEATHER_API_HOST, QWEATHER_LOC_ID, date, QWEATHER_KEY);
    if (http_get_json(url)) parse_sun(&tmp);

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_weather = tmp;
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "weather ok: %s %d/%d hum=%d aqi=%d %s/%s",
             tmp.now_text, tmp.days[0].t_max, tmp.days[0].t_min,
             tmp.humidity, tmp.aqi, tmp.sunrise, tmp.sunset);
    ok = true;
    return ok;
}

/* ==================== SNTP 校时 ==================== */

static bool sntp_sync_once(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(NET_TIME_NTP_SERVER);
    cfg.start = true;
    cfg.smooth_sync = false;

    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "sntp init failed, err=%s", esp_err_to_name(err));
        return false;
    }

    /* 最多等 15s；超时不算致命，下一轮刷新会重试 */
    err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sntp sync timeout (%s), will retry next cycle", esp_err_to_name(err));
        return false;
    }

    time_t now = 0;
    struct tm tmv = {0};
    time(&now);
    localtime_r(&now, &tmv);
    ESP_LOGI(TAG, "sntp synced: %04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    s_time_valid = true;
    port_time_mark_synced();   /* ★ 向下推送：任何层（含驱动）此后可读可信墙钟 */
    return true;
}

/* ==================== 服务任务 ==================== */

static void net_time_task(void *arg)
{
    (void)arg;

    /* IPv4 且只取 SNTP 结果，TZ 决定 localtime 的偏移（必须早于首次校时） */
    setenv("TZ", NET_TIME_NTP_TZ, 1);
    tzset();

    /* ★ 2026-12-09：任务改为"早建、等通知"。
     *   内部 RAM 只剩最后几 KB 连续块，6 KB 的 net_time 栈和 8 KB 的 miniapp
     *   栈如果等 GOT_IP 再建，谁后建谁失败（实测 net_time not running → 时间/天气全废）。
     *   现在 main 在开机早期就把本任务建好，这里先睡到 WiFi 拿到 IP 的通知，
     *   再做 SNTP/天气；GOT_IP 时 net_time_service_start() 会 xTaskNotifyGive 唤醒。 */
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "woke by GOT_IP notify");

    for (;;) {
        if (net_time_link_up()) {
            if (!s_time_valid) {
                sntp_sync_once();
                ESP_LOGI(TAG, "sntp stage done (valid=%d), start weather", (int)s_time_valid);
            }
            fetch_weather_once();
            ESP_LOGI(TAG, "weather pass done (time_valid=%d, ready=%d, day_count=%d, now=%dC %s)",
                     (int)s_time_valid, (int)s_weather.ready,
                     (int)s_weather.day_count, (int)s_weather.now_temp, s_weather.now_text);
            /* 定时等待：被 net_time_service_start() 的通知提前唤醒则立即重试 */
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(QWEATHER_REFRESH_SEC * 1000)) > 0) {
                ESP_LOGI(TAG, "refresh requested by notify");
            }
        } else {
            /* 链路没就绪就不碰 SNTP/TLS（正是之前硬看门狗复位的触发点），15 s 后再看 */
            ESP_LOGW(TAG, "link down, skip sntp/weather, retry in 15 s");
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15000)) > 0) {
                ESP_LOGI(TAG, "refresh requested by notify (while link down)");
            }
        }
    }
}

/* ==================== 对外 API ==================== */

void net_time_service_start(void)
{
    if (s_task) {
        /* 已在运行：给个通知让它立刻刷新一轮（重新联网场景） */
        s_ip_seen = true;
        xTaskNotifyGive(s_task);
        ESP_LOGI(TAG, "already running, refresh notified");
        return;
    }

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "mutex create failed");
        return;
    }

    /* ★ P2-2：8 KB HTTP 缓冲从内部 .bss 挪到 PSRAM（理由见 s_http_buf 声明处）。 */
    if (!s_http_buf) {
        s_http_buf = (char *)heap_caps_malloc(NET_TIME_HTTP_BUF, MALLOC_CAP_SPIRAM);
        if (s_http_buf) {
            ESP_LOGI(TAG, "http buf %d B -> PSRAM (freed %d B internal)",
                     NET_TIME_HTTP_BUF, NET_TIME_HTTP_BUF);
        } else {
            /* 降级：PSRAM 不可用（或已耗尽）时退回内部 RAM —— 天气功能不要跟着消失。 */
            s_http_buf = (char *)heap_caps_malloc(NET_TIME_HTTP_BUF, MALLOC_CAP_INTERNAL);
            if (!s_http_buf) {
                ESP_LOGE(TAG, "http buf alloc failed (PSRAM and INTERNAL both), service NOT started");
                return;
            }
            ESP_LOGW(TAG, "PSRAM alloc failed, http buf falls back to INTERNAL RAM");
        }
    }

    /* ★ 静态创建 + PSRAM 栈（理由见 s_task_tcb 声明处）：
     *   动态 xTaskCreate 只能从内部 RAM 拿栈；这里自己先把栈缓冲挑地方分配好，
     *   再交给 xTaskCreateStaticPinnedToCore —— 内部 RAM 一分不占（除 TCB 几十字节）。 */
    if (s_task_stack == NULL) {
        s_task_stack = (StackType_t *)heap_caps_aligned_alloc(16, NET_TIME_TASK_STACK,
                                                             MALLOC_CAP_SPIRAM);
        s_task_stack_in_psram = (s_task_stack != NULL);
        if (s_task_stack == NULL) {
            s_task_stack = (StackType_t *)heap_caps_aligned_alloc(16, NET_TIME_TASK_STACK,
                                                                 MALLOC_CAP_INTERNAL);
            ESP_LOGW(TAG, "PSRAM stack failed, fallback to INTERNAL (%d B)", NET_TIME_TASK_STACK);
        }
    }
    if (s_task_stack == NULL) {
        ESP_LOGE(TAG, "task stack alloc failed (PSRAM and INTERNAL both), service NOT started");
        return;
    }

    memset(s_task_stack, 0, NET_TIME_TASK_STACK);
    s_task = xTaskCreateStaticPinnedToCore(net_time_task, "net_time",
                                           NET_TIME_TASK_STACK / sizeof(StackType_t),
                                           NULL, NET_TIME_TASK_PRIO,
                                           s_task_stack, &s_task_tcb,
                                           NET_TIME_TASK_CORE);
    if (s_task == NULL) {
        ESP_LOGE(TAG, "task create failed");
        return;
    }
    ESP_LOGI(TAG, "task created: stack=%d B in %s", NET_TIME_TASK_STACK,
             s_task_stack_in_psram ? "PSRAM" : "INTERNAL");

    /* ★★ 2026-12-09 关键：**建完不许立刻唤醒**。
     *   之前在这里无条件 xTaskNotifyGive()，任务当场去跑 SNTP/天气 TLS ——
     *   可那时 Wi-Fi 还没 GOT_IP、netif 未就绪，实机立刻
     *   `HP_SYS_HP_WDT1_RESET`（日志：sntp synced 之后直接硬看门狗复位，之后
     *   每次开机都在同一行崩、进不了 UI）。只有"本函数是在已经拿到 IP 之后才
     *   被调的"（s_ip_seen）才需要补一次通知，补的是"早建成功、却没有后续
     *   GOT_IP 通知"的那种竞态。 */
    if (s_ip_seen) {
        /* 只有"本函数是在 GOT_IP 之后被调"（s_ip_seen 已被 on_got_ip 置位）才补通知；
         * 开机早期那次调用链路还没起来，任务继续睡 —— 不许在这里自己判断链路，
         * 因为 esp_netif 那时可能还没初始化（实测会直接 panic）。 */
        xTaskNotifyGive(s_task);
    }

    ESP_LOGI(TAG, "net_time service started, ntp=%s loc=%s",
             NET_TIME_NTP_SERVER, QWEATHER_LOC_ID);
}

void net_time_service_on_got_ip(void)
{
    /* ★ 唯一"确实已联网"的入口：只有 Wi-Fi 事件里的 GOT_IP 会调到这里。
     *   顺序：先置位再 start()，这样即使任务此前没建起来，start() 内部也会
     *   在创建成功后补一次通知（不会再出现"任务睡死、时间停在 1970"）。 */
    s_ip_seen = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
        ESP_LOGI(TAG, "GOT_IP: refresh notified");
    } else {
        net_time_service_start();
    }
}

bool net_time_service_time_valid(void)
{
    return s_time_valid;
}

/* ---------------------------------------------------------------------------
 *  ★ 可信时间（S8-1，方案 §5.1）
 * ------------------------------------------------------------------------- */
/** 真时间与占位符**长度必须一致**（19 + NUL）：UI 排版不跳，且一眼看出不可信 */
#define NET_TIME_STR_MAX        20
#define NET_TIME_PLACEHOLDER    "---- -- -- --:--:--"

#define NET_TIME_CLAMP(v, lo, hi)   ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))

void net_time_service_get(net_time_t *out)
{
    time_t   now;
    struct tm tmv;

    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    if (!s_time_valid) {
        return;                     /* valid=false，其余字段保持 0 */
    }

    now = time(NULL);
    if (now <= (time_t)1600000000 || localtime_r(&now, &tmv) == NULL) {
        /* 校时标志为真、但时间戳明显不合理（时钟被改 / TZ 没生效）⇒ 宁可报"不可信"。
         * 打卡记录里一条错时间是查不出来的，而"不可信"至少是**可见**的。 */
        return;
    }

    out->valid = true;
    out->year  = tmv.tm_year + 1900;
    out->mon   = tmv.tm_mon + 1;        /* ★ tm_mon 是 0..11，这里转成 1..12 */
    out->day   = tmv.tm_mday;
    out->hour  = tmv.tm_hour;
    out->min   = tmv.tm_min;
    out->sec   = tmv.tm_sec;
    out->epoch = now;
}

void net_time_service_format(const net_time_t *t, char *out, size_t out_len)
{
    int y, mo, d, h, mi, s;

    if (out == NULL || out_len == 0) {
        return;
    }
    if (out_len < NET_TIME_STR_MAX) {
        out[0] = '\0';              /* 宁可空串，也不静默截出"2026-09-28 10:3" */
        return;
    }
    if (t == NULL || !t->valid) {
        memcpy(out, NET_TIME_PLACEHOLDER, sizeof(NET_TIME_PLACEHOLDER));
        return;
    }

    /* ★ clamp 不是为了防脏数据，而是为了**让 GCC 能证明不截断**：
     *   本工程开了 -Werror=format-truncation=，GCC 按 int 的最坏值（-2147483648，
     *   11 字符）估算 %d 的宽度。不 clamp 时 6 个字段最坏 = 6×11 + 5 分隔 = 71 字符，
     *   GCC 就能"证明"20 字节装不下而报错。clamp 后最坏 = 19，证明通过。 */
    y  = NET_TIME_CLAMP(t->year, 0, 9999);
    mo = NET_TIME_CLAMP(t->mon,  0, 99);
    d  = NET_TIME_CLAMP(t->day,  0, 99);
    h  = NET_TIME_CLAMP(t->hour, 0, 99);
    mi = NET_TIME_CLAMP(t->min,  0, 99);
    s  = NET_TIME_CLAMP(t->sec,  0, 99);

    snprintf(out, out_len, "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, h, mi, s);
}

void net_time_service_now_str(char *out, size_t out_len)
{
    net_time_t t;
    net_time_service_get(&t);
    net_time_service_format(&t, out, out_len);
}

void net_time_service_get_weather(weather_data_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        *out = s_weather;
        xSemaphoreGive(s_lock);
    }
}
