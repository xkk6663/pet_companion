/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file page_miniapp.c
 * @brief S12 A 阶段：小应用宿主页面（单应用独占、纯 C）
 *
 * 与例程 miniapp_ui.cc 对应，但落在本工程的 page_manager 上：
 *   create  → 全屏根对象 + DRAW_MAIN 绘制回调 + 30ms 上屏 timer + 按键接管
 *   destroy → 归还按键通道、通知运行时可回收 VM、删根对象
 *   退出     → SET 按住 ≥3 s（走 button_service 现成的长按通道）
 *
 * 纪律：这个文件只在 LVGL 线程跑；Lua 永远在 miniapp_task 里跑，两边只通过
 *       miniapp_screen 的双缓冲场景交接。
 */

#include "page_miniapp.h"

#include <stdbool.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "platform/board_map.h"
#include "middleware/camera/camera_service.h"
#include "middleware/miniapp/miniapp_runtime.h"
#include "middleware/miniapp/miniapp_screen.h"
#include "middleware/periph/button_service.h"
#include "page_main.h"
#include "pet_overlay.h"

static const char *TAG = "PAGE_MINIAPP";

static lv_obj_t   *s_root;
static lv_obj_t   *s_surface;   /* 真正挂 DRAW_MAIN 的全屏子对象（例程同款做法：
                                  * screen 根对象本身不参与 DRAW_MAIN 事件） */
static lv_timer_t *s_timer;
static volatile bool s_exit_req;

#define MI_FRAME_MIN_MS  26            /* ~38 FPS：跟手与 CPU 的折中 */

/* ---- SET 长按 3s → 退出（iot_button 任务上下文：只置标志） ---- */
static void on_long_exit(void)
{
    s_exit_req = true;
}

/* ---- Lua app.exit() / MODE 键 → 退出（miniapp 任务上下文：同样只置标志） ---- */
static void on_app_exit(void)
{
    s_exit_req = true;
}

/* ---- 应用独占前台：所有按键都投给 Lua 应用，不再转给桌宠浮窗 ----
 * 键位约定（产品定版）：SET=暂停/继续、MODE=app.exit()、VOL± 仍是系统音量。
 * 浮窗此时已 suspend，再喂给它只会误触发语音动作。 */
static void key_cb(btn_id_t id, btn_evt_t evt)
{
    miniapp_input_push((int)id, (int)evt);
}

/* ---- 触摸：轮询面板触摸 indev，投给 Lua 的 touch.pop() ----
 * ★ 不走对象事件：miniapp 的画布是全屏裸对象，命中测试/事件分发在不同页面
 *   状态下并不稳（用户实测"手指点没反应"，而注入口能过）。
 *   直接读 indev 的按下状态与坐标，边沿判 DOWN/MOVE/UP，链路最短。 */
#include "platform/port_display.h"
static bool s_touch_down;
static int  s_touch_x = -1;
static int  s_touch_y = -1;

static void poll_touch(void)
{
    lv_indev_t *indev = disp_input_dev();
    if (indev == NULL || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    bool down = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
    if (down) {
        if (!s_touch_down) {
            s_touch_down = true;
            s_touch_x = p.x;
            s_touch_y = p.y;
            ESP_LOGI(TAG, "touch down (%d,%d)", p.x, p.y);
            miniapp_touch_push(p.x, p.y, MI_TOUCH_DOWN);
        } else if (p.x != s_touch_x || p.y != s_touch_y) {
            /* 触摸面板有 ±1~2px 抖动，位移小于 3px 不推 MOVE，免得刷爆 Lua */
            if (LV_ABS(p.x - s_touch_x) + LV_ABS(p.y - s_touch_y) >= 3) {
                s_touch_x = p.x;
                s_touch_y = p.y;
                miniapp_touch_push(p.x, p.y, MI_TOUCH_MOVE);
            }
        }
    } else if (s_touch_down) {
        s_touch_down = false;
        s_touch_x = p.x;   /* 抬手的真实落点：用上次 MOVE 的坐标会让"滑动"退化成 dx=0 的假点击 */
        s_touch_y = p.y;
        ESP_LOGI(TAG, "touch up (%d,%d)", p.x, p.y);
        miniapp_touch_push(p.x, p.y, MI_TOUCH_UP);
    }
}

static void miniapp_draw_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_DRAW_MAIN) {
        return;
    }
    miniapp_screen_render(lv_event_get_layer(e));
}

