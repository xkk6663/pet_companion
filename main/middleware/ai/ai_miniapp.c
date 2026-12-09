/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ai_miniapp.c
 * @brief 小应用（云端下发 Lua）MCP 工具
 *
 * ★ 为什么只改这里就够：caps 上报的真值来自本机 MCP 引擎的 tools/list
 *   （见 ai_action.c 文件头），动作名由 "self.miniapp.install" 自动转成
 *   "miniapp_install"，云端按 caps 里的参数模板补齐后下发。
 *
 * ★ 当前为 M0：只验证"caps 可见 → 云端 function-calling → /action → 设备回执"
 *   这条链路，参数校验与回执格式先定死，Lua 运行时尚未接入
 *   （计划见 docs/开发文档/S12_小应用Lua运行时_可行性计划.md）。
 */

#include <stdio.h>
#include <string.h>

#include "ai_miniapp.h"
#include "middleware/miniapp/miniapp_runtime.h"
#include "esp_log.h"
#include "esp_check.h"

#define TAG "AI_MINIAPP"

/* 工具名与动作名：self.miniapp.install → miniapp_install（act_from_mcp 转换） */
#define TOOL_INSTALL      "self.miniapp.install"
#define TOOL_APPS_INSTALL "self.miniapp.apps_install"   /* → apps_install（v2 目录包） */

/* 与运行时 MINIAPP_MAX_SOURCE_BYTES 一致（miniapp_runtime.h 的 MI_MAX_SRC） */
#define MINIAPP_MAX_SOURCE_BYTES 65536

/* 回执缓冲：运行时 verdict 里带 id/version/name，256B 够用；
 * 回调串行执行（引擎 tools/call 是单线程），静态缓冲安全 */
static char s_ret[256];

/** id 允许英文字母、数字、下划线和连字符，最长 64 */
static bool id_ok(const char *id)
{
    if (id == NULL || id[0] == '\0' || strlen(id) > 64) {
        return false;
    }
    for (const char *p = id; *p != '\0'; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

/** hash 必须 32 位小写十六进制（与云端 miniapp_install 约定一致） */
static bool hash_ok(const char *h)
{
    if (h == NULL || strlen(h) != 32) {
        return false;
    }
    for (const char *p = h; *p != '\0'; p++) {
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) {
            return false;
        }
    }
    return true;
}

static esp_mcp_value_t cb_install(const esp_mcp_property_list_t *props)
{
    const char *id = esp_mcp_property_list_get_property_string(props, "id");
    const char *ver = esp_mcp_property_list_get_property_string(props, "version");
    const char *name = esp_mcp_property_list_get_property_string(props, "name");
    const char *url = esp_mcp_property_list_get_property_string(props, "url");
    const char *hash = esp_mcp_property_list_get_property_string(props, "hash");
    int size = esp_mcp_property_list_get_property_int(props, "size");

    if (!id_ok(id)) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_id\"}");
        ESP_LOGW(TAG, "install rejected: bad id");
        return esp_mcp_value_create_string(s_ret);
    }
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_url\"}");
        ESP_LOGW(TAG, "install rejected: bad url");
        return esp_mcp_value_create_string(s_ret);
    }
    if (size <= 0 || size > MINIAPP_MAX_SOURCE_BYTES) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_size\"}");
        ESP_LOGW(TAG, "install rejected: size=%d", size);
        return esp_mcp_value_create_string(s_ret);
    }
    if (!hash_ok(hash)) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_hash\"}");
        ESP_LOGW(TAG, "install rejected: bad hash");
        return esp_mcp_value_create_string(s_ret);
    }

    /* 参数已通过：交给运行时（M1 起真的下载 + 校验 + 候选 VM） */
    ESP_LOGI(TAG, "install -> runtime: id=%s v=%s size=%d", id,
             ver != NULL ? ver : "?", size);
    esp_err_t err = miniapp_runtime_install(id, ver, name, url, size, hash,
                                            s_ret, sizeof(s_ret), 15000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "runtime install err=%s verdict=%s", esp_err_to_name(err), s_ret);
    }
    return esp_mcp_value_create_string(s_ret);
}

/**
 * v2：按 ESP-Claw 官方 App 包格式安装。
 * base_url 指向包根（<base_url>/_metadata.json + files[]），设备逐文件下载后原子切换。
 */
