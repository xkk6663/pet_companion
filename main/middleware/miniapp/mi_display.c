/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mi_display.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"

#include "esp_log.h"

#include "mi_dfn.h"
#include "miniapp_runtime.h"
#include "miniapp_screen.h"

static const char *TAG = "MI_DISPLAY";

#define MI_DISPLAY_SCREEN_MT  "mi.display.screen"
#define MI_DISPLAY_FONT_MT    "mi.display.font"
#define MI_CLIP_STACK_MAX     4

typedef struct {
    bool active;
    int  tx, ty;                 /* translate 累积 */
    int  cx, cy, cw, ch;         /* 当前裁剪（屏幕坐标；cw<=0 = 无） */
    int  depth;
    struct { int tx, ty, cx, cy, cw, ch; } st[MI_CLIP_STACK_MAX];
} mi_scr_ud_t;

typedef struct {
    mi_dfn_t dfn;
} mi_font_ud_t;

static int l_scr_gc(lua_State *L);
static int l_scr_close(lua_State *L);

static mi_scr_ud_t *check_screen(lua_State *L, int idx)
{
    mi_scr_ud_t *s = luaL_checkudata(L, idx, MI_DISPLAY_SCREEN_MT);
    if (s == NULL || !s->active) {
        luaL_error(L, "display screen is closed");
    }
    return s;
}

static uint32_t color_rgb(lua_State *L, int idx)
{
    if (lua_istable(L, idx)) {
        lua_getfield(L, idx, "r");
        int r = (int)luaL_optinteger(L, -1, 255);
        lua_pop(L, 1);
        lua_getfield(L, idx, "g");
        int g = (int)luaL_optinteger(L, -1, 255);
        lua_pop(L, 1);
        lua_getfield(L, idx, "b");
        int b = (int)luaL_optinteger(L, -1, 255);
        lua_pop(L, 1);
        return ((uint32_t)(r & 0xFF) << 16) | ((uint32_t)(g & 0xFF) << 8) | (uint32_t)(b & 0xFF);
    }
    /* ★ 2026-12-09：生态包颜色普遍是 "#RRGGBB" / "#RGB" / "#AARRGGBB" 字符串
     *   （snake_game 的 C.bg 就是 "#101D22"），只收 number 会在 begin() 直接报错。 */
    if (lua_type(L, idx) == LUA_TSTRING) {
        const char *s = lua_tostring(L, idx);
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#') s++;
        else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        size_t n = strlen(s);
        unsigned long v = strtoul(s, NULL, 16);
        if (n == 3) {   /* #RGB → 每通道复制一位 */
            int r = (int)((v >> 8) & 0xF), g = (int)((v >> 4) & 0xF), b = (int)(v & 0xF);
            r = r * 17; g = g * 17; b = b * 17;
            return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
        if (n == 8) v >>= 8;   /* #AARRGGBB：丢掉 alpha，保留 RGB */
        return (uint32_t)v & 0xFFFFFFu;
    }
    lua_Integer v = luaL_checkinteger(L, idx);
    return (uint32_t)v & 0xFFFFFFu;
}

static int color_opa(lua_State *L, int idx)
{
    if (!lua_istable(L, idx)) {
        uint32_t a = (uint32_t)luaL_checkinteger(L, idx) >> 24;
        return a != 0 ? (int)(a & 0xFF) : 255;
    }
    lua_getfield(L, idx, "a");
    int a = (int)luaL_optinteger(L, -1, 255);
    lua_pop(L, 1);
    return a;
}

/** 应用 translate + clip，再交给场景层。 */
static void apply_clip(mi_scr_ud_t *s)
{
    if (s->cw > 0) {
        miniapp_screen_clip(s->cx, s->cy, s->cw, s->ch);
    } else {
        miniapp_screen_clip_reset();
    }
}

static int to_screen(mi_scr_ud_t *s, int *x, int *y)
{
    *x += s->tx;
    *y += s->ty;
    return 0;
}

/* ---------------- screen 方法 ---------------- */

static int l_info(lua_State *L)
{
    (void)check_screen(L, 1);
    lua_createtable(L, 0, 7);
    lua_pushinteger(L, MI_SCR_W); lua_setfield(L, -2, "width");
    lua_pushinteger(L, MI_SCR_H); lua_setfield(L, -2, "height");
    lua_pushstring(L, "rgb565"); lua_setfield(L, -2, "pixel_format");
    lua_pushinteger(L, 2); lua_setfield(L, -2, "bytes_per_pixel");
    lua_pushinteger(L, 1); lua_setfield(L, -2, "framebuffer_count");
    lua_pushinteger(L, MI_SCR_W * MI_SCR_H * 2); lua_setfield(L, -2, "framebuffer_bytes");
    lua_pushboolean(L, 1); lua_setfield(L, -2, "touch_available");
    return 1;
}

static int l_stats(lua_State *L)
{
    (void)check_screen(L, 1);
    lua_createtable(L, 0, 6);
    lua_pushinteger(L, 0); lua_setfield(L, -2, "draw_us");
    lua_pushinteger(L, 0); lua_setfield(L, -2, "present_us");
    lua_pushinteger(L, 0); lua_setfield(L, -2, "sync_us");
    lua_pushinteger(L, 0); lua_setfield(L, -2, "dirty_pixels");
    lua_pushinteger(L, 0); lua_setfield(L, -2, "dirty_rects");
    lua_pushinteger(L, (lua_Integer)miniapp_screen_arena_used()); lua_setfield(L, -2, "submitted_bytes");
    lua_pushinteger(L, MI_SCR_W * MI_SCR_H * 2); lua_setfield(L, -2, "framebuffer_bytes");
    return 1;
}

static int l_begin(lua_State *L)
{
    (void)check_screen(L, 1);
    bool clear = false;
    uint32_t rgb = 0;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "clear");
        if (!lua_isnil(L, -1)) {
            clear = true;
            rgb = color_rgb(L, -1);
        }
        lua_pop(L, 1);
    }
    miniapp_screen_begin(clear);
    if (clear) {
        miniapp_screen_rect(0, 0, MI_SCR_W, MI_SCR_H, rgb);
    }
    return 0;
}

