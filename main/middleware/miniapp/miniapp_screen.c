/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_screen.c
 * @brief 小应用屏幕后端：场景双缓冲 + arena + LVGL 图元渲染（S17 display facade 底座）
 */

#include "miniapp_screen.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "platform/port_ui.h"

LV_FONT_DECLARE(lv_font_cn_20);

static const char *TAG = "MI_SCREEN";

enum {
    SH_RECT = 0,
    SH_CIRCLE,
    SH_CIRCLE_STROKE,
    SH_ARC,
    SH_LINE,
    SH_TRI,
    SH_BLIT,
};

typedef struct {
    uint8_t  kind;
    uint8_t  opa;
    int16_t  x, y, w, h;          /* rect / blit / circle 外接框 / line p1 / tri p1 */
    int16_t  ax, ay, bx, by;      /* line p2 / tri p2,p3 */
    uint16_t width;               /* 线宽 / 弧宽 */
    uint16_t radius;              /* 圆角半径 */
    uint16_t stroke;              /* 1 = 只描边 */
    uint32_t rgb;
    uint32_t off;                 /* blit：arena 偏移 */
    uint32_t bytes;
    uint32_t sig;                 /* blit 内容签名（脏区判定） */
} mi_shape_t;

typedef struct {
    int16_t  x, y, w, h;          /* 脏区用外接框 */
    uint32_t rgb;
    uint16_t len;
    char     s[MI_SCR_TEXT_MAX + 1];
    const lv_font_t *font;        /* 可为 NULL = ASCII 默认字体 */
} mi_text_t;

typedef struct {
    int       nshapes;
    int       ntexts;
    uint32_t  used;               /* arena 已用字节 */
    uint8_t  *arena;
    mi_shape_t shapes[MI_SCR_MAX_SHAPES];
    mi_text_t  texts[MI_SCR_MAX_TEXTS];
} mi_scene_t;

/* 三个场景 ≈ 100KB，必须放 PSRAM：静态 .bss 会挤爆内部 DRAM，
 * 导致 esp_wifi_init 拿不到 rx buffer 直接 abort bootloop（实测）。 */
static mi_scene_t *s_pend;
static mi_scene_t *s_vis;
static mi_scene_t *s_prev;
static SemaphoreHandle_t s_mtx;
static bool s_inited;
static bool s_vis_valid;
static volatile bool s_dirty;
static uint32_t s_draw_count;
static volatile int s_last_drawn;   /* 最近一帧实际下发的图元数（诊断用） */
static lv_area_t s_last_clip;       /* 最近一帧的权威裁剪区（诊断用） */
static lv_area_t s_last_buf;        /* 最近一帧 LVGL 交给我们的 buf_area（诊断用） */
/* ★ 2026-12-10 分段计时（决定下一步走"缩图元"还是"换光栅器"）：
 *   bg  = 擦底色；sh = 图元重放；tx = 文本；这三段都在 DRAW_MAIN 回调里，
 *   加起来 ≈ page_miniapp 日志里的 render=xxx ms/frame。累计到下一次 present 清零。 */
static volatile int64_t s_us_bg, s_us_sh, s_us_tx;

/* ★★ 2026-12-09 根治"画面不刷新/自己消失/游戏进去是空的"：
 *   原来的交接方式是 take_dirty() 在 LVGL 的 4 ms 超时里抢 s_mtx，再对 1024 个图元做
 *   memcmp 比对。实机日志证明它长期拿不到 / 判不出来：fps 行里 inv=0px（tick 一次
 *   invalidate 都没发出），而 LVGL 只在下屏另一处 130x42 小角 invalidate 时才回调我们，
 *   于是 1024 个图元只落屏 2 个。屏幕其余部分当然不刷新。
 *   现在改成"present 侧快照 + tick 侧无锁比序号"：
 *     · present()（Lua 线程，已在锁内）把本帧 mark_dirty 累计出来的 s_add_area 快照到
 *       s_pub_area / s_pub_full，并把 s_pub_seq +1；
 *     · tick（LVGL 线程）只比较 s_pub_seq，变了就 invalidate 那块，永不阻塞、永不丢帧。
 *   脏区的"记账权"回到产生它的那一侧，正是 esp-claw display_dirty 的做法。 */
static volatile uint32_t s_pub_seq;      /* 每 present 一次 +1 */
static uint32_t          s_taken_seq;    /* tick 已经消化到的序号 */
static lv_area_t         s_pub_area;     /* present 时快照的脏区 */
static volatile bool     s_pub_full;     /* 需要整层重绘 */
static uint32_t          s_pub_frames;   /* present 累计次数（诊断） */

