/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file lua_image.h
 * @brief `lua_module_image` 的最小桩（S18 决策 D2：`screen:image()` 一期不支持）
 *
 * 官方 `lua_module_display.c` 的 `screen:image()` 会先调
 * `lua_image_require_format()` 把 Lua 里的图片对象转成裸像素；本工程一期
 * 不移植 `lua_module_image`（jpeg 解码 + PPA + resize，约 90 KB），所以这里
 * 一律返回 `ESP_ERR_NOT_SUPPORTED` —— 绑定层会转成 Lua 错误
 * `display image failed: ...`，与旧实现 `l_image` 的 "not supported" 等价，
 * 官方契约允许（`display_image_contract.lua` 里就是期望它报错）。
 *
 * 贴图需求走 `screen:blit()`（官方 `display_bitmap`，三种格式全支持）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LUA_IMAGE_FORMAT_RGB565LE = 0,
    LUA_IMAGE_FORMAT_BGR888,
} lua_image_format_t;

typedef struct {
    const uint8_t *data;
    size_t bytes;
    int width;
    int height;
    /* 本工程为桩实现，永远为 false；保留字段与官方 view 对齐 */
    bool owned;
} lua_image_view_t;

esp_err_t lua_image_require_format(lua_State *L, int index, lua_image_format_t format, lua_image_view_t *view);
void lua_image_release_view(lua_image_view_t *view);

#ifdef __cplusplus
}
#endif