static int l_present(lua_State *L)
{
    (void)check_screen(L, 1);
    bool full = false;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "full");
        full = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    (void)full;
    lua_pushboolean(L, miniapp_screen_present() ? 1 : 0);
    return 1;
}

static int l_save(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    if (s->depth >= MI_CLIP_STACK_MAX) {
        return 0;
    }
    s->st[s->depth].tx = s->tx;
    s->st[s->depth].ty = s->ty;
    s->st[s->depth].cx = s->cx;
    s->st[s->depth].cy = s->cy;
    s->st[s->depth].cw = s->cw;
    s->st[s->depth].ch = s->ch;
    s->depth++;
    return 0;
}

static int l_restore(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    if (s->depth <= 0) {
        luaL_error(L, "display restore without save");
    }
    s->depth--;
    s->tx = s->st[s->depth].tx;
    s->ty = s->st[s->depth].ty;
    s->cx = s->st[s->depth].cx;
    s->cy = s->st[s->depth].cy;
    s->cw = s->st[s->depth].cw;
    s->ch = s->st[s->depth].ch;
    apply_clip(s);
    return 0;
}

static int l_translate(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    s->tx += (int)luaL_checkinteger(L, 2);
    s->ty += (int)luaL_checkinteger(L, 3);
    return 0;
}