/* 场景裁剪（facade 的 save/clip 栈落到这里；-1 表示全屏） */
static int s_clip_x = -1, s_clip_y, s_clip_w, s_clip_h;
static bool s_add_has;
static lv_area_t s_add_area;
static lv_area_t s_render_area = {0, 0, MI_SCR_W - 1, MI_SCR_H - 1};  /* 本帧要画的区域 */
static uint32_t s_last_dirty_px;

static const lv_font_t *font_for(int size)
{
    if (size >= 24) {
        return &lv_font_montserrat_20;
    }
    return &lv_font_montserrat_14;
}

static const lv_font_t *font_auto(const char *s)
{
    for (const char *p = s; *p; p++) {
        if ((uint8_t)*p >= 0x80) {
            lv_font_t *f = (lv_font_t *)port_ui_binfont_get();
            return f != NULL ? f : &lv_font_cn_20;
        }
    }
    return NULL;
}

static int utf8_next(const char *s, uint32_t *cp)
{
    const uint8_t *p = (const uint8_t *)s;
    if (p[0] < 0x80) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); return 2;
    }
    if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        return 3;
    }
    if ((p[0] & 0xF8) == 0xF0) {
        *cp = 0; return 4;          /* 4 字节（emoji）：当缺字处理 */
    }
    *cp = p[0]; return 1;
}

int miniapp_screen_measure_text(const lv_font_t *font, const char *utf8, int *w, int *h)
{
    if (utf8 == NULL) {
        return 0;
    }
    if (font == NULL) {
        font = font_auto(utf8);
        if (font == NULL) {
            font = font_for(14);
        }
    }
    int width = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = 0;
        int step = utf8_next(p, &cp);
        lv_font_glyph_dsc_t g;
        if (cp != 0 && lv_font_get_glyph_dsc(font, &g, cp, 0)) {
            width += g.adv_w;
        }
        p += step;
    }
    if (w) {
        *w = width;
    }
    if (h) {
        *h = font->line_height;
    }
    return width;
}

bool miniapp_screen_init(void)
{
    if (s_inited) {
        return true;
    }
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
    }
    if (s_mtx == NULL) {
        return false;
    }
    if (s_pend == NULL || s_vis == NULL || s_prev == NULL) {
        size_t sz = sizeof(mi_scene_t);
        if (!s_pend) s_pend = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_vis)  s_vis  = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_prev) s_prev = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_pend || !s_vis || !s_prev) {
            ESP_LOGE(TAG, "scene alloc failed (%u B x3)", (unsigned)sz);
            return false;
        }
        ESP_LOGI(TAG, "scenes in psram: %u B x3", (unsigned)sz);
    }
    for (int i = 0; i < 2; i++) {
        uint8_t *buf = heap_caps_malloc(MI_SCR_ARENA_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            ESP_LOGE(TAG, "arena alloc failed (%u B)", (unsigned)MI_SCR_ARENA_BYTES);
            if (s_pend->arena) {
                heap_caps_free(s_pend->arena);
                s_pend->arena = NULL;
            }
            return false;
        }
        if (i == 0) {
            s_pend->arena = buf;
        } else {
            s_vis->arena = buf;
        }
    }
    s_inited = true;
    ESP_LOGI(TAG, "scenes up: %d shapes, %d texts, arena %u KB x2",
             MI_SCR_MAX_SHAPES, MI_SCR_MAX_TEXTS, (unsigned)(MI_SCR_ARENA_BYTES / 1024));
    return true;
}

/* ★ 2026-12-09：生态 canvas 是“持久画布”——begin({}) 不带 clear 时，上一帧
 * 内容必须保留（应用只重画变化区域，HUD/按钮这类静态元素不会每帧重画）。
 * 之前每帧都清空，导致游戏进行中 HUD 文字消失、看起来像卡死。 */
void miniapp_screen_begin(bool clear)
{
    if (!s_inited) {
        return;
    }
    if (clear) {
        s_pend->nshapes = 0;
        s_pend->ntexts = 0;
        s_pend->used = 0;
    } else {
        /* 继承上一帧：文本全留；图元只留非 blit（blit 的像素池会复用） */
        int nt = s_vis->ntexts;
        if (nt > MI_SCR_MAX_TEXTS) {
            nt = MI_SCR_MAX_TEXTS;
        }
        if (nt > 0) {
            memcpy(s_pend->texts, s_vis->texts, sizeof(mi_text_t) * (size_t)nt);
        }
        s_pend->ntexts = nt;
        int n = 0;
        for (int i = 0; i < s_vis->nshapes && n < MI_SCR_MAX_SHAPES; i++) {
            if (s_vis->shapes[i].kind == SH_BLIT) {
                continue;
            }
            s_pend->shapes[n++] = s_vis->shapes[i];
        }
        s_pend->nshapes = n;
        s_pend->used = 0;
    }
    s_clip_x = -1;
    s_add_has = false;
}

