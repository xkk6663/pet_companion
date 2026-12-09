/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mi_dfn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "MI_DFN";

#define DFN_HEADER_SIZE   20
/* ★ 2026-12-09：生态 DFN1 的索引项是 18 字节（cp:u32 off:u32 advance:i16
 *   x_off:i16 y_off:i16 w:u16 h:u16），不是 20。之前按 20 解析直接 bad_record，
 *   所有生态字库（ui-24/36/48.dfn）都加载失败。 */
#define DFN_RECORD_SIZE   18
#define DFN_MAX_GLYPHS    4096
#define DFN_MAX_BYTES     (512 * 1024)
#define DFN_NO_FALLBACK   0xFFFFFFFFu

typedef struct {
    uint32_t cp;
    uint32_t off;      /* 相对位图段起点（1bpp 打包） */
    int16_t  advance;
    int16_t  x_offset;
    int16_t  y_offset;
    uint16_t width;
    uint16_t height;
    uint32_t a8off;    /* 相对展开后的 A8 段起点 */
} dfn_rec_t;

struct mi_dfn_s {
    lv_font_t font;
    uint8_t  *data;    /* 整个文件（PSRAM） */
    dfn_rec_t *recs;
    int       count;
    int       ascent;
    int       descent;
    int       default_advance;
    uint32_t  fallback;
    const uint8_t *bitmap;   /* data + DFN_HEADER_SIZE + count*RECORD */
    uint8_t  *a8;      /* 展开成 LVGL 直接可用的 A8 位图（PSRAM） */
};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int16_t  rds16(const uint8_t *p) { return (int16_t)rd16(p); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int find_index(const struct mi_dfn_s *f, uint32_t cp)
{
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->recs[mid].cp == cp) {
            return mid;
        }
        if (f->recs[mid].cp < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static bool dfn_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc,
                          uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    struct mi_dfn_s *f = (struct mi_dfn_s *)font->dsc;
    if (f == NULL) {
        return false;
    }
    int idx = find_index(f, letter);
    if (idx < 0 && f->fallback != DFN_NO_FALLBACK) {
        idx = find_index(f, f->fallback);
    }
    if (idx < 0) {
        /* 缺字：用默认宽度占位，让排版不至于塌掉 */
        dsc->adv_w = (uint16_t)f->default_advance;
        dsc->box_w = 0;
        dsc->box_h = 0;
        dsc->ofs_x = 0;
        dsc->ofs_y = 0;
        dsc->format = LV_FONT_GLYPH_FORMAT_NONE;
        dsc->gid.index = 0;
        return true;
    }
    const dfn_rec_t *r = &f->recs[idx];
    dsc->adv_w = (uint16_t)(r->advance > 0 ? r->advance : f->default_advance);
    dsc->box_w = r->width;
    dsc->box_h = r->height;
    dsc->ofs_x = r->x_offset;
    dsc->ofs_y = (int16_t)(-(r->y_offset + (int)r->height));
    dsc->format = LV_FONT_GLYPH_FORMAT_A8;
    dsc->stride = r->width;
    dsc->gid.index = (uint32_t)idx;
    return true;
}

static const void *dfn_glyph_bitmap(lv_font_glyph_dsc_t *g, lv_draw_buf_t *draw_buf)
{
    if (g == NULL) {
        return NULL;
    }
    const lv_font_t *font = g->resolved_font;
    if (font == NULL) {
        return NULL;
    }
    struct mi_dfn_s *f = (struct mi_dfn_s *)font->dsc;
    if (f == NULL || f->a8 == NULL || g->gid.index >= (uint32_t)f->count) {
        return NULL;
    }
    const dfn_rec_t *r = &f->recs[g->gid.index];
    if (r->width == 0 || r->height == 0) {
        return NULL;
    }
    const uint8_t *src = f->a8 + r->a8off;
    if (draw_buf == NULL) {
        /* LVGL 9 对 A8 普通字形允许直接返回原始位图指针 */
        return src;
    }
    uint8_t *dst = draw_buf->data;
    uint32_t stride_out = draw_buf->header.stride;
    for (uint32_t y = 0; y < r->height; y++) {
        memcpy(dst + y * stride_out, src + y * r->width, r->width);
        if (stride_out > r->width) {
            memset(dst + y * stride_out + r->width, 0, stride_out - r->width);
        }
    }
    draw_buf->header.w = r->width;
    draw_buf->header.h = r->height;
    return draw_buf;
}

mi_dfn_t mi_dfn_load(const char *path, char *err, size_t err_cap)
{
    if (path == NULL) {
        if (err) snprintf(err, err_cap, "bad_path");
        return NULL;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err) snprintf(err, err_cap, "bad_open");
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size < DFN_HEADER_SIZE || size > DFN_MAX_BYTES) {
        fclose(fp);
        if (err) snprintf(err, err_cap, "bad_size");
        return NULL;
    }
    uint8_t *data = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data == NULL) {
        fclose(fp);
        if (err) snprintf(err, err_cap, "bad_alloc");
        return NULL;
    }
    if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_read");
        return NULL;
    }
    fclose(fp);

    if (memcmp(data, "DFN1", 4) != 0) {
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_magic");
        return NULL;
    }
    int ascent = rds16(data + 4);
    int descent = rds16(data + 6);
    int default_advance = rds16(data + 8);
    uint32_t count = rd32(data + 12);
    uint32_t fallback = rd32(data + 16);
    if (rd16(data + 10) != 0 || ascent < 0 || descent < 0 || ascent + descent < 1 ||
        default_advance < 1 || count == 0 || count > DFN_MAX_GLYPHS ||
        (size_t)DFN_HEADER_SIZE + (size_t)count * DFN_RECORD_SIZE > (size_t)size) {
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_header");
        return NULL;
    }

    struct mi_dfn_s *f = heap_caps_calloc(1, sizeof(*f), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    dfn_rec_t *recs = heap_caps_calloc(count, sizeof(dfn_rec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (f == NULL || recs == NULL) {
        if (f) heap_caps_free(f);
        if (recs) heap_caps_free(recs);
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_alloc");
        return NULL;
    }

    const uint8_t *rec = data + DFN_HEADER_SIZE;
    uint32_t bitmap_bytes = (uint32_t)size - DFN_HEADER_SIZE - count * DFN_RECORD_SIZE;
    uint32_t expect_off = 0;
    uint32_t a8_total = 0;
    uint32_t prev_cp = 0;
    bool ok = true;
    for (uint32_t i = 0; i < count; i++, rec += DFN_RECORD_SIZE) {
        dfn_rec_t *r = &recs[i];
        r->cp = rd32(rec);
        r->off = rd32(rec + 4);
        r->advance = rds16(rec + 8);
        r->x_offset = rds16(rec + 10);
        r->y_offset = rds16(rec + 12);
        r->width = rd16(rec + 14);
        r->height = rd16(rec + 16);
        uint32_t gsize = ((r->width + 7u) / 8u) * r->height;
        if (r->cp == 0 || (i > 0 && r->cp <= prev_cp) || r->off != expect_off ||
            r->width > 512 || r->height > 512 || expect_off + gsize > bitmap_bytes) {
            ok = false;
            break;
        }
        r->a8off = a8_total;
        a8_total += (uint32_t)r->width * r->height;
        prev_cp = r->cp;
        expect_off += gsize;
    }
    if (!ok) {
        heap_caps_free(recs);
        heap_caps_free(f);
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_record");
        return NULL;
    }

    /* 1bpp → A8 展开：LVGL 9 的 lv_draw_label 走 A8 字形直读，
     *   draw_buf 为 NULL 时不会再帮我们转换。 */
    uint8_t *a8 = heap_caps_malloc(a8_total ? a8_total : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (a8 == NULL) {
        heap_caps_free(recs);
        heap_caps_free(f);
        heap_caps_free(data);
        if (err) snprintf(err, err_cap, "bad_alloc");
        return NULL;
    }
    for (int i = 0; i < (int)count; i++) {
        const dfn_rec_t *r = &recs[i];
        const uint8_t *src = data + DFN_HEADER_SIZE + count * DFN_RECORD_SIZE + r->off;
        uint32_t stride_in = (r->width + 7u) / 8u;
        uint8_t *dst = a8 + r->a8off;
        for (uint32_t y = 0; y < r->height; y++) {
            const uint8_t *row = src + y * stride_in;
            for (uint32_t x = 0; x < r->width; x++) {
                dst[y * r->width + x] = (row[x >> 3] & (0x80u >> (x & 7u))) ? 0xFF : 0x00;
            }
        }
    }

    f->data = data;
    f->recs = recs;
    f->a8 = a8;
    f->count = (int)count;
    f->ascent = ascent;
    f->descent = descent;
    f->default_advance = default_advance;
    f->fallback = fallback;
    f->bitmap = data + DFN_HEADER_SIZE + (size_t)count * DFN_RECORD_SIZE;

    f->font.get_glyph_dsc = dfn_glyph_dsc;
    f->font.get_glyph_bitmap = dfn_glyph_bitmap;
    f->font.line_height = (int16_t)(ascent + descent);
    f->font.base_line = (int16_t)descent;
    f->font.dsc = f;
    f->font.static_bitmap = 0;
    ESP_LOGI(TAG, "loaded %s: %d glyphs, %dx%d", path, f->count,
             f->font.line_height, ascent);
    return f;
}

const lv_font_t *mi_dfn_lvfont(mi_dfn_t dfn)
{
    return dfn != NULL ? &dfn->font : NULL;
}

int mi_dfn_height(mi_dfn_t dfn)
{
    return dfn != NULL ? dfn->font.line_height : 0;
}

void mi_dfn_free(mi_dfn_t dfn)
{
    if (dfn == NULL) {
        return;
    }
    if (dfn->recs) {
        heap_caps_free(dfn->recs);
    }
    if (dfn->a8) {
        heap_caps_free(dfn->a8);
    }
    if (dfn->data) {
        heap_caps_free(dfn->data);
    }
    heap_caps_free(dfn);
}
