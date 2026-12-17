/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "miniapp_icon.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"

#include "miniapp_catalog.h"
#include "catalog_ca.h"

static const char *TAG = "MI_ICON";

#define ICON_PX     64
#define ICON_CACHE  32   /* ★ 必须 >= 列表里所有 app 数（当前 17）：dsc 被 lv_image 长期持有，
                          *   槽位被淘汰重填后旧行会"变成新图"，表现为多张封面一模一样。 */

/* ★ 内置 4 个 app 的 64×64 封面（CMake EMBED_FILES 打进固件）。
 *   内置 app 只写 apps_rom 的 Lua，没有 assets/icon.jpg；不拦一下就会落到
 *   第 3 步"按生态 URL 拉图标"，无网/弱网下把 LVGL 任务卡 15 s（现象：第一次
 *   进 APPS 页整体卡住）。所以本地目录之后、联网之前先查这张表。 */
extern const uint8_t icon_snake_jpg_start[]    asm("_binary_icon_snake_jpg_start");
extern const uint8_t icon_snake_jpg_end[]      asm("_binary_icon_snake_jpg_end");
extern const uint8_t icon_g2048_jpg_start[]    asm("_binary_icon_g2048_jpg_start");
extern const uint8_t icon_g2048_jpg_end[]      asm("_binary_icon_g2048_jpg_end");
extern const uint8_t icon_breakout_jpg_start[] asm("_binary_icon_breakout_jpg_start");
extern const uint8_t icon_breakout_jpg_end[]   asm("_binary_icon_breakout_jpg_end");
extern const uint8_t icon_probe_jpg_start[]    asm("_binary_icon_probe_jpg_start");
extern const uint8_t icon_probe_jpg_end[]      asm("_binary_icon_probe_jpg_end");

typedef struct {
    const char       *id;
    const uint8_t    *start;
    const uint8_t    *end;
} mi_builtin_icon_t;

static const mi_builtin_icon_t s_builtin_icons[] = {
    { "snake",    icon_snake_jpg_start,    icon_snake_jpg_end },
    { "g2048",    icon_g2048_jpg_start,    icon_g2048_jpg_end },
    { "breakout", icon_breakout_jpg_start, icon_breakout_jpg_end },
    { "probe",    icon_probe_jpg_start,    icon_probe_jpg_end },
};

typedef struct {
    bool used;
    char id[48];
    uint32_t tick;
    uint8_t *pix;            /* 64*64*2 RGB565 */
    lv_image_dsc_t dsc;
} icon_slot_t;

static icon_slot_t s_slots[ICON_CACHE];
static uint32_t s_tick;

static bool read_file_all(const char *path, uint8_t **out, int *len)
{
    *out = NULL;
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 64 * 1024) {
        fclose(f);
        return false;
    }
    uint8_t *b = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (b == NULL) {
        fclose(f);
        return false;
    }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        heap_caps_free(b);
        fclose(f);
        return false;
    }
    fclose(f);
    *out = b;
    *len = (int)sz;
    return true;
}

static bool http_get_small(const char *url, uint8_t **out, int *len)
{
    *out = NULL;
    *len = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        /* 商店同源（skills-lab.esp-claw.com），全局 bundle 匹配不到它的链，
         * 复用商店内置的 trust anchor，见 catalog_ca.h */
        .cert_pem = CATALOG_CA_PEM,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return false;
    }
    bool ok = false;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int clen = esp_http_client_fetch_headers(cli);
        if (esp_http_client_get_status_code(cli) == 200 && clen > 0 && clen < 64 * 1024) {
            uint8_t *b = heap_caps_malloc((size_t)clen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            int got = 0;
            if (b != NULL) {
                while (got < clen) {
                    int n = esp_http_client_read(cli, (char *)b + got, clen - got);
                    if (n <= 0) {
                        break;
                    }
                    got += n;
                }
                if (got == clen) {
                    *out = b;
                    *len = got;
                    ok = true;
                } else {
                    heap_caps_free(b);
                }
            }
        }
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return ok;
}

