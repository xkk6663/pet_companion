/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 商店页（独立 Page）：Skills Lab 生态目录 → 安装/续装 → 直接开跑。
 */
#include "page_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"

#include "ui_theme.h"
#include "ui_binfont.h"
#include "page_manager.h"
#include "page_miniapp.h"
#include "middleware/miniapp/miniapp_catalog.h"
#include "middleware/miniapp/miniapp_icon.h"
#include "middleware/miniapp/miniapp_runtime.h"
#include "middleware/net/wifi_manager.h"

LV_FONT_DECLARE(lv_font_cn_20);

static const char *TAG = "PAGE_STORE";

#define ROWS_MAX 64
#define ROW_H    80

static lv_obj_t   *s_root;
static lv_obj_t   *s_list;
static lv_obj_t   *s_status;
static lv_obj_t   *s_bar;
static lv_timer_t *s_timer;
static uint32_t    s_built_gen;
static int         s_built_state = -1;

static const lv_font_t *cjk_font(void)
{
    lv_font_t *f = ui_binfont_get();
    return f != NULL ? f : &lv_font_cn_20;
}

static void rebuild(void);

static const char *source_text(const char *id)
{
    if (mi_catalog_is_installed(id)) {
        return "已安装";
    }
    return "未安装";
}

static void row_action(const char *id)
{
    if (mi_catalog_is_installed(id)) {
        const char *cur = miniapp_runtime_current_id();
        if (cur != NULL && strcmp(cur, id) == 0 && miniapp_runtime_is_active()) {
            PageManager_Load(&Page_Miniapp);
            return;
        }
        if (miniapp_runtime_launch_async(id) != ESP_OK) {
            ESP_LOGW(TAG, "launch %s failed", id);
        }
        return;
    }
    if (!mi_catalog_install_async(id)) {
        ESP_LOGW(TAG, "install %s rejected (busy?)", id);
    } else {
        lv_label_set_text_fmt(s_status, "正在安装 %s…", id);
    }
}

static void action_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    const char *id = (const char *)lv_event_get_user_data(e);
    row_action(id);
}

static void row_build(int idx, const mi_cat_item_t *it, int y)
{
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_set_size(row, 736, ROW_H);
    lv_obj_set_pos(row, 0, y);
    lv_obj_set_style_bg_color(row, COL_CARD, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(row, COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* 图标 64×64 */
    const lv_image_dsc_t *dsc = mi_icon_get(it->id, it->icon);
    if (dsc != NULL) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, dsc);
        lv_obj_set_pos(img, 6, (ROW_H - 64) / 2);
    } else {
        lv_obj_t *ph = lv_obj_create(row);
        lv_obj_set_size(ph, 64, 64);
        lv_obj_set_pos(ph, 6, (ROW_H - 64) / 2);
        lv_obj_set_style_bg_color(ph, COL_DARK, 0);
        lv_obj_set_style_radius(ph, 8, 0);
        lv_obj_t *t = lv_label_create(ph);
        lv_label_set_text(t, "LUA");
        lv_obj_set_style_text_font(t, UI_FONT, 0);
        lv_obj_set_style_text_color(t, COL_SUBTEXT, 0);
        lv_obj_center(t);
    }

    lv_obj_t *title = lv_label_create(row);
    lv_label_set_text(title, it->title);
    lv_obj_set_style_text_font(title, cjk_font(), 0);
    lv_obj_set_style_text_color(title, COL_TEXT, 0);
    lv_obj_set_pos(title, 82, 6);

    char sub[128];
    snprintf(sub, sizeof(sub), "%s · %.1fKB · %s%s", it->id,
             it->size / 1024.0f, source_text(it->id), it->needs_imu ? " · 需IMU" : "");
    lv_obj_t *sub_l = lv_label_create(row);
    lv_label_set_text(sub_l, sub);
    lv_obj_set_style_text_font(sub_l, cjk_font(), 0);
    lv_obj_set_style_text_color(sub_l, COL_SUBTEXT, 0);
    lv_obj_set_pos(sub_l, 82, 32);

    lv_obj_t *desc = lv_label_create(row);
    lv_label_set_text(desc, it->desc);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
    lv_obj_set_width(desc, 430);
    lv_obj_set_style_text_font(desc, cjk_font(), 0);
    lv_obj_set_style_text_color(desc, COL_SUBTEXT, 0);
    lv_obj_set_pos(desc, 82, 52);

    /* 右侧动作：安装 / 打开 */
    const char *act = mi_catalog_is_installed(it->id) ? "打开" : "安装";
    lv_obj_t *btn = lv_btn_create(row);
    lv_obj_set_size(btn, 90, 40);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_bg_color(btn, mi_catalog_is_installed(it->id) ? COL_GREEN : COL_CYAN, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, action_cb, LV_EVENT_CLICKED, (void *)mi_catalog_at(idx)->id);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, act);
    lv_obj_set_style_text_font(bl, cjk_font(), 0);
    lv_obj_set_style_text_color(bl, COL_DARK, 0);
    lv_obj_center(bl);
}

static void rebuild(void)
{
    if (s_list == NULL) {
        return;
    }
    lv_obj_clean(s_list);
    int n = mi_catalog_count();
    int y = 0;
    for (int i = 0; i < n && i < ROWS_MAX; i++) {
        const mi_cat_item_t *it = mi_catalog_at(i);
        if (it == NULL) {
            continue;
        }
        row_build(i, it, y);
        y += ROW_H + 8;
    }
    /* ★ 2026-12-11：这里以前把 s_list 的高度也设成内容高度（LV_MAX(y, 330)），
     *   容器被撑到和别人一样高 → 滚动区间恒为 0，手指怎么划都不动。
     *   容器必须保持固定的可视高度（create 时设的 352），让子行溢出到框外，
     *   LVGL 才会按子对象范围算出可滚动的距离。 */
    lv_obj_update_layout(s_list);
    s_built_gen = mi_catalog_gen();
}