void miniapp_screen_clip(int x, int y, int w, int h)
{
    s_clip_x = x;
    s_clip_y = y;
    s_clip_w = w;
    s_clip_h = h;
}

void miniapp_screen_clip_reset(void)
{
    s_clip_x = -1;
}

static void clip_rect(int *x, int *y, int *w, int *h)
{
    if (s_clip_x < 0) {
        return;
    }
    int x2 = *x + *w;
    int y2 = *y + *h;
    int cx2 = s_clip_x + s_clip_w;
    int cy2 = s_clip_y + s_clip_h;
    if (*x < s_clip_x) *x = s_clip_x;
    if (*y < s_clip_y) *y = s_clip_y;
    if (x2 > cx2) x2 = cx2;
    if (y2 > cy2) y2 = cy2;
    *w = x2 - *x;
    *h = y2 - *y;
}

static bool clip_ok(int x, int y, int w, int h)
{
    if (s_clip_x < 0) {
        return true;
    }
    return !(x >= s_clip_x + s_clip_w || y >= s_clip_y + s_clip_h ||
             x + w <= s_clip_x || y + h <= s_clip_y);
}

/** 记录本帧真正改动过的区域（只刷这些像素，不再整屏比对重绘） */
static void mark_dirty(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (!s_add_has) {
        s_add_area.x1 = x;
        s_add_area.y1 = y;
        s_add_area.x2 = x + w - 1;
        s_add_area.y2 = y + h - 1;
        s_add_has = true;
        return;
    }
    s_add_area.x1 = LV_MIN(s_add_area.x1, x);
    s_add_area.y1 = LV_MIN(s_add_area.y1, y);
    s_add_area.x2 = LV_MAX(s_add_area.x2, x + w - 1);
    s_add_area.y2 = LV_MAX(s_add_area.y2, y + h - 1);
}

/** 不透明矩形会遮住其范围内先前画的内容：把被完全覆盖的矩形/文本删掉，
 *  否则持久画布会越积越多（snake 每帧重画 510 个网格点）。 */
static void prune_covered(int x, int y, int w, int h)
{
    int keep = 0;
    for (int i = 0; i < s_pend->nshapes; i++) {
        mi_shape_t *sh = &s_pend->shapes[i];
        if (sh->kind == SH_RECT && sh->x >= x && sh->y >= y &&
            sh->x + sh->w <= x + w && sh->y + sh->h <= y + h) {
            continue;
        }
        if (keep != i) {
            s_pend->shapes[keep] = *sh;
        }
        keep++;
    }
    s_pend->nshapes = keep;

    keep = 0;
    for (int i = 0; i < s_pend->ntexts; i++) {
        mi_text_t *t = &s_pend->texts[i];
        if (t->x >= x && t->y >= y && t->x + t->w <= x + w && t->y + t->h <= y + h) {
            continue;
        }
        if (keep != i) {
            s_pend->texts[keep] = *t;
        }
        keep++;
    }
    s_pend->ntexts = keep;
}

static mi_shape_t *new_shape(void)
{
    if (s_pend->nshapes >= MI_SCR_MAX_SHAPES) {
        return NULL;
    }
    mi_shape_t *sh = &s_pend->shapes[s_pend->nshapes++];
    memset(sh, 0, sizeof(*sh));
    sh->opa = 255;
    return sh;
}

void miniapp_screen_rect(int x, int y, int w, int h, uint32_t rgb)
{
    clip_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    mark_dirty(x, y, w, h);
    prune_covered(x, y, w, h);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_RECT;
    sh->x = (int16_t)x; sh->y = (int16_t)y;
    sh->w = (int16_t)w; sh->h = (int16_t)h;
    sh->rgb = rgb;
}

void miniapp_screen_round_rect(int x, int y, int w, int h, int radius, uint32_t rgb, bool stroke)
{
    clip_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    mark_dirty(x, y, w, h);
    if (!stroke) {
        prune_covered(x, y, w, h);
    }
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_RECT;
    sh->x = (int16_t)x; sh->y = (int16_t)y;
    sh->w = (int16_t)w; sh->h = (int16_t)h;
    sh->rgb = rgb;
    sh->radius = (uint16_t)(radius > 0 ? radius : 0);
    sh->stroke = stroke ? 1 : 0;
}

void miniapp_screen_circle(int cx, int cy, int r, uint32_t rgb)
{
    if (r <= 0 || !clip_ok(cx - r, cy - r, r * 2 + 1, r * 2 + 1)) {
        return;
    }
    mark_dirty(cx - r, cy - r, r * 2 + 1, r * 2 + 1);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_CIRCLE;
    sh->x = (int16_t)cx; sh->y = (int16_t)cy;
    sh->w = (int16_t)r; sh->h = (int16_t)r;
    sh->rgb = rgb;
}

