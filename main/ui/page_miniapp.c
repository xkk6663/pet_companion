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
 *   退出     → **MODE 键（唯一退出方式）**（2026-12-09 用户拍板：删掉 SET 长按 3 s 的备用通道）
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
#include "middleware/miniapp/display_port/mi_disp_rawp.h"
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
static int s_last_fps;   /* 供串口 shell 的 fps 命令读 */
static int64_t s_inv_px; /* 本统计窗口内实际发出 invalidate 的总像素（诊断"只刷一角"用） */

#define MI_FRAME_MIN_MS  24            /* ~40 FPS 上限：留出 IDLE0 的空转，避免 task_wdt */

/* ---- Lua app.exit() / MODE 键 → 退出（miniapp / LVGL 上下文：同样只置标志） ----
 * ★ 2026-12-09 用户拍板：**SET 长按 3 s 退出通道已删除**，MODE 是唯一退出键。
 *   原来的 on_long_exit 挂在 button_service_set_set_long_cb() 上，现已解绑；
 *   这样 SET 的在应用内只剩"投给 Lua"一种语义，行为不再随长按时长分叉。 */
static void on_app_exit(void)
{
    s_exit_req = true;
}

/* ---- 应用独占前台：所有按键都投给 Lua 应用，不再转给桌宠浮窗 ----
 * 键位约定（产品定版，2026-12-09 用户拍板）：
 *   **MODE = 所有小应用的统一退出键**（不再看应用里自绘的"退出"按钮，
 *     也不分内置/生态包）；SET/VOL± 仍投给应用，SET 长按 = 普通长按事件。 */
static void key_cb(btn_id_t id, btn_evt_t evt)
{
    if (id == BTN_ID_MODE &&
        (evt == BTN_EVT_PRESS_DOWN || evt == BTN_EVT_SINGLE_CLICK)) {
        s_exit_req = true;
        return;
    }
    miniapp_input_push((int)id, (int)evt);
}

/* ---- 串口注入用：走和真按键同一条路径（否则测不出 MODE 退出） ----
 * port_shell 的 `key k e` 以前直接 miniapp_input_push，绕过了下面的 key_cb，
 * 导致"生态包 MODE 退出"这段逻辑在串口闭环里根本测不到。 */
void page_miniapp_key_inject(int id, int evt)
{
    if (s_root == NULL) {
        miniapp_input_push(id, evt);      /* 页没开：保持老语义 */
        return;
    }
    key_cb((btn_id_t)id, (btn_evt_t)evt);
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
    int64_t t0 = esp_timer_get_time();
    miniapp_screen_render(lv_event_get_layer(e));
    int64_t dt = esp_timer_get_time() - t0;

    /* 串口 FPS 统计：没有局域网也能判断"卡顿"到底几帧 */
    static uint32_t s_frames;
    static int64_t s_t0;
    static int64_t s_rend_us;    /* 本窗口内 render 总耗时 */
    static int64_t s_dirty_px;   /* 本窗口内脏区总像素 */
    s_frames++;
    s_rend_us += dt;
    s_dirty_px += (int64_t)miniapp_screen_last_dirty_px();
    int64_t now = esp_timer_get_time();
    if (s_t0 == 0) {
        s_t0 = now;
    } else if (now - s_t0 >= 2000000) {
        int fps = (int)((int64_t)s_frames * 1000000 / (now - s_t0));
        s_last_fps = fps;
        int cx1 = 0, cy1 = 0, cx2 = 0, cy2 = 0;
        miniapp_screen_last_clip(&cx1, &cy1, &cx2, &cy2);
        int bx1 = 0, by1 = 0, bx2 = 0, by2 = 0;
        miniapp_screen_last_buf(&bx1, &by1, &bx2, &by2);
        /* ★ 2026-12-10 分段：bg=擦底色 sh=图元重放 tx=文本（us 累计 → ms/帧） */
        int64_t us_bg = 0, us_sh = 0, us_tx = 0;
        miniapp_screen_take_draw_us(&us_bg, &us_sh, &us_tx);
        double nfr = (double)(s_frames ? s_frames : 1);
        ESP_LOGI(TAG, "fps=%d (%u frames / %lld ms) render=%.1fms/frame dirty=%lldpx/frame shapes=%d drawn=%d clip=(%d,%d)-(%d,%d) buf=(%d,%d)-(%d,%d) inv=%lldpx present=%u take=%u seg[bg=%.1f sh=%.1f tx=%.1f]us_shape",
                 fps, (unsigned)s_frames, (long long)((now - s_t0) / 1000),
                 (double)s_rend_us / 1000.0 / nfr,
                 (long long)(s_dirty_px / (s_frames ? s_frames : 1)),
                 miniapp_screen_shape_count(), miniapp_screen_last_drawn(),
                 cx1, cy1, cx2, cy2, bx1, by1, bx2, by2,
                 (long long)(s_inv_px / (s_frames ? s_frames : 1)),
                 (unsigned)miniapp_screen_present_count(),
                 (unsigned)miniapp_screen_taken_count(),
                 (double)us_bg / 1000.0 / nfr, (double)us_sh / 1000.0 / nfr, (double)us_tx / 1000.0 / nfr,
                 (double)us_sh / nfr / (double)(miniapp_screen_last_drawn() ? miniapp_screen_last_drawn() : 1));
        s_frames = 0;
        s_rend_us = 0;
        s_dirty_px = 0;
        s_inv_px = 0;
        s_t0 = now;
    }
}

