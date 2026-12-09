/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 生态兼容 Lua 模块层：display / delay / storage / json / system + 受限沙箱
 * （require / loadfile / io.open / debug.getinfo）。
 * 文件访问限制在当前应用目录 + /sdcard + /littlefs，写操作只允许 storage。
 */
#pragma once

#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 新 VM 建好后调用：注册模块表、require/loadfile/io/debug 沙箱。 */
void mi_modules_install(lua_State *L);

#ifdef __cplusplus
}
#endif
