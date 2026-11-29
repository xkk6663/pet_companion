/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_store.c
 * @brief S12 M2-1锛歀ua 灏忓簲鐢ㄤ粨搴撳疄鐜帮紙瑙佸ご鏂囦欢閲岀殑鐩綍甯冨眬璇存槑锛? */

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

/* ================= 灏忓伐鍏?================= */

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

/* id 鍙厑璁?[a-z0-9_-]锛岄槻姝?../ 閫冮€?*/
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

static int file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    return (int)st.st_size;
}

/* 鏋佺畝 JSON 鍙栧€硷細鎵?"key":"value"锛堝€奸噷涓嶅厑璁歌浆涔夛紝澶熺敤锛?*/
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
                continue;                    /* 绌虹洰褰?鍗婅鐘舵€佷笉绠?*/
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
            /* M1 鏃у竷灞€锛?id>.lua 骞抽摵 */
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

/* ================= 瀹夎 / 璇诲彇 / 鍒犻櫎 ================= */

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

    /* 鏃х増鏈暀涓€浠?.bak锛堝け璐ヤ笉褰卞搷瀹夎锛?*/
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
    ESP_LOGI(TAG, "removed %s (%s)", id, any ? "ok" : "nothing");
    return any;
}

/* ================= SD 瀵煎叆 ================= */

int mi_store_list_sd(char names[][64], int max)
{
    DIR *d = opendir(MI_STORE_SD_ROOT);
    if (d == NULL) {
        return 0;                        /* 娌℃彃鍗?娌＄洰褰曢兘绠楃┖锛屼笉鎶ラ敊 */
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

    /* 鏂囦欢鍚?鈫?id锛堝幓 .lua锛屽彧鐣欏悎娉曞瓧绗︼級 */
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
            *p = (char)(*p - 'A' + 'a');   /* 缁熶竴灏忓啓 */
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
