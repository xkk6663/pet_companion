/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "miniapp_catalog.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "catalog_ca.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/task_ext.h"

#include "miniapp_store.h"
#include "miniapp_icon.h"
#include "middleware/net/wifi_manager.h"

static const char *TAG = "MI_CAT";

#define CAT_URL        "https://skills-lab.esp-claw.com/raw/apps-data.json"
#define CAT_BASE       "https://skills-lab.esp-claw.com/raw/apps"
#define CAT_MAX_FILES  160
#define CAT_REL_MAX    96
#define CAT_RETRY      3

/* 目录条目 / 安装文件表都放 PSRAM：内部 DRAM 在 wifi 初始化前只剩 ~30KB，
 * 19KB 的静态表会直接把 esp_wifi_init 打挂（实测 bootloop）。 */
static mi_cat_item_t *s_items;
static int s_count;
static volatile mi_cat_state_t s_state = MI_CAT_IDLE;
static volatile uint32_t s_gen;
static char s_msg[96];
static char s_root[40];
static SemaphoreHandle_t s_cat_mtx;
static volatile bool s_cancel;

static volatile int s_prog_done, s_prog_total;
static char s_prog_file[CAT_REL_MAX];

static char s_cmd_id[MI_CAT_ID_MAX];
static char (*s_rels)[CAT_REL_MAX];   /* PSRAM：160×96 文件表 */
static volatile int s_cmd;          /* 0 none, 1 refresh, 2 install */
static TaskHandle_t s_task;
/* ★ 2026-12-10：目录扫描任务永久单例、栈必须内部（会读 littlefs/写 .catalog.json），
 *   改 .bss 静态栈，避免和 Page_Main 抢同一段连续堆。 */
TASK_INT_STATIC(s_cat, 5120);
static SemaphoreHandle_t s_cmd_sem;

/* ---------------- 路径 ---------------- */

static bool dir_ok(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void root_pick(void)
{
    snprintf(s_root, sizeof(s_root), "%s", dir_ok("/sdcard") ? "/sdcard/apps" : "/littlefs/apps");
}

const char *mi_catalog_root(void)
{
    if (s_root[0] == '\0') {
        root_pick();
    }
    return s_root;
}

bool mi_catalog_app_dir(const char *id, char *out, size_t cap)
{
    char p[160];
    snprintf(p, sizeof(p), "/sdcard/apps/%s", id);
    if (dir_ok(p)) { snprintf(out, cap, "%s", p); return true; }
    snprintf(p, sizeof(p), "/littlefs/apps/%s", id);
    if (dir_ok(p)) { snprintf(out, cap, "%s", p); return true; }
    return false;
}

bool mi_catalog_is_installed(const char *id)
{
    char d[160], f[200];
    if (!mi_catalog_app_dir(id, d, sizeof(d))) {
        return false;
    }
    snprintf(f, sizeof(f), "%s/launcher.json", d);
    struct stat st;
    return stat(f, &st) == 0;
}

static bool ensure_dir(const char *path)
{
    char tmp[200];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    return mkdir(tmp, 0777) == 0 || dir_ok(tmp);
}

static bool rm_rf(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return true;
    }
    if (!S_ISDIR(st.st_mode)) {
        return remove(path) == 0;
    }
    DIR *d = opendir(path);
    if (d == NULL) {
        return false;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char sub[400];
        snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        rm_rf(sub);
    }
    closedir(d);
    return rmdir(path) == 0;
}

static void rm_parts(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char sub[400];
        snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        size_t nl = strlen(de->d_name);
        if (nl > 5 && strcmp(de->d_name + nl - 5, ".part") == 0) {
            remove(sub);
            continue;
        }
        rm_parts(sub);
    }
    closedir(d);
}

/* ---------------- HTTP ---------------- */

