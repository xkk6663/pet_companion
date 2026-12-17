/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file cap_lua.h
 * @brief `cap_lua`（esp-claw 的 Lua job 生命周期）的**最小垫片**（S18 移植用）
 *
 * 官方 `lua_module_display.c` 只用到 4 个符号：
 *   · `cap_lua_register_module()`     —— 本工程不需要（`mi_modules.c` 的 require 表
 *     已经静态注册了 display，函数名同样是 `luaopen_display`），实现为空操作；
 *   · `cap_lua_runtime_job_id()`      —— 返回当前小应用 id；
 *   · `cap_lua_register_exit_cleanup()` —— 存回调，由 `miniapp_runtime` 在
 *     `lua_close()` 之前调用（官方那套是用来 release screen 的）；
 *   · `cap_lua_stop_job()`            —— 官方“右上角划动退出”手势用，
 *     本工程转成 `miniapp_runtime_request_exit()`（软停，和 MODE 键同一条路）。
 *
 * 注意：官方 `CAP_LUA_JOB_ID_LEN` 是 9（job id 短标识），本工程直接复用
 * 小应用 id（最长 64），所以这里放大到 32 —— 比 id 短，超长就截断，仅用于日志。
 */
#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAP_LUA_JOB_ID_LEN 32

typedef void (*cap_lua_exit_cleanup_fn_t)(lua_State *L);

esp_err_t cap_lua_register_module(const char *name, lua_CFunction open_fn);
esp_err_t cap_lua_register_exit_cleanup(cap_lua_exit_cleanup_fn_t cleanup_fn);
const char *cap_lua_runtime_job_id(lua_State *L);
esp_err_t cap_lua_stop_job(const char *id_or_name, uint32_t wait_ms, char *output, size_t output_size);

/** 本工程内部：`miniapp_runtime` 在 lua_close 之前调用，触发 display 的 release。 */
void mi_cap_lua_run_exit_cleanup(lua_State *L);

#ifdef __cplusplus
}
#endif
