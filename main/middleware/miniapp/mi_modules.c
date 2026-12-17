/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mi_modules.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lauxlib.h"
#include "lualib.h"
#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "../audio/audio_service.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if CONFIG_MI_DISPLAY_BACKEND_OFFICIAL
/* S18：官方 `lua_module_display`（渲染核 + 绑定）。require 表里仍是
 * `luaopen_display`，只是实现换成了官方那份；`lua_module_display_register()`
 * 负责建互斥锁并把 `<close>` 退出清理注册到 cap_lua 垫片。 */
#include "display/lua_module_display.h"
#else
#include "mi_display.h"
#endif
#include "miniapp_runtime.h"

static const char *TAG = "MI_MODULES";

#define MI_IO_MAX_BYTES (512 * 1024)
#define MI_IO_FILE_MT   "mi.io.file"

static char s_app_dir[256];

/* ---------------- 路径 ---------------- */

static bool path_safe(const char *p)
{
    return p != NULL && p[0] != '\0' && strstr(p, "..") == NULL && strchr(p, '\\') == NULL;
}

/** 相对路径按应用目录展开；绝对路径必须落在允许根内。 */
static bool resolve_path(const char *in, char *out, size_t cap)
{
    if (!path_safe(in)) {
        return false;
    }
    if (in[0] == '/') {
        bool ok = strncmp(in, "/sdcard", 7) == 0 || strncmp(in, "/littlefs", 9) == 0;
        if (!ok) {
            return false;
        }
        snprintf(out, cap, "%s", in);
        return true;
    }
    if (s_app_dir[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s/%s", s_app_dir, in);
    return true;
}

static bool read_all(const char *path, uint8_t **out, int *out_len)
{
    *out = NULL;
    *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > MI_IO_MAX_BYTES) {
        fclose(f);
        return false;
    }
    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(f);
        return false;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        heap_caps_free(buf);
        fclose(f);
        return false;
    }
    fclose(f);
    *out = buf;
    *out_len = (int)sz;
    return true;
}

/* ---------------- io.open 受限文件 ---------------- */

typedef struct {
    FILE *fp;
} mi_io_file_t;

static mi_io_file_t *check_file(lua_State *L)
{
    mi_io_file_t *f = luaL_checkudata(L, 1, MI_IO_FILE_MT);
    if (f->fp == NULL) {
        luaL_error(L, "attempt to use a closed file");
    }
    return f;
}

static int l_file_read(lua_State *L)
{
    mi_io_file_t *f = check_file(L);
    const char *fmt = lua_isnoneornil(L, 2) ? "l" : luaL_optstring(L, 2, "l");
    if (fmt[0] == '*') {
        fmt++;
    }
    if (strcmp(fmt, "a") == 0) {
        fseek(f->fp, 0, SEEK_END);
        long sz = ftell(f->fp);
        fseek(f->fp, 0, SEEK_SET);
        if (sz < 0 || sz > MI_IO_MAX_BYTES) {
            lua_pushnil(L);
            return 1;
        }
        char *buf = heap_caps_malloc((size_t)sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            lua_pushnil(L);
            return 1;
        }
        size_t got = fread(buf, 1, (size_t)sz, f->fp);
        buf[got] = '\0';
        lua_pushlstring(L, buf, got);
        heap_caps_free(buf);
        return 1;
    }
    if (strcmp(fmt, "l") == 0) {
        char line[512];
        if (fgets(line, sizeof(line), f->fp) == NULL) {
            lua_pushnil(L);
            return 1;
        }
        size_t n = strlen(line);
        if (n > 0 && line[n - 1] == '\n') {
            line[n - 1] = '\0';
            n--;
        }
        lua_pushlstring(L, line, n);
        return 1;
    }
    if (strcmp(fmt, "n") == 0) {
        double v = 0;
        if (fscanf(f->fp, "%lf", &v) != 1) {
            lua_pushnil(L);
            return 1;
        }
        lua_pushnumber(L, v);
        return 1;
    }
    return luaL_error(L, "io file:read format '%s' unsupported", fmt);
}

