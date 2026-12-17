/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_store.c
 * @brief Lua 小应用仓库：ESP-Claw 官方 App 包格式（launcher.json + scripts/ + assets/）
 *
 * 关键设计（对照官方 app-package-spec.md / app_registry.c）：
 *   · 清单文件名 launcher.json，schema_version 必须为 1，id 必须等于目录名；
 *   · entry 必须是包内相对 .lua 且文件存在；
 *   · 未知字段忽略（我们在写清单时保留 version/builtin/requires/catalog 扩展）；
 *   · 发布顺序：先写支撑文件，最后写 launcher.json（staging 内 commit 前会复检）；
 *   · SYSTEM(ROM) / DATA 双根，同 id 时 DATA 覆盖 ROM，删除只允许 DATA。
 *
 * 线程纪律：只做文件 I/O；大缓冲一律 PSRAM；本文件不开 LVGL、不跑 Lua。
 */

#include "miniapp_store.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#define TAG "MI_STORE"

static bool commit_root(const char *id, const char *root, char *err, size_t errcap);
static void sd_backup_pkg(const char *id);
static void staging_dir(const char *id, char *out, size_t cap);

/* ============================================================
 *  小工具
 * ============================================================ */

static void path_app(const char *root, const char *id, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", root, id);
}

static void path_rel(const char *root, const char *id, const char *rel, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s/%s", root, id, rel);
}

static void *psram_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
    }
    return p;
}

/** 官方 id 规则：1..63，[A-Za-z0-9_-]。目录名必须能直接当路径段。 */
static bool id_ok(const char *id)
{
    if (id == NULL || id[0] == '\0' || strlen(id) >= MI_APP_ID_MAX) {
        return false;
    }
    for (const char *p = id; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

/** 包内相对路径：非空、相对、无 `..`、无反斜杠、无控制字符、段数 ≤4。 */
static bool rel_ok(const char *rel)
{
    if (rel == NULL || rel[0] == '\0' || rel[0] == '/' || strlen(rel) >= MI_APP_PATH_MAX) {
        return false;
    }
    if (strstr(rel, "..") != NULL || strchr(rel, '\\') != NULL || strstr(rel, "//") != NULL) {
        return false;
    }
    int segs = 1;
    for (const char *p = rel; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20) {
            return false;
        }
        if (c == '/') {
            if (p[1] == '\0' || p[1] == '/') {
                return false;
            }
            if (++segs > 4) {
                return false;
            }
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

/** 建目录（逐级）。 */
static bool mkdir_p(const char *path)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0 || len >= sizeof(tmp)) {
        return false;
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
                *p = '/';
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    return (int)st.st_size;
}

/** 去掉 UTF-8 BOM 与尾部换行（内置应用 EMBED 会多一个 '\0'）。 */
static void trim_source(const uint8_t **src, int *len)
{
    if (*len >= 3 && (*src)[0] == 0xEF && (*src)[1] == 0xBB && (*src)[2] == 0xBF) {
        *src += 3;
        *len -= 3;
    }
    while (*len > 0) {
        uint8_t c = (*src)[*len - 1];
        if (c == '\0' || c == '\n' || c == '\r') {
            (*len)--;
        } else {
            break;
        }
    }
}

/** JSON 字符串转义（够用于 name/description：只处理 " \ 和 <0x20）。 */
static void json_escape(const char *in, char *out, size_t cap)
{
    size_t used = 0;
    if (cap == 0) {
        return;
    }
    for (const char *p = in; *p && used + 2 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[used++] = '\\';
            out[used++] = (char)c;
        } else if (c < 0x20) {
            out[used++] = ' ';
        } else {
            out[used++] = (char)c;
        }
    }
    out[used] = '\0';
}

/* ============================================================
 *  目录操作
 * ============================================================ */

static bool remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        return errno == ENOENT;
    }
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[256];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (is_dir(child)) {
            if (!remove_tree(child)) {
                ok = false;
            }
        } else if (unlink(child) != 0) {
            ok = false;
        }
    }
    closedir(d);
    if (rmdir(path) != 0 && errno != ENOENT) {
        ok = false;
    }
    return ok;
}

/** 流式复制文件（4 KB PSRAM 缓冲，避免栈爆）。 */
static bool copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (in == NULL) {
        return false;
    }
    FILE *out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return false;
    }
    uint8_t *buf = psram_alloc(4096);
    if (buf == NULL) {
        fclose(in);
        fclose(out);
        return false;
    }
    bool ok = true;
    while (true) {
        size_t n = fread(buf, 1, 4096, in);
        if (n > 0 && fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
        if (n < 4096) {
            if (ferror(in)) {
                ok = false;
            }
            break;
        }
    }
    heap_caps_free(buf);
    fclose(in);
    fclose(out);
    if (!ok) {
        unlink(dst);
    }
    return ok;
}

/** 递归复制目录（目标目录须不存在或为空）。 */
static bool copy_tree(const char *src, const char *dst)
{
    if (!mkdir_p(dst)) {
        return false;
    }
    DIR *d = opendir(src);
    if (d == NULL) {
        return false;
    }
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char s[256], t[256];
        snprintf(s, sizeof(s), "%s/%s", src, de->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, de->d_name);
        if (is_dir(s)) {
            if (!copy_tree(s, t)) {
                ok = false;
            }
        } else if (!copy_file(s, t)) {
            ok = false;
        }
    }
    closedir(d);
    return ok;
}

/** 目录总字节数。 */
static int dir_bytes(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        return -1;
    }
    int total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[256];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (is_dir(child)) {
            int sub = dir_bytes(child);
            if (sub > 0) {
                total += sub;
            }
        } else {
            int sz = file_size(child);
            if (sz > 0) {
                total += sz;
            }
        }
    }
    closedir(d);
    return total;
}

/* ============================================================
 *  清单解析
 * ============================================================ */

static bool read_manifest_text(const char *dir, char **out)
{
    *out = NULL;
    char path[256];
    snprintf(path, sizeof(path), "%s/launcher.json", dir);
    int sz = file_size(path);
    if (sz < 0 || sz > MI_APP_MANIFEST_MAX) {
        return false;
    }
    char *buf = psram_alloc((size_t)sz + 1);
    if (buf == NULL) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        heap_caps_free(buf);
        return false;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        heap_caps_free(buf);
        return false;
    }
    buf[sz] = '\0';
    *out = buf;
    return true;
}

/**
 * 解析 launcher.json（官方规则 + 我们的扩展）。
 * @param want_id 目录名（必须与清单 id 一致）
 */
