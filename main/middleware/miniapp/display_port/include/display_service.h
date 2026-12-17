/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file display_service.h
 * @brief `display_service` 的**最小兼容子集**（S18 移植用）
 *
 * 官方 `components/common/display_service`（70 KB）依赖 `esp_lv_adapter`
 * （dummy draw + LVGL 会话编排）。本工程用的是 `esp_lvgl_port`，没有这个
 * adapter，所以不移植整套服务，只实现 `display_core.c` / `lua_module_display.c`
 * 真正引用的符号（6 个 + 1 个本工程扩展）。
 *
 * 与官方头文件的差异（有意为之，别“补齐”）：
 *   · 去掉 `#include "lvgl.h"` 与 `lv_draw_buf_t` 相关 API —— 中间层不允许碰 LVGL
 *     （分层护栏 G4），而且那部分（capture / observers / default screen）本工程用不到；
 *   · 增加 `display_service_session_get_framebuffers()`：把面板两块 fb 交给
 *     `display_create()` 做零拷贝（官方是 adapter 自己管 fb，没这个入口）。
 *
 * 语义约定（与官方对齐）：
 *   · `open` 单例：已有一个 EXCLUSIVE_RAW 会话时返回 `ESP_ERR_INVALID_STATE`
 *     （Lua 侧会转成 `display already open`）；
 *   · `close` 可重复调用，第二次返回 `ESP_OK`（官方 Lua 契约要求 close 两次幂等）；
 *   · `raw_blit` 只在 `EXCLUSIVE_RAW` 会话上有效。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct display_service_session_t *display_service_session_handle_t;

typedef enum {
    DISPLAY_SERVICE_PANEL_INTERFACE_SPI = 0,
    DISPLAY_SERVICE_PANEL_INTERFACE_I80,
    DISPLAY_SERVICE_PANEL_INTERFACE_RGB,
    DISPLAY_SERVICE_PANEL_INTERFACE_DSI,
    DISPLAY_SERVICE_PANEL_INTERFACE_PARLIO,
} display_service_panel_interface_t;

typedef struct {
    uint16_t width;
    uint16_t height;
    uint32_t bits_per_pixel;
    display_service_panel_interface_t panel_interface;
    bool touch_available;
} display_service_info_t;

typedef enum {
    DISPLAY_SERVICE_MODE_SHARED_LVGL = 0,
    DISPLAY_SERVICE_MODE_EXCLUSIVE_LVGL,
    DISPLAY_SERVICE_MODE_EXCLUSIVE_RAW,
} display_service_mode_t;

typedef void (*display_service_session_cleanup_cb_t)(display_service_session_handle_t session, void *user_ctx);
typedef void (*display_service_session_exit_request_cb_t)(display_service_session_handle_t session, void *user_ctx);

typedef struct {
    const char *owner_name;
    display_service_mode_t mode;
    uint32_t flags;
    display_service_session_cleanup_cb_t cleanup_cb;
    display_service_session_exit_request_cb_t exit_request_cb;
    void *user_ctx;
} display_service_session_config_t;

typedef struct {
    int x_start;
    int y_start;
    int x_end;
    int y_end;
    const void *frame_buffer;
    size_t stride_bytes;
    bool wait;
} display_service_raw_blit_t;

#ifndef CONFIG_ESP_LCD_TOUCH_MAX_POINTS
#define CONFIG_ESP_LCD_TOUCH_MAX_POINTS 5
#endif

typedef struct {
    uint8_t id;
    int32_t x;
    int32_t y;
} display_service_touch_point_t;

typedef struct {
    uint8_t count;
    display_service_touch_point_t points[CONFIG_ESP_LCD_TOUCH_MAX_POINTS];
} display_service_touch_snapshot_t;

esp_err_t display_service_open(const display_service_session_config_t *config,
                               display_service_session_handle_t *ret_session);
esp_err_t display_service_close(display_service_session_handle_t session);
bool display_service_session_is_valid(display_service_session_handle_t session);
esp_err_t display_service_session_get_info(display_service_session_handle_t session, display_service_info_t *info);
esp_err_t display_service_session_raw_blit(display_service_session_handle_t session,
                                           const display_service_raw_blit_t *blit);
esp_err_t display_service_session_get_touch_snapshot(display_service_session_handle_t session,
                                                     display_service_touch_snapshot_t *snapshot);

/**
 * @brief 本工程扩展：把面板 framebuffer 借给 display 核心（S18 §8 零拷贝）
 *
 * @param fb     输出数组（至少 max 项），值为 NULL 表示该槽不可用
 * @param max    数组容量（调用方传 2）
 * @param count  实际可用块数（0/1/2）；< 2 时调用方必须回退自持 fb
 */
esp_err_t display_service_session_get_framebuffers(display_service_session_handle_t session,
                                                   void *fb[], uint8_t max, uint8_t *count);

#ifdef __cplusplus
}
#endif
