/**
 * @file tab_apps.c
 * @brief APPS tab：Lua 小应用管理器（列表 / 选中 / 打开 / 删除）
 *
 * 布局（800x480）：
 *   ┌────────────────────────────────────────────────────────┐
 *   │ LUA APPS                                    [ 删除 ]     │
 *   │ ┌────────────────────────────────────────────────────┐ │
 *   │ │ 贪吃蛇                                              │ │ ← 选中：青色描边
 *   │ │ 2048                                                │ │
 *   │ │ 打砖块                                              │ │
 *   │ └────────────────────────────────────────────────────┘ │
 *   └────────────────────────────────────────────────────────┘
 *
 * 交互（2026-11-29 定版，不再改回双击）：
 *   · 第一次点行 = 选中（只改边框，不重建列表，不闪回顶部）；
 *   · 已选中的行再点一次 = 直接打开（无 450ms 双击窗口）；
 *   · 删除在右上角，需连点两次确认（3s 内）。
 *
 * 纪律：
 *   · 只读运行时状态 + 只做仓库 I/O，不摸 Lua；
 *   · 打开走 miniapp_runtime_launch_async（编译在 miniapp_task 里，不卡 LVGL）；
 *   · 列表重扫只在 tab 活跃/内容变化时做，别在 tick 里反复扫 flash。
 *//*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tab_apps.c
 * @brief S12 M2-2：APPS tab = Lua 小应用管理器（列表 / 选中 / 打开 / 删除）
 *
 * 布局（800x480，tab bar 48px 在底部；可见区约 430px）：
 *   ┌────────────────────────────────────────────────────────┐
 *   │ LUA APPS                              ● 3 个应用 · 空闲 │
 *   │ ┌────────────────────────────────────────────────────┐ │
 *   │ │ 贪吃蛇                 snake · v1 · 3.1 KB          │ │ ← 选中：青色描边
 *   │ │ 2048                   g2048 · v1 · 6.2 KB          │ │
 *   │ │ 打砖块                 breakout · v1 · 4.8 KB        │ │
 *   │ └────────────────────────────────────────────────────┘ │
 *   │ [ 打开应用 ]   [ 删除 ]                                  │
 *   │ 提示：进入后长按 SET 3 秒退出；删除需连点两次确认          │
 *   └────────────────────────────────────────────────────────┘
 *
 * 纪律：
 *   · 只读运行时状态 + 只做仓库 I/O，不摸 Lua；
 *   · 打开走 miniapp_runtime_launch_async（编译在 miniapp_task 里，不卡 LVGL）；
 *   · 列表重扫只在 tab 活跃/内容变化时做，别在 tick 里反复扫 flash。
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "lvgl.h"

#include "tab_apps.h"
#include "ui_theme.h"
#include "ui_binfont.h"
#include "page_manager.h"
#include "page_main.h"
#include "page_miniapp.h"
#include "page_store.h"
#include "middleware/miniapp/miniapp_runtime.h"
#include "middleware/miniapp/miniapp_store.h"
#include "middleware/miniapp/miniapp_icon.h"

LV_FONT_DECLARE(lv_font_cn_20);

static const char *TAG = "TAB_APPS";

#define APPS_LIST_MAX   32
#define DEL_CONFIRM_MS  3000

static const lv_font_t *cjk_font(void)
{
    lv_font_t *f = ui_binfont_get();
    return f != NULL ? f : &lv_font_cn_20;
}

static lv_obj_t   *s_root;
static lv_obj_t   *s_list;
static lv_obj_t   *s_empty;
static lv_obj_t   *s_del_btn;
static lv_obj_t   *s_del_lbl;
static lv_timer_t *s_timer;

/* mi_app_info_t 涨到 ~480B（entry/icon/requires 字段），32 条静态表要 15KB 内部 RAM；
 * 开机后内部 DRAM 只剩 ~30KB，这里改放 PSRAM（懒分配，不占 .bss）。 */
static mi_app_info_t *s_apps;
static lv_obj_t *s_rows[APPS_LIST_MAX];
static void select_style(void);
static int  s_count;
static int  s_sel = -1;

static bool     s_del_armed;
static uint32_t s_del_at;

static char s_sig[96];

static void rebuild_rows(void);
static void open_idx(int idx);

/* ------------------------------------------------------------------ 仓库 */