static bool parse_manifest(const char *dir, const char *want_id, mi_app_info_t *out,
                           char *args_json, size_t args_cap, int max_entry,
                           char *err, size_t err_cap)
{
    char *text = NULL;
    if (!read_manifest_text(dir, &text)) {
        if (err) snprintf(err, err_cap, "manifest_missing");
        return false;
    }
    cJSON *root = cJSON_Parse(text);
    heap_caps_free(text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        if (err) snprintf(err, err_cap, "manifest_invalid");
        return false;
    }

    cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    cJSON *entry = cJSON_GetObjectItemCaseSensitive(root, "entry");
    cJSON *icon = cJSON_GetObjectItemCaseSensitive(root, "icon");
    cJSON *dname = cJSON_GetObjectItemCaseSensitive(root, "display_name");
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    cJSON *args = cJSON_GetObjectItemCaseSensitive(root, "args");
    cJSON *order = cJSON_GetObjectItemCaseSensitive(root, "order");
    cJSON *visible = cJSON_GetObjectItemCaseSensitive(root, "visible");
    cJSON *reqs = cJSON_GetObjectItemCaseSensitive(root, "requires");

    bool ok = cJSON_IsNumber(schema) && schema->valueint == 1 &&
              cJSON_IsString(id) && id->valuestring != NULL &&
              id_ok(id->valuestring) && strcmp(id->valuestring, want_id) == 0 &&
              cJSON_IsString(entry) && entry->valuestring != NULL &&
              rel_ok(entry->valuestring) &&
              strcmp(entry->valuestring + strlen(entry->valuestring) - 4, ".lua") == 0;
    if (ok && dname != NULL) {
        ok = cJSON_IsString(dname) && dname->valuestring != NULL && dname->valuestring[0] != '\0';
    }
    if (ok && args != NULL) {
        ok = cJSON_IsObject(args);
    }
    if (ok && order != NULL) {
        ok = cJSON_IsNumber(order);
    }
    if (ok && visible != NULL) {
        ok = cJSON_IsBool(visible);
    }
    if (!ok) {
        cJSON_Delete(root);
        if (err) snprintf(err, err_cap, "manifest_field");
        return false;
    }

    memset(out, 0, sizeof(*out));
    snprintf(out->id, sizeof(out->id), "%s", id->valuestring);
    snprintf(out->entry, sizeof(out->entry), "%s", entry->valuestring);
    snprintf(out->name, sizeof(out->name), "%s",
             (dname != NULL && dname->valuestring) ? dname->valuestring : id->valuestring);
    snprintf(out->version, sizeof(out->version), "%s",
             (ver != NULL && cJSON_IsString(ver) && ver->valuestring) ? ver->valuestring : "1");
    out->order = (order != NULL) ? order->valueint : 0;
    out->visible = (visible != NULL) ? cJSON_IsTrue(visible) : true;

    /* requires 数组 → 逗号串（未知类型忽略，不为此拒包，与官方"未知字段忽略"一致） */
    if (reqs != NULL && cJSON_IsArray(reqs)) {
        int pos = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, reqs) {
            if (!cJSON_IsString(it) || it->valuestring == NULL || it->valuestring[0] == '\0') {
                continue;
            }
            int n = (int)strlen(it->valuestring);
            int need = n + (pos > 0 ? 1 : 0);
            if (pos + need >= (int)sizeof(out->requires)) {
                break;
            }
            if (pos > 0) {
                out->requires[pos++] = ',';
            }
            memcpy(out->requires + pos, it->valuestring, (size_t)n);
            pos += n;
            out->requires[pos] = '\0';
        }
    }

    if (icon != NULL && cJSON_IsString(icon) && icon->valuestring != NULL &&
        rel_ok(icon->valuestring)) {
        char ipath[256];
        snprintf(ipath, sizeof(ipath), "%s/%s", dir, icon->valuestring);
        if (is_file(ipath)) {
            snprintf(out->icon, sizeof(out->icon), "%s", icon->valuestring);
        } else {
            ESP_LOGW(TAG, "icon missing, fallback: %s", ipath);
        }
    }
    if (args_json != NULL && args_cap > 0) {
        if (args != NULL) {
            char *s = cJSON_PrintUnformatted(args);
            snprintf(args_json, args_cap, "%s", s != NULL ? s : "{}");
            if (s != NULL) {
                cJSON_free(s);
            }
        } else {
            snprintf(args_json, args_cap, "{}");
        }
    }

    char epath[256];
    snprintf(epath, sizeof(epath), "%s/%s", dir, entry->valuestring);
    if (!is_file(epath)) {
        cJSON_Delete(root);
        if (err) snprintf(err, err_cap, "entry_missing");
        return false;
    }
    out->size = file_size(epath);
    if (max_entry <= 0) {
        max_entry = MI_APP_MAX_BYTES;
    }
    if (out->size <= 0 || out->size > max_entry) {
        cJSON_Delete(root);
        if (err) snprintf(err, err_cap, "entry_bad_size");
        return false;
    }

    cJSON_Delete(root);
    return true;
}

/* ============================================================
 *  扫描
 * ============================================================ */

static bool id_in_list(const mi_app_info_t *list, int n, const char *id)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].id, id) == 0) {
            return true;
        }
    }
    return false;
}

static int scan_root(const char *root, bool builtin, bool on_sd, mi_app_info_t *out, int max, int n)
{
    if (!is_dir(root)) {
        return n;
    }
    DIR *d = opendir(root);
    if (d == NULL) {
        return n;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] == '.' || !id_ok(de->d_name)) {
            continue;
        }
        char dir[256];
        path_app(root, de->d_name, dir, sizeof(dir));
        if (!is_dir(dir)) {
            continue;
        }
        if (id_in_list(out, n, de->d_name)) {
            continue;                       /* 前面的根优先（DATA 覆盖 SD/ROM） */
        }
        mi_app_info_t info;
        char err[24] = {0};
        int max_entry = on_sd ? MI_SD_MAX_BYTES : MI_APP_MAX_BYTES;
        if (!parse_manifest(dir, de->d_name, &info, NULL, 0, max_entry, err, sizeof(err))) {
            ESP_LOGW(TAG, "skip %s/%s: %s", root, de->d_name, err);
            continue;
        }
        info.builtin = builtin;
        info.legacy = false;
        info.on_sd = on_sd;
        out[n++] = info;
    }
    closedir(d);
    return n;
}

