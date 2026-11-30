/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mcu_rgb565_bmp.h"

#include <string.h>

size_t mcu_rgb565_bmp_stride(int w)
{
    return ((size_t)w * 3 + 3) & ~(size_t)3;
}

static inline void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void mcu_rgb565_bmp_header(uint8_t *hdr, int w, int h)
{
    const uint32_t stride = (uint32_t)mcu_rgb565_bmp_stride(w);
    const uint32_t image = stride * (uint32_t)h;

    memset(hdr, 0, MCU_RGB565_BMP_HDR);
    hdr[0] = 'B';
    hdr[1] = 'M';
    put_u32(hdr + 2, MCU_RGB565_BMP_HDR + image);   /* bfSize */
    put_u32(hdr + 10, MCU_RGB565_BMP_HDR);          /* bfOffBits */
    put_u32(hdr + 14, 40);                           /* biSize */
    put_u32(hdr + 18, (uint32_t)w);                  /* biWidth */
    put_u32(hdr + 22, (uint32_t)(-h));               /* 负高度 = top-down */
    put_u16(hdr + 26, 1);                            /* biPlanes */
    put_u16(hdr + 28, 24);                           /* biBitCount */
    put_u32(hdr + 34, image);                        /* biSizeImage */
    put_u32(hdr + 38, 2835);                         /* 72 DPI */
    put_u32(hdr + 42, 2835);
}

void mcu_rgb565_bmp_row(const uint8_t *rgb565, int w, int y, uint8_t *dst_bgr)
{
    const uint16_t *src = (const uint16_t *)rgb565 + (size_t)y * (size_t)w;
    for (int x = 0; x < w; x++) {
        const uint16_t v = src[x];
        const uint8_t r = (uint8_t)((v >> 11) & 0x1F);
        const uint8_t g = (uint8_t)((v >> 5) & 0x3F);
        const uint8_t b = (uint8_t)(v & 0x1F);
        /* 5/6 bit 扩展到 8 bit（复制高位，保证 0x1F -> 0xFF） */
        dst_bgr[x * 3 + 0] = (uint8_t)((b << 3) | (b >> 2));
        dst_bgr[x * 3 + 1] = (uint8_t)((g << 2) | (g >> 4));
        dst_bgr[x * 3 + 2] = (uint8_t)((r << 3) | (r >> 2));
    }
}