static int l_file_close(lua_State *L)
{
    mi_io_file_t *f = luaL_checkudata(L, 1, MI_IO_FILE_MT);
    if (f->fp != NULL) {
        fclose(f->fp);
        f->fp = NULL;
    }
    return 0;
}

static int l_file_gc(lua_State *L)
{
    mi_io_file_t *f = luaL_testudata(L, 1, MI_IO_FILE_MT);
    if (f != NULL && f->fp != NULL) {
        fclose(f->fp);
        f->fp = NULL;
    }
    return 0;
}

static int l_file_seek(lua_State *L)
{
    mi_io_file_t *f = check_file(L);
    const char *whence = luaL_optstring(L, 2, "cur");
    long off = (long)luaL_optinteger(L, 3, 0);
    int w = SEEK_SET;
    if (strcmp(whence, "cur") == 0) w = SEEK_CUR;
    else if (strcmp(whence, "end") == 0) w = SEEK_END;
    fseek(f->fp, off, w);
    lua_pushinteger(L, (lua_Integer)ftell(f->fp));
    return 1;
}

static int l_io_open(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    const char *mode = luaL_optstring(L, 2, "r");
    if (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL) {
        return luaL_error(L, "io.open is read-only; use storage.write_file");
    }
    char full[320];
    if (!resolve_path(path, full, sizeof(full))) {
        lua_pushnil(L);
        lua_pushstring(L, "bad_path");
        return 2;
    }
    FILE *fp = fopen(full, "rb");
    if (fp == NULL) {
        lua_pushnil(L);
        lua_pushstring(L, strerror(errno));
        return 2;
    }
    mi_io_file_t *f = lua_newuserdata(L, sizeof(*f));
    f->fp = fp;
    luaL_getmetatable(L, MI_IO_FILE_MT);
    lua_setmetatable(L, -2);
    return 1;
}

/* ---------------- debug 沙箱 ---------------- */

static int l_debug_getinfo(lua_State *L)
{
    (void)luaL_optinteger(L, 1, 1);
    (void)luaL_optstring(L, 2, "S");
    lua_createtable(L, 0, 4);
    char src[320];
    /* ★ 2026-12-09：生态包用 source 反推自身目录，正则形如
     *   ^@(.*)/scripts/[^/]+$。桩里必须带上 /scripts/<file>，否则 assert
     *   "cannot resolve XXX path"。这里给一个稳定的虚构入口名。 */
    snprintf(src, sizeof(src), "@%s/scripts/main.lua",
             s_app_dir[0] ? s_app_dir : "?");
    lua_pushstring(L, src);
    lua_setfield(L, -2, "source");
    lua_pushstring(L, s_app_dir[0] ? s_app_dir : "?");
    lua_setfield(L, -2, "short_src");
    lua_pushinteger(L, -1);
    lua_setfield(L, -2, "currentline");
    lua_pushstring(L, "main");
    lua_setfield(L, -2, "what");
    return 1;
}

static int l_debug_traceback(lua_State *L)
{
    if (lua_isstring(L, 1)) {
        lua_pushvalue(L, 1);
    } else {
        lua_pushstring(L, "");
    }
    return 1;
}

/* ---------------- require / loadfile ---------------- */

/* 这些库表定义在文件后半段，先声明，供 require 工厂函数引用 */
static const luaL_Reg s_storage_lib[];
static const luaL_Reg s_json_lib[];
static const luaL_Reg s_system_lib[];
static const luaL_Reg s_delay_lib[];
static const luaL_Reg s_audio_lib[];

/* 生态包普遍写 require("delay")/require("json")，而模块表只有 display，
 * 结果所有包在 toplevel 就 module not found（真机 17 个 app 全打不开）。
 * 这里给每个内置库补一个 luaopen_*，返回同名全局表的拷贝。 */