/** legacy：<dir>/app.lua（M2）与 <id>.lua（M1 平铺）。 */
static int scan_legacy(mi_app_info_t *out, int max, int n)
{
    const char *root = MI_STORE_LEGACY_ROOT;
    if (!is_dir(root)) {
        return n;
    }
    DIR *d = opendir(root);
    if (d == NULL) {
        return n;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] == '.' || !id_ok(de->d_name)) {
            continue;
        }
        char path[256];
        path_app(root, de->d_name, path, sizeof(path));
        bool dir_case = is_dir(path);
        int sz = -1;
        char id[MI_APP_ID_MAX];
        if (dir_case) {
            char lua[256];
            path_rel(root, de->d_name, "app.lua", lua, sizeof(lua));
            sz = file_size(lua);
            snprintf(id, sizeof(id), "%s", de->d_name);
        } else {
            /* 平铺 <id>.lua */
            const char *dot = strrchr(de->d_name, '.');
            if (dot == NULL || strcmp(dot, ".lua") != 0) {
                continue;
            }
            size_t idlen = (size_t)(dot - de->d_name);
            if (idlen == 0 || idlen >= sizeof(id)) {
                continue;
            }
            memcpy(id, de->d_name, idlen);
            id[idlen] = '\0';
            sz = file_size(path);
            dir_case = false;
        }
        if (!id_ok(id) || sz <= 0 || sz > MI_APP_MAX_BYTES) {
            continue;
        }
        if (id_in_list(out, n, id)) {
            continue;
        }
        mi_app_info_t info;
        memset(&info, 0, sizeof(info));
        snprintf(info.id, sizeof(info.id), "%s", id);
        snprintf(info.name, sizeof(info.name), "%s", id);
        snprintf(info.version, sizeof(info.version), "1");
        snprintf(info.entry, sizeof(info.entry), "%s", dir_case ? "app.lua" : de->d_name);
        info.size = sz;
        info.order = 1000;                 /* legacy 排后面，待迁移 */
        info.visible = true;
        info.legacy = true;
        out[n++] = info;
    }
    closedir(d);
    return n;
}

int mi_store_scan(mi_app_info_t *out, int max)
{
    if (out == NULL || max <= 0 || !mi_store_init()) {
        return -1;
    }
    int n = 0;
    n = scan_root(MI_STORE_ROOT, false, false, out, max, n);
    n = scan_root(MI_STORE_SD_ROOT, false, true, out, max, n);
    n = scan_root(MI_STORE_ROM_ROOT, true, false, out, max, n);
    n = scan_legacy(out, max, n);

    /* 排序：order 升序，同 order 按 id 字典序（稳定、可预期） */
    for (int i = 1; i < n; i++) {
        mi_app_info_t key = out[i];
        int j = i - 1;
        while (j >= 0 && (out[j].order > key.order ||
                          (out[j].order == key.order && strcmp(out[j].id, key.id) > 0))) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }
    return n;
}

bool mi_store_init(void)
{
    mkdir(MI_STORE_ROOT, 0777);
    mkdir(MI_STORE_STAGING, 0777);
    mkdir(MI_STORE_TRASH, 0777);
    return is_dir(MI_STORE_ROOT);
}

/* ============================================================
 *  查询 / 读取
 * ============================================================ */

static bool resolve_dir(const char *id, char *dir, size_t cap, bool *builtin, bool *legacy, bool *on_sd)
{
    if (!id_ok(id)) {
        return false;
    }
    char p[256];

    path_app(MI_STORE_ROOT, id, p, sizeof(p));
    if (is_dir(p) && is_file((snprintf(p, sizeof(p), "%s/%s/launcher.json", MI_STORE_ROOT, id), p))) {
        snprintf(dir, cap, "%s/%s", MI_STORE_ROOT, id);
        if (builtin) *builtin = false;
        if (legacy) *legacy = false;
        if (on_sd) *on_sd = false;
        return true;
    }
    /* S17：SD 就地跑 —— 卡上包与 DATA 包同等可用，优先级仅次于 DATA */
    path_app(MI_STORE_SD_ROOT, id, p, sizeof(p));
    if (is_dir(p) && is_file((snprintf(p, sizeof(p), "%s/%s/launcher.json", MI_STORE_SD_ROOT, id), p))) {
        snprintf(dir, cap, "%s/%s", MI_STORE_SD_ROOT, id);
        if (builtin) *builtin = false;
        if (legacy) *legacy = false;
        if (on_sd) *on_sd = true;
        return true;
    }
    path_app(MI_STORE_ROM_ROOT, id, p, sizeof(p));
    if (is_dir(p) && is_file((snprintf(p, sizeof(p), "%s/%s/launcher.json", MI_STORE_ROM_ROOT, id), p))) {
        snprintf(dir, cap, "%s/%s", MI_STORE_ROM_ROOT, id);
        if (builtin) *builtin = true;
        if (legacy) *legacy = false;
        if (on_sd) *on_sd = false;
        return true;
    }
    /* legacy 目录 / 平铺 */
    snprintf(p, sizeof(p), "%s/%s/app.lua", MI_STORE_LEGACY_ROOT, id);
    if (is_file(p)) {
        snprintf(dir, cap, "%s/%s", MI_STORE_LEGACY_ROOT, id);
        if (builtin) *builtin = false;
        if (legacy) *legacy = true;
        if (on_sd) *on_sd = false;
        return true;
    }
    snprintf(p, sizeof(p), "%s/%s.lua", MI_STORE_LEGACY_ROOT, id);
    if (is_file(p)) {
        snprintf(dir, cap, "%s", p);       /* 平铺时 dir 是文件路径 */
        if (builtin) *builtin = false;
        if (legacy) *legacy = true;
        if (on_sd) *on_sd = false;
        return true;
    }
    return false;
}

bool mi_store_exists(const char *id)
{
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    return resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd);
}

bool mi_store_info(const char *id, mi_app_info_t *out)
{
    if (out == NULL) {
        return false;
    }
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    if (!resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd)) {
        return false;
    }
    if (legacy) {
        memset(out, 0, sizeof(*out));
        snprintf(out->id, sizeof(out->id), "%s", id);
        snprintf(out->name, sizeof(out->name), "%s", id);
        snprintf(out->version, sizeof(out->version), "1");
        out->size = file_size(dir);
        out->order = 1000;
        out->visible = true;
        out->legacy = true;
        return out->size > 0;
    }
    char err[24] = {0};
    if (!parse_manifest(dir, id, out, NULL, 0, on_sd ? MI_SD_MAX_BYTES : MI_APP_MAX_BYTES,
                        err, sizeof(err))) {
        return false;
    }
    out->builtin = builtin;
    out->on_sd = on_sd;
    return true;
}

bool mi_store_args(const char *id, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    snprintf(out, cap, "{}");
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    if (!resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd) || legacy) {
        return true;
    }
    mi_app_info_t info;
    char err[24] = {0};
    (void)parse_manifest(dir, id, &info, out, cap, on_sd ? MI_SD_MAX_BYTES : MI_APP_MAX_BYTES,
                         err, sizeof(err));
    return true;
}

