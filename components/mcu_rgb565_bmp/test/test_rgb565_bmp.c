/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * host 侧单测：RGB565 → 24-bit BMP 的头、跨度和像素展开。
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mcu_rgb565_bmp.h"

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

int main(void)
{
    /* 行跨度 4 字节对齐 */
    assert(mcu_rgb565_bmp_stride(1) == 4);
    assert(mcu_rgb565_bmp_stride(2) == 8);
    assert(mcu_rgb565_bmp_stride(3) == 12);
    assert(mcu_rgb565_bmp_stride(800) == 2400);

    /* 54 字节头：top-down、24bpp、BGR */
    uint8_t hdr[MCU_RGB565_BMP_HDR];
    mcu_rgb565_bmp_header(hdr, 3, 2);
    const uint32_t stride = (uint32_t)mcu_rgb565_bmp_stride(3);
    assert(hdr[0] == 'B' && hdr[1] == 'M');
    assert(rd32(hdr + 2) == MCU_RGB565_BMP_HDR + stride * 2);
    assert(rd32(hdr + 10) == MCU_RGB565_BMP_HDR);
    assert(rd32(hdr + 14) == 40);
    assert(rd32(hdr + 18) == 3);
    assert((int32_t)rd32(hdr + 22) == -2);
    assert(rd16(hdr + 26) == 1);
    assert(rd16(hdr + 28) == 24);
    assert(rd32(hdr + 34) == stride * 2);
    assert(rd32(hdr + 38) == 2835);
    assert(rd32(hdr + 42) == 2835);

    /* 像素：红/绿/蓝/黑/白 → BGR */
    const uint16_t pixels[5] = { 0xF800, 0x07E0, 0x001F, 0x0000, 0xFFFF };
    uint8_t row[5 * 3];
    mcu_rgb565_bmp_row((const uint8_t *)pixels, 5, 0, row);
    const uint8_t expect[5][3] = {
        { 0, 0, 255 },
        { 0, 255, 0 },
        { 255, 0, 0 },
        { 0, 0, 0 },
        { 255, 255, 255 },
    };
    for (int i = 0; i < 5; i++) {
        assert(memcmp(row + i * 3, expect[i], 3) == 0);
    }

    printf("ALL PASS\n");
    return 0;
}