static int open_storage(lua_State *L)
{
    lua_newtable(L);
    luaL_setfuncs(L, s_storage_lib, 0);
    return 1;
}

static int open_json(lua_State *L)
{
    lua_newtable(L);
    luaL_setfuncs(L, s_json_lib, 0);
    return 1;
}

static int open_system(lua_State *L)
{
    lua_newtable(L);
    luaL_setfuncs(L, s_system_lib, 0);
    return 1;
}

static int open_delay(lua_State *L)
{
    lua_newtable(L);
    luaL_setfuncs(L, s_delay_lib, 0);
    return 1;
}

static int open_audio(lua_State *L)
{
    lua_newtable(L);
    luaL_setfuncs(L, s_audio_lib, 0);
    return 1;
}

static int l_require(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    static const struct {
        const char *name;
        lua_CFunction fn;
    } mods[] = {
        { "display", luaopen_display },
        { "storage", open_storage },
        { "json",    open_json },
        { "system",  open_system },
        { "delay",   open_delay },
        { "audio",   open_audio },
        { NULL, NULL },
    };
    lua_getfield(L, LUA_REGISTRYINDEX, "mi.modules");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "mi.modules");
    }
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1)) {
        return 1;                       /* 已加载 */
    }
    lua_pop(L, 1);
    for (int i = 0; mods[i].name != NULL; i++) {
        if (strcmp(mods[i].name, name) == 0) {
            lua_pushcfunction(L, mods[i].fn);
            lua_pushstring(L, name);
            lua_call(L, 1, 1);
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, name);
            return 1;
        }
    }
    return luaL_error(L, "module '%s' not found", name);
}

static int load_file_common(lua_State *L, bool exec)
{
    const char *path = luaL_checkstring(L, 1);
    char full[320];
    if (!resolve_path(path, full, sizeof(full))) {
        lua_pushnil(L);
        lua_pushstring(L, "bad_path");
        return 2;
    }
    if (luaL_loadfilex(L, full, "t") != LUA_OK) {
        lua_pushnil(L);
        lua_insert(L, -2);              /* nil, err */
        return 2;
    }
    if (!exec) {
        return 1;
    }
    lua_call(L, 0, LUA_MULTRET);
    return lua_gettop(L) - 1;
}

static int l_loadfile(lua_State *L) { return load_file_common(L, false); }
static int l_dofile(lua_State *L)   { return load_file_common(L, true); }

/* ---------------- storage ---------------- */

static bool is_dir_path(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int l_root_dir(lua_State *L)
{
    lua_pushstring(L, is_dir_path("/sdcard") ? "/sdcard" : "/littlefs");
    return 1;
}

static int l_join_path(lua_State *L)
{
    int n = lua_gettop(L);
    char out[320];
    size_t used = 0;
    out[0] = '\0';
    for (int i = 1; i <= n; i++) {
        const char *p = luaL_checkstring(L, i);
        if (p[0] == '/') {
            used = 0;
        }
        if (used > 0 && out[used - 1] != '/') {
            out[used++] = '/';
        }
        size_t l = strlen(p);
        if (used + l >= sizeof(out)) {
            return luaL_error(L, "storage.join_path too long");
        }
        memcpy(out + used, p, l);
        used += l;
        out[used] = '\0';
    }
    lua_pushstring(L, out);
    return 1;
}

static int l_exists(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushboolean(L, 0);
        return 1;
    }
    struct stat st;
    lua_pushboolean(L, stat(full, &st) == 0);
    return 1;
}

static int l_stat(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushnil(L);
        return 1;
    }
    struct stat st;
    if (stat(full, &st) != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 3);
    lua_pushinteger(L, (lua_Integer)st.st_size); lua_setfield(L, -2, "size");
    lua_pushboolean(L, S_ISDIR(st.st_mode));    lua_setfield(L, -2, "is_dir");
    lua_pushinteger(L, (lua_Integer)st.st_mtime); lua_setfield(L, -2, "mtime");
    return 1;
}