static bool http_download(const char *url, const char *dest)
{
    char tmp[420];
    snprintf(tmp, sizeof(tmp), "%s.part", dest);

    for (int attempt = 0; attempt < CAT_RETRY; attempt++) {
        if (s_cancel) {
            return false;
        }
        FILE *f = fopen(tmp, "wb");
        if (f == NULL) {
            return false;
        }
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = 30000,
            .buffer_size = 4096,
            /* 商店只跟 skills-lab.esp-claw.com 说话：用内置的服务器证书链做锚，
             * 不走全局 bundle（实测 bundle 匹配不上 GTS 链，见 catalog_ca.h）。 */
            .cert_pem = CATALOG_CA_PEM,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&cfg);
        bool ok = false;
        if (cli != NULL) {
            if (esp_http_client_open(cli, 0) == ESP_OK) {
                esp_http_client_fetch_headers(cli);
                if (esp_http_client_get_status_code(cli) == 200) {
                    char chunk[2048];
                    bool wfail = false;
                    while (!esp_http_client_is_complete_data_received(cli)) {
                        int n = esp_http_client_read(cli, chunk, sizeof(chunk));
                        if (n <= 0) {
                            break;
                        }
                        if (fwrite(chunk, 1, (size_t)n, f) != (size_t)n) {
                            wfail = true;
                            break;
                        }
                    }
                    ok = !wfail && esp_http_client_is_complete_data_received(cli);
                }
            }
            esp_http_client_close(cli);
            esp_http_client_cleanup(cli);
        }
        fclose(f);
        if (ok) {
            remove(dest);
            if (rename(tmp, dest) == 0) {
                return true;
            }
        }
        remove(tmp);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return false;
}

/** 阻塞读整个 URL 到 PSRAM（目录 JSON 27KB 级）。 */
static uint8_t *http_get_mem(const char *url, int *out_len)
{
    *out_len = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .cert_pem = CATALOG_CA_PEM,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return NULL;
    }
    uint8_t *buf = NULL;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int len = esp_http_client_fetch_headers(cli);
        if (esp_http_client_get_status_code(cli) == 200 && len > 0 && len < 256 * 1024) {
            buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            int got = 0;
            if (buf != NULL) {
                while (got < len) {
                    int n = esp_http_client_read(cli, (char *)buf + got, len - got);
                    if (n <= 0) {
                        break;
                    }
                    got += n;
                }
                if (got == len) {
                    *out_len = got;
                } else {
                    heap_caps_free(buf);
                    buf = NULL;
                }
            }
        }
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return buf;
}

/* ---------------- 目录解析 ---------------- */

static void copy_cstr(char *dst, size_t cap, const char *src)
{
    if (src == NULL) {
        src = "";
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool needs_imu(const cJSON *item)
{
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(item, "metadata");
    const cJSON *per = cJSON_GetObjectItemCaseSensitive(meta, "peripherals");
    if (!cJSON_IsArray(per)) {
        return false;
    }
    for (const cJSON *p = per->child; p != NULL; p = p->next) {
        if (cJSON_IsString(p) && p->valuestring != NULL && strcmp(p->valuestring, "imu") == 0) {
            return true;
        }
    }
    return false;
}

static int parse_catalog(const uint8_t *json, int len)
{
    if (s_items == NULL) {
        return -1;
    }
    cJSON *root = cJSON_ParseWithLength((const char *)json, (size_t)len);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return -1;
    }
    int n = 0;
    for (const cJSON *it = root->child; it != NULL && n < MI_CAT_MAX; it = it->next) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (!cJSON_IsString(id) || id->valuestring == NULL) {
            continue;
        }
        mi_cat_item_t *t = &s_items[n];
        memset(t, 0, sizeof(*t));
        copy_cstr(t->id, sizeof(t->id), id->valuestring);
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(it, "title");
        copy_cstr(t->title, sizeof(t->title),
                  cJSON_IsString(title) ? title->valuestring : id->valuestring);
        const cJSON *desc = cJSON_GetObjectItemCaseSensitive(it, "description");
        copy_cstr(t->desc, sizeof(t->desc), cJSON_IsString(desc) ? desc->valuestring : "");
        const cJSON *icon = cJSON_GetObjectItemCaseSensitive(it, "icon");
        copy_cstr(t->icon, sizeof(t->icon), cJSON_IsString(icon) ? icon->valuestring : "");
        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(it, "totalSize");
        t->size = cJSON_IsNumber(sz) ? sz->valueint : 0;
        const cJSON *fe = cJSON_GetObjectItemCaseSensitive(it, "featured");
        t->featured = cJSON_IsTrue(fe);
        t->needs_imu = needs_imu(it);
        n++;
    }
    cJSON_Delete(root);
    return n;
}

