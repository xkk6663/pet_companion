/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file event_bus.c
 * @brief 下行消息总线实现（见 event_bus.h）
 *
 * ★ 相对 URL 的处理：云端下发的 `audio.url` / `image.url` 是**相对路径**
 *   （`/static/tts_xxxx.wav`，网关文档 §5.3 明写）。esp_audio_simple_player 与
 *   esp_http_client 都只认绝对地址 ⇒ 这里统一用 ws_client_get_http_base()
 *   把 `ws://host:port` 换成 `http://host:port` 再拼，设备端零配置。
 */

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "event_bus.h"
#include "xiaozhi_service.h"
#include "ws_client.h"
#include "cloud_media_service.h"
#include "middleware/periph/safe_reboot.h"
#include "middleware/audio/audio_service.h"

static const char *TAG = "EVT";

static xiaozhi_evt_cb_t s_cb;
static event_bus_action_cb_t s_action_cb;
static event_bus_system_cb_t s_system_cb;

static char s_cmd_table[EVENT_BUS_CMD_MAX][32];
static int  s_cmd_count;

static void emit(xiaozhi_evt_id_t id, const char *text, int role, esp_err_t err)
{
    if (s_cb) {
        xiaozhi_evt_t evt = { .id = id, .text = text, .role = role, .err = err };
        s_cb(&evt);
    }
}

/* 相对路径 → 绝对 URL；已是 http(s):// 的原样返回 */
static void abs_url(const char *in, char *out, size_t out_size)
{
    if (in == NULL) {
        out[0] = '\0';
        return;
    }
    if (strncmp(in, "http://", 7) == 0 || strncmp(in, "https://", 8) == 0) {
        snprintf(out, out_size, "%s", in);
        return;
    }
    char base[96];
    ws_client_get_http_base(base, sizeof(base));
    if (base[0] == '\0') {
        snprintf(out, out_size, "%s", in);
        return;
    }
    snprintf(out, out_size, "%s%s", base, (in[0] == '/') ? "" : "/");
    size_t used = strlen(out);
    snprintf(out + used, out_size - used, "%s", in);
}

static void handle_system(cJSON *root, const char *line)
{
    cJSON *cmd = cJSON_GetObjectItem(root, "cmd");
    if (!cJSON_IsString(cmd)) {
        return;
    }
    const char *c = cmd->valuestring;

    if (strcmp(c, "reboot") == 0) {
        emit(XZ_EVT_TEXT, "Rebooting device...", 1, ESP_OK);
        vTaskDelay(pdMS_TO_TICKS(300));      /* 让气泡与日志先落 */
        safe_reboot_perform("gateway system cmd");
        return;
    }
    if (strcmp(c, "set_volume") == 0) {
        cJSON *v = cJSON_GetObjectItem(root, "value");
        int vol = cJSON_IsNumber(v) ? v->valueint : -1;
        if (vol < 0 || vol > 90) {
            ESP_LOGW(TAG, "set_volume: bad value %d", vol);
            return;
        }
        if (xiaozhi_service_set_volume(vol) != ESP_OK) {
            audio_cmd_t ac = { .id = AUDIO_CMD_SET_VOLUME, .value = vol };
            audio_service_post_cmd(&ac);
        }
        ESP_LOGI(TAG, "set_volume(%d)", vol);
        return;
    }
    if (strcmp(c, "command_table") == 0) {
        cJSON *list = cJSON_GetObjectItem(root, "list");
        if (!cJSON_IsArray(list)) {
            return;
        }
        s_cmd_count = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, list) {
            if (s_cmd_count >= EVENT_BUS_CMD_MAX) {
                break;
            }
            if (!cJSON_IsString(it) || it->valuestring == NULL) {
                continue;
            }
            snprintf(s_cmd_table[s_cmd_count], sizeof(s_cmd_table[0]), "%s",
                     it->valuestring);
            s_cmd_count++;
        }
        ESP_LOGI(TAG, "command_table: %d items", s_cmd_count);
        return;
    }
    /* 业务动作（explain / punch / light / capture）由业务层回调处理，event_bus 只做通道 */
    if (s_system_cb != NULL && s_system_cb(c, line)) {
        return;
    }
    ESP_LOGI(TAG, "system cmd '%s' ignored (v1)", c);
}