static int l_mkdir(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "bad_path");
        return 2;
    }
    if (is_dir_path(full)) {
        lua_pushboolean(L, 1);
        return 1;
    }
    /* 逐级 mkdir */
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s", full);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    bool ok = mkdir(tmp, 0777) == 0 || is_dir_path(tmp);
    lua_pushboolean(L, ok);
    if (!ok) {
        lua_pushstring(L, strerror(errno));
        return 2;
    }
    return 1;
}

static int l_read_file(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushnil(L);
        lua_pushstring(L, "bad_path");
        return 2;
    }
    uint8_t *buf = NULL;
    int len = 0;
    if (!read_all(full, &buf, &len)) {
        lua_pushnil(L);
        lua_pushstring(L, "read_failed");
        return 2;
    }
    lua_pushlstring(L, (const char *)buf, (size_t)len);
    heap_caps_free(buf);
    return 1;
}

static int l_write_file(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "bad_path");
        return 2;
    }
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    FILE *f = fopen(full, "wb");
    if (f == NULL) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, strerror(errno));
        return 2;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    lua_pushboolean(L, ok);
    if (!ok) {
        lua_pushstring(L, "write_failed");
        return 2;
    }
    return 1;
}

static int l_remove(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, remove(full) == 0);
    return 1;
}

static int l_rename(lua_State *L)
{
    char a[320], b[320];
    if (!resolve_path(luaL_checkstring(L, 1), a, sizeof(a)) ||
        !resolve_path(luaL_checkstring(L, 2), b, sizeof(b))) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, rename(a, b) == 0);
    return 1;
}

static int l_listdir(lua_State *L)
{
    char full[320];
    if (!resolve_path(luaL_checkstring(L, 1), full, sizeof(full))) {
        lua_pushnil(L);
        return 1;
    }
    DIR *d = opendir(full);
    if (d == NULL) {
        lua_pushnil(L);
        return 1;
    }
    lua_newtable(L);
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        lua_pushstring(L, de->d_name);
        lua_rawseti(L, -2, ++n);
    }
    closedir(d);
    return 1;
}

static int l_free_space(lua_State *L)
{
    /* FATFS/littlefs 没有统一 statvfs；这里只报“可用与否” */
    lua_pushinteger(L, is_dir_path("/sdcard") ? 1 : 0);
    return 1;
}

static int l_get_app_setting(lua_State *L) { (void)L; lua_pushnil(L); return 1; }
static int l_set_app_setting(lua_State *L) { (void)L; lua_pushboolean(L, 0); return 1; }

/* ---------------- json ---------------- */

static void push_json(lua_State *L, const cJSON *v)
{
    if (v == NULL) { lua_pushnil(L); return; }
    if (cJSON_IsObject(v)) {
        lua_newtable(L);
        for (const cJSON *c = v->child; c != NULL; c = c->next) {
            push_json(L, c);
            lua_setfield(L, -2, c->string != NULL ? c->string : "");
        }
        return;
    }
    if (cJSON_IsArray(v)) {
        lua_newtable(L);
        int i = 1;
        for (const cJSON *c = v->child; c != NULL; c = c->next) {
            push_json(L, c);
            lua_rawseti(L, -2, i++);
        }
        return;
    }
    if (cJSON_IsString(v)) { lua_pushstring(L, v->valuestring != NULL ? v->valuestring : ""); return; }
    if (cJSON_IsBool(v)) { lua_pushboolean(L, cJSON_IsTrue(v)); return; }
    if (cJSON_IsNumber(v)) { lua_pushnumber(L, v->valuedouble); return; }
    lua_pushnil(L);
}

static bool table_is_array(lua_State *L, int idx)
{
    lua_Integer n = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        lua_pop(L, 1);
        n++;
    }
    lua_pushnil(L);
    lua_Integer max = 0;
    while (lua_next(L, idx) != 0) {
        lua_pop(L, 1);
        if (!lua_isinteger(L, -1)) {
            return false;
        }
        lua_Integer k = lua_tointeger(L, -1);
        if (k > max) max = k;
    }
    return n > 0 && max == n;
}

