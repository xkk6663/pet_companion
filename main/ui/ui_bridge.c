/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ui_bridge.c
 * @brief 实现 main/platform/port_ui.h：让 platform / middleware 不直接依赖 ui/。
 */

#include "platform/port_ui.h"

#include "lvgl.h"

#include "esp_log.h"

#include "overlay_manager.h"
#include "page_main.h"
#include "page_manager.h"
#include "page_miniapp.h"
#include "tab_video.h"
#include "ui_binfont.h"

void port_ui_miniapp_key_inject(int id, int evt)
{
    page_miniapp_key_inject(id, evt);
}

int port_ui_miniapp_last_fps(void)
{
    return page_miniapp_last_fps();
}

int port_ui_back(void)
{
    if (PageManager_GetCurrent() == &Page_Main) {
        return 0;
    }
    PageManager_Back();
    return 1;
}

void port_ui_request_tab(int idx)
{
    page_main_request_tab(idx);
}

bool port_ui_camera_yield(void)
{
    return ui_camera_yield();
}

static void pet_open_async(void *arg)
{
    (void)arg;
    overlay_open(OVERLAY_PET);
}

static void pet_close_async(void *arg)
{
    (void)arg;
    overlay_close(OVERLAY_PET);
}

void port_ui_pet_overlay_async(bool open)
{
    lv_async_call(open ? pet_open_async : pet_close_async, NULL);
}

bool port_ui_miniapp_open(void)
{
    if (PageManager_GetCurrent() == &Page_Miniapp) {
        return false;
    }
    PageManager_Load(&Page_Miniapp);
    return true;
}

void port_ui_miniapp_close_if_open(void)
{
    if (PageManager_GetCurrent() == &Page_Miniapp) {
        PageManager_Back();
    }
}

void *port_ui_binfont_get(void)
{
    return (void *)ui_binfont_get();
}

/* 抓屏用的 flush 钩子：记录"正在显示"的 framebuffer，供 screen_shot 服务读取。
 * 放在 UI 层，middleware 不再直接 include lvgl.h（layer_guard G4）。 */
static lv_display_flush_cb_t s_shot_orig_flush;
static void                 *s_shot_on_screen_fb;

static void shot_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (lv_display_flush_is_last(disp)) {
        s_shot_on_screen_fb = px_map;
    }
    if (s_shot_orig_flush != NULL) {
        s_shot_orig_flush(disp, area, px_map);
    }
}

void port_ui_screen_shot_hook(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp == NULL || lv_display_get_flush_cb(disp) == shot_flush_cb) {
        return;
    }
    s_shot_orig_flush = lv_display_get_flush_cb(disp);
    if (s_shot_orig_flush != NULL) {
        lv_display_set_flush_cb(disp, shot_flush_cb);
        ESP_LOGI("UI_BRIDGE", "screen shot flush hook installed");
    }
}

void *port_ui_screen_shot_on_screen_fb(void)
{
    return s_shot_on_screen_fb;
}