static int l_clip(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2) + s->tx;
    int y = (int)luaL_checkinteger(L, 3) + s->ty;
    int w = (int)luaL_checkinteger(L, 4);
    int h = (int)luaL_checkinteger(L, 5);
    if (w <= 0 || h <= 0) {
        luaL_error(L, "display clip requires positive width and height");
    }
    if (s->cw > 0) {
        /* 与当前裁剪求交 */
        int x2 = x + w, y2 = y + h;
        if (x < s->cx) x = s->cx;
        if (y < s->cy) y = s->cy;
        if (x2 > s->cx + s->cw) x2 = s->cx + s->cw;
        if (y2 > s->cy + s->ch) y2 = s->cy + s->ch;
        w = x2 - x;
        h = y2 - y;
        if (w <= 0 || h <= 0) {
            w = 0;
            h = 0;
        }
    }
    s->cx = x;
    s->cy = y;
    s->cw = w;
    s->ch = h;
    apply_clip(s);
    return 0;
}

static int l_fill_rect(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    int w = (int)luaL_checkinteger(L, 4), h = (int)luaL_checkinteger(L, 5);
    uint32_t rgb = color_rgb(L, 6);
    to_screen(s, &x, &y);
    apply_clip(s);
    if (w > 0 && h > 0) {
        miniapp_screen_rect(x, y, w, h, rgb);
    }
    return 0;
}

static int l_stroke_rect(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    int w = (int)luaL_checkinteger(L, 4), h = (int)luaL_checkinteger(L, 5);
    uint32_t rgb = color_rgb(L, 6);
    to_screen(s, &x, &y);
    apply_clip(s);
    if (w > 0 && h > 0) {
        miniapp_screen_round_rect(x, y, w, h, 0, rgb, true);
    }
    return 0;
}

static int l_line(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x0 = (int)luaL_checkinteger(L, 2), y0 = (int)luaL_checkinteger(L, 3);
    int x1 = (int)luaL_checkinteger(L, 4), y1 = (int)luaL_checkinteger(L, 5);
    uint32_t rgb = color_rgb(L, 6);
    int width = (int)luaL_optinteger(L, 7, 1);
    to_screen(s, &x0, &y0);
    to_screen(s, &x1, &y1);
    apply_clip(s);
    miniapp_screen_line(x0, y0, x1, y1, rgb, width);
    return 0;
}

static int l_fill_circle(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int cx = (int)luaL_checkinteger(L, 2), cy = (int)luaL_checkinteger(L, 3);
    int r = (int)luaL_checkinteger(L, 4);
    uint32_t rgb = color_rgb(L, 5);
    to_screen(s, &cx, &cy);
    apply_clip(s);
    miniapp_screen_circle(cx, cy, r, rgb);
    return 0;
}

static int l_stroke_circle(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int cx = (int)luaL_checkinteger(L, 2), cy = (int)luaL_checkinteger(L, 3);
    int r = (int)luaL_checkinteger(L, 4);
    uint32_t rgb = color_rgb(L, 5);
    to_screen(s, &cx, &cy);
    apply_clip(s);
    miniapp_screen_circle_stroke(cx, cy, r, rgb);
    return 0;
}

static int l_arc(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int cx = (int)luaL_checkinteger(L, 2), cy = (int)luaL_checkinteger(L, 3);
    int r = (int)luaL_checkinteger(L, 4);
    int a0 = (int)luaL_checknumber(L, 5), a1 = (int)luaL_checknumber(L, 6);
    uint32_t rgb = color_rgb(L, 7);
    int width = (int)luaL_optinteger(L, 8, 1);
    to_screen(s, &cx, &cy);
    apply_clip(s);
    miniapp_screen_arc(cx, cy, r, a0, a1, rgb, width);
    return 0;
}

static int l_fill_round_rect(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    int w = (int)luaL_checkinteger(L, 4), h = (int)luaL_checkinteger(L, 5);
    int r = (int)luaL_checkinteger(L, 6);
    uint32_t rgb = color_rgb(L, 7);
    to_screen(s, &x, &y);
    apply_clip(s);
    if (w > 0 && h > 0) {
        miniapp_screen_round_rect(x, y, w, h, r, rgb, false);
    }
    return 0;
}