int mi_store_size(const char *id)
{
    mi_app_info_t info;
    return mi_store_info(id, &info) ? info.size : -1;
}

static bool read_file_psram(const char *path, uint8_t **out, int *out_len)
{
    *out = NULL;
    *out_len = 0;
    int sz = file_size(path);
    if (sz <= 0 || sz > MI_SD_MAX_BYTES) {
        return false;
    }
    uint8_t *buf = psram_alloc((size_t)sz);
    if (buf == NULL) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        heap_caps_free(buf);
        return false;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        heap_caps_free(buf);
        return false;
    }
    *out = buf;
    *out_len = sz;
    return true;
}

int mi_store_rom_size(const char *id)
{
    if (!id_ok(id)) {
        return -1;
    }
    char dir[256];
    path_app(MI_STORE_ROM_ROOT, id, dir, sizeof(dir));
    if (!is_dir(dir)) {
        return -1;
    }
    mi_app_info_t info;
    char err[24] = {0};
    if (!parse_manifest(dir, id, &info, NULL, 0, MI_APP_MAX_BYTES, err, sizeof(err))) {
        return -1;
    }
    return info.size;
}

bool mi_store_load(const char *id, uint8_t **out, int *out_len)
{
    if (out == NULL || out_len == NULL) {
        return false;
    }
    *out = NULL;
    *out_len = 0;

    mi_app_info_t info;
    if (!mi_store_info(id, &info)) {
        return false;
    }
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    if (!resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd)) {
        return false;
    }
    char path[300];
    if (legacy) {
        if (is_dir(dir)) {
            snprintf(path, sizeof(path), "%s/app.lua", dir);
        } else {
            snprintf(path, sizeof(path), "%s", dir);
        }
    } else {
        snprintf(path, sizeof(path), "%s/%s", dir, info.entry);
    }
    return read_file_psram(path, out, out_len);
}

/* ============================================================
 *  单文件安装（包装成 v2 包）
 * ============================================================ */

static bool write_manifest_simple(const char *dir, const char *id, const char *version,
                                  const char *name, const char *entry, bool builtin,
                                  const char *requires, const char *catalog_json)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/launcher.json", dir);

    char ename[MI_APP_NAME_MAX];
    json_escape(name != NULL ? name : id, ename, sizeof(ename));

    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    fprintf(f, "{\"schema_version\":1,\"id\":\"%s\",\"display_name\":\"%s\","
              "\"version\":\"%s\",\"entry\":\"%s\",\"args\":{},\"order\":%d,"
              "\"visible\":true,\"builtin\":%s,\"runtime\":\"claw-screen\","
              "\"requires\":[%s]%s%s}\n",
            id, ename, (version != NULL && version[0]) ? version : "1", entry,
            builtin ? 10 : 20, builtin ? "true" : "false",
            requires != NULL ? requires : "\"screen\",\"touch\",\"input\",\"sound\"",
            catalog_json != NULL ? ",\"catalog\":" : "",
            catalog_json != NULL ? catalog_json : "");
    fclose(f);
    return true;
}

static bool save_single_to(const char *root, const char *id, const char *version,
                           const char *name, const uint8_t *src, int len, bool builtin)
{
    if (!id_ok(id) || src == NULL || len <= 0 || len > MI_APP_MAX_BYTES) {
        ESP_LOGE(TAG, "save reject id=%s len=%d", id != NULL ? id : "?", len);
        return false;
    }
    if (!mi_pkg_begin(id)) {
        return false;
    }
    char stage[256];
    staging_dir(id, stage, sizeof(stage));

    /* 官方发布顺序：先脚本，最后 launcher.json */
    if (!mi_pkg_write(id, "scripts/main.lua", src, len) ||
        !write_manifest_simple(stage, id, version, name, "scripts/main.lua", builtin, NULL, NULL)) {
        mi_pkg_abort(id);
        return false;
    }
    char err[32] = {0};
    if (!commit_root(id, root, err, sizeof(err))) {
        ESP_LOGE(TAG, "commit %s -> %s failed: %s", id, root, err);
        return false;
    }
    return true;
}

bool mi_store_save(const char *id, const char *version, const char *name,
                   const char *hash, const uint8_t *src, int len)
{
    (void)hash;
    return save_single_to(MI_STORE_ROOT, id, version, name, src, len, false);
}

bool mi_store_rom_save(const char *id, const char *version, const char *name,
                       const char *hash, const uint8_t *src, int len)
{
    (void)hash;
    return save_single_to(MI_STORE_ROM_ROOT, id, version, name, src, len, true);
}

bool mi_store_remove(const char *id)
{
    if (!id_ok(id)) {
        return false;
    }
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    if (!resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd)) {
        return false;
    }
    if (builtin) {
        ESP_LOGW(TAG, "refuse remove builtin %s", id);
        return false;
    }
    if (legacy) {
        /* legacy 只读兼容，不在此删除；迁移后由新包接管 */
        return false;
    }
    if (on_sd) {
        /* SD 包：目录直接删（FATFS 没有原子；先删 staging 残留） */
        char stage[300];
        snprintf(stage, sizeof(stage), "%s/%s", MI_STORE_SD_ROOT "/.staging", id);
        remove_tree(stage);
        bool ok = remove_tree(dir);
        if (ok) {
            mi_store_notify_changed();
        }
        ESP_LOGI(TAG, "removed sd app %s -> %d", id, ok);
        return ok;
    }
    /* DATA 包：移到 .trash 后删除，避免半删状态被扫描到 */
    mkdir_p(MI_STORE_TRASH);
    char trash[300];
    snprintf(trash, sizeof(trash), "%s/%s", MI_STORE_TRASH, id);
    remove_tree(trash);
    bool moved = (rename(dir, trash) == 0);
    if (!moved) {
        moved = remove_tree(dir);
    } else {
        remove_tree(trash);
    }
    char sdb[300];
    snprintf(sdb, sizeof(sdb), "%s/%s", MI_STORE_SD_BACKUP, id);
    if (is_dir(sdb)) {
        remove_tree(sdb);
    }
    ESP_LOGI(TAG, "removed %s (%s)", id, moved ? "ok" : "fail");
    if (moved) {
        mi_store_notify_changed();
    }
    return moved;
}

/* ============================================================
 *  v2 包安装
 * ============================================================ */

static void staging_dir(const char *id, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", MI_STORE_STAGING, id);
}

