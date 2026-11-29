/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_store.h
 * @brief S12 M2-1：Lua 小应用仓库（littlefs 内，目录化）
 *
 * 目录布局（内部 flash，掉电安全、开机即可用）：
 *   /littlefs/miniapp/<id>/app.lua         当前版本（原子写入，见下）
 *   /littlefs/miniapp/<id>/app.lua.bak     上一版本（安装失败/回滚用）
 *   /littlefs/miniapp/<id>/manifest.json   {id,version,name,hash,size}
 *
 * 兼容旧布局：M1 曾把源码平铺成 /littlefs/miniapp/<id>.lua，读取时自动回落。
 *
 * SD 卡不参与运行，只作为导入源（/sdcard/miniapps/ 目录下的 .lua 文件），
 * 见 miniapp_store_import_from_sd() / mi_store_list_sd()：
 *   · 内部 flash 是"已安装区"：开机可枚举、离线可启动、拔卡不影响；
 *   · SD 是"分发区"：用户拷进去的包，导入时才校验+拷入 flash。
 *
 * 线程纪律：本模块只做文件 I/O，不开 LVGL、不跑 Lua；调用方负责在
 *          miniapp_task（内部 RAM 栈）里调，别在 LVGL/ai_action 栈上调。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MI_STORE_ROOT        "/littlefs/miniapp"
#define MI_STORE_SD_ROOT     "/sdcard/miniapps"
#define MI_STORE_SD_BACKUP   "/sdcard/miniapps/backup"
#define MI_APP_MAX_BYTES     65536     /* 单应用 Lua 源上限（与云端 publish 一致） */
#define MI_APP_MAX_COUNT     64        /* 最多装多少个应用 */
#define MI_APP_ID_MAX        65
#define MI_APP_VER_MAX       33
#define MI_APP_NAME_MAX      33

typedef struct {
    char     id[MI_APP_ID_MAX];
    char     version[MI_APP_VER_MAX];
    char     name[MI_APP_NAME_MAX];
    int      size;
    bool     legacy;      /* true = M1 平铺文件 <id>.lua，false = 目录化 */
} mi_app_info_t;

/** 建根目录（幂等）。 */
bool mi_store_init(void);

/**
 * 扫描已安装应用。
 * @param out     输出数组
 * @param max     数组容量
 * @return        实际条目数（<0 表示根目录不可用）
 */
int mi_store_scan(mi_app_info_t *out, int max);

/** 该 id 是否已安装（目录或旧平铺文件任一存在）。 */
bool mi_store_exists(const char *id);

/** 已安装应用的 Lua 源码字节数（不存在返回 -1）。 */
int mi_store_size(const char *id);

/**
 * 原子安装：先写 app.lua.tmp → 校验长度 → rename 成 app.lua
 * （旧版先 rename 成 app.lua.bak，失败还能回落）。
 * @return false = 空间不足/写失败（调用方以此拒绝回执 ok）
 */
bool mi_store_save(const char *id, const char *version, const char *name,
                   const char *hash, const uint8_t *src, int len);

/**
 * 读源码。成功时 *out 指向 PSRAM 缓冲，调用方用 heap_caps_free 释放。
 * @return false = 不存在/读失败/超限
 */
bool mi_store_load(const char *id, uint8_t **out, int *out_len);

/** 删除应用（目录 + 旧平铺文件都删干净）。 */
bool mi_store_remove(const char *id);

/**
 * 从 SD 导入：把 /sdcard/miniapps/<file> 的文件名（去 .lua）当 id，
 * 读入并安装到 littlefs。
 * @param file     文件名（不含路径），如 "clock.lua"
 * @param errout   失败原因（bad_size/io/..），可为 NULL
 */
bool mi_store_import_from_sd(const char *file, char *errout, size_t errcap);

/** 列出 SD 导入源（.lua 文件），返回条目数。 */
int mi_store_list_sd(char names[][64], int max);

/**
 * 从 SD 备份区自动补装：扫描 /sdcard/miniapps/backup 下的 .lua 文件，
 * 只装 littlefs 里不存在的 id，已存在的不覆盖。SD 未挂载时返回 -1。
 * 设计给开机异步任务调用（会写 littlefs，不能在 LVGL 线程跑）。
 * @return 本次补装数量；-1 表示 SD 不可用
 */
int mi_store_restore_from_sd(void);

#ifdef __cplusplus
}
#endif