static int l_stroke_round_rect(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    int w = (int)luaL_checkinteger(L, 4), h = (int)luaL_checkinteger(L, 5);
    int r = (int)luaL_checkinteger(L, 6);
    uint32_t rgb = color_rgb(L, 7);
    to_screen(s, &x, &y);
    apply_clip(s);
    if (w > 0 && h > 0) {
        miniapp_screen_round_rect(x, y, w, h, r, rgb, true);
    }
    return 0;
}

static int l_fill_triangle(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x1 = (int)luaL_checkinteger(L, 2), y1 = (int)luaL_checkinteger(L, 3);
    int x2 = (int)luaL_checkinteger(L, 4), y2 = (int)luaL_checkinteger(L, 5);
    int x3 = (int)luaL_checkinteger(L, 6), y3 = (int)luaL_checkinteger(L, 7);
    uint32_t rgb = color_rgb(L, 8);
    to_screen(s, &x1, &y1);
    to_screen(s, &x2, &y2);
    to_screen(s, &x3, &y3);
    apply_clip(s);
    miniapp_screen_triangle(x1, y1, x2, y2, x3, y3, rgb);
    return 0;
}

static int l_blit(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);
    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    size_t len = 0;
    const char *pixels = luaL_checklstring(L, 4, &len);
    luaL_checktype(L, 5, LUA_TTABLE);
    lua_getfield(L, 5, "width");
    int w = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 5, "height");
    int h = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 5, "format");
    const char *fmt = lua_isnil(L, -1) ? "rgb565" : luaL_checkstring(L, -1);
    lua_pop(L, 1);
    if (strcmp(fmt, "rgb565") != 0) {
        luaL_error(L, "display blit only supports rgb565");
    }
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h * 2u != len) {
        luaL_error(L, "display blit byte length does not match dimensions");
    }
    lua_getfield(L, 5, "opacity");
    int opa = (int)luaL_optinteger(L, -1, 255);
    lua_pop(L, 1);
    to_screen(s, &x, &y);
    apply_clip(s);
    (void)miniapp_screen_blit(x, y, w, h, pixels, (int)len, opa);
    return 0;
}

static const lv_font_t *opts_font(lua_State *L, int idx)
{
    if (!lua_istable(L, idx)) {
        return NULL;
    }
    lua_getfield(L, idx, "font");
    const lv_font_t *font = NULL;
    if (!lua_isnil(L, -1)) {
        mi_font_ud_t *f = luaL_testudata(L, -1, MI_DISPLAY_FONT_MT);
        if (f != NULL && f->dfn != NULL) {
            font = mi_dfn_lvfont(f->dfn);
        } else {
            luaL_error(L, "display font is closed");
        }
    } else {
        lua_getfield(L, idx, "font_size");
        int size = (int)luaL_optinteger(L, -1, 20);
        lua_pop(L, 1);
        font = (size >= 40) ? &lv_font_montserrat_48
             : (size >= 24) ? &lv_font_montserrat_20 : &lv_font_montserrat_14;
    }
    lua_pop(L, 1);
    return font;
}