void miniapp_screen_circle_stroke(int cx, int cy, int r, uint32_t rgb)
{
    if (r <= 0 || !clip_ok(cx - r, cy - r, r * 2 + 1, r * 2 + 1)) {
        return;
    }
    mark_dirty(cx - r, cy - r, r * 2 + 1, r * 2 + 1);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_CIRCLE_STROKE;
    sh->x = (int16_t)cx; sh->y = (int16_t)cy;
    sh->w = (int16_t)r;
    sh->rgb = rgb;
}

void miniapp_screen_line(int x1, int y1, int x2, int y2, uint32_t rgb, int width)
{
    if (!clip_ok(LV_MIN(x1, x2), LV_MIN(y1, y2),
                 LV_ABS(x2 - x1) + 1, LV_ABS(y2 - y1) + 1)) {
        return;
    }
    mark_dirty(LV_MIN(x1, x2), LV_MIN(y1, y2),
               LV_ABS(x2 - x1) + 1, LV_ABS(y2 - y1) + 1);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_LINE;
    sh->x = (int16_t)x1; sh->y = (int16_t)y1;
    sh->ax = (int16_t)x2; sh->ay = (int16_t)y2;
    sh->width = (uint16_t)(width > 0 ? width : 1);
    sh->rgb = rgb;
}

void miniapp_screen_arc(int cx, int cy, int r, int a0, int a1, uint32_t rgb, int width)
{
    if (r <= 0 || !clip_ok(cx - r, cy - r, r * 2 + 1, r * 2 + 1)) {
        return;
    }
    mark_dirty(cx - r, cy - r, r * 2 + 1, r * 2 + 1);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_ARC;
    sh->x = (int16_t)cx; sh->y = (int16_t)cy;
    sh->w = (int16_t)r;
    sh->ax = (int16_t)a0; sh->ay = (int16_t)a1;
    sh->width = (uint16_t)(width > 0 ? width : 1);
    sh->rgb = rgb;
}

void miniapp_screen_triangle(int x1, int y1, int x2, int y2, int x3, int y3, uint32_t rgb)
{
    int lx = LV_MIN(x1, LV_MIN(x2, x3));
    int ly = LV_MIN(y1, LV_MIN(y2, y3));
    int hx = LV_MAX(x1, LV_MAX(x2, x3));
    int hy = LV_MAX(y1, LV_MAX(y2, y3));
    if (!clip_ok(lx, ly, hx - lx + 1, hy - ly + 1)) {
        return;
    }
    mark_dirty(lx, ly, hx - lx + 1, hy - ly + 1);
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return;
    }
    sh->kind = SH_TRI;
    sh->x = (int16_t)x1; sh->y = (int16_t)y1;
    sh->ax = (int16_t)x2; sh->ay = (int16_t)y2;
    sh->bx = (int16_t)x3; sh->by = (int16_t)y3;
    sh->rgb = rgb;
}

static uint32_t pixel_sig(const uint8_t *p, int len)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i += 64) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

bool miniapp_screen_blit(int x, int y, int w, int h, const void *pixels, int len, int opa)
{
    if (pixels == NULL || w <= 0 || h <= 0 || len <= 0) {
        return false;
    }
    if ((size_t)w * (size_t)h * 2u != (size_t)len) {
        return false;
    }
    if (!clip_ok(x, y, w, h)) {
        return false;
    }
    uint32_t need = (uint32_t)len;
    if (s_pend->used + need > MI_SCR_ARENA_BYTES) {
        return false;
    }
    mi_shape_t *sh = new_shape();
    if (sh == NULL) {
        return false;
    }
    uint32_t off = (s_pend->used + 3u) & ~3u;
    if (off + need > MI_SCR_ARENA_BYTES) {
        s_pend->nshapes--;
        return false;
    }
    memcpy(s_pend->arena + off, pixels, need);
    s_pend->used = off + need;
    mark_dirty(x, y, w, h);

    sh->kind = SH_BLIT;
    sh->x = (int16_t)x; sh->y = (int16_t)y;
    sh->w = (int16_t)w; sh->h = (int16_t)h;
    sh->off = off;
    sh->bytes = need;
    sh->opa = (uint8_t)(opa < 0 ? 0 : (opa > 255 ? 255 : opa));
    sh->sig = pixel_sig((const uint8_t *)pixels, len);
    return true;
}

static mi_text_t *new_text(void)
{
    if (s_pend->ntexts >= MI_SCR_MAX_TEXTS) {
        return NULL;
    }
    mi_text_t *t = &s_pend->texts[s_pend->ntexts++];
    memset(t, 0, sizeof(*t));
    return t;
}

