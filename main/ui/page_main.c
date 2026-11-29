/*
 * SPDX-FileCopyrightText: 2021-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file page_main.c
 * @brief Main tab-view page, refactored from the former ui_disp.c.
 *        Wall-paper gesture is delegated to overlay_wallpaper.
 */

#include "esp_log.h"
#include "platform/port_display.h"
#include "lvgl.h"

#include "page_main.h"
#include "ui_theme.h"
#include "ui_common.h"
#include "tab_sys_entry.h"
#include "tab_apps.h"
#include "tab_record.h"
#include "tab_camera.h"
#include "tab_video.h"
#include "tab_files.h"
#include "tab_music.h"
#include "overlay_wallpaper.h"
#include "overlay_manager.h"
#include "overlay_wp_particles.h"
#include "page_splash.h"
#include "pet_overlay.h"
#include "middleware/periph/button_service.h"

static const char *TAG = "PAGE_MAIN";

static lv_obj_t  *s_tabview;
static lv_obj_t  *s_tab_btns;
static uint32_t   s_tab_vid_idx = 1;    /* VIDEO 页下标：建页时按实际顺序算出（见 main_create） */
static uint32_t   s_tab_files_idx = 2;  /* FILES 页下标（S4 文件管理，同上） */
static uint32_t   s_tab_music_idx = 3;  /* MUSIC 页下标（本地播放 / 蓝牙推流） */
static uint32_t   s_tab_rec_idx = 4;    /* REC 页下标（录音 + 双麦可视化） */
static uint32_t   s_tab_sys_idx = 5;    /* SYS 页下标（设置，用于 encoder 组绑定） */
static lv_group_t *s_group_sys;

/* ★★ 2026-11-20 屏保（SET 长按 ≥3 s）：
 *   · 屏保本体 = **原来的粒子 splash 页**（壁纸 + 漂浮粒子 + 上滑退出提示），
 *     上电不再自动进，只由长按 SET 按需拉起。
 *   · 下拉浮层（overlay_wallpaper：壁纸+时钟/天气）是**另一套东西**，只走下拉手势，
 *     两者互不替代、互不借用。
 *   · 按键回调跑在 iot_button 任务上下文 ⇒ 只置 volatile 标志，绝不碰 LVGL；
 *     真正的装/卸页动作在 100 ms lv_timer 里执行（LVGL 线程，本工程铁律）。 */
static volatile bool s_saver_req;
static lv_timer_t   *s_saver_timer;

/* iot_button 任务上下文：只打标记 */
static void set_long_press_cb(void)
{
    s_saver_req = true;
}

/* splash 上滑 → 退出屏保（splash 现在只作为屏保存在，退出统一走 Back） */
static void screensaver_exit_cb(void)
{
    PageManager_Back();
}

/* LVGL 线程：长按 SET 切换屏保（开着就收起，关着就拉起） */
static void saver_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_saver_req) {
        return;
    }
    s_saver_req = false;

    if (PageManager_GetCurrent() == &Page_Splash) {
        PageManager_Back();
        ESP_LOGI(TAG, "screensaver off (SET long-press)");
        return;
    }
    /* 浮层在 lv_layer_top 上、盖在**所有** screen 之上：桌宠或下拉壁纸正开着就先收掉，
     * 不然屏保会被压在下面看不见。 */
    if (overlay_any_active()) {
        overlay_close(overlay_get_active());
    }
    PageManager_Load(&Page_Splash);
    ESP_LOGI(TAG, "screensaver on (SET long-press)");
}

/* ★★ tab 绑定的后台动作（取景流 / 文件管理页 / 本地播放页）都写在这里。
 *   ★ 必须放在 refresh_group() **之前**：那个函数在没有 encoder 输入设备的
 *     触摸方案下整段 early-out，把通知写进去就永远收不到。
 *   ★ 三个 set_active 天然互斥：同一时刻只有一个 tab 活跃。
 *   ★ page_main_play_music() 也要复用本函数 —— 因为 lv_tabview_set_active()
 *     本身**不发** LV_EVENT_VALUE_CHANGED（见 lv_tabview.c），手动切页时必须补。 */