void event_bus_on_line(const char *line)
{
    if (line == NULL || line[0] != '{') {
        return;
    }
    cJSON *root = cJSON_Parse(line);
    if (root == NULL) {
        ESP_LOGW(TAG, "bad json: %.80s", line);
        return;
    }

    cJSON *type = cJSON_GetObjectItem(root, "type");
    const char *t = cJSON_IsString(type) ? type->valuestring : NULL;

    if (t == NULL) {
        cJSON_Delete(root);
        return;
    }

    /* ★ 每条下行都留一行类型日志：F-S9-A 那次排查里，设备"连上了、也发出去了、
     *   但零下行日志"，靠这条才能一眼分清是"没收到"还是"收到没处理"。
     *   只打 type，不打全文（音频/图片 URL 很长，全文会刷屏）。 */
    ESP_LOGI(TAG, "rx <- %s", t);

    if (strcmp(t, "text") == 0) {
        cJSON *txt = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(txt) && txt->valuestring[0]) {
            /* role: 0 = 用户（网关回显的 ASR 结果），1/缺省 = 大肥鱼。
             * ★ 以前写死 role=1 ⇒ 用户说的那句永远不显示，答非所问时
             *   没法判断是 ASR 错了还是模型跑偏（S9 P0 补）。 */
            cJSON *rj = cJSON_GetObjectItem(root, "role");
            int role = cJSON_IsNumber(rj) ? rj->valueint : 1;
            /* ★ 必须打日志：这条链路"云端→WS→总线→UI 队列"任何一环断掉，
             *   现象都一样（屏幕上没反应）。没有日志就只能靠猜，而 UI 在
             *   splash/其它页时队列会被丢弃，日志是唯一的"到过这里"证据。 */
            ESP_LOGI(TAG, "text <- %.96s", txt->valuestring);
            emit(XZ_EVT_TEXT, txt->valuestring, role, ESP_OK);
        }
    } else if (strcmp(t, "emotion") == 0) {
        cJSON *name = cJSON_GetObjectItem(root, "name");
        if (cJSON_IsString(name)) {
            ESP_LOGI(TAG, "emotion <- %s", name->valuestring);
            emit(XZ_EVT_EMOJI, name->valuestring, 0, ESP_OK);
        }
    } else if (strcmp(t, "audio") == 0) {
        cJSON *url = cJSON_GetObjectItem(root, "url");
        if (cJSON_IsString(url) && url->valuestring[0]) {
            char abs[256];
            abs_url(url->valuestring, abs, sizeof(abs));
            cJSON *dur = cJSON_GetObjectItem(root, "duration_ms");
            /* ★ 2026-11-11 §40：网关把"这一句的原文"塞进 audio 帧一起下发。
             *   设备不让它立刻显示，而是**跟着这条 TTS 排队**，等它真正起播
             *   时才抛 XZ_EVT_TEXT ⇒ 一句一个气泡，文字和声音对齐。
             *   没有这个字段时行为与旧版完全一致（text=NULL）。 */
            cJSON *tx = cJSON_GetObjectItem(root, "text");
            const char *sent = cJSON_IsString(tx) ? tx->valuestring : NULL;
            ESP_LOGI(TAG, "audio <- %s (%d ms) %s", abs,
                     cJSON_IsNumber(dur) ? dur->valueint : 0,
                     (sent != NULL) ? "with text" : "");
            esp_err_t err = xiaozhi_service_cloud_audio_play_ex(abs, sent);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "audio play rejected: %s", esp_err_to_name(err));
            }
        }
    } else if (strcmp(t, "image") == 0) {
        cJSON *url = cJSON_GetObjectItem(root, "url");
        cJSON *cap = cJSON_GetObjectItem(root, "caption");
        if (cJSON_IsString(url) && url->valuestring[0]) {
            char abs[256];
            abs_url(url->valuestring, abs, sizeof(abs));
            cloud_media_service_fetch(abs, cJSON_IsString(cap) ? cap->valuestring : "");
        }
    } else if (strcmp(t, "action") == 0) {
        /* 反向工具 relay：服务层只做路由，动作分派在业务层回调里（入队，不阻塞收包任务） */
        if (s_action_cb == NULL || !s_action_cb(line)) {
            ESP_LOGW(TAG, "action relay not handled (business hooks not ready)");
        }
    } else if (strcmp(t, "system") == 0) {
        handle_system(root, line);
    } else if (strcmp(t, "error") == 0) {
        cJSON *code = cJSON_GetObjectItem(root, "code");
        cJSON *msg = cJSON_GetObjectItem(root, "message");
        char body[128];
        snprintf(body, sizeof(body), "%s: %s",
                 cJSON_IsString(code) ? code->valuestring : "error",
                 cJSON_IsString(msg) ? msg->valuestring : "failed");
        ESP_LOGW(TAG, "gateway error %s", body);
        emit(XZ_EVT_ERROR, body, 0, ESP_FAIL);
    } else {
        ESP_LOGI(TAG, "type '%s' ignored", t);
    }

    cJSON_Delete(root);
}

void event_bus_init(void)
{
    s_cmd_count = 0;
    memset(s_cmd_table, 0, sizeof(s_cmd_table));
}

void event_bus_set_evt_cb(xiaozhi_evt_cb_t cb)
{
    s_cb = cb;
}

void event_bus_set_action_cb(event_bus_action_cb_t cb)
{
    s_action_cb = cb;
}

void event_bus_set_system_cb(event_bus_system_cb_t cb)
{
    s_system_cb = cb;
}

const char *event_bus_command_at(int idx)
{
    if (idx < 0 || idx >= s_cmd_count) {
        return NULL;
    }
    return s_cmd_table[idx];
}

const char *event_bus_command_table(void)
{
    static char joined[EVENT_BUS_CMD_MAX * 34];
    joined[0] = '\0';
    size_t o = 0;
    for (int i = 0; i < s_cmd_count; i++) {
        int n = snprintf(joined + o, sizeof(joined) - o, "%s%s",
                         i ? " · " : "", s_cmd_table[i]);
        if (n <= 0 || (size_t)n >= sizeof(joined) - o) {
            break;
        }
        o += (size_t)n;
    }
    return joined;
}