static cJSON *table_to_json(lua_State *L, int idx, int depth)
{
    if (depth > 12) {
        return NULL;
    }
    if (lua_isboolean(L, idx)) {
        return cJSON_CreateBool(lua_toboolean(L, idx));
    }
    if (lua_isnumber(L, idx)) {
        return cJSON_CreateNumber(lua_tonumber(L, idx));
    }
    if (lua_isstring(L, idx)) {
        return cJSON_CreateString(lua_tostring(L, idx));
    }
    if (!lua_istable(L, idx)) {
        return cJSON_CreateNull();
    }
    bool arr = table_is_array(L, idx);
    cJSON *node = arr ? cJSON_CreateArray() : cJSON_CreateObject();
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (arr) {
            cJSON *v = table_to_json(L, lua_gettop(L), depth + 1);
            cJSON_AddItemToArray(node, v != NULL ? v : cJSON_CreateNull());
        } else {
            const char *k = lua_tostring(L, -2);
            if (k != NULL) {
                cJSON *v = table_to_json(L, lua_gettop(L), depth + 1);
                cJSON_AddItemToObject(node, k, v != NULL ? v : cJSON_CreateNull());
            }
        }
        lua_pop(L, 1);
    }
    return node;
}

static int l_json_encode(lua_State *L)
{
    luaL_checkany(L, 1);
    cJSON *v = table_to_json(L, 1, 0);
    if (v == NULL) {
        return luaL_error(L, "json.encode nesting too deep");
    }
    char *s = cJSON_PrintUnformatted(v);
    cJSON_Delete(v);
    if (s == NULL) {
        return luaL_error(L, "json.encode oom");
    }
    lua_pushstring(L, s);
    cJSON_free(s);
    return 1;
}

static int l_json_decode(lua_State *L)
{
    const char *s = luaL_checkstring(L, 1);
    cJSON *v = cJSON_Parse(s);
    if (v == NULL) {
        lua_pushnil(L);
        lua_pushstring(L, "invalid_json");
        return 2;
    }
    push_json(L, v);
    cJSON_Delete(v);
    return 1;
}

/* ---------------- system / delay / audio ---------------- */

static int l_millis(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)(esp_timer_get_time() / 1000));
    return 1;
}

static int l_sys_info(lua_State *L)
{
    lua_createtable(L, 0, 4);
    lua_pushinteger(L, (lua_Integer)esp_get_free_heap_size()); lua_setfield(L, -2, "free_heap");
    lua_pushinteger(L, (lua_Integer)esp_get_free_internal_heap_size()); lua_setfield(L, -2, "free_internal");
    lua_pushinteger(L, (lua_Integer)(esp_timer_get_time() / 1000)); lua_setfield(L, -2, "uptime_ms");
    lua_pushstring(L, "pet_companion"); lua_setfield(L, -2, "product");
    return 1;
}

/* 生态语义：system.time() → 秒；system.date(fmt) → 本地时间字符串；
 * system.uptime() → 秒；system.millis() → 毫秒。 */
static int l_sys_time(lua_State *L)
{
    time_t now = time(NULL);
    if (now < 0) {
        return luaL_error(L, "system clock not set");
    }
    lua_pushnumber(L, (lua_Number)now);
    return 1;
}

static int l_sys_date(lua_State *L)
{
    const char *fmt = luaL_optstring(L, 1, "%Y-%m-%d %H:%M:%S");
    char buf[128];
    struct tm local_time;
    time_t now = time(NULL);
    localtime_r(&now, &local_time);
    if (strftime(buf, sizeof(buf), fmt, &local_time) == 0) {
        return luaL_error(L, "system.date: bad format");
    }
    lua_pushstring(L, buf);
    return 1;
}

