/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * S17 商店目录：拉取 Skills Lab 生态 apps-data.json，缓存到本地，按清单逐文件安装。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MI_CAT_MAX       64
#define MI_CAT_ID_MAX    48
#define MI_CAT_TITLE_MAX 48
#define MI_CAT_DESC_MAX  128
#define MI_CAT_ICON_MAX  64

typedef struct {
    char id[MI_CAT_ID_MAX];
    char title[MI_CAT_TITLE_MAX];
    char desc[MI_CAT_DESC_MAX];
    char icon[MI_CAT_ICON_MAX];   /* 包内相对路径，如 assets/icon.jpg */
    int  size;                    /* totalSize（字节） */
    bool featured;
    bool needs_imu;
} mi_cat_item_t;

typedef enum {
    MI_CAT_IDLE = 0,
    MI_CAT_REFRESHING,
    MI_CAT_INSTALLING,
    MI_CAT_ERROR,
} mi_cat_state_t;

/** 首次调用：建互斥/读缓存（有缓存就能立刻出列表，不阻塞 UI）。 */
bool mi_catalog_init(void);

int mi_catalog_count(void);
const mi_cat_item_t *mi_catalog_at(int idx);
const mi_cat_item_t *mi_catalog_find(const char *id);

mi_cat_state_t mi_catalog_state(void);
const char *mi_catalog_message(void);       /* 最近一次错误/进度文案（只读） */
uint32_t mi_catalog_gen(void);              /* 列表版本号，UI 变了才重建 */

/** 异步：刷新生态目录（联网）。重复调用返回 false。 */
bool mi_catalog_refresh_async(void);

/** 异步：安装/续装某个应用（联网）。 */
bool mi_catalog_install_async(const char *id);

bool mi_catalog_busy(void);

/** 安装进度：已下载文件数 / 总数 / 当前文件。 */
void mi_catalog_progress(int *done, int *total, const char **cur_file);

/** 取消当前的刷新/安装（下一块数据前生效）。 */
void mi_catalog_cancel(void);

/** 本地是否装了这个应用（SD 或 littlefs）。 */
bool mi_catalog_is_installed(const char *id);

/** 应用所在目录（装在哪根就返回哪根）；未装返回 false。 */
bool mi_catalog_app_dir(const char *id, char *out, size_t cap);

/** 目录/安装根（SD 优先）。 */
const char *mi_catalog_root(void);

/** 从根上删除应用（SD 与 littlefs 都删）。 */
bool mi_catalog_remove(const char *id);

#ifdef __cplusplus
}
#endif
