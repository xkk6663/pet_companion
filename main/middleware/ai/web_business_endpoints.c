/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file web_business_endpoints.c
 * @brief L4 业务层：打卡/壁纸相关的网页端点，经 web_action 注册表挂到 L2 web_server。
 *
 * 这样 web_server.c 不再 include punch_service.h / wallpaper_service.h（layer_guard G1）。
 */

#include "web_business_endpoints.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "middleware/camera/punch_service.h"
#include "middleware/media/wallpaper_service.h"
#include "middleware/net/web_action.h"
#include "middleware/net/web_server.h"

#define TAG "WEB_BIZ"
#define UPNAME_MAX 80

static bool name_safe(const char *n)
{
    if (!n || !n[0]) {
        return false;
    }
    if (n[0] == '.' || strchr(n, '/') || strchr(n, '\\') || strchr(n, ' ') || strchr(n, ':')) {
        return false;
    }
    return strstr(n, "..") == NULL;
}

/* ---------------- 打卡事件槽（原在 web_server.c，整体迁到业务层） ---------------- */
typedef struct {
    SemaphoreHandle_t mtx;
    punch_record_t    rec;
    uint32_t          gen;
} evt_slot_t;

static evt_slot_t s_evt;

static void on_punch_done(const punch_record_t *rec, void *ctx)
{
    (void)ctx;
    if (rec == NULL || s_evt.mtx == NULL) {
        return;
    }
    if (xSemaphoreTake(s_evt.mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_evt.rec = *rec;
        s_evt.gen++;
        uint32_t g = s_evt.gen;
        xSemaphoreGive(s_evt.mtx);
        ESP_LOGI(TAG, "evt gen=%u type=%s err=%s name=%s",
                 (unsigned)g, rec->clear_op ? "clear" : "punch",
                 esp_err_to_name(rec->err), rec->name);
    }
}

static esp_err_t ep_punch_last(httpd_req_t *req)
{
    web_log_req(req, "punch/last");

    char gen_s[16] = "0";
    web_query_get(req, "gen", gen_s, sizeof(gen_s));
    uint32_t client_gen = (uint32_t)strtoul(gen_s, NULL, 10);

    char body[768];
    char name_e[FACE_NAME_MAX * 2];
    char path_e[PUNCH_PATH_MAX * 2];

    xSemaphoreTake(s_evt.mtx, portMAX_DELAY);
    uint32_t cur_gen = s_evt.gen;
    int has_new = (cur_gen != client_gen);
    punch_record_t rec = s_evt.rec;
    xSemaphoreGive(s_evt.mtx);

    if (!has_new) {
        snprintf(body, sizeof(body), "{\"gen\":%u}", (unsigned)cur_gen);
    } else if (cur_gen == 0) {
        snprintf(body, sizeof(body), "{\"gen\":0,\"has\":0}");
    } else {
        web_json_esc(name_e, sizeof(name_e), rec.name);
        web_json_esc(path_e, sizeof(path_e), rec.path);
        snprintf(body, sizeof(body),
                     "{\"gen\":%u,\"has\":1,\"type\":\"%s\",\"err\":\"%s\","
                     "\"name\":\"%s\",\"person_id\":%d,\"score\":%.3f,"
                     "\"path\":\"%s\",\"time_valid\":%s,\"elapsed_ms\":%u}",
                     (unsigned)cur_gen,
                     rec.clear_op ? "clear" : "punch",
                     esp_err_to_name(rec.err),
                     name_e, rec.person_id, (double)rec.score, path_e,
                     rec.time_valid ? "true" : "false",
                     (unsigned)rec.elapsed_ms);
        ESP_LOGI(TAG, "punch/last served gen=%u %s", (unsigned)cur_gen,
                 rec.clear_op ? "clear" : rec.name);
    }
    return web_send_json(req, body);
}

static esp_err_t ep_attendance_list(httpd_req_t *req)
{
    web_log_req(req, "attendance/list");
    int64_t t0 = esp_timer_get_time();

    punch_log_t *logs = heap_caps_malloc(sizeof(punch_log_t) * PUNCH_LOG_MAX,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!logs) {
        return web_send_json(req, "{\"error\":\"no_mem\"}");
    }
    int n = punch_service_log_read(logs, PUNCH_LOG_MAX);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, "{\"rows\":[", -1);
    char line[512], name_e[FACE_NAME_MAX * 2], rel_e[PUNCH_REL_MAX * 2];
    for (int i = n - 1; i >= 0; i--) {
        web_json_esc(name_e, sizeof(name_e), logs[i].name);
        web_json_esc(rel_e, sizeof(rel_e), logs[i].rel);
        int m = snprintf(line, sizeof(line),
                         "%s{\"seq\":%d,\"person_id\":%d,\"name\":\"%s\","
                         "\"date\":\"%s\",\"time\":\"%s\",\"rel\":\"%s\","
                         "\"score\":%.3f,\"epoch_s\":%lld}",
                         (i == n - 1) ? "" : ",",
                         logs[i].seq, logs[i].person_id, name_e,
                         logs[i].date, logs[i].time, rel_e,
                         (double)logs[i].score, (long long)logs[i].epoch_s);
        if (httpd_resp_send_chunk(req, line, m) != ESP_OK) {
            heap_caps_free(logs);
            ESP_LOGW(TAG, "attendance/list send fail");
            return ESP_FAIL;
        }
    }
    heap_caps_free(logs);
    httpd_resp_send_chunk(req, "]}", -1);
    httpd_resp_send_chunk(req, NULL, 0);

    ESP_LOGI(TAG, "attendance/list %d rows in %u ms",
             n, (unsigned)((esp_timer_get_time() - t0) / 1000));
    return ESP_OK;
}

