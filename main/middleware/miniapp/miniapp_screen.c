/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_screen.c
 * @brief S12 A 阶段：小应用屏幕后端实现（场景模型，无 canvas）
 */

#include "miniapp_screen.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "ui/ui_binfont.h"    /* 全 CJK bin 字体：中文文本走它，别用稀疏 cn_20 */
#include "ui/ui_theme.h"      /* UI_FONT / UI_FONT_BIG：按 size 选 ASCII 字体 */

LV_FONT_DECLARE(lv_font_cn_20);

#define TAG "MINIAPP_SCR"

/* 裁剪区相交判断（不依赖 LVGL 内部 _lv_area_intersect，避免私有符号） */
static bool area_overlap(const lv_area_t *a, const lv_area_t *b)
{
    return !(a->x1 > b->x2 || a->x2 < b->x1 || a->y1 > b->y2 || a->y2 < b->y1);
}

typedef enum {
    MI_SHAPE_RECT = 0,
    MI_SHAPE_CIRCLE,
    MI_SHAPE_LINE,
    MI_SHAPE_ARC,
} mi_shape_kind_t;

typedef struct {
    int16_t  x;
    int16_t  y;
    int16_t  w;
    int16_t  h;
    uint32_t color;
    uint16_t width;    /* 线宽 / 弧宽 */
    uint16_t a0;       /* 弧起始角 */
    uint16_t a1;       /* 弧结束角 */
    uint8_t  kind;
} mi_shape_t;

typedef struct {
    int16_t  x;
    int16_t  y;
    uint32_t color;
    uint8_t  align;    /* 0=left 1=center 2=right */
    uint8_t  size;     /* 期望字号：<20 用 montserrat_14，>=20 用 montserrat_20；CJK 固定 bin 28 */
    char     text[MI_SCR_TEXT_MAX + 1];
} mi_text_t;

typedef struct {
    uint32_t   bg;
    uint16_t   shape_cnt;
    uint16_t   text_cnt;
    mi_shape_t shapes[MI_SCR_MAX_SHAPES];
    mi_text_t  texts[MI_SCR_MAX_TEXTS];
} mi_scene_t;

static mi_scene_t *s_pend;
static mi_scene_t *s_vis;
static mi_scene_t *s_draw;             /* take_dirty 时对 s_vis 的快照：保证"这次重绘的内容就是脏区对应的内容" */
static SemaphoreHandle_t s_mtx;
static bool s_dirty;
static bool s_inited;
static volatile uint32_t s_draw_cnt;   /* 真正画到屏上的帧数（首帧屏障用） */
static lv_area_t s_darea;              /* 本帧脏矩形 */
static bool s_darea_valid;             /* s_darea 自上次 take_dirty 以来是否有效 */
static bool s_dfull;                   /* 脏矩形无效 → 整屏重绘 */
static bool s_draw_valid;              /* s_draw 是否已有可画快照 */

/* ================= 内部工具（调用方自行持锁） ================= */

static mi_shape_t *pend_shape(void)
{
    if (s_pend->shape_cnt >= MI_SCR_MAX_SHAPES) {
        return NULL;
    }
    mi_shape_t *s = &s_pend->shapes[s_pend->shape_cnt++];
    memset(s, 0, sizeof(*s));
    return s;
}

static mi_text_t *pend_text(void)
{
    if (s_pend->text_cnt >= MI_SCR_MAX_TEXTS) {
        return NULL;
    }
    mi_text_t *t = &s_pend->texts[s_pend->text_cnt++];
    memset(t, 0, sizeof(*t));
    return t;
}

/* ================= 脏区计算（调用方自行持锁） ================= */

static void union_area(lv_area_t *u, const lv_area_t *a)
{
    if (a->x1 < u->x1) u->x1 = a->x1;
    if (a->y1 < u->y1) u->y1 = a->y1;
    if (a->x2 > u->x2) u->x2 = a->x2;
    if (a->y2 > u->y2) u->y2 = a->y2;
}

