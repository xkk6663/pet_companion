/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mcu_rgb565_bmp.h
 * @brief RGB565 → 24-bit BMP 转换（纯 C，不依赖 LVGL / ESP-IDF）
 *
 * 只负责字节编码：BMP 头、行跨度、逐行 RGB565 → BGR888。
 * framebuffer 的获取、LVGL 锁、HTTP 发送由调用方负责。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** BMP BITMAPINFOHEADER 大小（54 字节 = 14 文件头 + 40 信息头） */
#define MCU_RGB565_BMP_HDR 54

/** 24-bit BMP 的行跨度：4 字节对齐 */
size_t mcu_rgb565_bmp_stride(int w);

/** 填充 54 字节 BMP 头（top-down，24bpp，BGR） */
void mcu_rgb565_bmp_header(uint8_t *hdr, int w, int h);

/**
 * @brief 把 RGB565 的第 y 行转成 BGR888 写入 dst_bgr。
 *
 * @param rgb565 整帧起始地址（不是行首）
 * @param w      宽
 * @param y      行号
 * @param dst_bgr 输出，至少 w*3 字节；行尾 padding 由调用方补
 */
void mcu_rgb565_bmp_row(const uint8_t *rgb565, int w, int y, uint8_t *dst_bgr);

#ifdef __cplusplus
}
#endif
