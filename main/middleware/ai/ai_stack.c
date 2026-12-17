/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ai_stack.c
 * @brief L4 业务组合层：把 ai_* 工具/动作接到 services 的会话与事件总线上。
 *
 * 依赖方向（layer_guard）：
 *   xiaozhi_service.c / event_bus.c（services）不再 include ai_*；
 *   它们只调用 xiaozhi_service.h 声明、本文件实现的钩子。
 *   本文件在 business 层，可向下 include services 头与全部 ai_* 业务头。
 */

#include <string.h>

#include "esp_log.h"
#include "cJSON.h"

#include "xiaozhi_service.h"
#include "event_bus.h"

#include "esp_mcp_engine.h"
#include "ai_action.h"
#include "ai_camera.h"
#include "ai_device.h"
#include "ai_light.h"
#include "ai_miniapp.h"
#include "ai_music.h"
#include "ai_punch.h"
#include "ai_speaker.h"
#include "middleware/camera/capture_service.h"

static const char *TAG = "AISTACK";

esp_err_t xiaozhi_ai_attach_tools(void *mcp_engine)
{
    esp_mcp_t *mcp = (esp_mcp_t *)mcp_engine;
    if (mcp == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    struct { const char *name; esp_err_t (*fn)(esp_mcp_t *); } tab[] = {
        { "light",   ai_light_attach   },
        { "speaker", ai_speaker_attach },
        { "camera",  ai_camera_attach  },
        { "punch",   ai_punch_attach   },
        { "music",   ai_music_attach   },
        { "device",  ai_device_attach  },
        { "miniapp", ai_miniapp_attach },   /* S12：云端下发 Lua 小应用 */
    };
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        esp_err_t ret = tab[i].fn(mcp);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "ai_%s_attach failed: %s", tab[i].name, esp_err_to_name(ret));
            return ret;
        }
    }
    return ESP_OK;
}

bool xiaozhi_ai_bind_result_cb(xiaozhi_ai_result_cb_t cb)
{
    bool camera_ok = (ai_camera_init() == ESP_OK);
    if (camera_ok) {
        ai_camera_set_result_cb(cb);
    }
    ai_punch_set_result_cb(cb);
    ai_music_set_result_cb(cb);
    return camera_ok;
}

void xiaozhi_ai_report_caps(void)
{
    ai_action_report_caps();
}

static bool ai_action_line_cb(const char *line)
{
    cJSON *root = cJSON_Parse(line);
    if (root == NULL) {
        return false;
    }
    cJSON *name = cJSON_GetObjectItem(root, "name");
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *args = cJSON_GetObjectItem(root, "args");
    char *aj = cJSON_IsObject(args) ? cJSON_PrintUnformatted(args) : NULL;
    esp_err_t e = ai_action_dispatch(cJSON_IsString(name) ? name->valuestring : NULL,
                                     aj, cJSON_IsNumber(id) ? id->valueint : 0);
    if (aj != NULL) {
        cJSON_free(aj);
    }
    ESP_LOGI(TAG, "action '%s' -> %s",
             cJSON_IsString(name) ? name->valuestring : "?", esp_err_to_name(e));
    cJSON_Delete(root);
    return true;
}

static bool ai_system_cmd_cb(const char *cmd, const char *line)
{
    if (strcmp(cmd, "explain") == 0) {
        cJSON *root = cJSON_Parse(line);
        cJSON *q = root ? cJSON_GetObjectItem(root, "text") : NULL;
        esp_err_t e = ai_camera_explain_cloud(cJSON_IsString(q) ? q->valuestring : NULL);
        ESP_LOGI(TAG, "explain -> %s", esp_err_to_name(e));
        cJSON_Delete(root);
        return true;
    }
    if (strcmp(cmd, "punch") == 0) {
        ESP_LOGI(TAG, "punch -> %s", esp_err_to_name(ai_punch_trigger()));
        return true;
    }
    if (strcmp(cmd, "light") == 0) {
        cJSON *root = cJSON_Parse(line);
        cJSON *set = root ? cJSON_GetObjectItem(root, "set") : NULL;
        if (!cJSON_IsObject(set)) {
            ESP_LOGW(TAG, "light: missing 'set' object");
            cJSON_Delete(root);
            return true;
        }
        char *js = cJSON_PrintUnformatted(set);
        if (js != NULL) {
            ESP_LOGI(TAG, "light -> %s (%s)", esp_err_to_name(ai_light_set_json(js)), js);
            cJSON_free(js);
        }
        cJSON_Delete(root);
        return true;
    }
    if (strcmp(cmd, "capture") == 0) {
        ESP_LOGI(TAG, "capture -> %s", esp_err_to_name(capture_service_request()));
        return true;
    }
    return false;
}

esp_err_t xiaozhi_ai_init_actions(void)
{
    event_bus_set_action_cb(ai_action_line_cb);
    event_bus_set_system_cb(ai_system_cmd_cb);
    return ai_action_init();
}