static int l_text(lua_State *L)
{
    mi_scr_ud_t *s = check_screen(L, 1);

    /* ★ 2026-12-09：同时吃两种调用风格
     *   ① 生态包（官方 display facade）：text(x, y, w, h, text, size, color, align)
     *      snake_game 就是这么写的：text(x,y,w-12,h,str,23,C.text,true)
     *   ② 本工程旧风格：text(x, y, text, {font_size=..., color=...}) */
    if (lua_type(L, 4) == LUA_TNUMBER && lua_type(L, 5) == LUA_TNUMBER &&
        lua_type(L, 6) == LUA_TSTRING) {
        int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
        int w = (int)luaL_checkinteger(L, 4), h = (int)luaL_checkinteger(L, 5);
        size_t len = 0;
        const char *text = luaL_checklstring(L, 6, &len);
        (void)len;
        int size = (int)luaL_optinteger(L, 7, 16);
        uint32_t rgb = 0xFFFFFF;
        if (!lua_isnoneornil(L, 8)) {
            rgb = color_rgb(L, 8);
        }
        const lv_font_t *font = (size >= 40) ? &lv_font_montserrat_48
                                : (size >= 24) ? &lv_font_montserrat_20
                                : (size >= 16) ? &lv_font_montserrat_14
                                : &lv_font_montserrat_14;
        int tw = 0, th = 0;
        miniapp_screen_measure_text(font, text, &tw, &th);
        /* 第三/四参数是布局框：true / "center" → 居中；"right" → 右对齐 */
        bool center = false, right = false;
        if (lua_type(L, 9) == LUA_TBOOLEAN) {
            center = lua_toboolean(L, 9) != 0;
        } else if (lua_type(L, 9) == LUA_TSTRING) {
            const char *a = lua_tostring(L, 9);
            center = strcmp(a, "center") == 0;
            right  = strcmp(a, "right") == 0;
        }
        if (center && w > tw) x += (w - tw) / 2;
        else if (right && w > tw) x += (w - tw);
        if (h > th) y += (h - th) / 2;
        to_screen(s, &x, &y);
        apply_clip(s);
        miniapp_screen_text_font(x, y, text, font, rgb, 0);
        return 0;
    }

    int x = (int)luaL_checkinteger(L, 2), y = (int)luaL_checkinteger(L, 3);
    size_t len = 0;
    const char *text = luaL_checklstring(L, 4, &len);
    (void)len;
    const lv_font_t *font = opts_font(L, 5);
    uint32_t rgb = 0xFFFFFF;
    if (lua_istable(L, 5)) {
        lua_getfield(L, 5, "color");
        if (!lua_isnil(L, -1)) {
            rgb = color_rgb(L, -1);
        }
        lua_pop(L, 1);
    }
    to_screen(s, &x, &y);
    apply_clip(s);
    miniapp_screen_text_font(x, y, text, font, rgb, 0);
    return 0;
}

static int l_measure_text(lua_State *L)
{
    (void)check_screen(L, 1);
    size_t len = 0;
    const char *text = luaL_checklstring(L, 2, &len);
    (void)len;
    const lv_font_t *font = opts_font(L, 3);
    int w = 0, h = 0;
    miniapp_screen_measure_text(font, text, &w, &h);
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    return 2;
}

static int l_touch(lua_State *L)
{
    (void)check_screen(L, 1);
    enum { MAXP = 8 };
    int ids[MAXP], xs[MAXP], ys[MAXP];
    int count = miniapp_runtime_touch_snapshot(ids, xs, ys, MAXP);
    lua_createtable(L, 0, 1);
    lua_createtable(L, count, 0);
    for (int i = 0; i < count; i++) {
        lua_createtable(L, 0, 3);
        lua_pushinteger(L, ids[i]); lua_setfield(L, -2, "id");
        lua_pushinteger(L, xs[i]);  lua_setfield(L, -2, "x");
        lua_pushinteger(L, ys[i]);  lua_setfield(L, -2, "y");
        lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "points");
    return 1;
}

static int l_image(lua_State *L)
{
    (void)L;
    return luaL_error(L, "display.image is not supported on this device");
}

static int l_close(lua_State *L)
{
    mi_scr_ud_t *s = luaL_checkudata(L, 1, MI_DISPLAY_SCREEN_MT);
    if (s != NULL && s->active) {
        s->active = false;
        miniapp_screen_hide();
        ESP_LOGI(TAG, "display closed");
    }
    return 0;
}

static int l_scr_gc(lua_State *L)
{
    mi_scr_ud_t *s = luaL_testudata(L, 1, MI_DISPLAY_SCREEN_MT);
    if (s != NULL && s->active) {
        s->active = false;
        miniapp_screen_hide();
    }
    return 0;
}