static void reload_store(void)
{
    if (s_apps == NULL) {
        return;
    }
    /* ★ 2026-11-29：原来这里开了 mi_app_info_t tmp[APPS_LIST_MAX] 局部数组，
     *   sizeof(mi_app_info_t)=136B × 64 ≈ 8.7KB，直接把 UI(main) 任务栈打穿
     *   （panic: Stack protection fault，SP 越界 1.4KB）。现在直接扫进静态表。 */
    int n = mi_store_scan(s_apps, APPS_LIST_MAX);
    if (n < 0) {
        n = 0;
    }
    if (n > APPS_LIST_MAX) {
        n = APPS_LIST_MAX;
    }
    /* 官方 visible 语义：false 的条目仍可被 API 列出，但 APPS 列表不显示 */
    int vis = 0;
    for (int i = 0; i < n; i++) {
        if (s_apps[i].visible) {
            s_apps[vis++] = s_apps[i];
        }
    }
    s_count = vis;

    char sig[96];
    size_t used = 0;
    sig[0] = '\0';
    for (int i = 0; i < n && i < 6; i++) {          /* 前 6 个 id 足以判变化 */
        size_t l = strlen(s_apps[i].id);
        if (used + l + 2 >= sizeof(sig)) {
            break;
        }
        memcpy(sig + used, s_apps[i].id, l);
        used += l;
        sig[used++] = ',';
        sig[used] = '\0';
    }
    snprintf(sig + used, sizeof(sig) - used, "#%d", n);

    if (strcmp(sig, s_sig) != 0) {
        snprintf(s_sig, sizeof(s_sig), "%s", sig);
        /* ★ 列表变化后不默认选中：否则第一行一直带高亮，用户第一下点就直接进应用，
         *   跟"先选中、再点一次进入"的手感对不上。 */
        s_sel = -1;
        s_del_armed = false;
        rebuild_rows();
    }
}

/* ------------------------------------------------------------------ 行 */

static void row_click_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    lv_obj_t *row = lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(row);
    if (idx < 0 || idx >= s_count) {
        return;
    }
    /* ★ 两段式：第一次点=选中（只亮边框）；已选中的行再点一次=直接打开。
     *   不再依赖 450ms 双击窗口，手指慢一点也进得去。 */
    if (idx == s_sel) {
        s_del_armed = false;
        open_idx(idx);
        return;
    }
    s_sel = idx;
    s_del_armed = false;
    select_style();          /* 只改边框，不重建行 —— 重建会把列表滚回顶部 */
}

static void store_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (PageManager_GetCurrent() == &Page_Main) {
        PageManager_Load(&Page_Store);
    }
}

static lv_obj_t *row_build(int idx)
{
    const mi_app_info_t *a = &s_apps[idx];
    const char *cur = miniapp_runtime_current_id();
    bool running = (cur != NULL && cur[0] != '\0' && strcmp(cur, a->id) == 0);

    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_set_size(row, 720, 72);
    lv_obj_set_style_bg_color(row, COL_CARD, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(row, (idx == s_sel) ? COL_CYAN : COL_BORDER, 0);
    lv_obj_set_style_border_width(row, (idx == s_sel) ? 2 : 1, 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(row, (void *)(intptr_t)idx);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, NULL);

    /* S17：64×64 图标（SD/生态包有 icon.jpg；内置/旧包没有就画占位） */
    const lv_image_dsc_t *dsc = mi_icon_get(a->id, "assets/icon.jpg");
    if (dsc != NULL) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, dsc);
        lv_obj_set_pos(img, 4, 4);
    } else {
        lv_obj_t *ph = lv_obj_create(row);
        lv_obj_set_size(ph, 64, 64);
        lv_obj_set_pos(ph, 4, 4);
        lv_obj_set_style_bg_color(ph, COL_DARK, 0);
        lv_obj_set_style_radius(ph, 8, 0);
        lv_obj_clear_flag(ph, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *t = lv_label_create(ph);
        lv_label_set_text(t, "LUA");
        lv_obj_set_style_text_font(t, UI_FONT, 0);
        lv_obj_set_style_text_color(t, COL_SUBTEXT, 0);
        lv_obj_center(t);
    }

    lv_obj_t *name = lv_label_create(row);
    /* 运行中只靠绿色字，不加 [运行中] 后缀（保持列表干净） */
    lv_label_set_text(name, a->name);
    lv_obj_set_style_text_font(name, cjk_font(), 0);
    lv_obj_set_style_text_color(name, running ? COL_GREEN : COL_TEXT, 0);
    lv_obj_set_pos(name, 82, 6);

    /* 来源小字：SD / 内置 / 旧版 —— 一眼看出能不能删、从哪来 */
    const char *src = a->on_sd ? "SD" : (a->builtin ? "内置" : "本地");
    char sub[160];
    snprintf(sub, sizeof(sub), "%.60s · %s", a->id, src);
    lv_obj_t *sl = lv_label_create(row);
    lv_label_set_text(sl, sub);
    lv_obj_set_style_text_font(sl, cjk_font(), 0);
    lv_obj_set_style_text_color(sl, running ? COL_GREEN : COL_SUBTEXT, 0);
    lv_obj_set_pos(sl, 82, 36);

    return row;
}