bool mi_pkg_begin(const char *id)
{
    if (!id_ok(id) || !mi_store_init()) {
        return false;
    }
    char dir[256];
    staging_dir(id, dir, sizeof(dir));
    remove_tree(dir);
    if (!mkdir_p(dir)) {
        return false;
    }
    char scripts[300];
    snprintf(scripts, sizeof(scripts), "%s/scripts", dir);
    mkdir(scripts, 0777);
    return true;
}

bool mi_pkg_has(const char *id, const char *rel)
{
    if (!id_ok(id) || !rel_ok(rel)) {
        return false;
    }
    char path[320];
    path_rel(MI_STORE_STAGING, id, rel, path, sizeof(path));
    return is_file(path);
}

bool mi_pkg_write(const char *id, const char *rel, const uint8_t *data, int len)
{
    if (!id_ok(id) || !rel_ok(rel) || data == NULL || len <= 0 || len > MI_APP_MAX_BYTES) {
        return false;
    }
    char path[320];
    path_rel(MI_STORE_STAGING, id, rel, path, sizeof(path));

    /* 建父目录 */
    char parent[320];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash != NULL) {
        *slash = '\0';
        if (!mkdir_p(parent)) {
            return false;
        }
    }

    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open %s failed", path);
        return false;
    }
    size_t wrote = fwrite(data, 1, (size_t)len, f);
    fclose(f);
    if (wrote != (size_t)len) {
        unlink(path);
        return false;
    }
    return true;
}

bool mi_pkg_read(const char *id, const char *rel, uint8_t **out, int *out_len)
{
    if (!id_ok(id) || !rel_ok(rel) || out == NULL || out_len == NULL) {
        return false;
    }
    char path[320];
    path_rel(MI_STORE_STAGING, id, rel, path, sizeof(path));
    if (!is_file(path)) {
        path_rel(MI_STORE_ROOT, id, rel, path, sizeof(path));
    }
    return read_file_psram(path, out, out_len);
}

bool mi_pkg_entry(const char *id, char *entry, size_t entry_cap,
                  uint8_t **src, int *src_len,
                  char *display_name, size_t name_cap,
                  char *version, size_t ver_cap,
                  char *args_json, size_t args_cap,
                  char *err, size_t err_cap)
{
    if (src == NULL || src_len == NULL) {
        return false;
    }
    *src = NULL;
    *src_len = 0;

    char dir[256], apath[320];
    staging_dir(id, dir, sizeof(dir));
    mi_app_info_t info;
    if (!parse_manifest(dir, id, &info, args_json, args_cap, MI_APP_MAX_BYTES, err, err_cap)) {
        return false;
    }
    snprintf(apath, sizeof(apath), "%s/%s", dir, info.entry);
    if (!read_file_psram(apath, src, src_len)) {
        if (err) snprintf(err, err_cap, "entry_read");
        return false;
    }
    if (entry != NULL) {
        snprintf(entry, entry_cap, "%s", info.entry);
    }
    if (display_name != NULL) {
        snprintf(display_name, name_cap, "%s", info.name);
    }
    if (version != NULL) {
        snprintf(version, ver_cap, "%s", info.version);
    }
    return true;
}

static bool commit_root(const char *id, const char *root, char *err, size_t err_cap)
{
    if (!id_ok(id)) {
        if (err) snprintf(err, err_cap, "bad_id");
        return false;
    }
    char stage[256], target[256];
    staging_dir(id, stage, sizeof(stage));
    path_app(root, id, target, sizeof(target));

    mi_app_info_t info;
    if (!parse_manifest(stage, id, &info, NULL, 0, MI_APP_MAX_BYTES, err, err_cap)) {
        return false;
    }
    int total = dir_bytes(stage);
    if (total <= 0 || total > MI_APP_MAX_PKG_BYTES) {
        if (err) snprintf(err, err_cap, "pkg_bad_size");
        return false;
    }

    mkdir_p(root);
    mkdir_p(MI_STORE_TRASH);

    /* 旧包先移走（保留到 commit 成功后再删） */
    char trash[300];
    snprintf(trash, sizeof(trash), "%s/%s", MI_STORE_TRASH, id);
    remove_tree(trash);
    bool had_old = is_dir(target);
    if (had_old) {
        if (rename(target, trash) != 0) {
            if (!remove_tree(target)) {
                if (err) snprintf(err, err_cap, "old_busy");
                return false;
            }
            had_old = false;
        }
    }

    if (rename(stage, target) != 0) {
        if (had_old) {
            rename(trash, target);         /* 回滚旧包 */
        }
        if (err) snprintf(err, err_cap, "rename_fail");
        return false;
    }
    if (had_old) {
        remove_tree(trash);
    }

    ESP_LOGI(TAG, "committed %s (%s, %s, %d B) -> %s", id, info.name, info.version, total, root);

    /* DATA 包落成后镜像一份到 SD（整包格式），失败只 warn 不影响安装 */
    if (strcmp(root, MI_STORE_ROOT) == 0) {
        sd_backup_pkg(id);
    }
    /* ★ 2026-12-17：通知 APPS 页重新扫描，否则新装应用（云端下发/商店安装）
     *   要等用户切一次 tab 才会出现在列表里。 */
    mi_store_notify_changed();
    return true;
}

bool mi_pkg_commit(const char *id, char *err, size_t err_cap)
{
    return commit_root(id, MI_STORE_ROOT, err, err_cap);
}

void mi_pkg_abort(const char *id)
{
    if (!id_ok(id)) {
        return;
    }
    char dir[256];
    staging_dir(id, dir, sizeof(dir));
    remove_tree(dir);
}

/* ============================================================
 *  SD 卡：整包备份 / 恢复 / 导入
 * ============================================================ */

static bool sd_mounted(void)
{
    struct stat st;
    return stat("/sdcard", &st) == 0 && S_ISDIR(st.st_mode);
}

/* ============================================================
 *  能力预检：本机能提供的模块白名单
 *
 *  固件只注册 screen/input/touch/sound/app 五个全局，require 也不加载
 *  任何文件。生态包写 require("lvgl") 这类依赖，在装机阶段就拦下来，
 *  比装完在运行时报 bad_source 更省事，也避免用户误以为"装上了就能用"。
 * ============================================================ */
static bool module_supported(const char *name)
{
    static const char *const ok[] = {
        "screen", "input", "touch", "sound", "app",
        "table", "string", "math", "utf8", "_G", NULL
    };
    if (name == NULL || name[0] == '\0') {
        return true;
    }
    for (int i = 0; ok[i] != NULL; i++) {
        if (strcmp(ok[i], name) == 0) {
            return true;
        }
    }
    return false;
}