int miniapp_screen_text(int x, int y, const char *utf8, int size, uint32_t rgb)
{
    if (utf8 == NULL) {
        return 0;
    }
    const lv_font_t *font = font_auto(utf8);
    if (font == NULL) {
        font = font_for(size);
    }
    return miniapp_screen_text_font(x, y, utf8, font, rgb, 0);
}

int miniapp_screen_text_font(int x, int y, const char *utf8, const lv_font_t *font,
                             uint32_t rgb, int max_width)
{
    if (utf8 == NULL || utf8[0] == '\0') {
        return 0;
    }
    if (font == NULL) {
        font = font_for(14);
    }
    size_t len = strlen(utf8);
    if (len > MI_SCR_TEXT_MAX) {
        len = MI_SCR_TEXT_MAX;
    }
    int tw = 0, th = 0;
    miniapp_screen_measure_text(font, utf8, &tw, &th);
    if (max_width > 0 && tw > max_width) {
        tw = max_width;
    }
    /* 同一位置重复绘制（HUD 每次 refresh 都会重画）→ 就地更新，避免文本堆积 */
    for (int i = 0; i < s_pend->ntexts; i++) {
        mi_text_t *e = &s_pend->texts[i];
        if (e->x == x && e->y == y && e->len == len && strcmp(e->s, utf8) == 0) {
            e->rgb = rgb;
            e->font = font;
            e->w = (int16_t)tw;
            e->h = (int16_t)(th > 0 ? th : font->line_height);
            mark_dirty(x, y, (int)tw, e->h);
            return (int)len;
        }
    }

    mi_text_t *t = new_text();
    if (t == NULL) {
        return 0;
    }
    t->x = (int16_t)x;
    t->y = (int16_t)y;
    t->w = (int16_t)tw;
    t->h = (int16_t)(th > 0 ? th : font->line_height);
    t->rgb = rgb;
    t->font = font;
    t->len = (uint16_t)len;
    memcpy(t->s, utf8, len);
    t->s[len] = '\0';
    mark_dirty(x, y, (int)tw, (int)t->h);
    return (int)len;
}

bool miniapp_screen_present(void)
{
    if (!s_inited) {
        return false;
    }
    if (s_mtx == NULL || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    bool first = !s_vis_valid;               /* 首帧必须整层，否则残留旧缓冲 */
    mi_scene_t *tmp = s_vis;
    s_vis = s_pend;
    s_pend = tmp;
    s_pend->nshapes = 0;
    s_pend->ntexts = 0;
    s_pend->used = 0;
    s_vis_valid = true;
    s_dirty = true;

    /* 本帧脏区 = begin() 之后所有 mark_dirty 的并集（产生侧自己记账，最准） */
    lv_area_t a;
    if (s_add_has) {
        a = s_add_area;
    } else {
        a.x1 = 0; a.y1 = 0; a.x2 = MI_SCR_W - 1; a.y2 = MI_SCR_H - 1;
    }
    if (a.x1 < 0) { a.x1 = 0; }
    if (a.y1 < 0) { a.y1 = 0; }
    if (a.x2 > MI_SCR_W - 1) { a.x2 = MI_SCR_W - 1; }
    if (a.y2 > MI_SCR_H - 1) { a.y2 = MI_SCR_H - 1; }

    int64_t px = 0;
    if (a.x1 <= a.x2 && a.y1 <= a.y2) {
        px = (int64_t)(a.x2 - a.x1 + 1) * (int64_t)(a.y2 - a.y1 + 1);
    }
    s_pub_area = a;
    s_pub_full = first || px > (int64_t)MI_SCR_W * MI_SCR_H * 2 / 3;
    s_pub_frames++;
    s_pub_seq++;                             /* 通知 LVGL 侧：有新帧要上屏 */
    s_add_has = false;                       /* 下一帧重新累计 */

    xSemaphoreGive(s_mtx);
    return true;
}

void miniapp_screen_hide(void)
{
    if (!s_inited) {
        return;
    }
    if (s_mtx != NULL && xSemaphoreTake(s_mtx, portMAX_DELAY) == pdTRUE) {
        s_vis->nshapes = 0;
        s_vis->ntexts = 0;
        s_vis->used = 0;
        s_vis_valid = false;
        s_dirty = false;
        xSemaphoreGive(s_mtx);
    }
}

static void union_area(lv_area_t *a, int x, int y, int w, int h, bool *has)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (!*has) {
        a->x1 = (int32_t)x;
        a->y1 = (int32_t)y;
        a->x2 = (int32_t)(x + w - 1);
        a->y2 = (int32_t)(y + h - 1);
        *has = true;
        return;
    }
    a->x1 = LV_MIN(a->x1, (int32_t)x);
    a->y1 = LV_MIN(a->y1, (int32_t)y);
    a->x2 = LV_MAX(a->x2, (int32_t)(x + w - 1));
    a->y2 = LV_MAX(a->y2, (int32_t)(y + h - 1));
}