static void page_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (s_exit_req) {
        s_exit_req = false;
        if (PageManager_GetCurrent() == &Page_Miniapp) {
            ESP_LOGI(TAG, "exit requested (MODE / app.exit() / SET long-press)");
            PageManager_Back();
        }
        return;
    }
    if (s_root == NULL || s_surface == NULL) {
        return;
    }

    poll_touch();

    /* ★ 2026-11-29：不再"一帧在飞就等"。
     *   LVGL 本来就是单线程：timer 在两次 refresh 之间跑，invalidate 只会被
     *   合并到下一帧，不会重入。原来的 inflight 门控会把帧率砍半（33ms 门控
     *   实际 ~15fps），用户看到的就是"断断续续/跟不上按键"。
     *   脏区已做累计 + 快照，直接提交是安全的。 */
    lv_area_t a;
    bool full = false;
    if (miniapp_screen_take_dirty(&a, &full)) {
        if (full) {
            lv_obj_invalidate(s_surface);
        } else {
            lv_obj_invalidate_area(s_surface, &a);
        }
    }
}

static lv_obj_t *mini_create(lv_obj_t *parent)
{
    (void)parent;
    s_exit_req = false;
    s_touch_down = false;
    s_touch_x = -1;
    s_touch_y = -1;
    miniapp_touch_flush();

    lv_obj_t *page = lv_obj_create(NULL);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_style_bg_color(page, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    s_root = page;

    /* 绘制面：必须是一个普通子对象 —— screen 根对象不走 DRAW_MAIN 事件
     * （例程 miniapp_ui.cc 的 canvas 也是建在 screen_active 下面的）。 */
    lv_obj_t *surf = lv_obj_create(page);
    lv_obj_remove_style_all(surf);
    lv_obj_set_pos(surf, 0, 0);
    lv_obj_set_size(surf, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_style_bg_color(surf, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(surf, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(surf, 0, 0);
    lv_obj_clear_flag(surf, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(surf, miniapp_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_flag(surf, LV_OBJ_FLAG_CLICKABLE);      /* 触摸要能命中这个面 */
    s_surface = surf;

    /* 浮窗在 lv_layer_top 上会盖住整屏，先把桌宠收掉（对话后端不停）
     * 再把它自己的 50ms 轮询停掉 —— 小应用在前台时它纯属白耗 CPU。 */
    pet_overlay_hide();
    pet_overlay_set_suspend(true);
    page_main_suspend(true);

    /* ★ 视频与 WiFi 争内部 DMA：CAM 预览不停，WS 就会反复被 AP 踢下线
     *   （用户实测"不关视频连不上 WiFi"）。进小应用先把预览流放掉；
     *   回到 Main 的 CAM tab 时它自己的定时器会重新起流。 */
    if (camera_service_is_running() && camera_service_owner() == CAM_OWNER_PREVIEW) {
        camera_service_stop();
        ESP_LOGI(TAG, "camera preview stopped for miniapp");
    }

    /* 长按通道：先摘屏保，再挂"退出小应用"；单击通道：吞 SET、转发其它 */
    page_main_enable_screensaver_key(false);
    button_service_set_set_long_cb(on_long_exit);
    button_service_set_evt_cb(key_cb);
    miniapp_runtime_set_exit_cb(on_app_exit);
    /* VOL+/VOL- 保持全局音量键：小应用内也能调音量（不拦截、不改写） */

    s_timer = lv_timer_create(page_tick_cb, MI_FRAME_MIN_MS, NULL);

    /* 首帧直接整屏刷一次（不等 33ms 定时器） */
    lv_obj_invalidate(surf);

    ESP_LOGI(TAG, "page created");
    return page;
}

static void mini_destroy(lv_obj_t *page)
{
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    s_exit_req = false;
    s_touch_down = false;
    s_touch_x = -1;
    s_touch_y = -1;

    /* 归还按键语义：长按 → 屏保；单击 → 桌宠浮窗 */
    button_service_set_set_long_cb(NULL);
    button_service_set_evt_cb(pet_overlay_key_feed);
    miniapp_runtime_set_exit_cb(NULL);
    /* 音量键保持全局有效 */
    page_main_enable_screensaver_key(true);

    /* 恢复 Main 页轮询 + 浮窗轮询 */
    page_main_suspend(false);
    pet_overlay_set_suspend(false);

    s_root = NULL;
    s_surface = NULL;
    if (page) {
        lv_obj_del(page);
    }

    /* 通知运行时：页面已关，回收 VM / 清场景 */
    miniapp_runtime_page_closed();
    ESP_LOGI(TAG, "page destroyed");
}

const Page_t Page_Miniapp = {
    .create = mini_create,
    .destroy = mini_destroy,
    .name = "Miniapp",
};