const char *mi_src_check_require(const char *code, int len, char *err, size_t cap)
{
    if (err != NULL && cap > 0) {
        err[0] = '\0';
    }
    if (code == NULL || len <= 0) {
        return NULL;
    }

    for (int i = 0; i + 7 <= len; i++) {
        if (memcmp(code + i, "require", 7) != 0) {
            continue;
        }
        /* 前一个字符是标识符/点号 → 是 myrequire / a.require，跳过 */
        if (i > 0) {
            char c = code[i - 1];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '.') {
                continue;
            }
        }
        /* 前 12 字符内有 pcall → 软依赖（缺模块时包自己降级），放过 */
        int w = (i - 12 < 0) ? 0 : (i - 12);
        bool soft = false;
        for (int k = w; k + 5 <= i; k++) {
            if (memcmp(code + k, "pcall", 5) == 0) {
                soft = true;
                break;
            }
        }
        if (soft) {
            continue;
        }

        int k = i + 7;
        while (k < len && (code[k] == ' ' || code[k] == '\t')) {
            k++;
        }
        if (k >= len || code[k] != '(') {
            continue;
        }
        k++;
        while (k < len && (code[k] == ' ' || code[k] == '\t')) {
            k++;
        }
        if (k >= len || (code[k] != '"' && code[k] != '\'')) {
            continue;
        }
        char quote = code[k++];
        char name[48];
        int n = 0;
        while (k < len && code[k] != quote && n < (int)sizeof(name) - 1) {
            name[n++] = code[k++];
        }
        name[n] = '\0';
        if (n == 0 || k >= len || code[k] != quote) {
            continue;
        }

        if (module_supported(name)) {
            /* 模块我们有，但 require 不开放加载：改用全局更省事 */
            if (err != NULL && cap > 0) {
                snprintf(err, cap, "require_style:%s", name);
            }
        } else {
            if (err != NULL && cap > 0) {
                snprintf(err, cap, "unsupported_module:%s", name);
            }
        }
        ESP_LOGW(TAG, "module check reject: %s", err != NULL ? err : name);
        return "unsupported_module";
    }
    return NULL;
}

/* 扫一个 .lua 文件，命中就填 err 并返回 false */
static bool check_one_lua(const char *path, char *err, size_t cap)
{
    uint8_t *buf = NULL;
    int len = 0;
    if (!read_file_psram(path, &buf, &len)) {
        return true;   /* 读不到就不拦，交给后面的编译/清单校验 */
    }
    const char *bad = mi_src_check_require((const char *)buf, len, err, cap);
    heap_caps_free(buf);
    return bad == NULL;
}

bool mi_pkg_check_modules(const char *id, char *err, size_t err_cap)
{
    if (err != NULL && err_cap > 0) {
        err[0] = '\0';
    }
    if (!id_ok(id)) {
        if (err != NULL) snprintf(err, err_cap, "bad_id");
        return false;
    }

    char root[256];
    staging_dir(id, root, sizeof(root));
    if (!is_dir(root)) {
        bool builtin = false;
        bool legacy = false;
        bool on_sd = false;
        if (!resolve_dir(id, root, sizeof(root), &builtin, &legacy, &on_sd)) {
            if (err != NULL) snprintf(err, err_cap, "not_found");
            return false;
        }
        if (legacy) {
            uint8_t *src = NULL;
            int len = 0;
            if (mi_store_load(id, &src, &len)) {
                const char *bad = mi_src_check_require((const char *)src, len, err, err_cap);
                heap_caps_free(src);
                if (bad != NULL) {
                    return false;
                }
            }
            return true;
        }
    }

    /* 1) launcher.json 声明的 requires */
    mi_app_info_t info;
    char merr[48] = {0};
    char entry[MI_APP_PATH_MAX] = {0};
    if (parse_manifest(root, id, &info, NULL, 0, MI_SD_MAX_BYTES, merr, sizeof(merr))) {
        if (info.entry[0] != '\0') {
            snprintf(entry, sizeof(entry), "%s", info.entry);
        }
        if (info.requires[0] != '\0') {
            char buf[MI_APP_PATH_MAX];
            snprintf(buf, sizeof(buf), "%s", info.requires);
            char *save = NULL;
            for (char *tok = strtok_r(buf, ",", &save); tok != NULL;
                 tok = strtok_r(NULL, ",", &save)) {
                while (*tok == ' ' || *tok == '\t') {
                    tok++;
                }
                if (tok[0] == '\0') {
                    continue;
                }
                if (!module_supported(tok)) {
                    if (err != NULL) snprintf(err, err_cap, "unsupported_module:%s", tok);
                    ESP_LOGW(TAG, "manifest requires 不支持: %s", tok);
                    return false;
                }
            }
        }
    }

    /* 2) scripts 目录里的直接 require() */
    char sdir[256];
    snprintf(sdir, sizeof(sdir), "%s/scripts", root);
    DIR *d = opendir(sdir);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t nl = strlen(de->d_name);
            if (de->d_name[0] == '.' || nl < 5) {
                continue;
            }
            if (strcmp(de->d_name + nl - 4, ".lua") != 0) {
                continue;
            }
            char p[384];
            snprintf(p, sizeof(p), "%s/%s", sdir, de->d_name);
            if (!check_one_lua(p, err, err_cap)) {
                closedir(d);
                return false;
            }
        }
        closedir(d);
    }

    /* 3) entry 不在 scripts/ 下时补扫一次 */
    if (entry[0] != '\0' && strncmp(entry, "scripts/", 8) != 0) {
        char p[384];
        snprintf(p, sizeof(p), "%s/%s", root, entry);
        if (!check_one_lua(p, err, err_cap)) {
            return false;
        }
    }
    return true;
}

static void sd_backup_pkg(const char *id)
{
    if (!sd_mounted()) {
        return;
    }
    mkdir_p(MI_STORE_SD_ROOT);
    mkdir_p(MI_STORE_SD_BACKUP);

    char src[256], dst[300], tmp[320];
    path_app(MI_STORE_ROOT, id, src, sizeof(src));
    snprintf(dst, sizeof(dst), "%s/%s", MI_STORE_SD_BACKUP, id);
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);

    remove_tree(tmp);
    if (!copy_tree(src, tmp)) {
        ESP_LOGW(TAG, "sd backup copy %s failed", id);
        remove_tree(tmp);
        return;
    }
    remove_tree(dst);
    if (rename(tmp, dst) != 0) {
        ESP_LOGW(TAG, "sd backup rename %s failed", id);
        remove_tree(tmp);
        return;
    }
    ESP_LOGI(TAG, "sd backup mirrored: %s", id);
}