static void shape_bbox(const mi_shape_t *sh, int *x, int *y, int *w, int *h)
{
    switch (sh->kind) {
    case SH_CIRCLE:
    case SH_CIRCLE_STROKE:
        *x = sh->x - sh->w; *y = sh->y - sh->w;
        *w = sh->w * 2 + 1; *h = sh->w * 2 + 1;
        break;
    case SH_ARC:
        *x = sh->x - sh->w; *y = sh->y - sh->w;
        *w = sh->w * 2 + 1; *h = sh->w * 2 + 1;
        break;
    case SH_LINE:
        *x = LV_MIN(sh->x, sh->ax);
        *y = LV_MIN(sh->y, sh->ay);
        *w = LV_ABS(sh->ax - sh->x) + sh->width + 2;
        *h = LV_ABS(sh->ay - sh->y) + sh->width + 2;
        break;
    case SH_TRI:
        *x = LV_MIN(sh->x, LV_MIN(sh->ax, sh->bx));
        *y = LV_MIN(sh->y, LV_MIN(sh->ay, sh->by));
        *w = LV_MAX(sh->x, LV_MAX(sh->ax, sh->bx)) - *x + 1;
        *h = LV_MAX(sh->y, LV_MAX(sh->ay, sh->by)) - *y + 1;
        break;
    default:
        *x = sh->x; *y = sh->y; *w = sh->w; *h = sh->h;
        break;
    }
}

bool miniapp_screen_frame_dirty(void)
{
    bool d = s_dirty;
    s_dirty = false;
    return d;
}

bool miniapp_screen_take_dirty(lv_area_t *area, bool *full)
{
    if (area == NULL || full == NULL || !s_inited) {
        return false;
    }
    /* ★ 无锁：只读 present 侧写好的快照。tick 永远不会因为抢不到 s_mtx 而丢帧。 */
    uint32_t seq = s_pub_seq;
    if (seq == s_taken_seq) {
        return false;                    /* 没有新帧 */
    }
    s_taken_seq = seq;

    lv_area_t a = s_pub_area;
    bool f = s_pub_full;
    if (a.x1 > a.x2 || a.y1 > a.y2 ||
        a.x2 < 0 || a.y2 < 0 || a.x1 >= MI_SCR_W || a.y1 >= MI_SCR_H) {
        a.x1 = 0; a.y1 = 0; a.x2 = MI_SCR_W - 1; a.y2 = MI_SCR_H - 1;
        f = true;
    }
    *area = a;
    *full = f;
    s_render_area = a;
    s_last_dirty_px = (uint32_t)((int32_t)(a.x2 - a.x1 + 1) * (int32_t)(a.y2 - a.y1 + 1));
    return true;
}

uint32_t miniapp_screen_present_count(void)
{
    return s_pub_frames;
}

uint32_t miniapp_screen_taken_count(void)
{
    return s_taken_seq;
}

uint32_t miniapp_screen_draw_count(void)
{
    return s_draw_count;
}

uint32_t miniapp_screen_last_dirty_px(void)
{
    return s_last_dirty_px;
}

int miniapp_screen_shape_count(void)
{
    return s_vis ? s_vis->nshapes : 0;
}

uint32_t miniapp_screen_arena_used(void)
{
    return s_pend->used;
}

/* ---------------- 渲染 ---------------- */

