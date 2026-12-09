/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Lua 小应用仓库：littlefs(DATA) + SD(就地跑) + ROM(内置只读) + legacy(平铺)。
 * S17 起根目录有优先级：DATA > SD > ROM > legacy。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MI_APP_ID_MAX        65
#define MI_APP_VER_MAX       33
#define MI_APP_NAME_MAX      65
#define MI_APP_PATH_MAX      96
#define MI_APP_MANIFEST_MAX  4096
#define MI_APP_MAX_FILES     16
#define MI_APP_MAX_BYTES     65536
#define MI_APP_MAX_PKG_BYTES 98304

/* 各根的实际挂载路径（store 内部与 web 端点共用） */
#define MI_STORE_ROOT         "/littlefs/apps"
#define MI_STORE_ROM_ROOT     "/littlefs/apps_rom"
#define MI_STORE_LEGACY_ROOT  "/littlefs/miniapp"
#define MI_STORE_STAGING      "/littlefs/apps/.staging"
#define MI_STORE_TRASH        "/littlefs/apps/.trash"
#define MI_STORE_SD_ROOT      "/sdcard/apps"
#define MI_STORE_SD_LEGACY    "/sdcard/miniapps"
#define MI_STORE_SD_BACKUP    "/sdcard/apps/.backup"
#define MI_STORE_SD_LEGACY_BK "/sdcard/miniapps/backup"

/* SD 根放宽（生态包实测：fruit 561KB / aquarium 702KB / mosaico 1.45MB） */
#define MI_SD_APP_MAX_FILES  64
#define MI_SD_MAX_BYTES      524288
#define MI_SD_MAX_PKG_BYTES  4194304

typedef enum {
    MI_STORE_ROOT_DATA = 0,     /* /littlefs/apps（默认安装目标） */
    MI_STORE_ROOT_SD = 1,       /* /sdcard/apps（就地跑，不拷贝） */
    MI_STORE_ROOT_ROM = 2,      /* 内置只读 */
    MI_STORE_ROOT_LEGACY = 3,   /* /littlefs/miniapp 平铺旧格式 */
} mi_root_t;

typedef struct {
    char     id[MI_APP_ID_MAX];
    char     version[MI_APP_VER_MAX];
    char     name[MI_APP_NAME_MAX];
    char     entry[MI_APP_PATH_MAX];
    char     icon[MI_APP_PATH_MAX];
    char     requires[MI_APP_PATH_MAX];
    int      size;
    int      order;
    bool     visible;
    bool     builtin;
    bool     legacy;
    bool     on_sd;
} mi_app_info_t;

/* ---------------- 基础仓库 ---------------- */

bool mi_store_init(void);
int  mi_store_scan(mi_app_info_t *out, int max);
bool mi_store_exists(const char *id);
bool mi_store_info(const char *id, mi_app_info_t *out);
bool mi_store_args(const char *id, char *out, size_t cap);
int  mi_store_size(const char *id);
int  mi_store_rom_size(const char *id);
bool mi_store_load(const char *id, uint8_t **out, int *out_len);
bool mi_store_save(const char *id, const char *version, const char *name,
                   const char *hash, const uint8_t *src, int len);
bool mi_store_rom_save(const char *id, const char *version, const char *name,
                       const char *hash, const uint8_t *src, int len);
bool mi_store_remove(const char *id);

/* ---------------- 整包 staging ---------------- */

bool mi_pkg_begin(const char *id);
bool mi_pkg_has(const char *id, const char *rel);
bool mi_pkg_write(const char *id, const char *rel, const uint8_t *data, int len);
bool mi_pkg_read(const char *id, const char *rel, uint8_t **out, int *out_len);
bool mi_pkg_entry(const char *id, char *entry, size_t entry_cap,
                  uint8_t **src, int *src_len,
                  char *display_name, size_t name_cap,
                  char *version, size_t ver_cap,
                  char *args_json, size_t args_cap,
                  char *err, size_t err_cap);
bool mi_pkg_commit(const char *id, char *err, size_t err_cap);
void mi_pkg_abort(const char *id);
const char *mi_src_check_require(const char *code, int len, char *err, size_t cap);
bool mi_pkg_check_modules(const char *id, char *err, size_t err_cap);

/* ---------------- SD 导入 / 迁移 ---------------- */

int  mi_store_list_sd(char names[][64], int max);
bool mi_store_import_from_sd(const char *name, char *errout, size_t errcap);
int  mi_store_restore_from_sd(void);
int  mi_store_migrate_legacy(void);

/* ---------------- S17：根目录 / 分层上限 / 变更序号 ---------------- */

int  mi_root_max_entry(mi_root_t root);
int  mi_root_max_files(mi_root_t root);
int  mi_root_max_pkg(mi_root_t root);
bool mi_store_root_dir(mi_root_t root, char *out, size_t cap);
bool mi_store_root_of(const char *id, mi_root_t *out);
bool mi_store_dir(const char *id, char *out, size_t cap);
bool mi_store_remove_ex(const char *id, mi_root_t root);
uint32_t mi_store_change_seq(void);
void mi_store_notify_changed(void);

/** 校验已落在目标目录里的包（清单合法 + entry 存在 + 分层上限；不做模块预检）。 */
bool mi_store_validate_dir(const char *id, const char *dir, mi_root_t root,
                           char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