static esp_err_t ep_wallpaper_list(httpd_req_t *req)
{
    web_log_req(req, "wallpaper/list");

    char cur[80] = "";
    wallpaper_service_get_current_name(cur, sizeof(cur));
    char cur_e[160];
    web_json_esc(cur_e, sizeof(cur_e), cur);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char head[224];
    int hn = snprintf(head, sizeof(head), "{\"current\":\"%s\",\"files\":[", cur_e);
    httpd_resp_send_chunk(req, head, hn);

    char line[384], nm_e[160];
    int count = 0;
    DIR *d = opendir(WALLPAPER_POOL_DIR);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *nm = ent->d_name;
            const char *ext = strrchr(nm, '.');
            if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg"))) {
                continue;
            }
            char full[PUNCH_PATH_MAX + 160];
            snprintf(full, sizeof(full), "%s/%s", WALLPAPER_POOL_DIR, nm);
            struct stat st;
            long long size = 0;
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
                size = (long long)st.st_size;
            }
            web_json_esc(nm_e, sizeof(nm_e), nm);
            int m = snprintf(line, sizeof(line), "%s{\"name\":\"%s\",\"size\":%lld}",
                             count ? "," : "", nm_e, size);
            if (httpd_resp_send_chunk(req, line, m) != ESP_OK) {
                closedir(d);
                return ESP_FAIL;
            }
            count++;
        }
        closedir(d);
    }
    httpd_resp_send_chunk(req, "]}", -1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t ep_wallpaper_set(httpd_req_t *req)
{
    web_log_req(req, "wallpaper/set");

    char name[UPNAME_MAX] = "";
    if (web_query_get(req, "name", name, sizeof(name)) != ESP_OK || !name_safe(name)) {
        return web_send_json(req, "{\"error\":\"bad_name\"}");
    }
    const char *ext = strrchr(name, '.');
    if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg"))) {
        return web_send_json(req, "{\"error\":\"bad_ext\"}");
    }
    char full[PUNCH_PATH_MAX + UPNAME_MAX];
    snprintf(full, sizeof(full), "%s/%s", WALLPAPER_POOL_DIR, name);
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        return web_send_json(req, "{\"error\":\"not_in_pool\"}");
    }

    esp_err_t e = wallpaper_service_request_set(name);
    if (e != ESP_OK) {
        char body[96];
        snprintf(body, sizeof(body), "{\"error\":\"busy\",\"rc\":\"%s\"}",
                 esp_err_to_name(e));
        return web_send_json(req, body);
    }
    ESP_LOGI(TAG, "wallpaper set -> '%s'", name);
    return web_send_json(req, "{\"ok\":1}");
}

static bool wallpaper_upload_validator(const char *dir_tag, const char *path)
{
    if (dir_tag == NULL || strcmp(dir_tag, "wallpaper") != 0) {
        return true;
    }
    return wallpaper_service_validate_file(path) == ESP_OK;
}

esp_err_t web_business_endpoints_init(void)
{
    memset(&s_evt, 0, sizeof(s_evt));
    s_evt.mtx = xSemaphoreCreateMutex();
    if (s_evt.mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    punch_service_set_done_cb(on_punch_done, NULL);
    web_server_set_upload_validator(wallpaper_upload_validator);

    esp_err_t e = web_action_register("/api/punch/last", HTTP_GET, ep_punch_last);
    if (e != ESP_OK) return e;
    e = web_action_register("/api/attendance/list", HTTP_GET, ep_attendance_list);
    if (e != ESP_OK) return e;
    e = web_action_register("/api/wallpaper/list", HTTP_GET, ep_wallpaper_list);
    if (e != ESP_OK) return e;
    return web_action_register("/api/wallpaper/set", HTTP_POST, ep_wallpaper_set);
}