static esp_mcp_value_t cb_apps_install(const esp_mcp_property_list_t *props)
{
    const char *id = esp_mcp_property_list_get_property_string(props, "id");
    const char *ver = esp_mcp_property_list_get_property_string(props, "version");
    const char *name = esp_mcp_property_list_get_property_string(props, "name");
    const char *base = esp_mcp_property_list_get_property_string(props, "base_url");
    int size = esp_mcp_property_list_get_property_int(props, "size");

    if (!id_ok(id)) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_id\"}");
        return esp_mcp_value_create_string(s_ret);
    }
    if (base == NULL || (strncmp(base, "http://", 7) != 0 && strncmp(base, "https://", 8) != 0) ||
        strlen(base) >= 250) {
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_url\"}");
        ESP_LOGW(TAG, "apps_install rejected: bad base_url");
        return esp_mcp_value_create_string(s_ret);
    }
    if (size < 0 || size > 98304) {          /* MI_APP_MAX_PKG_BYTES */
        snprintf(s_ret, sizeof(s_ret), "{\"ok\":false,\"reason\":\"bad_size\"}");
        return esp_mcp_value_create_string(s_ret);
    }

    ESP_LOGI(TAG, "apps_install -> runtime: id=%s v=%s base=%s size=%d", id,
             ver != NULL ? ver : "?", base, size);
    esp_err_t err = miniapp_runtime_install_pkg(id, ver, name, base, size,
                                                s_ret, sizeof(s_ret), 25000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "runtime apps_install err=%s verdict=%s", esp_err_to_name(err), s_ret);
    }
    return esp_mcp_value_create_string(s_ret);
}

static esp_err_t add_tool(esp_mcp_t *mcp, const char *name, const char *desc,
                          esp_mcp_tool_callback_t cb,
                          esp_mcp_property_t *const *props, int n_props)
{
    esp_mcp_tool_t *tool = esp_mcp_tool_create(name, desc, cb);
    ESP_RETURN_ON_FALSE(tool, ESP_FAIL, TAG, "tool create %s failed", name);
    for (int i = 0; i < n_props; i++) {
        ESP_RETURN_ON_FALSE(esp_mcp_tool_add_property(tool, props[i]) == ESP_OK,
                            ESP_FAIL, TAG, "add prop to %s failed", name);
    }
    ESP_RETURN_ON_FALSE(esp_mcp_add_tool(mcp, tool) == ESP_OK,
                        ESP_FAIL, TAG, "add tool %s failed", name);
    ESP_LOGI(TAG, "mcp tool: %s (%d props)", name, n_props);
    return ESP_OK;
}

esp_err_t ai_miniapp_attach(esp_mcp_t *mcp)
{
    ESP_RETURN_ON_FALSE(mcp, ESP_ERR_INVALID_ARG, TAG, "null mcp");

    /* 每个声明属性都必须带 default：引擎 tools/call 缺参直接判失败，
     * 云端会按 caps 里的模板补齐（见 ai_action.c:299） */
    esp_mcp_property_t *p_id = esp_mcp_property_create_with_string("id", "");
    esp_mcp_property_t *p_ver = esp_mcp_property_create_with_string("version", "1");
    esp_mcp_property_t *p_name = esp_mcp_property_create_with_string("name", "小应用");
    esp_mcp_property_t *p_url = esp_mcp_property_create_with_string("url", "");
    esp_mcp_property_t *p_size = esp_mcp_property_create_with_int("size", 0);
    esp_mcp_property_t *p_hash = esp_mcp_property_create_with_string("hash", "");

    esp_mcp_property_t *props[] = { p_id, p_ver, p_name, p_url, p_size, p_hash };

    esp_err_t ret = add_tool(mcp, TOOL_INSTALL,
        "安装并运行一个 Lua 小应用（单文件，legacy）。传 http(s) 源码地址、字节数与 md5；"
        "设备下载校验后替换当前应用。屏幕 800x480，按键 set/mode/vol+/vol-，有灯和扬声器。",
        cb_install, props, 6);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "miniapp tool attach failed");
        return ret;
    }

    /* v2：官方 App 包（launcher.json + scripts/ + assets/），优先用它 */
    esp_mcp_property_t *p_bid = esp_mcp_property_create_with_string("id", "");
    esp_mcp_property_t *p_bver = esp_mcp_property_create_with_string("version", "1");
    esp_mcp_property_t *p_bname = esp_mcp_property_create_with_string("name", "小应用");
    esp_mcp_property_t *p_base = esp_mcp_property_create_with_string("base_url", "");
    esp_mcp_property_t *p_bsize = esp_mcp_property_create_with_int("size", 0);
    esp_mcp_property_t *bprops[] = { p_bid, p_bver, p_bname, p_base, p_bsize };

    ret = add_tool(mcp, TOOL_APPS_INSTALL,
        "按 ESP-Claw 官方 App 包格式安装：base_url 指向包根目录（其下有 _metadata.json、"
        "launcher.json、scripts/、assets/），设备逐文件下载、校验清单后原子切换。"
        "优先于单文件安装；屏幕 800x480，按键 set/mode/vol+/vol-，有灯和扬声器。",
        cb_apps_install, bprops, 5);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "apps_install tool attach failed");
    }
    return ret;
}