static void shape_area(const mi_shape_t *s, lv_area_t *a)
{
    int pad = (int)s->width + 1;
    switch (s->kind) {
    case MI_SHAPE_CIRCLE:
    case MI_SHAPE_ARC:
        a->x1 = s->x - s->w - pad;
        a->y1 = s->y - s->w - pad;
        a->x2 = s->x + s->w + pad;
        a->y2 = s->y + s->w + pad;
        break;
    case MI_SHAPE_LINE: {
        int x1 = s->x < s->w ? s->x : s->w;   /* 线用 x/y→w/h 两个端点 */
        int y1 = s->y < s->h ? s->y : s->h;
        int x2 = s->x > s->w ? s->x : s->w;
        int y2 = s->y > s->h ? s->y : s->h;
        a->x1 = x1 - pad;
        a->y1 = y1 - pad;
        a->x2 = x2 + pad;
        a->y2 = y2 + pad;
        break;
    }
    default:
        a->x1 = s->x;
        a->y1 = s->y;
        a->x2 = s->x + s->w - 1;
        a->y2 = s->y + s->h - 1;
        break;
    }
}

static const lv_font_t *ascii_font(int size);
static int text_width(const char *s, int size, int n);

static void text_area(const mi_text_t *t, lv_area_t *a)
{
    /* ★ 2026-11-29：宽度必须按真实字体量，不能拍脑袋 10/30 px。
     *   估小了会漏掉文字右端，脏区不覆盖 → 旧字尾部残留（"n=1" 鬼影同款）。 */
    int n = (int)strlen(t->text);
    int w = text_width(t->text, t->size, n);
    const lv_font_t *af = ascii_font(t->size);
    lv_font_t *bin = ui_binfont_get();
    int h = af != NULL ? af->line_height : 20;
    if (bin != NULL && bin->line_height > h) {
        h = bin->line_height;
    }
    a->x1 = t->x;
    a->y1 = (lv_coord_t)(t->y - 2);
    a->x2 = (lv_coord_t)(t->x + (w > 0 ? w : 8));
    a->y2 = (lv_coord_t)(t->y + h + 2);
}

/* ================= 对外：场景构建 ================= */

