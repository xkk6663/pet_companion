/*
 * SPDX-License-Identifier: Apache-2.0
 * 商店图标：64×64 JPEG → RGB565，LRU 8 张。
 */
#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 取应用图标（成功返回可挂到 lv_image 的描述符，失败 NULL）。 */
const lv_image_dsc_t *mi_icon_get(const char *app_id, const char *rel_icon);

/** 预取：只填缓存不解码，用于列表滚动时提前下载。 */
void mi_icon_prefetch(const char *app_id, const char *rel_icon);

#ifdef __cplusplus
}
#endif
