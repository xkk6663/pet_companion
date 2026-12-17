/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_disp_service.c
 * @brief `display_service` 最小子集实现（S18 §4.3）
 *
 * 语义逐条对齐官方 `display_service.c`（对 `display_core` / Lua 绑定可见的部分）：
 *   · 单例 EXCLUSIVE_RAW；第二次 open → `ESP_ERR_INVALID_STATE`
 *     （Lua 侧报 `display already open`，官方契约测试就是这个期望）；
 *   · `close` 幂等：对已关闭/无效会话返回 `ESP_OK`；
 *   · `raw_blit` 只接受 EXCLUSIVE_RAW 会话，其它模式 `ESP_ERR_INVALID_STATE`；
 *   · `get_info` 报面板几何与 bpp，`touch_available` = 触摸 indev 是否存在。
 */

#include "mi_disp_rawp.h"
#include <stdio.h>

#include "esp_log.h"
#include "platform/board_map.h"
#include "platform/port_display.h"
#include "miniapp_runtime.h"

static const char *TAG = "MI_DSVC";

struct display_service_session_t {
    bool valid;
    display_service_mode_t mode;
    char owner[32];
};

static struct display_service_session_t s_session;
static display_service_session_exit_request_cb_t s_exit_cb;
static void *s_exit_ctx;

bool display_service_session_is_valid(display_service_session_handle_t session)
{
    return session != NULL && session->valid;
}

esp_err_t display_service_open(const display_service_session_config_t *config,
                               display_service_session_handle_t *ret_session)
{
    if (config == NULL || ret_session == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *ret_session = NULL;
    if (config->mode != DISPLAY_SERVICE_MODE_EXCLUSIVE_RAW) {
        /* 本工程只支持 RAW 独占（小应用那条路）；其余模式由 LVGL 主 UI 自己管 */
        ESP_LOGW(TAG, "open: unsupported mode %d", (int)config->mode);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_session.valid) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = mi_disp_rawp_enter();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open: rawp enter failed: %s", esp_err_to_name(err));
        return err;
    }

    s_session.valid = true;
    s_session.mode = config->mode;
    s_exit_cb = config->exit_request_cb;
    s_exit_ctx = config->user_ctx;
    const char *owner = config->owner_name != NULL ? config->owner_name : "lua_display";
    snprintf(s_session.owner, sizeof(s_session.owner), "%s", owner);
    *ret_session = &s_session;
    ESP_LOGI(TAG, "session opened: owner=%s fb=%s", s_session.owner,
             mi_disp_rawp_active() ? "panel" : "none");
    return ESP_OK;
}

esp_err_t display_service_close(display_service_session_handle_t session)
{
    if (session == NULL || !session->valid) {
        return ESP_OK;             /* 幂等：官方 Lua 契约要求 close 两次不报错 */
    }
    session->valid = false;
    s_exit_cb = NULL;
    s_exit_ctx = NULL;
    esp_err_t err = mi_disp_rawp_exit();
    ESP_LOGI(TAG, "session closed: owner=%s (%s)", session->owner, esp_err_to_name(err));
    return err;
}

esp_err_t display_service_session_get_info(display_service_session_handle_t session, display_service_info_t *info)
{
    if (session == NULL || !session->valid || info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    info->width = BOARD_LCD_H_RES;
    info->height = BOARD_LCD_V_RES;
    info->bits_per_pixel = 16;                 /* 面板是 RGB565 */
    info->panel_interface = DISPLAY_SERVICE_PANEL_INTERFACE_RGB;
    info->touch_available = (disp_input_dev() != NULL);
    return ESP_OK;
}

esp_err_t display_service_session_raw_blit(display_service_session_handle_t session,
                                           const display_service_raw_blit_t *blit)
{
    if (session == NULL || !session->valid) {
        return ESP_ERR_INVALID_STATE;
    }
    if (session->mode != DISPLAY_SERVICE_MODE_EXCLUSIVE_RAW) {
        return ESP_ERR_INVALID_STATE;
    }
    return mi_disp_rawp_submit(blit);
}

esp_err_t display_service_session_get_touch_snapshot(display_service_session_handle_t session,
                                                     display_service_touch_snapshot_t *snapshot)
{
    if (session == NULL || !session->valid || snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    int ids[CONFIG_ESP_LCD_TOUCH_MAX_POINTS] = {0};
    int xs[CONFIG_ESP_LCD_TOUCH_MAX_POINTS] = {0};
    int ys[CONFIG_ESP_LCD_TOUCH_MAX_POINTS] = {0};
    int n = miniapp_runtime_touch_snapshot(ids, xs, ys, CONFIG_ESP_LCD_TOUCH_MAX_POINTS);
    if (n < 0) {
        n = 0;
    }
    snapshot->count = (uint8_t)n;
    for (int i = 0; i < n; ++i) {
        snapshot->points[i].id = (uint8_t)ids[i];
        snapshot->points[i].x = xs[i];
        snapshot->points[i].y = ys[i];
    }
    return ESP_OK;
}

esp_err_t display_service_session_get_framebuffers(display_service_session_handle_t session,
                                                   void *fb[], uint8_t max, uint8_t *count)
{
    if (session == NULL || !session->valid || fb == NULL || count == NULL) {
        if (count != NULL) {
            *count = 0;
        }
        return ESP_ERR_INVALID_ARG;
    }
    return mi_disp_rawp_get_fb(fb, max, count);
}

/* 官方 exit gesture（右上角划动退出）最终落到这里：转成"请求退出小应用"，
 * 与 MODE 键同一条软停路径（Lua 侧 delay 会抛 "stopped"）。 */
bool mi_disp_service_exit_requested(void)
{
    if (s_exit_cb == NULL) {
        return false;
    }
    s_exit_cb(&s_session, s_exit_ctx);
    return true;
}
