/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_store.c
 * @brief S12 M2-1：Lua 小应用仓库实现（见头文件里的目录布局说明）。 */

#include "miniapp_store.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "middleware/periph/fs_service.h"

#define TAG "MI_STORE"

/* ================= 小工具 ================= */

static void app_dir(const char *id, char *out, size_t cap)
{
    snprintf(out, cap, MI_STORE_ROOT "/%.64s", id);
}

static void app_lua(const char *id, char *out, size_t cap)
{
    snprintf(out, cap, MI_STORE_ROOT "/%.64s/app.lua", id);
}

static void legacy_lua(const char *id, char *out, size_t cap)
{
    snprintf(out, cap, MI_STORE_ROOT "/%.64s.lua", id);
}

/* id 只允许 [a-z0-9_-]，防止 ../ 逃逸 */
static bool id_ok(const char *id)
{
    if (id == NULL || id[0] == '\0' || strlen(id) >= MI_APP_ID_MAX) {
        return false;
    }
    if (id[0] == '-' || id[0] == '_') {
        return false;
    }
    for (const char *p = id; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

/* ================= SD 镜像（防 storage-flash 丢应用） ================= */

/* 只 stat 挂载点，不尝试创建 "/sdcard"：没插卡时它不存在，创建会在内部 flash 上留垃圾。 */
static bool sd_mounted(void)
{
    struct stat st;
    return stat("/sdcard", &st) == 0 && S_ISDIR(st.st_mode);
}

static void sd_backup_ensure_dir(void)
{
    mkdir(MI_STORE_SD_ROOT, 0777);
    mkdir(MI_STORE_SD_BACKUP, 0777);
}

/* 把刚安装的源码原子镜像到 SD：先写 .tmp 再 rename，掉电不会留半个文件。
 * SD 未挂载时静默跳过，不影响主流程。 */
static void sd_backup_mirror(const char *id, const uint8_t *src, int len)
{
    if (!sd_mounted() || id == NULL || src == NULL || len <= 0) {
        return;
    }
    sd_backup_ensure_dir();

    char path[192], tmp[196];
    snprintf(path, sizeof(path), MI_STORE_SD_BACKUP "/%.64s.lua", id);
    snprintf(tmp, sizeof(tmp), "%.191s.tmp", path);

    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        ESP_LOGW(TAG, "sd mirror open %s failed", tmp);
        return;
    }
    size_t wrote = fwrite(src, 1, (size_t)len, f);
    fclose(f);
    if (wrote != (size_t)len) {
        unlink(tmp);
        ESP_LOGW(TAG, "sd mirror short %u/%d", (unsigned)wrote, len);
        return;
    }
    unlink(path);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        ESP_LOGW(TAG, "sd mirror rename -> %s failed", path);
    }
}

/* 删除应用时同步删 SD 镜像，否则下次开机会被 restore 又补回来。 */
static void sd_backup_unlink(const char *id)
{
    if (!sd_mounted() || id == NULL) {
        return;
    }
    char path[192];
    snprintf(path, sizeof(path), MI_STORE_SD_BACKUP "/%.64s.lua", id);
    if (unlink(path) == 0) {
        ESP_LOGI(TAG, "sd backup removed: %s", id);
    }
}

static int file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    return (int)st.st_size;
}

/* 极简 JSON 取值：找 "key":"value"（值里不允许转义，够用） */
static bool json_str(const char *buf, const char *key, char *out, size_t cap)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (p == NULL) {
        return false;
    }
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) {
        return false;
    }
    p = strchr(p, '"');
    if (p == NULL) {
        return false;
    }
    p++;
    const char *e = strchr(p, '"');
    if (e == NULL || (size_t)(e - p) >= cap) {
        return false;
    }
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = '\0';
    return true;
}

/* ================= 鍒濆鍖?/ 鎵弿 ================= */