/** 内置 app 封面：从固件里拷一份到 PSRAM（调用方按 heap_caps_free 释放）。 */
static bool builtin_icon_copy(const char *id, uint8_t **out, int *len)
{
    *out = NULL;
    *len = 0;
    for (int i = 0; i < (int)(sizeof(s_builtin_icons) / sizeof(s_builtin_icons[0])); i++) {
        const mi_builtin_icon_t *b = &s_builtin_icons[i];
        if (strcmp(id, b->id) != 0) {
            continue;
        }
        int n = (int)(b->end - b->start);
        if (n <= 0 || n > 64 * 1024) {
            return false;
        }
        uint8_t *buf = heap_caps_malloc((size_t)n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            return false;
        }
        memcpy(buf, b->start, (size_t)n);
        *out = buf;
        *len = n;
        return true;
    }
    return false;
}

/** 只读本地图标 jpg：应用目录 → .icons 缓存 → 内置封面。
 *  ★ 2026-12-11：这个函数会被 LVGL 任务（page_store 的 rebuild）直接调用，
 *    绝对不能在这里发网络请求。之前 mi_icon_get 走到"按生态 URL 拉一份"分支，
 *    商店页 27 个应用 = LVGL 任务里连续 27 次 TLS 握手，表现为点商店后
 *    CPU 100%、触屏全无响应、面板停在最后一帧。网络预取改由 mi_cat 任务做
 *    （见 miniapp_catalog.c 的 prefetch_icons）。 */
static bool obtain_jpg_local(const char *id, const char *rel, uint8_t **out, int *len)
{
    char p[200];
    /* 1) 已安装目录 */
    if (mi_catalog_app_dir(id, p, sizeof(p))) {
        char sub[240];
        snprintf(sub, sizeof(sub), "%s/%s", p, rel);
        if (read_file_all(sub, out, len)) {
            return true;
        }
    }
    /* 2) 本地图标缓存 */
    snprintf(p, sizeof(p), "%s/.icons/%s.jpg", mi_catalog_root(), id);
    if (read_file_all(p, out, len)) {
        return true;
    }
    /* 2.5) 内置 app 自带封面（不走网络） */
    if (builtin_icon_copy(id, out, len)) {
        return true;
    }
    return false;
}

/** 带网络拉取的完整版本：只允许在 mi_cat 后台任务里调用（见 mi_icon_prefetch）。 */
static bool obtain_jpg(const char *id, const char *rel, uint8_t **out, int *len)
{
    if (obtain_jpg_local(id, rel, out, len)) {
        return true;
    }
    char p[200];
    snprintf(p, sizeof(p), "%s/.icons/%s.jpg", mi_catalog_root(), id);
    /* 3) 生态拉取，落缓存 */
    char url[240];
    snprintf(url, sizeof(url), "https://skills-lab.esp-claw.com/raw/apps/%s/%s", id,
             (rel != NULL && rel[0] != '\0') ? rel : "assets/icon.jpg");
    if (!http_get_small(url, out, len)) {
        return false;
    }
    char dir[160];
    snprintf(dir, sizeof(dir), "%s/.icons", mi_catalog_root());
    mkdir(dir, 0777);
    FILE *f = fopen(p, "wb");
    if (f != NULL) {
        fwrite(*out, 1, (size_t)*len, f);
        fclose(f);
    }
    return true;
}

