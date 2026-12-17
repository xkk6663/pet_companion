/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file screen_shot.c
 * @brief RGB 面板 framebuffer 直读实现（设计与约束见 screen_shot.h）
 */

#include "screen_shot.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "platform/port_display.h"
#include "lvgl.h"

#define TAG "SCREEN_SHOT"

/* 直读 framebuffer 时，如何确保拿到的是"正在显示"的那一块？
 * 在 flush 回调（整屏、last）里记下 px_map —— 此刻还没换 buffer，
 * 它就是要扫描输出的那一块。之后持 LVGL 锁再拷，LVGL 不会写它。 */
static lv_display_flush_cb_t s_port_flush_cb;
static void                 *s_on_screen_fb;

static void screen_shot_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (lv_display_flush_is_last(disp)) {
        s_on_screen_fb = px_map;
    }
    if (s_port_flush_cb) {
        s_port_flush_cb(disp, area, px_map);
    }
}

/** 调用方必须持有 LVGL 锁 */
static void screen_shot_ensure_hook(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp == NULL || lv_display_get_flush_cb(disp) == screen_shot_flush_cb) {
        return;
    }
    s_port_flush_cb = lv_display_get_flush_cb(disp);
    if (s_port_flush_cb != NULL) {
        lv_display_set_flush_cb(disp, screen_shot_flush_cb);
        ESP_LOGI(TAG, "flush hook installed");
    }
}

esp_err_t screen_shot_take(uint8_t **rgb565, int *w, int *h, int scale)
{
    if (rgb565 == NULL || w == NULL || h == NULL ||
        (scale != 1 && scale != 2)) {
        return ESP_ERR_INVALID_ARG;
    }
    *rgb565 = NULL;

    /* LVGL direct 模式把这两块就是面板 framebuffer；两块内容经脏区同步保持一致，
     * 持锁期间不会有一帧只刷新了一半。取句柄与取缓冲都收在 platform/port_display，
     * 本文件不再认识 esp_lcd / BSP 类型。 */
    void *fb[2] = { NULL, NULL };
    esp_err_t err = disp_fb_get(&fb[0], &fb[1]);
    if (err != ESP_OK || fb[0] == NULL) {
        /* ★ 2026-12-09：BSP 的 panel 句柄在某些（重）初始化路径后会变 NULL，
         *   抓帧不该因此整体失效 —— 退路是 flush 回调记下的"在屏缓冲"，
         *   它在 direct/avoid_tearing 模式下就是面板 framebuffer 本身。 */
        ESP_LOGW(TAG, "disp_fb_get failed: %s, fallback to flush-recorded buffer",
                 esp_err_to_name(err));
    }

    const int dw = SCREEN_SHOT_W / scale;
    const int dh = SCREEN_SHOT_H / scale;
    const size_t bytes = (size_t)dw * (size_t)dh * sizeof(uint16_t);

    /* 64 字节对齐：后续若直接交给 esp_jpeg/其它硬件模块也满足其 16 字节要求 */
    uint8_t *dst = heap_caps_aligned_alloc(64, bytes,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dst == NULL) {
        ESP_LOGE(TAG, "snapshot alloc %u B failed (PSRAM tight?)", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }

    /* 只在这一小段持锁：先把指针处的完整一帧拷走，再去发网络 */
    if (!disp_lock_timeout(1000)) {
        ESP_LOGW(TAG, "lvgl lock timeout");
        heap_caps_free(dst);
        return ESP_ERR_TIMEOUT;
    }

    screen_shot_ensure_hook();
    /* ★ 2026-12-09：这里曾试过"句柄为空就 lv_refr_now 整屏刷一次"，实测会把设备
     *   直接打死（在 httpd 任务里强制刷新与 LVGL 任务抢刷新上下文）。因此不做
     *   主动重刷：hook 装好后下一帧自然会把在屏缓冲记下来，第二次请求就能取到。
     *   优先用 flush 时记下的"在屏"缓冲；首次抓图/软件旋转等异常时退回 fb[0] */
    const void *on_screen = s_on_screen_fb;
    /* ★ 2026-12-11：面板当前扫描的 fb 才是"屏幕上真正看到的"。
     *   RAW 小应用独占期间 LVGL 不 flush，s_on_screen_fb 会停在旧的那一块；
     *   只靠它抓图会抓到应用没在显示的画面（实测：只有背景、没有图元）。 */
    void *panel_cur = disp_panel_current_fb();
    if (panel_cur != NULL) {
        on_screen = panel_cur;
    }
    if (fb[0] != NULL && on_screen != fb[0] && on_screen != fb[1]) {
        on_screen = fb[0];
    }
    if (on_screen == NULL) {
        ESP_LOGW(TAG, "no framebuffer yet (flush hook just installed), retry");
        heap_caps_free(dst);
        disp_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    const uint16_t *src = (const uint16_t *)on_screen;
    if (scale == 1) {
        memcpy(dst, src, bytes);
    } else {
        uint16_t *d = (uint16_t *)dst;
        for (int y = 0; y < dh; y++) {
            const uint16_t *row = src + (size_t)y * scale * SCREEN_SHOT_W;
            for (int x = 0; x < dw; x++) {
                d[(size_t)y * dw + x] = row[x * scale];
            }
        }
    }
    disp_unlock();

    *rgb565 = dst;
    *w = dw;
    *h = dh;
    return ESP_OK;
}

void screen_shot_free(void *buf)
{
    if (buf != NULL) {
        heap_caps_free(buf);
    }
}