static int l_sys_uptime(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)(esp_timer_get_time() / 1000000));
    return 1;
}

static int l_delay_ms(lua_State *L)
{
    int ms = (int)luaL_checkinteger(L, 1);
    while (ms > 0) {
        if (miniapp_runtime_stop_requested()) {
            return luaL_error(L, "stopped");
        }
        int chunk = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(chunk));
        ms -= chunk;
    }
    return 0;
}

typedef struct {
    uint32_t period_ms;
    uint32_t next_ms;
} mi_periodic_t;

static int l_periodic_wait(lua_State *L)
{
    mi_periodic_t *p = luaL_checkudata(L, 1, "mi.delay.periodic");
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (p->next_ms == 0 || now >= p->next_ms + p->period_ms * 4) {
        p->next_ms = now + p->period_ms;
        return 1;
    }
    int32_t wait = (int32_t)(p->next_ms - now);
    if (wait > 0) {
        if (miniapp_runtime_stop_requested()) {
            return luaL_error(L, "stopped");
        }
        vTaskDelay(pdMS_TO_TICKS((uint32_t)wait));
    }
    p->next_ms += p->period_ms;
    return 1;
}

static int l_periodic_reset(lua_State *L)
{
    mi_periodic_t *p = luaL_checkudata(L, 1, "mi.delay.periodic");
    p->next_ms = 0;
    return 0;
}

static int l_delay_periodic(lua_State *L)
{
    uint32_t ms = (uint32_t)luaL_checkinteger(L, 1);
    mi_periodic_t *p = lua_newuserdata(L, sizeof(*p));
    p->period_ms = ms > 0 ? ms : 1;
    p->next_ms = 0;
    if (luaL_newmetatable(L, "mi.delay.periodic")) {
        lua_newtable(L);
        lua_pushcfunction(L, l_periodic_wait); lua_setfield(L, -2, "wait");
        lua_pushcfunction(L, l_periodic_reset); lua_setfield(L, -2, "reset");
        lua_setfield(L, -2, "__index");
    }
    lua_setmetatable(L, -2);
    return 1;
}

/* ---------------- audio（生态 facade 的最小可用桩） ----------------
 * snake_game 这类生态包会 audio.open_output() → out:info()/write()/set_volume()。
 * 本板音频播放链路走 audio_service，但 Lua 侧还没有真正的流式输出对象；
 * 先提供 16-bit / 16 kHz / 1ch 的“吞字节”输出对象，保证应用不因 audio 缺失而退出，
 * 游戏逻辑与画面照常跑（音效暂时无声）。 */

typedef struct { int volume; bool closed; int mode; } mi_aout_ud_t;
#define MI_AUDIO_OUT_MT "mi.audio.out"

static mi_aout_ud_t *check_aout(lua_State *L, int idx)
{
    return (mi_aout_ud_t *)luaL_checkudata(L, idx, MI_AUDIO_OUT_MT);
}

static int l_aout_info(lua_State *L)
{
    (void)check_aout(L, 1);
    lua_createtable(L, 0, 5);
    lua_pushinteger(L, 16000); lua_setfield(L, -2, "sample_rate");
    lua_pushinteger(L, 1);     lua_setfield(L, -2, "channels");
    lua_pushinteger(L, 16);    lua_setfield(L, -2, "bits");
    lua_pushstring(L, "s16le"); lua_setfield(L, -2, "format");
    return 1;
}

static int l_aout_write(lua_State *L)
{
    mi_aout_ud_t *o = check_aout(L, 1);
    if (o->closed) {
        lua_pushnil(L);
        lua_pushstring(L, "output closed");
        return 2;
    }
    size_t len = 0;
    const void *pcm = luaL_checklstring(L, 2, &len);
    esp_err_t err = ESP_OK;
    if (o->mode == 1) {
        err = audio_service_ext_write(pcm, len);
    } else if (o->mode == 2) {
        err = audio_service_ext_write_mono_duplex(pcm, len);
    }
    if (err == ESP_ERR_INVALID_STATE) {
        lua_pushnil(L);                 /* 忙：应用侧会稍后重试 */
        lua_pushstring(L, "busy");
        return 2;
    }
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushstring(L, "audio write failed");
        return 2;
    }
    static int s_wr;
    s_wr++;
    if (s_wr <= 3 || s_wr % 100 == 0) {
        ESP_LOGI("MI_AUDIO", "write#%d %u B mode=%d", s_wr, (unsigned)len, o->mode);
    }
    lua_pushinteger(L, (lua_Integer)len);
    return 1;
}