static void rebuild_rows(void)
{
    if (s_list == NULL) {
        return;
    }
    lv_obj_clean(s_list);
    memset(s_rows, 0, sizeof(s_rows));
    for (int i = 0; i < s_count && i < APPS_LIST_MAX; i++) {
        s_rows[i] = row_build(i);
    }
    if (s_empty != NULL) {
        if (s_count == 0) {
            lv_obj_clear_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void select_style(void)
{
    for (int i = 0; i < s_count && i < APPS_LIST_MAX; i++) {
        lv_obj_t *row = s_rows[i];
        if (row == NULL) {
            continue;
        }
        lv_obj_set_style_border_color(row, (i == s_sel) ? COL_CYAN : COL_BORDER, 0);
        lv_obj_set_style_border_width(row, (i == s_sel) ? 2 : 1, 0);
    }
    s_del_armed = false;
    if (s_sel >= 0 && s_sel < s_count) {
        lv_obj_clear_state(s_del_btn, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(s_del_btn, LV_STATE_DISABLED);
    }
    if (s_del_lbl) {
        lv_label_set_text(s_del_lbl, "删除");
        lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);
    }
}

/* ------------------------------------------------------------------ 动作 */

static void open_idx(int idx)
{
    if (PageManager_GetCurrent() != &Page_Main) {
        return;                       /* 已经不在 Main 上，别重复压栈 */
    }
    if (idx < 0 || idx >= s_count) {
        return;
    }
    const mi_app_info_t *a = &s_apps[idx];
    const char *cur = miniapp_runtime_current_id();

    if (cur != NULL && cur[0] != '\0' && strcmp(cur, a->id) == 0 && miniapp_runtime_is_active()) {
        PageManager_Load(&Page_Miniapp);      /* VM 已在跑，直接把它压上来 */
        return;
    }
    if (miniapp_runtime_launch_async(a->id) != ESP_OK) {
        return;
    }
}

static void del_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (s_sel < 0 || s_sel >= s_count) {
        return;
    }
    const mi_app_info_t *a = &s_apps[s_sel];
    const char *cur = miniapp_runtime_current_id();
    if (cur != NULL && cur[0] != '\0' && strcmp(cur, a->id) == 0 && miniapp_runtime_is_active()) {
        s_del_armed = false;
        return;
    }

    if (!s_del_armed) {
        s_del_armed = true;
        s_del_at = lv_tick_get();
        lv_label_set_text(s_del_lbl, "确认删除");
        lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);
        return;
    }

    if (a->builtin) {
        /* 官方 SYSTEM 根语义：内置应用只读，删除入口直接拒绝 */
        s_del_armed = false;
        lv_label_set_text(s_del_lbl, "内置不可删");
        lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);
        return;
    }
    bool ok = mi_store_remove(a->id);
    s_del_armed = false;
    ESP_LOGI(TAG, "remove %s -> %d", a->id, ok);
    reload_store();
    rebuild_rows();
}

/* ------------------------------------------------------------------ 刷新 */

static void refresh_ui(void)
{
    if (s_root == NULL) {
        return;
    }
    if (s_sel >= 0 && s_sel < s_count) {
        lv_obj_clear_state(s_del_btn, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(s_del_btn, LV_STATE_DISABLED);
    }
    lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);

    if (s_del_armed && lv_tick_elaps(s_del_at) > DEL_CONFIRM_MS) {
        s_del_armed = false;
        lv_label_set_text(s_del_lbl, "删除");
        lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);
    } else if (!s_del_armed) {
        lv_label_set_text(s_del_lbl, "删除");
    }
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    refresh_ui();
    /* 商店安装完成会 bump 变更序号：这里自动重扫，列表立刻出现新应用 */
    static uint32_t s_seq;
    uint32_t seq = mi_store_change_seq();
    if (seq != s_seq) {
        s_seq = seq;
        reload_store();
    }
}

