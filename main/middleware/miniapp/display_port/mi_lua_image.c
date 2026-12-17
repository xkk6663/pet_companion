/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_lua_image.c
 * @brief `lua_module_image` 桩（S18 决策 D2：一期 `screen:image()` 不支持）
 *
 * 一律返回 `ESP_ERR_NOT_SUPPORTED`，绑定层转成 Lua 错误
 * `display image failed: ESP_ERR_NOT_SUPPORTED`。贴图走 `screen:blit()`。
 * 什么时候真需要贴图类小应用，再把官方 `lua_module_image` 整包搬进来
 * （jpeg 解码 + PPA + resize，约 90 KB）。
 */

#include "lua_image.h"

#include "esp_log.h"

static const char *TAG = "MI_LUAIMG";

esp_err_t lua_image_require_format(lua_State *L, int index, lua_image_format_t format, lua_image_view_t *view)
{
    (void)L;
    (void)index;
    (void)format;
    if (view != NULL) {
        view->data = NULL;
        view->bytes = 0;
        view->width = 0;
        view->height = 0;
        view->owned = false;
    }
    ESP_LOGD(TAG, "screen:image() not supported (S18 D2)");
    return ESP_ERR_NOT_SUPPORTED;
}

void lua_image_release_view(lua_image_view_t *view)
{
    if (view != NULL) {
        view->data = NULL;
        view->bytes = 0;
        view->width = 0;
        view->height = 0;
        view->owned = false;
    }
}