static bool decode_to_rgb565(const uint8_t *jpg, int len, uint8_t *dst)
{
    jpeg_dec_handle_t dec = NULL;
    jpeg_dec_header_info_t info = {0};
    jpeg_dec_io_t io = { .inbuf = (uint8_t *)jpg, .inbuf_len = len, .outbuf = NULL };
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB888;

    uint8_t *rgb = NULL;
    bool ok = false;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        return false;
    }
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK) {
        goto out;
    }
    {
        int out_len = 0;
        jpeg_dec_get_outbuf_len(dec, &out_len);
        if (out_len <= 0 || out_len > ICON_PX * ICON_PX * 8) {
            goto out;
        }
        rgb = heap_caps_malloc((size_t)out_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rgb == NULL) {
            goto out;
        }
        io.outbuf = rgb;
        if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK) {
            goto out;
        }
        /* 最近邻缩放到 64×64；RGB888 → RGB565 */
        for (int y = 0; y < ICON_PX; y++) {
            int sy = (int)((y * info.height) / ICON_PX);
            for (int x = 0; x < ICON_PX; x++) {
                int sx = (int)((x * info.width) / ICON_PX);
                const uint8_t *p = rgb + ((size_t)sy * info.width + sx) * 3;
                uint16_t c = (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
                dst[(y * ICON_PX + x) * 2] = (uint8_t)(c & 0xFF);
                dst[(y * ICON_PX + x) * 2 + 1] = (uint8_t)(c >> 8);
            }
        }
        ok = true;
    }
out:
    if (rgb != NULL) {
        heap_caps_free(rgb);
    }
    jpeg_dec_close(dec);
    return ok;
}

static icon_slot_t *slot_find(const char *id)
{
    for (int i = 0; i < ICON_CACHE; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].id, id) == 0) {
            s_slots[i].tick = ++s_tick;
            return &s_slots[i];
        }
    }
    return NULL;
}

static icon_slot_t *slot_alloc(void)
{
    icon_slot_t *victim = NULL;
    for (int i = 0; i < ICON_CACHE; i++) {
        if (!s_slots[i].used) {
            victim = &s_slots[i];
            break;
        }
        if (victim == NULL || s_slots[i].tick < victim->tick) {
            victim = &s_slots[i];
        }
    }
    if (victim->pix != NULL) {
        heap_caps_free(victim->pix);
    }
    memset(victim, 0, sizeof(*victim));
    victim->pix = heap_caps_malloc(ICON_PX * ICON_PX * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (victim->pix == NULL) {
        return NULL;
    }
    victim->tick = ++s_tick;
    victim->used = true;
    return victim;
}

const lv_image_dsc_t *mi_icon_get(const char *app_id, const char *rel_icon)
{
    if (app_id == NULL || app_id[0] == '\0') {
        return NULL;
    }
    icon_slot_t *s = slot_find(app_id);
    if (s != NULL) {
        return &s->dsc;
    }
    uint8_t *jpg = NULL;
    int len = 0;
    if (!obtain_jpg_local(app_id, rel_icon, &jpg, &len)) {
        return NULL;   /* 没有本地图标就让调用方画占位，网络预取完成后再重建 */
    }
    s = slot_alloc();
    bool ok = (s != NULL) && decode_to_rgb565(jpg, len, s->pix);
    heap_caps_free(jpg);
    if (!ok) {
        if (s != NULL) {
            heap_caps_free(s->pix);
            s->pix = NULL;
            s->used = false;
        }
        return NULL;
    }
    snprintf(s->id, sizeof(s->id), "%s", app_id);
    memset(&s->dsc, 0, sizeof(s->dsc));
    s->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s->dsc.header.w = ICON_PX;
    s->dsc.header.h = ICON_PX;
    s->dsc.header.stride = ICON_PX * 2;
    s->dsc.data_size = ICON_PX * ICON_PX * 2;
    s->dsc.data = s->pix;
    ESP_LOGI(TAG, "icon %s decoded", app_id);
    return &s->dsc;
}

void mi_icon_prefetch(const char *app_id, const char *rel_icon)
{
    if (slot_find(app_id) != NULL) {
        return;
    }
    uint8_t *jpg = NULL;
    int len = 0;
    if (obtain_jpg(app_id, rel_icon, &jpg, &len) && jpg != NULL) {
        heap_caps_free(jpg);
    }
}