static char *catalog_cache_path(void)
{
    static char p[64];
    snprintf(p, sizeof(p), "%s/.catalog.json", mi_catalog_root());
    return p;
}

static void load_cache(void)
{
    char *path = catalog_cache_path();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        return;
    }
    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf != NULL && fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
        int n = parse_catalog(buf, (int)sz);
        if (n >= 0) {
            s_count = n;
            s_gen++;
        }
    }
    if (buf != NULL) {
        heap_caps_free(buf);
    }
    fclose(f);
}

/* ---------------- 安装 ---------------- */

static bool fetch_file_list(const char *id, char rels[][CAT_REL_MAX], int *count, int max)
{
    *count = 0;
    FILE *f = fopen(catalog_cache_path(), "rb");
    if (f == NULL) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        return false;
    }
    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool ok = false;
    if (buf != NULL && fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
        cJSON *root = cJSON_ParseWithLength((const char *)buf, (size_t)sz);
        if (cJSON_IsArray(root)) {
            for (const cJSON *it = root->child; it != NULL; it = it->next) {
                const cJSON *jid = cJSON_GetObjectItemCaseSensitive(it, "id");
                if (!cJSON_IsString(jid) || strcmp(jid->valuestring, id) != 0) {
                    continue;
                }
                const cJSON *files = cJSON_GetObjectItemCaseSensitive(it, "files");
                if (cJSON_IsArray(files)) {
                    for (const cJSON *rel = files->child; rel != NULL && *count < max; rel = rel->next) {
                        if (cJSON_IsString(rel) && rel->valuestring != NULL &&
                            strstr(rel->valuestring, "..") == NULL) {
                            copy_cstr(rels[*count], CAT_REL_MAX, rel->valuestring);
                            (*count)++;
                        }
                    }
                }
                ok = (*count > 0);
                break;
            }
        }
        cJSON_Delete(root);
    }
    if (buf != NULL) {
        heap_caps_free(buf);
    }
    fclose(f);
    return ok;
}

static void set_state(mi_cat_state_t st, const char *msg)
{
    s_state = st;
    if (msg != NULL) {
        copy_cstr(s_msg, sizeof(s_msg), msg);
    }
}

/* 图标必须是"后台预取 + UI 只读"的模式：
 * 商店页 rebuild() 在 LVGL 任务里跑，mi_icon_get() 只查本地缓存，绝不联网；
 * 这里在 mi_cat 任务里把缺的图标一个个拉下来（第 3 步才走 https），拉完
 * 再 +gen，商店页下一拍 tick 自动重建，图标换成真的。 */
static void prefetch_icons(void)
{
    for (int i = 0; i < s_count; i++) {
        const mi_cat_item_t *it = mi_catalog_at(i);
        if (it == NULL || it->id[0] == '\0') {
            continue;
        }
        mi_icon_prefetch(it->id, it->icon);
    }
}