bool mi_store_init(void)
{
    mkdir(MI_STORE_ROOT, 0777);
    struct stat st;
    if (stat(MI_STORE_ROOT, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ESP_LOGE(TAG, "store root missing: %s", MI_STORE_ROOT);
        return false;
    }
    return true;
}

int mi_store_scan(mi_app_info_t *out, int max)
{
    if (!mi_store_init() || out == NULL || max <= 0) {
        return -1;
    }

    DIR *d = opendir(MI_STORE_ROOT);
    if (d == NULL) {
        return -1;
    }

    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }

        if (de->d_type == DT_DIR) {
            if (!id_ok(de->d_name)) {
                continue;
            }
            char lua[160];
            app_lua(de->d_name, lua, sizeof(lua));
            int sz = file_size(lua);
            if (sz < 0) {
                continue;                    /* 空目录/半装状态不管 */
            }
            mi_app_info_t *a = &out[n];
            memset(a, 0, sizeof(*a));
            snprintf(a->id, sizeof(a->id), "%.64s", de->d_name);
            snprintf(a->name, sizeof(a->name), "%.32s", de->d_name);
            snprintf(a->version, sizeof(a->version), "?");
            a->size = sz;
            a->legacy = false;

            char mf[160];
            snprintf(mf, sizeof(mf), MI_STORE_ROOT "/%.64s/manifest.json", de->d_name);
            FILE *f = fopen(mf, "rb");
            if (f != NULL) {
                char buf[512];
                size_t got = fread(buf, 1, sizeof(buf) - 1, f);
                fclose(f);
                buf[got] = '\0';
                char tmp[MI_APP_NAME_MAX];
                if (json_str(buf, "version", tmp, sizeof(tmp))) {
                    snprintf(a->version, sizeof(a->version), "%.32s", tmp);
                }
                if (json_str(buf, "name", tmp, sizeof(tmp))) {
                    snprintf(a->name, sizeof(a->name), "%.32s", tmp);
                }
            }
            n++;
        } else if (de->d_type == DT_REG) {
            /* M1 旧布局：<id>.lua 平铺 */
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
            if (!id_ok(id)) {
                continue;
            }
            char lua[160];
            legacy_lua(id, lua, sizeof(lua));
            int sz = file_size(lua);
            if (sz < 0) {
                continue;
            }
            mi_app_info_t *a = &out[n];
            memset(a, 0, sizeof(*a));
            snprintf(a->id, sizeof(a->id), "%.64s", id);
            snprintf(a->name, sizeof(a->name), "%.32s", id);
            snprintf(a->version, sizeof(a->version), "1");
            a->size = sz;
            a->legacy = true;
            n++;
        }
    }
    closedir(d);
    return n;
}

bool mi_store_exists(const char *id)
{
    if (!id_ok(id)) {
        return false;
    }
    char path[160];
    app_lua(id, path, sizeof(path));
    if (file_size(path) >= 0) {
        return true;
    }
    legacy_lua(id, path, sizeof(path));
    return file_size(path) >= 0;
}

/* ================= 安装 / 读取 / 删除 ================= */

int mi_store_size(const char *id)
{
    if (!id_ok(id)) {
        return -1;
    }
    char path[176];
    app_lua(id, path, sizeof(path));
    int sz = file_size(path);
    if (sz < 0) {
        legacy_lua(id, path, sizeof(path));
        sz = file_size(path);
    }
    return sz;
}