bool miniapp_screen_init(void)
{
    if (s_inited) {
        return s_pend != NULL && s_vis != NULL;
    }
    s_inited = true;
    s_mtx = xSemaphoreCreateMutex();
    s_pend = heap_caps_calloc(1, sizeof(mi_scene_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_vis = heap_caps_calloc(1, sizeof(mi_scene_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_draw = heap_caps_calloc(1, sizeof(mi_scene_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_mtx == NULL || s_pend == NULL || s_vis == NULL || s_draw == NULL) {
        ESP_LOGE(TAG, "scene alloc failed (%u B each)", (unsigned)sizeof(mi_scene_t));
        return false;
    }
    return true;
}

void miniapp_screen_begin(void)
{
    if (!miniapp_screen_init()) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_pend->bg = 0x000000;
    s_pend->shape_cnt = 0;
    s_pend->text_cnt = 0;
    xSemaphoreGive(s_mtx);
}

void miniapp_screen_rect(int x, int y, int w, int h, uint32_t rgb)
{
    if (w <= 0 || h <= 0 || !miniapp_screen_init()) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    mi_shape_t *s = pend_shape();
    if (s != NULL) {
        s->kind = MI_SHAPE_RECT;
        s->x = (int16_t)x;
        s->y = (int16_t)y;
        s->w = (int16_t)w;
        s->h = (int16_t)h;
        s->color = rgb & 0xFFFFFFu;
    }
    xSemaphoreGive(s_mtx);
}

void miniapp_screen_circle(int cx, int cy, int r, uint32_t rgb)
{
    if (r <= 0 || !miniapp_screen_init()) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    mi_shape_t *s = pend_shape();
    if (s != NULL) {
        s->kind = MI_SHAPE_CIRCLE;
        s->x = (int16_t)cx;
        s->y = (int16_t)cy;
        s->w = (int16_t)r;
        s->color = rgb & 0xFFFFFFu;
    }
    xSemaphoreGive(s_mtx);
}

void miniapp_screen_line(int x1, int y1, int x2, int y2, uint32_t rgb, int width)
{
    if (!miniapp_screen_init()) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    mi_shape_t *s = pend_shape();
    if (s != NULL) {
        s->kind = MI_SHAPE_LINE;
        s->x = (int16_t)x1;
        s->y = (int16_t)y1;
        s->w = (int16_t)x2;
        s->h = (int16_t)y2;
        s->width = (uint16_t)((width > 0 && width <= 4) ? width : 1);
        s->color = rgb & 0xFFFFFFu;
    }
    xSemaphoreGive(s_mtx);
}

void miniapp_screen_arc(int cx, int cy, int r, int a0, int a1, uint32_t rgb, int width)
{
    if (r <= 0 || !miniapp_screen_init()) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    mi_shape_t *s = pend_shape();
    if (s != NULL) {
        s->kind = MI_SHAPE_ARC;
        s->x = (int16_t)cx;
        s->y = (int16_t)cy;
        s->w = (int16_t)r;
        s->a0 = (uint16_t)a0;
        s->a1 = (uint16_t)a1;
        s->width = (uint16_t)((width > 0 && width <= 4) ? width : 1);
        s->color = rgb & 0xFFFFFFu;
    }
    xSemaphoreGive(s_mtx);
}

int miniapp_screen_text(int x, int y, const char *utf8, int size, uint32_t rgb)
{
    if (utf8 == NULL || utf8[0] == '\0' || !miniapp_screen_init()) {
        return 0;
    }
    int n = (int)strlen(utf8);
    if (n > MI_SCR_TEXT_MAX) {
        n = MI_SCR_TEXT_MAX;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    mi_text_t *t = pend_text();
    if (t != NULL) {
        t->x = (int16_t)x;
        t->y = (int16_t)y;
        t->color = rgb & 0xFFFFFFu;
        t->align = 0;
        t->size = (size > 0 && size < 255) ? (uint8_t)size : 14;
        memcpy(t->text, utf8, (size_t)n);
        t->text[n] = '\0';
    } else {
        n = 0;   /* 本帧文本已满 */
    }
    xSemaphoreGive(s_mtx);
    return n;
}

bool miniapp_screen_present(void)
{
    if (!miniapp_screen_init()) {
        return false;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);

    lv_area_t u = { 10000, 10000, -10000, -10000 };
    bool full = false;
    bool changed = false;

    if (s_draw_cnt == 0 || s_pend->bg != s_vis->bg) {
        full = true;                 /* 首帧 / 背景色变了 → 整屏 */
        changed = true;
    }

    if (!full) {
        uint16_t ns = s_pend->shape_cnt > s_vis->shape_cnt ? s_pend->shape_cnt : s_vis->shape_cnt;
        for (uint16_t i = 0; i < ns; i++) {
            lv_area_t a1, a2;
            bool p = i < s_pend->shape_cnt;
            bool v = i < s_vis->shape_cnt;
            if (p && v && memcmp(&s_pend->shapes[i], &s_vis->shapes[i], sizeof(mi_shape_t)) == 0) {
                continue;
            }
            if (v) {
                shape_area(&s_vis->shapes[i], &a2);
                union_area(&u, &a2);
                changed = true;
            }
            if (p) {
                shape_area(&s_pend->shapes[i], &a1);
                union_area(&u, &a1);
                changed = true;
            }
        }

        uint16_t nt = s_pend->text_cnt > s_vis->text_cnt ? s_pend->text_cnt : s_vis->text_cnt;
        for (uint16_t i = 0; i < nt; i++) {
            lv_area_t a1, a2;
            bool p = i < s_pend->text_cnt;
            bool v = i < s_vis->text_cnt;
            if (p && v && memcmp(&s_pend->texts[i], &s_vis->texts[i], sizeof(mi_text_t)) == 0) {
                continue;
            }
            if (v) {
                text_area(&s_vis->texts[i], &a2);
                union_area(&u, &a2);
                changed = true;
            }
            if (p) {
                text_area(&s_pend->texts[i], &a1);
                union_area(&u, &a1);
                changed = true;
            }
        }
    }

    s_vis->bg = s_pend->bg;
    s_vis->shape_cnt = s_pend->shape_cnt;
    s_vis->text_cnt = s_pend->text_cnt;
    if (s_pend->shape_cnt > 0) {
        memcpy(s_vis->shapes, s_pend->shapes,
               (size_t)s_pend->shape_cnt * sizeof(mi_shape_t));
    }
    if (s_pend->text_cnt > 0) {
        memcpy(s_vis->texts, s_pend->texts,
               (size_t)s_pend->text_cnt * sizeof(mi_text_t));
    }

    if (changed) {
        /* ★ 2026-11-29：脏区必须"累计"而不是"覆盖"。
         *   上一帧还在飞（s_inflight）时，page_miniapp 会先把脏区扣下不提交；
         *   这期间若来了新 present，旧的脏区被新 diff 覆盖，就会漏掉中间位置的球
         *   → 屏上出现"重影/拖尾"。这里改成与已挂起的脏区求并集，
         *   直到 take_dirty 真正取走才清空（并集覆盖相邻帧所有变化，必然覆盖
         *   从上一张真画出来的帧到当前帧的全部差异）。 */
        s_dirty = true;
        if (full) {
            s_dfull = true;
            s_darea_valid = false;
        } else if (!s_dfull) {
            lv_display_t *disp = lv_display_get_default();
            lv_coord_t hmax = disp ? (lv_coord_t)(lv_display_get_horizontal_resolution(disp) - 1) : 799;
            lv_coord_t vmax = disp ? (lv_coord_t)(lv_display_get_vertical_resolution(disp) - 1) : 479;
            if (u.x1 < 0) u.x1 = 0;
            if (u.y1 < 0) u.y1 = 0;
            if (u.x2 > hmax) u.x2 = hmax;
            if (u.y2 > vmax) u.y2 = vmax;
            if (s_darea_valid) {
                union_area(&s_darea, &u);
            } else {
                s_darea = u;
                s_darea_valid = true;
            }
        }
    }
    xSemaphoreGive(s_mtx);
    return true;
}

bool miniapp_screen_take_dirty(lv_area_t *area, bool *full)
{
    if (s_mtx == NULL) {
        return false;
    }
    bool d = false;
    if (xSemaphoreTake(s_mtx, 0) == pdTRUE) {
        if (s_dirty) {
            d = true;
            if (area != NULL) {
                *area = s_darea;
            }
            if (full != NULL) {
                *full = s_dfull;
            }
            /* ★ 快照：本帧要画的内容锁定为"生成这个脏区时的场景"。
             *   否则 Lua 可能在 take 之后、真正 draw 之前又 present 一帧，
             *   画面画的是新场景、脏区却是旧 diff，交界处就残留旧像素（拖影/鬼字）。 */
            memcpy(s_draw, s_vis, sizeof(mi_scene_t));
            s_draw_valid = true;
            s_dirty = false;
            s_dfull = false;
            s_darea_valid = false;
        }
        xSemaphoreGive(s_mtx);
    }
    return d;
}

void miniapp_screen_hide(void)
{
    if (s_vis == NULL || s_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_vis->shape_cnt = 0;
    s_vis->text_cnt = 0;
    s_dirty = true;
    s_dfull = true;          /* 场景清空 → 整屏刷掉旧画面 */
    s_darea_valid = false;
    xSemaphoreGive(s_mtx);
}

bool miniapp_screen_frame_dirty(void)
{
    lv_area_t a;
    bool full = false;
    return miniapp_screen_take_dirty(&a, &full);
}

/* ================= 对外：绘制（LVGL 线程） ================= */

/* 按 size 选 ASCII 字体（montserrat 只有 14/20/48 可用） */
static const lv_font_t *ascii_font(int size)
{
    if (size >= 40) {
        return UI_FONT_HUGE;
    }
    if (size >= 20) {
        return UI_FONT_BIG;
    }
    return UI_FONT;
}

/* 单个 run（同 ASCII 或同 CJK）画一段；@x 会向前推进 */
static void draw_run(lv_layer_t *layer, const char *s, int len, int *x, int y,
                     int size, uint32_t color)
{
    if (len <= 0) {
        return;
    }
    char tmp[MI_SCR_TEXT_MAX + 1];
    if (len > MI_SCR_TEXT_MAX) {
        len = MI_SCR_TEXT_MAX;
    }
    memcpy(tmp, s, (size_t)len);
    tmp[len] = '\0';

    bool cjk = (unsigned char)tmp[0] >= 0x80;
    lv_font_t *bin = ui_binfont_get();
    const lv_font_t *font = cjk ? (bin != NULL ? bin : &lv_font_cn_20) : ascii_font(size);

    /* ★ 2026-11-29：ASCII 与 CJK 混排必须对齐基线（按 font 的 base_line 算，
     *   不能只按 line_height 差值 —— 那样 CJK 会被抬得比英文高）。
     *   baseline_from_top = line_height - base_line。 */
    int dy = 0;
    const lv_font_t *ref = ascii_font(size);
    if (ref != NULL) {
        dy = (int)((ref->line_height - ref->base_line) - (font->line_height - font->base_line));
    }

    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = font;
    d.color = lv_color_hex(color);
    d.opa = LV_OPA_COVER;
    d.align = LV_TEXT_ALIGN_LEFT;
    d.text = tmp;

    lv_point_t sz;
    lv_text_get_size(&sz, tmp, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_area_t a = { (lv_coord_t)*x, (lv_coord_t)(y + dy),
                    (lv_coord_t)(*x + (sz.x > 0 ? sz.x : 1) - 1),
                    (lv_coord_t)(y + dy + (sz.y > 0 ? sz.y : 1) - 1) };
    lv_draw_label(layer, &d, &a);
    *x += (sz.x > 0 ? sz.x : 1);
}

static int text_width(const char *s, int size, int n)
{
    int total = 0;
    int i = 0;
    while (i < n) {
        int j = i;
        bool cjk = (unsigned char)s[i] >= 0x80;
        while (j < n && (((unsigned char)s[j] >= 0x80) == cjk)) {
            j++;
        }
        lv_font_t *bin = ui_binfont_get();
        const lv_font_t *font = cjk ? (bin != NULL ? bin : &lv_font_cn_20) : ascii_font(size);
        lv_point_t sz;
        lv_text_get_size(&sz, s + i, font, 0, 0, (lv_coord_t)(j - i), LV_TEXT_FLAG_NONE);
        total += sz.x > 0 ? sz.x : 1;
        i = j;
    }
    return total;
}

/* ★ 2026-11-29：混合串必须按 ASCII / CJK 拆成 run 分别画。
 *   bin 字体只有 CJK 字形，ASCII 走它会变一串方块（用户看到的"文字显示不了"）；
 *   反过来 CJK 走 montserrat 也是方块。 */
static void draw_text_runs(lv_layer_t *layer, const mi_text_t *t)
{
    int n = (int)strlen(t->text);
    if (n <= 0) {
        return;
    }
    int x = t->x;
    if (t->align != 0) {
        int w = text_width(t->text, t->size, n);
        if (t->align == 1) {
            x -= w / 2;
        } else if (t->align == 2) {
            x -= w;
        }
    }
    int i = 0;
    while (i < n) {
        int j = i;
        bool cjk = (unsigned char)t->text[i] >= 0x80;
        while (j < n && (((unsigned char)t->text[j] >= 0x80) == cjk)) {
            j++;
        }
        draw_run(layer, t->text + i, j - i, &x, t->y, t->size, t->color);
        i = j;
    }
}

void miniapp_screen_render(lv_layer_t *layer)
{
    if (s_vis == NULL || s_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);

    /* 画"脏区生成时锁定的快照"，不是实时场景：否则 take 之后 Lua 又 present，
     * 新场景画进旧脏区，边界处会残留上一帧像素。 */
    const mi_scene_t *sc = (s_draw_valid && s_draw != NULL) ? s_draw : s_vis;
    /* ★ 只画脏区内的图元：整场景几十个矩形都提交给 LVGL 再被裁剪，
     *   绘制单元仍要逐个走一遍（breakout 40 块砖 = CPU 60%+）。
     *   这里先做 bbox 相交剔除，一帧只提交真正要重画的那几个。 */
    const lv_area_t *clip = &layer->_clip_area;

    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_hex(sc->bg);
    bg.bg_opa = LV_OPA_COVER;
    bg.border_width = 0;
    bg.radius = 0;
    lv_draw_rect(layer, &bg, clip);

    for (uint16_t i = 0; i < sc->shape_cnt; i++) {
        const mi_shape_t *sh = &sc->shapes[i];
        lv_area_t sa;
        shape_area(sh, &sa);
        if (!area_overlap(&sa, clip)) {
            continue;
        }
        if (sh->kind == MI_SHAPE_LINE) {
            lv_draw_line_dsc_t d;
            lv_draw_line_dsc_init(&d);
            d.p1.x = sh->x;
            d.p1.y = sh->y;
            d.p2.x = sh->w;
            d.p2.y = sh->h;
            d.color = lv_color_hex(sh->color);
            d.opa = LV_OPA_COVER;
            d.width = sh->width;
            lv_draw_line(layer, &d);
        } else if (sh->kind == MI_SHAPE_ARC) {
            if (sh->a0 == sh->a1) {
                continue;
            }
            lv_draw_arc_dsc_t d;
            lv_draw_arc_dsc_init(&d);
            d.center.x = sh->x;
            d.center.y = sh->y;
            d.radius = sh->w;
            d.start_angle = sh->a0;
            d.end_angle = sh->a1;
            d.color = lv_color_hex(sh->color);
            d.opa = LV_OPA_COVER;
            d.width = sh->width;
            lv_draw_arc(layer, &d);
        } else {
            lv_draw_rect_dsc_t d;
            lv_draw_rect_dsc_init(&d);
            d.bg_color = lv_color_hex(sh->color);
            d.bg_opa = LV_OPA_COVER;
            d.border_width = 0;
            d.radius = (sh->kind == MI_SHAPE_CIRCLE) ? LV_RADIUS_CIRCLE : 0;
            lv_area_t a;
            if (sh->kind == MI_SHAPE_CIRCLE) {
                a.x1 = sh->x - sh->w;
                a.y1 = sh->y - sh->w;
                a.x2 = sh->x + sh->w - 1;
                a.y2 = sh->y + sh->w - 1;
            } else {
                a.x1 = sh->x;
                a.y1 = sh->y;
                a.x2 = sh->x + sh->w - 1;
                a.y2 = sh->y + sh->h - 1;
            }
            lv_draw_rect(layer, &d, &a);
        }
    }

    for (uint16_t i = 0; i < sc->text_cnt; i++) {
        const mi_text_t *t = &sc->texts[i];
        lv_area_t ta;
        text_area(t, &ta);
        if (!area_overlap(&ta, clip)) {
            continue;
        }
        draw_text_runs(layer, t);
    }

    s_draw_cnt++;
    xSemaphoreGive(s_mtx);
}

uint32_t miniapp_screen_draw_count(void)
{
    return s_draw_cnt;
}