static void do_refresh(void)
{
    /* 开机 8 s 时 WiFi 还没连上，直接拉会 sock<0 并就此停在 ERROR，
     * 商店永远空。没有网络就退回 IDLE，让页面 timer 联网后重试。 */
    if (!wifi_manager_is_connected()) {
        set_state(MI_CAT_IDLE, "等待网络…");
        return;
    }
    set_state(MI_CAT_REFRESHING, "刷新目录…");
    int len = 0;
    uint8_t *json = http_get_mem(CAT_URL, &len);
    if (json == NULL) {
        set_state(MI_CAT_ERROR, "目录下载失败");
        return;
    }
    int n = parse_catalog(json, len);
    if (n < 0) {
        heap_caps_free(json);
        set_state(MI_CAT_ERROR, "目录解析失败");
        return;
    }
    char *path = catalog_cache_path();
    ensure_dir(mi_catalog_root());
    FILE *f = fopen(path, "wb");
    if (f != NULL) {
        fwrite(json, 1, (size_t)len, f);
        fclose(f);
    }
    heap_caps_free(json);
    s_count = n;
    s_gen++;
    set_state(MI_CAT_IDLE, "目录已更新");
    /* 目录先立即可用（占位图标），icon 在后台补齐后再 +gen 触发一次重建 */
    prefetch_icons();
    s_gen++;
}

static void do_install(const char *id)
{
    char (*rels)[CAT_REL_MAX] = s_rels;
    if (rels == NULL) {
        set_state(MI_CAT_ERROR, "内存不足");
        return;
    }
    int total = 0;
    if (!fetch_file_list(id, rels, &total, CAT_MAX_FILES) || total == 0) {
        set_state(MI_CAT_ERROR, "清单缺失：先刷新目录");
        return;
    }
    s_prog_done = 0;
    s_prog_total = total;
    set_state(MI_CAT_INSTALLING, "安装中…");

    ensure_dir(mi_catalog_root());
    char stage[200];
    snprintf(stage, sizeof(stage), "%s/.staging/%s", mi_catalog_root(), id);
    /* 续装：只清掉上次断在半路 .part，已完成的文件保留（文件级续传） */
    ensure_dir(stage);
    rm_parts(stage);

    int done = 0;
    for (int i = 0; i < total && !s_cancel; i++) {
        copy_cstr(s_prog_file, sizeof(s_prog_file), rels[i]);
        char dst[400];
        snprintf(dst, sizeof(dst), "%.180s/%.90s", stage, rels[i]);
        {
            char parent[400];
            snprintf(parent, sizeof(parent), "%s", dst);
            char *slash = strrchr(parent, '/');
            if (slash != NULL) {
                *slash = '\0';
                ensure_dir(parent);
            }
        }
        struct stat st;
        if (stat(dst, &st) == 0 && st.st_size > 0) {
            done++;
            s_prog_done = done;
            continue;                          /* 断点续装 */
        }
        char url[400];
        snprintf(url, sizeof(url), "%s/%.60s/%.90s", CAT_BASE, id, rels[i]);
        if (!http_download(url, dst)) {
            char m[80];
            snprintf(m, sizeof(m), "下载失败：%s", rels[i]);
            set_state(MI_CAT_ERROR, m);
            return;
        }
        done++;
        s_prog_done = done;
    }
    if (s_cancel) {
        set_state(MI_CAT_IDLE, "已取消");
        return;
    }
    if (done != total) {
        set_state(MI_CAT_ERROR, "文件不完整");
        return;
    }

    /* 原子切换：旧 → .old，新 → 正式目录 */
    char final_dir[160], old_dir[170];
    snprintf(final_dir, sizeof(final_dir), "%s/%s", mi_catalog_root(), id);
    snprintf(old_dir, sizeof(old_dir), "%s/.old/%s", mi_catalog_root(), id);
    rm_rf(old_dir);
    ensure_dir("/sdcard/apps/.old");
    ensure_dir("/littlefs/apps/.old");
    {
        char oldroot[160];
        snprintf(oldroot, sizeof(oldroot), "%s/.old", mi_catalog_root());
        ensure_dir(oldroot);
    }
    if (dir_ok(final_dir)) {
        rename(final_dir, old_dir);
    }
    if (rename(stage, final_dir) != 0) {
        set_state(MI_CAT_ERROR, "落盘失败（磁盘满？）");
        return;
    }
    rm_rf(old_dir);
    mi_store_notify_changed();
    set_state(MI_CAT_IDLE, "安装完成");
    ESP_LOGI(TAG, "installed %s (%d files)", id, total);
}