bool mi_store_save(const char *id, const char *version, const char *name,
                   const char *hash, const uint8_t *src, int len)
{
    if (!id_ok(id) || src == NULL || len <= 0 || len > MI_APP_MAX_BYTES) {
        ESP_LOGE(TAG, "save reject id=%s len=%d", id != NULL ? id : "?", len);
        return false;
    }

    char dir[160];
    app_dir(id, dir, sizeof(dir));
    mkdir(dir, 0777);

    char lua[176], bak[176], tmp[176];
    app_lua(id, lua, sizeof(lua));
    snprintf(bak, sizeof(bak), "%.171s.bak", lua);
    snprintf(tmp, sizeof(tmp), "%.171s.tmp", lua);

    /* 旧版本留一份 .bak（失败不影响安装） */
    if (file_size(lua) >= 0) {
        unlink(bak);
        rename(lua, bak);
    }

    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open %s failed", tmp);
        return false;
    }
    size_t wrote = fwrite(src, 1, (size_t)len, f);
    fclose(f);
    if (wrote != (size_t)len) {
        unlink(tmp);
        ESP_LOGE(TAG, "write short %u/%d", (unsigned)wrote, len);
        return false;
    }
    if (rename(tmp, lua) != 0) {
        unlink(tmp);
        ESP_LOGE(TAG, "rename -> %s failed", lua);
        return false;
    }

    char mf[176];
    snprintf(mf, sizeof(mf), MI_STORE_ROOT "/%s/manifest.json", id);
    f = fopen(mf, "wb");
    if (f != NULL) {
        fprintf(f, "{\"id\":\"%s\",\"version\":\"%s\",\"name\":\"%s\",\"hash\":\"%s\",\"size\":%d}\n",
                id, version != NULL ? version : "1", name != NULL ? name : id,
                hash != NULL ? hash : "", len);
        fclose(f);
    }

    ESP_LOGI(TAG, "saved %s (%s v%s, %d B) -> %s", id, name != NULL ? name : id,
             version != NULL ? version : "1", len, lua);
    sd_backup_mirror(id, src, len);
    return true;
}

bool mi_store_load(const char *id, uint8_t **out, int *out_len)
{
    if (!id_ok(id) || out == NULL || out_len == NULL) {
        return false;
    }

    char path[176];
    app_lua(id, path, sizeof(path));
    int sz = file_size(path);
    if (sz < 0) {
        legacy_lua(id, path, sizeof(path));
        sz = file_size(path);
    }
    if (sz <= 0 || sz > MI_APP_MAX_BYTES) {
        ESP_LOGW(TAG, "load %s: size=%d", id, sz);
        return false;
    }

    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "load %s: oom", id);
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
        ESP_LOGE(TAG, "load %s: short read %u/%d", id, (unsigned)got, sz);
        return false;
    }
    *out = buf;
    *out_len = sz;
    return true;
}

bool mi_store_remove(const char *id)
{
    if (!id_ok(id)) {
        return false;
    }
    char lua[176], bak[176], tmp[176], mf[176], dir[160];
    app_lua(id, lua, sizeof(lua));
    snprintf(bak, sizeof(bak), "%.171s.bak", lua);
    snprintf(tmp, sizeof(tmp), "%.171s.tmp", lua);
    snprintf(mf, sizeof(mf), MI_STORE_ROOT "/%s/manifest.json", id);
    app_dir(id, dir, sizeof(dir));

    bool any = false;
    const char *files[] = { lua, bak, tmp, mf };
    for (int i = 0; i < 4; i++) {
        if (unlink(files[i]) == 0) {
            any = true;
        }
    }
    if (rmdir(dir) == 0) {
        any = true;
    }
    legacy_lua(id, lua, sizeof(lua));
    if (unlink(lua) == 0) {
        any = true;
    }
    sd_backup_unlink(id);
    ESP_LOGI(TAG, "removed %s (%s)", id, any ? "ok" : "nothing");
    return any;
}

/* ================= SD 导入 ================= */

int mi_store_list_sd(char names[][64], int max)
{
    DIR *d = opendir(MI_STORE_SD_ROOT);
    if (d == NULL) {
        return 0;                        /* 没插卡/没目录都算空，不报错 */
    }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_type != DT_REG && de->d_type != DT_UNKNOWN) {
            continue;
        }
        const char *dot = strrchr(de->d_name, '.');
        if (dot == NULL || strcmp(dot, ".lua") != 0) {
            continue;
        }
        snprintf(names[n], 64, "%.63s", de->d_name);
        n++;
    }
    closedir(d);
    return n;
}