static void draw_one(lv_layer_t *layer, const mi_shape_t *sh, const uint8_t *arena)
{
    lv_area_t area;
    switch (sh->kind) {
    case SH_RECT: {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.radius = sh->radius;
        if (sh->stroke) {
            d.bg_opa = LV_OPA_TRANSP;
            d.border_color = lv_color_hex(sh->rgb & 0xFFFFFF);
            d.border_opa = LV_OPA_COVER;
            d.border_width = 1;
        } else {
            d.bg_color = lv_color_hex(sh->rgb & 0xFFFFFF);
            d.bg_opa = (lv_opa_t)(((sh->rgb >> 24) & 0xFF) == 0 ? 255 : ((sh->rgb >> 24) & 0xFF));
        }
        area.x1 = sh->x; area.y1 = sh->y;
        area.x2 = sh->x + sh->w - 1; area.y2 = sh->y + sh->h - 1;
        lv_draw_rect(layer, &d, &area);
        break;
    }
    case SH_CIRCLE:
    case SH_CIRCLE_STROKE: {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.radius = LV_RADIUS_CIRCLE;
        if (sh->kind == SH_CIRCLE_STROKE) {
            d.bg_opa = LV_OPA_TRANSP;
            d.border_color = lv_color_hex(sh->rgb & 0xFFFFFF);
            d.border_opa = LV_OPA_COVER;
            d.border_width = 1;
        } else {
            d.bg_color = lv_color_hex(sh->rgb & 0xFFFFFF);
            d.bg_opa = LV_OPA_COVER;
        }
        area.x1 = sh->x - sh->w; area.y1 = sh->y - sh->w;
        area.x2 = sh->x + sh->w; area.y2 = sh->y + sh->w;
        lv_draw_rect(layer, &d, &area);
        break;
    }
    case SH_ARC: {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = lv_color_hex(sh->rgb & 0xFFFFFF);
        d.opa = LV_OPA_COVER;
        d.width = sh->width > 0 ? sh->width : 1;
        d.center.x = sh->x;
        d.center.y = sh->y;
        d.radius = sh->w;
        d.start_angle = sh->ax;
        d.end_angle = sh->ay;
        lv_draw_arc(layer, &d);
        break;
    }
    case SH_LINE: {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        d.color = lv_color_hex(sh->rgb & 0xFFFFFF);
        d.opa = LV_OPA_COVER;
        d.width = sh->width > 0 ? sh->width : 1;
        d.p1.x = sh->x;
        d.p1.y = sh->y;
        d.p2.x = sh->ax;
        d.p2.y = sh->ay;
        lv_draw_line(layer, &d);
        break;
    }
    case SH_TRI: {
        lv_draw_triangle_dsc_t d;
        lv_draw_triangle_dsc_init(&d);
        d.color = lv_color_hex(sh->rgb & 0xFFFFFF);
        d.opa = LV_OPA_COVER;
        d.p[0].x = sh->x; d.p[0].y = sh->y;
        d.p[1].x = sh->ax; d.p[1].y = sh->ay;
        d.p[2].x = sh->bx; d.p[2].y = sh->by;
        lv_draw_triangle(layer, &d);
        break;
    }
    case SH_BLIT: {
        if (sh->bytes == 0 || sh->off + sh->bytes > MI_SCR_ARENA_BYTES) {
            break;
        }
        lv_image_dsc_t img;
        memset(&img, 0, sizeof(img));
        img.header.magic = LV_IMAGE_HEADER_MAGIC;
        img.header.w = (uint32_t)sh->w;
        img.header.h = (uint32_t)sh->h;
        img.header.stride = (uint32_t)sh->w * 2u;
        img.header.cf = LV_COLOR_FORMAT_RGB565;
        img.data_size = sh->bytes;
        img.data = arena + sh->off;

        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = &img;
        d.opa = sh->opa == 0 ? 255 : sh->opa;
        area.x1 = sh->x; area.y1 = sh->y;
        area.x2 = sh->x + sh->w - 1; area.y2 = sh->y + sh->h - 1;
        lv_draw_image(layer, &d, &area);
        break;
    }
    default:
        break;
    }
}

static bool bbox_hit(const lv_area_t *clip, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return false;
    }
    return !(x > clip->x2 || y > clip->y2 ||
             x + w - 1 < clip->x1 || y + h - 1 < clip->y1);
}