int mi_store_list_sd(char names[][64], int max)
{
    int n = 0;
    if (!sd_mounted() || names == NULL || max <= 0) {
        return 0;
    }
    DIR *d = opendir(MI_STORE_SD_ROOT);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < max) {
            if (de->d_name[0] == '.' || !id_ok(de->d_name)) {
                continue;
            }
            char p[256];
            path_app(MI_STORE_SD_ROOT, de->d_name, p, sizeof(p));
            if (!is_dir(p)) {
                continue;
            }
            snprintf(names[n], 64, "%s", de->d_name);
            n++;
        }
        closedir(d);
    }
    /* legacy 单文件 */
    d = opendir(MI_STORE_SD_LEGACY);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < max) {
            const char *dot = strrchr(de->d_name, '.');
            if (dot == NULL || strcmp(dot, ".lua") != 0) {
                continue;
            }
            snprintf(names[n], 64, "%s", de->d_name);
            n++;
        }
        closedir(d);
    }
    return n;
}

bool mi_store_import_from_sd(const char *name, char *errout, size_t errcap)
{
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    if (!sd_mounted()) {
        if (errout) snprintf(errout, errcap, "no_sd");
        return false;
    }

    /* 整包目录 */
    char src[256];
    path_app(MI_STORE_SD_ROOT, name, src, sizeof(src));
    if (is_dir(src)) {
        if (!id_ok(name)) {
            if (errout) snprintf(errout, errcap, "bad_name");
            return false;
        }
        /* S17：SD 已经是注册根，卡上的包本来就能直接跑。
         * “导入”退化为一次校验 + 通知（不再拷进 littlefs，那是旧的 S16 语义）。 */
        char verr[32] = {0};
        if (mi_store_validate_dir(name, src, MI_STORE_ROOT_SD, verr, sizeof(verr))) {
            mi_store_notify_changed();
            if (errout) snprintf(errout, errcap, "ok_inplace");
            return true;
        }
        if (errout) snprintf(errout, errcap, "bad_pkg:%s", verr);
        return false;
    }

    /* legacy 单文件 */
    const char *dot = strrchr(name, '.');
    if (dot == NULL || strcmp(dot, ".lua") != 0) {
        if (errout) snprintf(errout, errcap, "bad_name");
        return false;
    }
    char id[MI_APP_ID_MAX];
    size_t idlen = (size_t)(dot - name);
    if (idlen == 0 || idlen >= sizeof(id)) {
        if (errout) snprintf(errout, errcap, "bad_name");
        return false;
    }
    memcpy(id, name, idlen);
    id[idlen] = '\0';
    for (char *p = id; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') {
            *p = (char)(*p - 'A' + 'a');
        }
    }
    if (!id_ok(id)) {
        if (errout) snprintf(errout, errcap, "bad_name");
        return false;
    }

    uint8_t *buf = NULL;
    int len = 0;
    snprintf(src, sizeof(src), "%s/%s", MI_STORE_SD_LEGACY, name);
    if (!read_file_psram(src, &buf, &len)) {
        if (errout) snprintf(errout, errcap, "io");
        return false;
    }
    const uint8_t *p = buf;
    trim_source(&p, &len);
    char merr[64] = {0};
    if (mi_src_check_require((const char *)p, len, merr, sizeof(merr)) != NULL) {
        heap_caps_free(buf);
        if (errout) snprintf(errout, errcap, "%s", merr);
        ESP_LOGW(TAG, "sd import rejected: %s", merr);
        return false;
    }
    bool ok = mi_store_save(id, "sd", id, NULL, p, len);
    heap_caps_free(buf);
    if (!ok && errout) {
        snprintf(errout, errcap, "save_fail");
    }
    return ok;
}

int mi_store_restore_from_sd(void)
{
    if (!sd_mounted()) {
        ESP_LOGI(TAG, "sd restore skipped (no /sdcard)");
        return -1;
    }
    int installed = 0;

    /* 1) 整包备份 */
    DIR *d = opendir(MI_STORE_SD_BACKUP);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.' || !id_ok(de->d_name)) {
                continue;
            }
            if (mi_store_exists(de->d_name)) {
                continue;                  /* 已存在不覆盖（避免旧备份回滚新版本） */
            }
            char err[32] = {0};
            if (mi_store_import_from_sd(de->d_name, err, sizeof(err))) {
                ESP_LOGI(TAG, "restored pkg %s", de->d_name);
                installed++;
            } else {
                ESP_LOGW(TAG, "restore %s failed: %s", de->d_name, err);
            }
        }
        closedir(d);
    }

    /* 2) legacy 单文件备份 */
    d = opendir(MI_STORE_SD_LEGACY_BK);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            const char *dot = strrchr(de->d_name, '.');
            if (dot == NULL || strcmp(dot, ".lua") != 0) {
                continue;
            }
            char id[MI_APP_ID_MAX];
            size_t idlen = (size_t)(dot - de->d_name);
            if (idlen == 0 || idlen >= sizeof(id)) {
                continue;
            }
            memcpy(id, de->d_name, idlen);
            id[idlen] = '\0';
            if (!id_ok(id) || mi_store_exists(id)) {
                continue;
            }
            char src[256];
            snprintf(src, sizeof(src), "%s/%s", MI_STORE_SD_LEGACY_BK, de->d_name);
            uint8_t *buf = NULL;
            int len = 0;
            if (!read_file_psram(src, &buf, &len)) {
                continue;
            }
            const uint8_t *p = buf;
            trim_source(&p, &len);
            if (mi_store_save(id, "sd-backup", id, NULL, p, len)) {
                installed++;
            }
            heap_caps_free(buf);
        }
        closedir(d);
    }

    ESP_LOGI(TAG, "sd restore done: new=%d", installed);
    return installed;
}

/* ============================================================
 *  legacy 迁移（读旧写新）
 * ============================================================ */

