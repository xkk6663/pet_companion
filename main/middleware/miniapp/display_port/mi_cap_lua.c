/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_cap_lua.c
 * @brief `cap_lua` 垫片实现（S18 §4.4）
 *
 * 官方 `lua_module_display.c` 里的 job 语义在本工程映射成：
 *   · job id      = 当前小应用 id（`miniapp_runtime_current_id()`）；
 *   · 注册模块     = 空操作（`mi_modules.c` 的 require 表已静态注册 display）；
 *   · 退出清理     = 存回调，`miniapp_runtime` 在 lua_close 之前调；
 *   · stop_job     = `miniapp_runtime_request_exit()`（软停，与 MODE 同路）。
 */

#include "cap_lua.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "miniapp_runtime.h"

static const char *TAG = "MI_CAPLUA";

static cap_lua_exit_cleanup_fn_t s_cleanup;

esp_err_t cap_lua_register_module(const char *name, lua_CFunction open_fn)
{
    /* require 表是静态的（mi_modules.c），这里只做登记自检 */
    if (name == NULL || open_fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGD(TAG, "module registered: %s", name);
    return ESP_OK;
}

esp_err_t cap_lua_register_exit_cleanup(cap_lua_exit_cleanup_fn_t cleanup_fn)
{
    if (cleanup_fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cleanup = cleanup_fn;
    ESP_LOGI(TAG, "exit cleanup registered");
    return ESP_OK;
}

const char *cap_lua_runtime_job_id(lua_State *L)
{
    (void)L;
    const char *id = miniapp_runtime_current_id();
    return (id != NULL && id[0] != '\0') ? id : "miniapp";
}

esp_err_t cap_lua_stop_job(const char *id_or_name, uint32_t wait_ms, char *output, size_t output_size)
{
    (void)wait_ms;
    ESP_LOGI(TAG, "stop_job(%s) -> request exit", id_or_name != NULL ? id_or_name : "?");
    miniapp_runtime_request_exit();
    if (output != NULL && output_size > 0) {
        snprintf(output, output_size, "{\"ok\":true,\"stopped\":\"%s\"}", id_or_name != NULL ? id_or_name : "");
    }
    return ESP_OK;
}

void mi_cap_lua_run_exit_cleanup(lua_State *L)
{
    if (s_cleanup != NULL && L != NULL) {
        s_cleanup(L);
    }
}