static void status_update(void)
{
    if (s_status == NULL) {
        return;
    }
    mi_cat_state_t st = mi_catalog_state();
    if (st == MI_CAT_REFRESHING) {
        lv_label_set_text(s_status, "刷新目录…");
    } else if (st == MI_CAT_INSTALLING) {
        int done = 0, total = 0;
        const char *f = NULL;
        mi_catalog_progress(&done, &total, &f);
        lv_label_set_text_fmt(s_status, "安装中 %d/%d · %s", done, total, f != NULL ? f : "");
        if (s_bar != NULL) {
            lv_bar_set_value(s_bar, total > 0 ? (done * 100) / total : 0, LV_ANIM_OFF);
        }
    } else if (st == MI_CAT_ERROR) {
        lv_label_set_text_fmt(s_status, "出错：%s", mi_catalog_message());
    } else {
        lv_label_set_text_fmt(s_status, "%d 个应用 · %s", mi_catalog_count(),
                              mi_catalog_message());
    }
    if (s_bar != NULL) {
        if (st == MI_CAT_INSTALLING) {
            lv_obj_clear_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    status_update();
    mi_cat_state_t st = mi_catalog_state();
    /* 目录为空且网络已就绪 → 自动补拉一次（开机时 WiFi 未连上会走这条路） */
    static uint32_t last_try;
    uint32_t now = lv_tick_get();
    if (mi_catalog_count() == 0 && (st == MI_CAT_IDLE || st == MI_CAT_ERROR) &&
        wifi_manager_is_connected() && (now - last_try) > 10000) {
        last_try = now;
        mi_catalog_refresh_async();
    }
    /* 目录换代、或安装态刚结束 → 重建行（图标/按钮文案会变） */
    if (s_built_gen != mi_catalog_gen() ||
        (s_built_state != (int)st && (st == MI_CAT_IDLE || st == MI_CAT_ERROR))) {
        s_built_state = (int)st;
        rebuild();
    }
}

/* ---------------- 头部动作 ---------------- */

static void refresh_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (!mi_catalog_refresh_async()) {
        lv_label_set_text(s_status, "正在忙，稍等…");
    }
}

static void back_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (PageManager_GetCurrent() == &Page_Store) {
        PageManager_Back();
    }
}

/* ---------------- 生命周期 ---------------- */

static lv_obj_t *store_create(lv_obj_t *parent)
{
    (void)parent;
    s_root = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_root, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_root);
    lv_label_set_text(title, "应用商店");
    lv_obj_set_style_text_font(title, cjk_font(), 0);
    lv_obj_set_style_text_color(title, COL_TEXT, 0);
    lv_obj_set_pos(title, 18, 12);

    lv_obj_t *refresh = lv_btn_create(s_root);
    lv_obj_set_size(refresh, 96, 38);
    lv_obj_align(refresh, LV_ALIGN_TOP_RIGHT, -118, 6);
    lv_obj_set_style_bg_color(refresh, COL_CYAN, 0);
    lv_obj_set_style_radius(refresh, 8, 0);
    lv_obj_add_event_cb(refresh, refresh_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = lv_label_create(refresh);
    lv_label_set_text(rl, "刷新");
    lv_obj_set_style_text_font(rl, cjk_font(), 0);
    lv_obj_set_style_text_color(rl, COL_DARK, 0);
    lv_obj_center(rl);

    lv_obj_t *back = lv_btn_create(s_root);
    lv_obj_set_size(back, 96, 38);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, -12, 6);
    lv_obj_set_style_bg_color(back, COL_CARD, 0);
    lv_obj_set_style_radius(back, 8, 0);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, "返回");
    lv_obj_set_style_text_font(bl, cjk_font(), 0);
    lv_obj_set_style_text_color(bl, COL_TEXT, 0);
    lv_obj_center(bl);

    s_status = lv_label_create(s_root);
    lv_label_set_text(s_status, "加载中…");
    lv_obj_set_style_text_font(s_status, cjk_font(), 0);
    lv_obj_set_style_text_color(s_status, COL_SUBTEXT, 0);
    lv_obj_set_pos(s_status, 18, 46);

    s_bar = lv_bar_create(s_root);
    lv_obj_set_size(s_bar, 560, 8);
    lv_obj_set_pos(s_bar, 18, 74);
    lv_bar_set_range(s_bar, 0, 100);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);

    s_list = lv_obj_create(s_root);
    lv_obj_set_size(s_list, 760, 352);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    if (mi_catalog_count() == 0) {
        mi_catalog_refresh_async();       /* 没缓存就自动拉一次 */
    }
    rebuild();
    status_update();
    s_timer = lv_timer_create(tick_cb, 500, NULL);
    ESP_LOGI(TAG, "store page created (%d items)", mi_catalog_count());
    return s_root;
}

static void store_destroy(lv_obj_t *page)
{
    if (s_timer != NULL) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (page != NULL) {
        lv_obj_del(page);
    }
    s_root = NULL;
    s_list = NULL;
    s_status = NULL;
    s_bar = NULL;
    s_built_gen = 0;
    s_built_state = -1;
}

const Page_t Page_Store = {
    .create = store_create,
    .destroy = store_destroy,
    .name = "store",
};
