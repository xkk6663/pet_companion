/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_dfn.h
 * @brief DFN1 位图字体（esp-claw display 的 .dfn）→ 动态 lv_font_t
 *
 * 生态包用 display.load_font("assets/ui-24.dfn") 拿到字体句柄，再 text/measure_text。
 * 这里把 DFN1 直接包装成 LVGL 自定义字体：get_glyph_dsc 用记录里的度量，
 * get_glyph_bitmap 把 1bpp 行对齐位图展开成 A8 写进 LVGL 给的 draw_buf。
 * 不做常驻字形缓存（LVGL 自己按 draw_buf 缓存），避免每字体几十 KB 的常驻占用。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mi_dfn_s *mi_dfn_t;

/**
 * @brief 从文件加载 DFN1 字体
 * @param path  绝对路径
 * @param err   失败原因（bad_open/bad_size/bad_magic/bad_record/bad_alloc）
 */
mi_dfn_t mi_dfn_load(const char *path, char *err, size_t err_cap);

/** 取 LVGL 字体对象（句柄释放后失效）。 */
const lv_font_t *mi_dfn_lvfont(mi_dfn_t dfn);

/** 字体像素高度（ascent+descent）。 */
int mi_dfn_height(mi_dfn_t dfn);

/** 释放字体（data + lv_font_t 一起）。 */
void mi_dfn_free(mi_dfn_t dfn);

#ifdef __cplusplus
}
#endif