int mi_store_migrate_legacy(void)
{
    const char *root = MI_STORE_LEGACY_ROOT;
    if (!is_dir(root)) {
        return 0;
    }
    DIR *d = opendir(root);
    if (d == NULL) {
        return 0;
    }
    int moved = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' || !id_ok(de->d_name)) {
            continue;
        }
        char path[256];
        path_app(root, de->d_name, path, sizeof(path));
        bool dir_case = is_dir(path);
        char id[MI_APP_ID_MAX];
        char lua[300];
        if (dir_case) {
            snprintf(id, sizeof(id), "%s", de->d_name);
            snprintf(lua, sizeof(lua), "%s/app.lua", path);
        } else {
            const char *dot = strrchr(de->d_name, '.');
            if (dot == NULL || strcmp(dot, ".lua") != 0) {
                continue;
            }
            size_t idlen = (size_t)(dot - de->d_name);
            if (idlen == 0 || idlen >= sizeof(id)) {
                continue;
            }
            memcpy(id, de->d_name, idlen);
            id[idlen] = '\0';
            snprintf(lua, sizeof(lua), "%s", path);
        }
        if (!id_ok(id) || mi_store_exists(id)) {
            continue;
        }
        uint8_t *buf = NULL;
        int len = 0;
        if (!read_file_psram(lua, &buf, &len)) {
            continue;
        }
        const uint8_t *p = buf;
        trim_source(&p, &len);

        /* 旧 manifest.json 里有 name/version，能读到就沿用 */
        char name[MI_APP_NAME_MAX] = {0};
        char ver[MI_APP_VER_MAX] = {0};
        snprintf(name, sizeof(name), "%s", id);
        snprintf(ver, sizeof(ver), "1");
        if (dir_case) {
            char mf[300];
            snprintf(mf, sizeof(mf), "%s/manifest.json", path);
            int msz = file_size(mf);
            if (msz > 0 && msz <= 1024) {
                char *mb = psram_alloc((size_t)msz + 1);
                FILE *f = fopen(mf, "rb");
                if (mb != NULL && f != NULL) {
                    size_t got = fread(mb, 1, (size_t)msz, f);
                    mb[got] = '\0';
                    cJSON *m = cJSON_Parse(mb);
                    if (cJSON_IsObject(m)) {
                        cJSON *n = cJSON_GetObjectItemCaseSensitive(m, "name");
                        cJSON *v = cJSON_GetObjectItemCaseSensitive(m, "version");
                        if (cJSON_IsString(n) && n->valuestring != NULL && n->valuestring[0]) {
                            snprintf(name, sizeof(name), "%s", n->valuestring);
                        }
                        if (cJSON_IsString(v) && v->valuestring != NULL && v->valuestring[0]) {
                            snprintf(ver, sizeof(ver), "%s", v->valuestring);
                        }
                    }
                    cJSON_Delete(m);
                }
                if (f != NULL) {
                    fclose(f);
                }
                if (mb != NULL) {
                    heap_caps_free(mb);
                }
            }
        }

        if (mi_store_save(id, ver, name, NULL, p, len)) {
            ESP_LOGI(TAG, "migrated legacy %s -> apps/%s", id, id);
            moved++;
        }
        heap_caps_free(buf);
    }
    closedir(d);
    return moved;
}

/* ============================================================
 *  S17：多根 / 变更通知 / SD 就地跑
 * ============================================================ */

static volatile uint32_t s_change_seq;

uint32_t mi_store_change_seq(void)
{
    return s_change_seq;
}

void mi_store_notify_changed(void)
{
    s_change_seq++;
}

int mi_root_max_entry(mi_root_t root)
{
    return root == MI_STORE_ROOT_SD ? MI_SD_MAX_BYTES : MI_APP_MAX_BYTES;
}

int mi_root_max_files(mi_root_t root)
{
    return root == MI_STORE_ROOT_SD ? MI_SD_APP_MAX_FILES : MI_APP_MAX_FILES;
}

int mi_root_max_pkg(mi_root_t root)
{
    return root == MI_STORE_ROOT_SD ? MI_SD_MAX_PKG_BYTES : MI_APP_MAX_PKG_BYTES;
}

bool mi_store_root_dir(mi_root_t root, char *out, size_t cap)
{
    const char *p = NULL;
    switch (root) {
    case MI_STORE_ROOT_DATA: p = MI_STORE_ROOT; break;
    case MI_STORE_ROOT_SD:   p = MI_STORE_SD_ROOT; break;
    case MI_STORE_ROOT_ROM:  p = MI_STORE_ROM_ROOT; break;
    case MI_STORE_ROOT_LEGACY: p = MI_STORE_LEGACY_ROOT; break;
    default: return false;
    }
    snprintf(out, cap, "%s", p);
    return true;
}

bool mi_store_root_of(const char *id, mi_root_t *out)
{
    char dir[256];
    bool builtin = false, legacy = false, on_sd = false;
    if (!resolve_dir(id, dir, sizeof(dir), &builtin, &legacy, &on_sd)) {
        return false;
    }
    if (out != NULL) {
        *out = legacy ? MI_STORE_ROOT_LEGACY
             : on_sd  ? MI_STORE_ROOT_SD
             : builtin ? MI_STORE_ROOT_ROM : MI_STORE_ROOT_DATA;
    }
    return true;
}

bool mi_store_dir(const char *id, char *out, size_t cap)
{
    bool builtin = false, legacy = false, on_sd = false;
    return resolve_dir(id, out, cap, &builtin, &legacy, &on_sd);
}

bool mi_store_remove_ex(const char *id, mi_root_t root)
{
    if (!id_ok(id)) {
        return false;
    }
    if (root == MI_STORE_ROOT_ROM) {
        return false;                      /* 内置只读 */
    }
    if (root == MI_STORE_ROOT_DATA || root == MI_STORE_ROOT_ROM) {
        return mi_store_remove(id);
    }
    if (root == MI_STORE_ROOT_SD) {
        char dir[256];
        path_app(MI_STORE_SD_ROOT, id, dir, sizeof(dir));
        if (!is_dir(dir)) {
            return false;
        }
        char stage[300];
        snprintf(stage, sizeof(stage), "%s/%s", MI_STORE_SD_ROOT "/.staging", id);
        remove_tree(stage);
        bool ok = remove_tree(dir);
        if (ok) {
            mi_store_notify_changed();
        }
        return ok;
    }
    return false;                          /* legacy 不删 */
}

/** 递归数文件（validate 用；只看数量上限，不统计隐藏文件）。 */
static int count_files_rec(const char *dir, int stop)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return 0;
    }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        if (is_dir(path)) {
            n += count_files_rec(path, stop - n);
        } else {
            n++;
        }
        if (n >= stop) {
            break;
        }
    }
    closedir(d);
    return n;
}

bool mi_store_validate_dir(const char *id, const char *dir, mi_root_t root,
                           char *err, size_t err_cap)
{
    if (!id_ok(id) || dir == NULL) {
        if (err) snprintf(err, err_cap, "bad_name");
        return false;
    }
    mi_app_info_t info;
    if (!parse_manifest(dir, id, &info, NULL, 0, mi_root_max_entry(root), err, err_cap)) {
        return false;
    }
    int files = count_files_rec(dir, mi_root_max_files(root) + 1);
    if (files > mi_root_max_files(root)) {
        if (err) snprintf(err, err_cap, "too_many_files");
        return false;
    }
    int bytes = dir_bytes(dir);
    if (bytes <= 0 || bytes > mi_root_max_pkg(root)) {
        if (err) snprintf(err, err_cap, "pkg_bad_size");
        return false;
    }
    return true;
}