/* ---------------- worker ---------------- */

static void cat_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_cmd_sem, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        int cmd = s_cmd;
        s_cmd = 0;
        s_cancel = false;
        if (cmd == 1) {
            do_refresh();
        } else if (cmd == 2) {
            do_install(s_cmd_id);
        }
    }
}

static bool kick(int cmd, const char *id)
{
    if (s_cat_mtx == NULL) {
        s_cat_mtx = xSemaphoreCreateMutex();
    }
    if (s_state == MI_CAT_REFRESHING || s_state == MI_CAT_INSTALLING) {
        return false;
    }
    if (s_cmd_sem == NULL) {
        s_cmd_sem = xSemaphoreCreateBinary();
    }
    s_cmd = cmd;
    if (id != NULL) {
        copy_cstr(s_cmd_id, sizeof(s_cmd_id), id);
    }
    if (s_task == NULL) {
        s_task = task_int_create_static(cat_task, "mi_cat", 5120, NULL, 4, tskNO_AFFINITY,
                                        &s_cat_tcb, s_cat_stack);
        if (s_task == NULL) {
            return false;
        }
    }
    s_state = (cmd == 1) ? MI_CAT_REFRESHING : MI_CAT_INSTALLING;
    xSemaphoreGive(s_cmd_sem);
    return true;
}

bool mi_catalog_refresh_async(void) { return kick(1, NULL); }
bool mi_catalog_install_async(const char *id) { return kick(2, id); }

bool mi_catalog_busy(void)
{
    return s_state == MI_CAT_REFRESHING || s_state == MI_CAT_INSTALLING;
}

void mi_catalog_cancel(void) { s_cancel = true; }

void mi_catalog_progress(int *done, int *total, const char **cur_file)
{
    if (done) { *done = s_prog_done; }
    if (total) { *total = s_prog_total; }
    if (cur_file) { *cur_file = s_prog_file; }
}

mi_cat_state_t mi_catalog_state(void) { return s_state; }
const char *mi_catalog_message(void) { return s_msg; }
uint32_t mi_catalog_gen(void) { return s_gen; }
int mi_catalog_count(void) { return s_count; }
const mi_cat_item_t *mi_catalog_at(int idx)
{
    return (idx >= 0 && idx < s_count) ? &s_items[idx] : NULL;
}
const mi_cat_item_t *mi_catalog_find(const char *id)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_items[i].id, id) == 0) {
            return &s_items[i];
        }
    }
    return NULL;
}

bool mi_catalog_remove(const char *id)
{
    char d[160];
    snprintf(d, sizeof(d), "/sdcard/apps/%s", id);
    rm_rf(d);
    snprintf(d, sizeof(d), "/littlefs/apps/%s", id);
    rm_rf(d);
    mi_store_notify_changed();
    return true;
}

bool mi_catalog_init(void)
{
    if (s_cat_mtx == NULL) {
        s_cat_mtx = xSemaphoreCreateMutex();
    }
    if (s_items == NULL) {
        s_items = heap_caps_malloc(sizeof(mi_cat_item_t) * MI_CAT_MAX,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_rels == NULL) {
        s_rels = heap_caps_malloc((size_t)CAT_MAX_FILES * CAT_REL_MAX,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    root_pick();
    load_cache();
    ESP_LOGI(TAG, "catalog init: %d cached, root=%s, items=%s, files=%s",
             s_count, s_root, s_items ? "psram" : "none", s_rels ? "psram" : "none");
    return s_items != NULL;
}