static void sync_tab_side_effects(void)
{
    bool vid_act   = (lv_tabview_get_tab_active(s_tabview) == s_tab_vid_idx);
    bool files_act = (lv_tabview_get_tab_active(s_tabview) == s_tab_files_idx);
    bool music_act = (lv_tabview_get_tab_active(s_tabview) == s_tab_music_idx);
    bool rec_act   = (lv_tabview_get_tab_active(s_tabview) == s_tab_rec_idx);
    tab_apps_set_active(lv_tabview_get_tab_active(s_tabview) == 0);
    tab_video_set_active(vid_act);
    tab_files_set_active(files_act);
    tab_music_set_active(music_act);
    tab_record_set_active(rec_act);
    page_main_refresh_group();
}

static void tab_changed_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        sync_tab_side_effects();
    }
}

static lv_obj_t *main_create(lv_obj_t *parent)
{
    lv_obj_t *page = ui_common_page_root(parent);

    s_tabview = lv_tabview_create(page);
    lv_tabview_set_tab_bar_size(s_tabview, 48);
    lv_obj_set_size(s_tabview, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_align(s_tabview, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(s_tabview, UI_FONT, 0);
    lv_obj_set_style_bg_color(s_tabview, COL_BG, 0);
    lv_obj_add_event_cb(s_tabview, tab_changed_event, LV_EVENT_VALUE_CHANGED, NULL);

    /* ★ S12 B1：APPS 插到最前面 —— 主界面先给 "Lua 小应用区"，
     *   对话仍走 pet_overlay 浮窗（SET）。后面各 tab 的下标全部用
     *   "add 后立刻取 count-1"，插进来会自动跟随，不用手改常数。 */
    lv_obj_t *tab_apps = lv_tabview_add_tab(s_tabview, LV_SYMBOL_EDIT"  APPS");
    lv_obj_t *tab_cam  = lv_tabview_add_tab(s_tabview, LV_SYMBOL_VIDEO"  CAM");    /* ★ S2-0：VIDEO 插在 CAM 之后 —— CAM 是"看/试"（RGB565 预览 + 模型），
     *   VIDEO 是"采"（JPEG 1280x720 拍照/录像），语义相邻。
     * ★ S4：FILES（文件管理）插在 VIDEO 与 SYS 之间；SYS 是设置，天然垫底。
     * ★ 下标**紧跟 add 之后**取 count-1 —— 旧写法"加完全部再取 count-1"只因为
     *   VIDEO 恰好是最后一个才对，插进 FILES 后那样取会指到 SYS（静默错页）。
     * ★ 2026-09-27 call/rec 阉割：CALL/REC 两页删除（main 主线已开发），
     *   页序变为 CAM(0)/VIDEO(1)/FILES(2)/SYS(3)。
     * ★ §40 REC 回归（本地录音版）插在 FILES 与 SYS 之间；
     *   M5 AI tab（小智对话）插在 REC 与 SYS 之间 ⇒
     *   页序 CAM(0)/VIDEO(1)/FILES(2)/REC(3)/AI(4)/SYS(5)。
     * ★ S6：AI tab 移除（升级为 lv_layer_top 浮窗 pet_overlay，SET/MODE
     *   硬件键进出）⇒ 页序 CAM(0)/VIDEO(1)/FILES(2)/REC(3)/SYS(4)。 */
    lv_obj_t *tab_vid  = lv_tabview_add_tab(s_tabview, LV_SYMBOL_IMAGE"  VIDEO");
    s_tab_vid_idx = lv_tabview_get_tab_count(s_tabview) - 1;
    lv_obj_t *tab_files = lv_tabview_add_tab(s_tabview, LV_SYMBOL_LIST"  FILES");
    s_tab_files_idx = lv_tabview_get_tab_count(s_tabview) - 1;
    /* ★ 本地音乐播放页（MUSIC）：FILES 点 .mp3 会自动切到这里并起播。
     *   §40 REC 与 S6 SYS 依次后移 ⇒ 页序 CAM(0)/VIDEO(1)/FILES(2)/MUSIC(3)/REC(4)/SYS(5)。 */
    lv_obj_t *tab_music = lv_tabview_add_tab(s_tabview, LV_SYMBOL_AUDIO"  MUSIC");
    s_tab_music_idx = lv_tabview_get_tab_count(s_tabview) - 1;
    lv_obj_t *tab_rec  = lv_tabview_add_tab(s_tabview, LV_SYMBOL_AUDIO"  REC");
    s_tab_rec_idx = lv_tabview_get_tab_count(s_tabview) - 1;
    lv_obj_t *tab_sys  = lv_tabview_add_tab(s_tabview, LV_SYMBOL_SETTINGS"  SYS");
    s_tab_sys_idx = lv_tabview_get_tab_count(s_tabview) - 1;

    /* Tab bar styling */
    s_tab_btns = lv_tabview_get_tab_btns(s_tabview);
    lv_obj_set_style_bg_color(s_tab_btns, COL_TABBAR, 0);
    lv_obj_set_style_text_color(s_tab_btns, COL_TAB_TXT, 0);
    lv_obj_set_style_text_color(s_tab_btns, COL_TAB_ACT, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(s_tab_btns, COL_TAB_ACT, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(s_tab_btns, 2, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_side(s_tab_btns, LV_BORDER_SIDE_BOTTOM, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(s_tab_btns, COL_TABBAR, LV_PART_ITEMS | LV_STATE_CHECKED);

    /* Bubble touch from tab-bar buttons so the pull-down gesture works. */
    uint32_t n = lv_obj_get_child_cnt(s_tab_btns);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *child = lv_obj_get_child(s_tab_btns, i);
        lv_obj_set_event_bubble(child, true);
    }

    /* Encoder groups (only created when an encoder indev exists) */
    lv_indev_t *indev = disp_input_dev();
    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_ENCODER) {
        s_group_sys = lv_group_create();
        lv_group_add_obj(s_group_sys, s_tab_btns);
        lv_indev_set_group(indev, s_group_sys);
    }

    tab_apps_create(tab_apps);
    tab_camera_build(tab_cam, NULL);
    tab_video_build(tab_vid, NULL);
    tab_files_build(tab_files, NULL);
    tab_music_build(tab_music, NULL);
    tab_record_build(tab_rec, NULL);
    tab_sys_entry_build(tab_sys, s_group_sys);

    /* Pull-down wallpaper overlay on lv_layer_top. */
    overlay_wallpaper_init(s_tab_btns);

    /* S6：AI 浮窗（lv_layer_top）+ SET/MODE 硬件键绑定。 */
    pet_overlay_init();

    /* ★ 屏保入口：SET 长按 ≥3 s 拉起**粒子 splash 页**（不是下拉的壁纸+时钟浮层）。 */
    page_splash_set_enter_cb(screensaver_exit_cb);
    /* 粒子层 1.15 MB canvas 缓冲在开机内存宽裕时一次拿稳（之后每次开屏保复用，
     * 不再反复 malloc/free —— 既不碎片化，也不会"第一次长按打不开"）。 */
    overlay_wp_particles_prealloc();
    button_service_set_set_long_cb(set_long_press_cb);
    s_saver_timer = lv_timer_create(saver_tick_cb, 100, NULL);

    ESP_LOGI(TAG, "main page created");
    return page;
}

static void main_destroy(lv_obj_t *page)
{
    tab_apps_destroy();
    tab_camera_destroy();
    tab_video_destroy();
    tab_files_destroy();
    tab_music_destroy();
    tab_record_destroy();
    tab_sys_entry_destroy();
    pet_overlay_deinit();
    overlay_wallpaper_deinit();

    /* 屏保：先摘掉按键通道与定时器，再拆页面（避免回调里引用已销毁对象）。 */
    page_splash_set_enter_cb(NULL);
    button_service_set_set_long_cb(NULL);
    s_saver_req = false;
    if (s_saver_timer) {
        lv_timer_del(s_saver_timer);
        s_saver_timer = NULL;
    }

    if (s_group_sys) {
        lv_group_del(s_group_sys);
        s_group_sys = NULL;
    }

    lv_obj_del(page);
    s_tabview = NULL;
    s_tab_btns = NULL;
}

void page_main_refresh_group(void)
{
    lv_indev_t *indev = disp_input_dev();
    if (indev && s_group_sys && s_tabview) {
        uint16_t tab = lv_tabview_get_tab_act(s_tabview);
        lv_group_set_editing(s_group_sys, false);
        /* ★ 页序 CAM(0)/VIDEO(1)/FILES(2)/MUSIC(3)/REC(4)/SYS(5)
         *   （S6：AI tab 移除，升级为 pet_overlay 浮窗）。
         *   CAM/VIDEO/FILES/MUSIC/REC 在 build 时传的就是 NULL，**没有** encoder 组，
         *   所以刻意不给它们 case，落到 switch 外面保持上一个组的绑定。
         *   ★ 本分支仅在存在 ENCODER 输入设备时才会执行（触摸方案下 s_group_* 全为 NULL，
         *     整个 if 直接跳过），因此这次改动对当前硬件无影响，只是别留错。 */
        if (tab == s_tab_sys_idx) {
            lv_group_add_obj(s_group_sys, s_tab_btns);
            lv_indev_set_group(indev, s_group_sys);
        }
        lv_tabview_set_act(s_tabview, tab, false);
    }
}

const Page_t Page_Main = {
    .create = main_create,
    .destroy = main_destroy,
    .name = "Main",
};

void page_main_enable_screensaver_key(bool on)
{
    /* 小应用页盖在上面时先摘掉长按通道，避免 SET 长按既退小应用又拉屏保。 */
    button_service_set_set_long_cb(on ? set_long_press_cb : NULL);
}

void page_main_suspend(bool on)
{
    /* 小应用页独占前台时，Main 页的 100 ms 屏保轮询没有意义，先停掉。
     * 屏保页面本身（Page_Splash）不依赖这个 timer，摘掉不影响已开的屏保。 */
    if (on) {
        s_saver_req = false;
        if (s_saver_timer) {
            lv_timer_del(s_saver_timer);
            s_saver_timer = NULL;
            ESP_LOGI(TAG, "main suspended (saver timer paused)");
        }
    } else if (s_saver_timer == NULL) {
        s_saver_timer = lv_timer_create(saver_tick_cb, 100, NULL);
        ESP_LOGI(TAG, "main resumed (saver timer back)");
    }
}

void page_main_play_music(const char *path){
    if (!s_tabview || !path || !path[0]) {
        return;
    }
    /* ★ 顺序：先切 tab、后起播（2026-11-01 起切页已不再停播，
       这里仍保持"先切后播"，保证 MUSIC 页上屏后再刷新歌词/进度）。 */
    lv_tabview_set_active(s_tabview, s_tab_music_idx, LV_ANIM_OFF);
    sync_tab_side_effects();          /* 手动切页不发 VALUE_CHANGED，这里补齐 */
    tab_music_play_path(path);
}

void page_main_select_tab(int idx)
{
    if (!s_tabview || idx < 0 || idx >= lv_tabview_get_tab_count(s_tabview)) {
        return;
    }
    lv_tabview_set_active(s_tabview, idx, LV_ANIM_OFF);
    sync_tab_side_effects();
}

/* 任意任务 → LVGL 线程：调试端点在 httpd 任务里调，不能直接碰 lv_tabview */
static void tab_async_cb(void *arg)
{
    page_main_select_tab((int)(intptr_t)arg);
}

void page_main_request_tab(int idx)
{
    lv_async_call(tab_async_cb, (void *)(intptr_t)idx);
}