static int l_aout_set_volume(lua_State *L)
{
    mi_aout_ud_t *o = check_aout(L, 1);
    int v = (int)luaL_optinteger(L, 2, o->volume);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    o->volume = v;
    audio_cmd_t cmd = { .id = AUDIO_CMD_SET_VOLUME, .value = v * 90 / 100 };
    audio_service_post_cmd(&cmd);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_aout_get_volume(lua_State *L)
{
    mi_aout_ud_t *o = check_aout(L, 1);
    lua_pushinteger(L, o->volume);
    return 1;
}

static int l_aout_close(lua_State *L)
{
    mi_aout_ud_t *o = check_aout(L, 1);
    if (!o->closed) {
        o->closed = true;
        if (o->mode == 1) {
            audio_service_ext_release();
        }
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_audio_open(lua_State *L)
{
    (void)L;
    mi_aout_ud_t *o = (mi_aout_ud_t *)lua_newuserdata(L, sizeof(*o));
    o->volume = 70;
    o->closed = false;
    o->mode = 0;

    /* 音效走音频服务：独占租借（小智 AFE 常驻）时直写 duplex，
     * 否则 STREAM 占用；两者都失败就退回静默对象，保证游戏不退出。 */
    if (audio_service_ext_is_exclusive()) {
        o->mode = 2;
    } else {
        audio_ext_fmt_t fmt = { .sample_rate = 16000, .channels = 1, .bits = 16 };
        if (audio_service_ext_claim(&fmt) == ESP_OK) {
            o->mode = 1;
        } else {
            o->mode = 0;
            ESP_LOGW("MI_AUDIO", "audio busy, effects muted for this app");
        }
    }
    ESP_LOGI("MI_AUDIO", "open_output mode=%d (%s)", o->mode,
             o->mode == 2 ? "duplex" : o->mode == 1 ? "stream" : "silent");
    if (luaL_newmetatable(L, MI_AUDIO_OUT_MT)) {
        lua_newtable(L);
        lua_pushcfunction(L, l_aout_info);       lua_setfield(L, -2, "info");
        lua_pushcfunction(L, l_aout_write);      lua_setfield(L, -2, "write");
        lua_pushcfunction(L, l_aout_set_volume); lua_setfield(L, -2, "set_volume");
        lua_pushcfunction(L, l_aout_get_volume); lua_setfield(L, -2, "get_volume");
        lua_pushcfunction(L, l_aout_close);      lua_setfield(L, -2, "close");
        lua_setfield(L, -2, "__index");
    }
    lua_setmetatable(L, -2);
    return 1;
}

static const luaL_Reg s_storage_lib[] = {
    { "get_root_dir", l_root_dir }, { "join_path", l_join_path },
    { "exists", l_exists }, { "stat", l_stat }, { "mkdir", l_mkdir },
    { "write_file", l_write_file }, { "read_file", l_read_file },
    { "remove", l_remove }, { "rename", l_rename }, { "listdir", l_listdir },
    { "get_free_space", l_free_space },
    { "get_app_setting", l_get_app_setting }, { "set_app_setting", l_set_app_setting },
    { NULL, NULL },
};

static const luaL_Reg s_json_lib[] = {
    { "encode", l_json_encode }, { "decode", l_json_decode }, { NULL, NULL },
};

static int l_os_clock(lua_State *L)
{
    lua_pushnumber(L, (lua_Number)(esp_timer_get_time() / 1000000.0));
    return 1;
}

static int l_os_difftime(lua_State *L)
{
    lua_Number a = luaL_checknumber(L, 1);
    lua_Number b = luaL_optnumber(L, 2, 0);
    lua_pushnumber(L, a - b);
    return 1;
}

static const luaL_Reg s_os_lib[] = {
    { "time", l_sys_time }, { "date", l_sys_date },
    { "clock", l_os_clock }, { "difftime", l_os_difftime },
    { NULL, NULL },
};

static const luaL_Reg s_system_lib[] = {
    { "millis", l_millis }, { "uptime", l_sys_uptime }, { "time", l_sys_time },
    { "date", l_sys_date }, { "info", l_sys_info }, { NULL, NULL },
};

static const luaL_Reg s_delay_lib[] = {
    { "delay_ms", l_delay_ms }, { "periodic", l_delay_periodic }, { "ms", l_delay_ms },
    { NULL, NULL },
};

static const luaL_Reg s_audio_lib[] = {
    { "open_output", l_audio_open }, { NULL, NULL },
};

void mi_modules_install(lua_State *L)
{
    const char *dir = miniapp_runtime_app_dir();
    snprintf(s_app_dir, sizeof(s_app_dir), "%s", dir != NULL ? dir : "");

    if (luaL_newmetatable(L, MI_IO_FILE_MT)) {
        lua_pushcfunction(L, l_file_gc); lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, l_file_close); lua_setfield(L, -2, "__close");
        lua_newtable(L);
        lua_pushcfunction(L, l_file_read); lua_setfield(L, -2, "read");
        lua_pushcfunction(L, l_file_read); lua_setfield(L, -2, "lines");
        lua_pushcfunction(L, l_file_close); lua_setfield(L, -2, "close");
        lua_pushcfunction(L, l_file_seek); lua_setfield(L, -2, "seek");
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, l_io_open); lua_setfield(L, -2, "open");
    lua_setglobal(L, "io");

    lua_newtable(L);
    lua_pushcfunction(L, l_debug_getinfo); lua_setfield(L, -2, "getinfo");
    lua_pushcfunction(L, l_debug_traceback); lua_setfield(L, -2, "traceback");
    lua_setglobal(L, "debug");

    lua_pushcfunction(L, l_require); lua_setglobal(L, "require");
    lua_pushcfunction(L, l_loadfile); lua_setglobal(L, "loadfile");
    lua_pushcfunction(L, l_dofile); lua_setglobal(L, "dofile");

    lua_newtable(L);
    luaL_setfuncs(L, s_storage_lib, 0);
    lua_setglobal(L, "storage");

    lua_newtable(L);
    luaL_setfuncs(L, s_json_lib, 0);
    lua_setglobal(L, "json");

    lua_newtable(L);
    luaL_setfuncs(L, s_system_lib, 0);
    lua_setglobal(L, "system");

    /* ★ 2026-12-09：生态包直接调 os.time/os.date/os.clock（标准 Lua os 库），
     *   之前沙箱没给 os，snake_game 在 toplevel 就 nil 索引失败。 */
    lua_newtable(L);
    luaL_setfuncs(L, s_os_lib, 0);
    lua_setglobal(L, "os");

    lua_newtable(L);
    luaL_setfuncs(L, s_delay_lib, 0);
    lua_setglobal(L, "delay");

    lua_newtable(L);
    luaL_setfuncs(L, s_audio_lib, 0);
    lua_setglobal(L, "audio");

#if CONFIG_MI_DISPLAY_BACKEND_OFFICIAL
    esp_err_t disp_err = lua_module_display_register();
    if (disp_err != ESP_OK) {
        ESP_LOGE(TAG, "display module register failed: %s", esp_err_to_name(disp_err));
    }
#endif
    ESP_LOGI(TAG, "modules installed, app_dir=%s", s_app_dir[0] ? s_app_dir : "(none)");
}