static const luaL_Reg s_screen_methods[] = {
    { "info", l_info }, { "stats", l_stats },
    { "close", l_close }, { "begin", l_begin }, { "present", l_present },
    { "save", l_save }, { "restore", l_restore }, { "translate", l_translate },
    { "clip", l_clip },
    { "fill_rect", l_fill_rect }, { "stroke_rect", l_stroke_rect }, { "line", l_line },
    { "fill_circle", l_fill_circle }, { "stroke_circle", l_stroke_circle }, { "arc", l_arc },
    { "fill_round_rect", l_fill_round_rect }, { "stroke_round_rect", l_stroke_round_rect },
    { "fill_triangle", l_fill_triangle }, { "touch", l_touch },
    { "image", l_image }, { "blit", l_blit },
    { "text", l_text }, { "measure_text", l_measure_text },
    { NULL, NULL },
};

static int l_open(lua_State *L)
{
    int count = 1;
    if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "framebuffer_count");
        count = (int)luaL_optinteger(L, -1, 1);
        lua_pop(L, 1);
    }
    if (count < 1 || count > 2) {
        return luaL_error(L, "display framebuffer_count must be 1 or 2");
    }
    if (!miniapp_screen_init()) {
        return luaL_error(L, "display init failed: out of PSRAM");
    }
    mi_scr_ud_t *s = lua_newuserdata(L, sizeof(*s));
    memset(s, 0, sizeof(*s));
    s->active = true;
    luaL_getmetatable(L, MI_DISPLAY_SCREEN_MT);
    lua_setmetatable(L, -2);
    miniapp_screen_begin(true);
    miniapp_screen_clip_reset();
    return 1;
}

static int l_pack_color(lua_State *L)
{
    int r = (int)luaL_optinteger(L, 1, 255);
    int g = (int)luaL_optinteger(L, 2, 255);
    int b = (int)luaL_optinteger(L, 3, 255);
    int a = (int)luaL_optinteger(L, 4, 255);
    lua_pushinteger(L, ((lua_Integer)(a & 0xFF) << 24) |
                       ((lua_Integer)(r & 0xFF) << 16) |
                       ((lua_Integer)(g & 0xFF) << 8) | (lua_Integer)(b & 0xFF));
    return 1;
}

static int l_font_close(lua_State *L)
{
    mi_font_ud_t *f = luaL_checkudata(L, 1, MI_DISPLAY_FONT_MT);
    if (f->dfn != NULL) {
        mi_dfn_free(f->dfn);
        f->dfn = NULL;
    }
    return 0;
}

static int l_load_font(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    mi_font_ud_t *f = lua_newuserdata(L, sizeof(*f));
    f->dfn = NULL;
    luaL_getmetatable(L, MI_DISPLAY_FONT_MT);
    lua_setmetatable(L, -2);

    char err[24] = {0};
    f->dfn = mi_dfn_load(path, err, sizeof(err));
    if (f->dfn == NULL) {
        ESP_LOGE(TAG, "load_font %s failed: %s", path, err);
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_pushstring(L, err);
        return 2;
    }
    return 1;
}

int luaopen_display(lua_State *L)
{
    if (luaL_newmetatable(L, MI_DISPLAY_SCREEN_MT)) {
        lua_pushcfunction(L, l_scr_gc); lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, l_close);  lua_setfield(L, -2, "__close");
        lua_newtable(L);
        luaL_setfuncs(L, s_screen_methods, 0);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
    if (luaL_newmetatable(L, MI_DISPLAY_FONT_MT)) {
        lua_pushcfunction(L, l_font_close); lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, l_font_close); lua_setfield(L, -2, "__close");
        /* ★ 生态包 cleanup 会 fonts[i]:close()，没有 __index 会报
         *   "attempt to index a mi.display.font value"。 */
        lua_newtable(L);
        lua_pushcfunction(L, l_font_close); lua_setfield(L, -2, "close");
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);

    lua_createtable(L, 0, 3);
    lua_pushcfunction(L, l_open);       lua_setfield(L, -2, "open");
    lua_pushcfunction(L, l_pack_color); lua_setfield(L, -2, "color");
    lua_pushcfunction(L, l_load_font);  lua_setfield(L, -2, "load_font");
    return 1;
}
