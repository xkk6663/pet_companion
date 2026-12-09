/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_display.h
 * @brief Lua 模块 `display`：esp-claw display API 的兼容 facade
 *
 * Lua 线程只做场景提交（miniapp_screen），LVGL 线程负责真正绘制 —— 与既有
 * 小应用纪律一致。DFN 字体由 mi_dfn 动态包装成 lv_font_t。
 */

#pragma once

#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

int luaopen_display(lua_State *L);

#ifdef __cplusplus
}
#endif