/* ------------------------------------------------------------------ 生命周期 */

void tab_apps_create(lv_obj_t *parent)
{
    if (s_apps == NULL) {
        s_apps = heap_caps_malloc(sizeof(mi_app_info_t) * APPS_LIST_MAX,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "apps table: %s (%u B)",
                 s_apps ? "psram" : "FAIL",
                 (unsigned)(sizeof(mi_app_info_t) * APPS_LIST_MAX));
    }
    s_root = parent;
    s_sig[0] = '\0';
    s_sel = -1;
    s_del_armed = false;

    lv_obj_set_style_bg_color(parent, COL_BG, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(parent, 14, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, "LUA APPS");
    lv_obj_set_style_text_font(title, UI_FONT_BIG, 0);
    lv_obj_set_style_text_color(title, COL_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 4, 0);

    /* 右上角：商店（独立页） + 删除（选中行后可用；连点两次确认） */
    lv_obj_t *store_btn = lv_btn_create(parent);
    lv_obj_set_size(store_btn, 108, 38);
    lv_obj_align(store_btn, LV_ALIGN_TOP_RIGHT, -128, -2);
    lv_obj_set_style_bg_color(store_btn, COL_CARD, 0);
    lv_obj_set_style_bg_opa(store_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(store_btn, 8, 0);
    lv_obj_add_event_cb(store_btn, store_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *store_lbl = lv_label_create(store_btn);
    lv_label_set_text(store_lbl, "商店");
    lv_obj_set_style_text_font(store_lbl, cjk_font(), 0);
    lv_obj_set_style_text_color(store_lbl, COL_CYAN, 0);
    lv_obj_center(store_lbl);

    s_del_btn = lv_btn_create(parent);
    lv_obj_set_size(s_del_btn, 108, 38);
    lv_obj_align(s_del_btn, LV_ALIGN_TOP_RIGHT, -2, -2);
    lv_obj_set_style_bg_color(s_del_btn, COL_RED, 0);
    lv_obj_set_style_bg_opa(s_del_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_del_btn, 8, 0);
    lv_obj_add_event_cb(s_del_btn, del_cb, LV_EVENT_CLICKED, NULL);
    s_del_lbl = lv_label_create(s_del_btn);
    lv_label_set_text(s_del_lbl, "删除");
    lv_obj_set_style_text_font(s_del_lbl, cjk_font(), 0);
    lv_obj_set_style_text_color(s_del_lbl, COL_DARK, 0);
    lv_obj_center(s_del_lbl);

    /* 列表区（可滚动） */
    s_list = lv_obj_create(parent);
    lv_obj_set_size(s_list, 736, 352);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_style_pad_row(s_list, 6, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

    s_empty = lv_label_create(parent);
    lv_label_set_text(s_empty, "暂无小应用");
    lv_obj_set_style_text_font(s_empty, cjk_font(), 0);
    lv_obj_set_style_text_color(s_empty, COL_SUBTEXT, 0);
    lv_obj_set_style_text_align(s_empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_empty, LV_ALIGN_TOP_MID, 0, 150);




    /* 内置示例：开机时由 miniapp_builtin 的独立任务装好（见 main.c），
     * 这里绝不做 flash 写——UI 任务栈/时延都扛不住。 */
    reload_store();
    rebuild_rows();
    refresh_ui();
    s_timer = lv_timer_create(tick_cb, 1000, NULL);

    ESP_LOGI(TAG, "apps tab created, count=%d", s_count);
}

void tab_apps_set_active(bool active)
{
    if (s_timer == NULL) {
        return;
    }
    lv_timer_set_period(s_timer, active ? 1000 : 10000);
    if (active) {
        reload_store();        /* 切回来才扫 flash，别常驻轮询目录 */
        rebuild_rows();
        refresh_ui();
    }
}

void tab_apps_destroy(void)
{
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    s_root = NULL;
    s_list = NULL;
    s_empty = NULL;
    s_del_btn = NULL;
    s_del_lbl = NULL;
    s_sig[0] = '\0';
}

void tab_apps_refresh(void)
{
    reload_store();
    rebuild_rows();
    refresh_ui();
}