void miniapp_screen_render(lv_layer_t *layer)
{
    if (!s_inited || layer == NULL) {
        return;
    }
    /* ★ LVGL 线程永远不能被 Lua 线程的锁拖住：拿不到就跳过这一帧，
     *   否则整块屏（含主界面、触摸）会一起僵死。 */
    if (s_mtx == NULL || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(4)) != pdTRUE) {
        return;
    }
    if (!s_vis_valid) {
        xSemaphoreGive(s_mtx);
        return;
    }

    /* ★★ 2026-12-09 根治"画面自己消失 / 点一下又回来"，同时不许整屏重绘：
     *   本工程是 RGB 面板 + avoid_tearing。之前按"上一帧脏区"剔除图元、却把
     *   底色整屏擦黑 —— LVGL 那边一旦把别的 invalidate 合并进来（HUD 文字、
     *   状态栏），脏区之外的图元就被我们擦没了：表现为"放一会自己变空，点一下
     *   （整层 invalidate）又画回来"。
     *   反过来做"每帧整屏下发所有图元"也不行：1024 个图元的软件绘制赶不上面板
     *   扫描，实测会刷出成片 `lcd.rgb: LCD underrun` 并最终 `HP_SYS_HP_WDT1_RESET`
     *   （硬看门狗复位 → 连崩 3 次锁进 SAFE MODE）。
     *   最终方案：脏区只当"裁剪窗口"用 —— 底色只擦脏区，图元也只画脏区内的，
     *   脏区之外一律不碰（帧缓冲是持久的，旧像素本来就是对的内容）。
     *
     *   ★ 裁剪窗口以 LVGL 给的权威区为准：layer->_clip_area 是本次刷新真正要画的
     *     区域（LVGL 会把多次 invalidate 合并、也可能因为别的控件而扩大）。用它
     *     既不会擦掉别人的区域，也不会漏画自己的图元 —— 相当于 esp-claw display
     *     里"脏区由渲染器自己掌握"的等价物，但脏区的最终裁决权交给显示层。 */
    lv_area_t full = {0, 0, MI_SCR_W - 1, MI_SCR_H - 1};
    lv_area_t clip = layer->_clip_area;      /* 权威裁剪：LVGL 本次刷新区域 */
    s_last_buf = layer->buf_area;            /* 诊断：LVGL 当前 draw buffer 的范围 */
    if (clip.x1 > clip.x2 || clip.y1 > clip.y2 ||
        clip.x2 < 0 || clip.y2 < 0 ||
        clip.x1 >= MI_SCR_W || clip.y1 >= MI_SCR_H) {
        clip = s_render_area;                /* 兜底：极端情况下退回自算脏区 */
    }
    if (clip.x1 > clip.x2 || clip.y1 > clip.y2) {
        clip = full;
    }
    if (clip.x1 < 0) { clip.x1 = 0; }
    if (clip.y1 < 0) { clip.y1 = 0; }
    if (clip.x2 > MI_SCR_W - 1) { clip.x2 = MI_SCR_W - 1; }
    if (clip.y2 > MI_SCR_H - 1) { clip.y2 = MI_SCR_H - 1; }
    s_last_clip = clip;

    /* 底色：只把脏区擦成黑（页面本来就是黑底） */
    int64_t t_seg = esp_timer_get_time();
    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_black();
    bg.bg_opa = LV_OPA_COVER;
    lv_draw_rect(layer, &bg, &clip);
    s_us_bg += esp_timer_get_time() - t_seg;

    t_seg = esp_timer_get_time();
    int drawn = 0;
    for (int i = 0; i < s_vis->nshapes; i++) {
        int bx, by, bw, bh;
        shape_bbox(&s_vis->shapes[i], &bx, &by, &bw, &bh);
        if (!bbox_hit(&clip, bx, by, bw, bh)) {
            continue;
        }
        draw_one(layer, &s_vis->shapes[i], s_vis->arena);
        drawn++;
    }
    s_us_sh += esp_timer_get_time() - t_seg;

    t_seg = esp_timer_get_time();
    for (int i = 0; i < s_vis->ntexts; i++) {
        const mi_text_t *t = &s_vis->texts[i];
        if (!bbox_hit(&clip, t->x, t->y, t->w, t->h)) {
            continue;
        }
        drawn++;
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.font = t->font;
        d.color = lv_color_hex(t->rgb & 0xFFFFFF);
        d.opa = LV_OPA_COVER;
        d.text = t->s;
        d.text_length = t->len;
        d.align = LV_TEXT_ALIGN_LEFT;
        lv_area_t a;
        a.x1 = t->x;
        a.y1 = t->y;
        a.x2 = MI_SCR_W - 1;
        a.y2 = t->y + (t->font != NULL ? t->font->line_height : 20) - 1;
        lv_draw_label(layer, &d, &a);
    }
    s_us_tx += esp_timer_get_time() - t_seg;

    s_draw_count++;
    s_last_drawn = drawn;
    xSemaphoreGive(s_mtx);
}

/* 分段耗时：返回自上次调用以来的累计值并清零（单位 us）。 */
void miniapp_screen_take_draw_us(int64_t *bg, int64_t *shapes, int64_t *text)
{
    if (bg)     { *bg = s_us_bg;     s_us_bg = 0; }
    if (shapes) { *shapes = s_us_sh; s_us_sh = 0; }
    if (text)   { *text = s_us_tx;   s_us_tx = 0; }
}

int miniapp_screen_last_drawn(void)
{
    return s_last_drawn;
}

void miniapp_screen_last_clip(int *x1, int *y1, int *x2, int *y2)
{
    if (x1) { *x1 = (int)s_last_clip.x1; }
    if (y1) { *y1 = (int)s_last_clip.y1; }
    if (x2) { *x2 = (int)s_last_clip.x2; }
    if (y2) { *y2 = (int)s_last_clip.y2; }
}

void miniapp_screen_last_buf(int *x1, int *y1, int *x2, int *y2)
{
    if (x1) { *x1 = (int)s_last_buf.x1; }
    if (y1) { *y1 = (int)s_last_buf.y1; }
    if (x2) { *x2 = (int)s_last_buf.x2; }
    if (y2) { *y2 = (int)s_last_buf.y2; }
}