static void page_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (s_exit_req) {
        s_exit_req = false;
        if (PageManager_GetCurrent() == &Page_Miniapp) {
            ESP_LOGI(TAG, "exit requested (MODE / app.exit())");
            PageManager_Back();
        }
        return;
    }
    if (s_root == NULL || s_surface == NULL) {
        return;
    }

    poll_touch();

    /* ★ S18：官方 display 后端独占期间，LVGL 这边只维护触摸采样，不再调度
     *   失效/重绘 —— 像素已由小应用直接写进面板 fb（flush 也被冻结了），
     *   这里的 invalidate 只会白跑一次 LVGL 渲染。 */
    if (mi_disp_rawp_active()) {
        return;
    }

    /* ★ 2026-11-29：不再"一帧在飞就等"。
     *   LVGL 本来就是单线程：timer 在两次 refresh 之间跑，invalidate 只会被
     *   合并到下一帧，不会重入。原来的 inflight 门控会把帧率砍半（33ms 门控
     *   实际 ~15fps），用户看到的就是"断断续续/跟不上按键"。
     *   脏区已做累计 + 快照，直接提交是安全的。 */
    lv_area_t a;
    bool full = false;
    if (miniapp_screen_take_dirty(&a, &full)) {
        int64_t w = (int64_t)(a.x2 - a.x1 + 1);
        int64_t h = (int64_t)(a.y2 - a.y1 + 1);
        if (w > 0 && h > 0) {
            s_inv_px += w * h;
        }
        if (full) {
            lv_obj_invalidate(s_surface);
        } else {
            lv_obj_invalidate_area(s_surface, &a);
        }
        /* 让 IDLE0 至少跑一次：连续满负荷重绘会把空闲任务饿到 task_wdt */
        vTaskDelay(1);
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

    /* 按键通道：MODE = 统一退出（SET 长按通道已按用户要求删除，这里显式解绑） */
    page_main_enable_screensaver_key(false);
    button_service_set_set_long_cb(NULL);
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

    /* ★ S18：RAW 独占兜底退出。生态包自己调 screen:close() / lua_close 时会走
     *   "解除冻结"的正常路径；但如果应用被 MODE 强退、VM 还没来得及回收，
     *   这里必须先把 LVGL flush 解冻，否则主界面会一直停在冻结态（黑屏）。
     *   幂等：正常路径已退出时这里什么都不做。 */
    mi_disp_rawp_exit();

    /* 通知运行时：页面已关，回收 VM / 清场景 */
    miniapp_runtime_page_closed();
    ESP_LOGI(TAG, "page destroyed");
}

int page_miniapp_last_fps(void)
{
    return s_last_fps;
}

const Page_t Page_Miniapp = {
    .create = mini_create,
    .destroy = mini_destroy,
    .name = "Miniapp",
};