bool mi_store_import_from_sd(const char *file, char *errout, size_t errcap)
{
    if (file == NULL || file[0] == '\0') {
        return false;
    }

    /* 文件名 -> id（去 .lua，只留合法字符） */
    char id[MI_APP_ID_MAX];
    const char *dot = strrchr(file, '.');
    size_t idlen = dot != NULL ? (size_t)(dot - file) : strlen(file);
    if (idlen == 0 || idlen >= sizeof(id)) {
        if (errout) snprintf(errout, errcap, "bad_name");
        return false;
    }
    memcpy(id, file, idlen);
    id[idlen] = '\0';
    for (char *p = id; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') {
            *p = (char)(*p - 'A' + 'a');   /* 统一小写 */
        }
    }
    if (!id_ok(id)) {
        if (errout) snprintf(errout, errcap, "bad_name");
        return false;
    }

    char path[256];
    snprintf(path, sizeof(path), MI_STORE_SD_ROOT "/%s", file);

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        if (errout) snprintf(errout, errcap, "io");
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        fclose(f);
        if (errout) snprintf(errout, errcap, "io");
        return false;
    }
    int len = (int)st.st_size;
    if (len <= 0 || len > MI_APP_MAX_BYTES) {
        fclose(f);
        if (errout) snprintf(errout, errcap, "bad_size");
        return false;
    }

    uint8_t *buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(f);
        if (errout) snprintf(errout, errcap, "oom");
        return false;
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) {
        heap_caps_free(buf);
        if (errout) snprintf(errout, errcap, "io");
        return false;
    }

    bool ok = mi_store_save(id, "sd", id, NULL, buf, len);
    heap_caps_free(buf);
    if (!ok && errout) {
        snprintf(errout, errcap, "save_fail");
    }
    return ok;
}

/* ================= SD 备份自动补装 ================= */

int mi_store_restore_from_sd(void)
{
    if (!sd_mounted()) {
        ESP_LOGI(TAG, "sd backup restore skipped (no /sdcard)");
        return -1;
    }
    DIR *d = opendir(MI_STORE_SD_BACKUP);
    if (d == NULL) {
        return 0;                        /* 有卡但还没备份目录：正常空状态 */
    }

    int installed = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        size_t nl = strlen(name);
        if (nl <= 4 || strcmp(name + nl - 4, ".lua") != 0) {
            continue;
        }
        size_t idl = nl - 4;
        if (idl == 0 || idl >= MI_APP_ID_MAX) {
            continue;
        }

        char id[MI_APP_ID_MAX];
        memcpy(id, name, idl);
        id[idl] = '\0';
        if (!id_ok(id)) {
            continue;                    /* 非法文件名不进仓库 */
        }
        if (mi_store_exists(id)) {
            continue;                    /* 已存在不覆盖，避免旧备份回滚新版本 */
        }

        char path[256];
        snprintf(path, sizeof(path), MI_STORE_SD_BACKUP "/%s", name);
        int len = file_size(path);
        if (len <= 0 || len > MI_APP_MAX_BYTES) {
            ESP_LOGW(TAG, "restore %s: bad size %d", id, len);
            continue;
        }

        uint8_t *buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            ESP_LOGW(TAG, "restore %s: oom", id);
            continue;
        }
        FILE *f = fopen(path, "rb");
        if (f == NULL) {
            heap_caps_free(buf);
            continue;
        }
        size_t got = fread(buf, 1, (size_t)len, f);
        fclose(f);
        if (got != (size_t)len) {
            heap_caps_free(buf);
            ESP_LOGW(TAG, "restore %s: short read %u/%d", id, (unsigned)got, len);
            continue;
        }

        if (mi_store_save(id, "sd-backup", id, NULL, buf, len)) {
            ESP_LOGI(TAG, "restored from SD backup: %s (%d B)", id, len);
            installed++;
        }
        heap_caps_free(buf);
    }
    closedir(d);
    ESP_LOGI(TAG, "sd backup restore done: new=%d", installed);
    return installed;
}
