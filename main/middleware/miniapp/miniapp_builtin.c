/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_builtin.c
 * @brief 内置示例应用表（源码由 CMake EMBED_TXTFILES 打进来）
 *
 * 线程纪律：写 littlefs 会进 cache-disabled 段，不能在 UI(LVGL) 任务的栈上做。
 *           正常路径由 main.c 开机时调 miniapp_builtin_sync_async() 起一个
 *           一次性任务（内部 RAM 栈）装；UI 只扫仓库。
 */

#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "miniapp_builtin.h"
#include "miniapp_store.h"

static const char *TAG = "MI_BUILTIN";

extern const uint8_t snake_lua_start[]    asm("_binary_snake_lua_start");
extern const uint8_t snake_lua_end[]      asm("_binary_snake_lua_end");
extern const uint8_t g2048_lua_start[]    asm("_binary_g2048_lua_start");
extern const uint8_t g2048_lua_end[]      asm("_binary_g2048_lua_end");
extern const uint8_t breakout_lua_start[] asm("_binary_breakout_lua_start");
extern const uint8_t breakout_lua_end[]   asm("_binary_breakout_lua_end");
extern const uint8_t probe_lua_start[]    asm("_binary_probe_lua_start");
extern const uint8_t probe_lua_end[]      asm("_binary_probe_lua_end");

typedef struct {
    const char       *id;
    const char       *name;      /* 列表显示名（可用中文） */
    const char       *version;
    const uint8_t    *start;
    const uint8_t    *end;
} mi_builtin_t;

static const mi_builtin_t s_builtin[] = {
    { "snake",    "贪吃蛇",  "1", snake_lua_start,    snake_lua_end },
    { "g2048",    "2048",    "1", g2048_lua_start,    g2048_lua_end },
    { "breakout", "打砖块",  "1", breakout_lua_start, breakout_lua_end },
    { "probe",    "输入探针", "1", probe_lua_start,    probe_lua_end },
};

int miniapp_builtin_count(void)
{
    return (int)(sizeof(s_builtin) / sizeof(s_builtin[0]));
}

/* 本 boot 内是否已经装过（避免重复刷 flash） */
static bool s_synced;

static void builtin_task(void *arg)
{
    (void)arg;
    /* ★ 2026-12-01：先把 legacy 布局（/littlefs/miniapp 单文件或目录）迁成
     *   /littlefs/apps 的官方包（读旧写新，旧目录保留不删）。 */
    int migrated = mi_store_migrate_legacy();
    if (migrated > 0) {
        ESP_LOGI(TAG, "legacy migrated %d app(s)", migrated);
    }

    int n = miniapp_builtin_sync();
    ESP_LOGI(TAG, "boot sync done: new=%d", n);

    /* ★ SD 可能比本任务晚挂载：等 3 s 再扫备份，避免一上电就判“没插卡”。
     *   只补 littlefs 缺失的 id，不覆盖已有版本。 */
    vTaskDelay(pdMS_TO_TICKS(3000));
    int restored = mi_store_restore_from_sd();
    if (restored > 0) {
        ESP_LOGI(TAG, "sd backup restored %d app(s)", restored);
    }
    vTaskDelete(NULL);
}

esp_err_t miniapp_builtin_sync_async(void)
{
    if (s_synced) {
        return ESP_OK;
    }
    s_synced = true;                     /* 先占位，防重入 */
    if (xTaskCreate(builtin_task, "mi_builtin", 6144, NULL, 4, NULL) != pdPASS) {
        s_synced = false;
        ESP_LOGW(TAG, "spawn builtin task failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

int miniapp_builtin_sync(void)
{
    s_synced = true;
    if (!mi_store_init()) {
        ESP_LOGE(TAG, "store init failed");
        return -1;
    }

    int installed = 0;
    for (int i = 0; i < miniapp_builtin_count(); i++) {
        const mi_builtin_t *b = &s_builtin[i];
        /* ★ EMBED_TXTFILES 会在末尾补一个 '\0'，end-start 比真实源码多 1 字节。
         *   直接写进 littlefs 会让 Lua 词法器在最后一行报 "unexpected symbol"，
         *   所以统一按真实长度（net_len）落盘。 */
        int start = 0;
        /* ★ 源码若被编辑器写成 UTF-8 BOM，Lua 会在第 1 行报
         *   `unexpected symbol near '<\239>'`，装机前先剥掉 BOM。 */
        if ((b->end - b->start) >= 3 && b->start[0] == 0xEF &&
            b->start[1] == 0xBB && b->start[2] == 0xBF) {
            start = 3;
        }
        int net_len = (int)(b->end - b->start) - start;
        while (net_len > 0 && (b->start[start + net_len - 1] == '\0' ||
                               b->start[start + net_len - 1] == '\n' ||
                               b->start[start + net_len - 1] == '\r')) {
            net_len--;
        }
        if (net_len <= 0 || net_len > MI_APP_MAX_BYTES) {
            ESP_LOGW(TAG, "%s bad size %d", b->id, net_len);
            continue;
        }

        if (mi_store_exists(b->id)) {
            /* 已存在（DATA 覆盖或 ROM 旧版）：只按 ROM 根比对尺寸，避免被 DATA 版本误导 */
            int st_size = mi_store_rom_size(b->id);
            if (st_size == net_len) {
                continue;
            }
            ESP_LOGW(TAG, "%s rom size %d != %d, refreshing", b->id, st_size, net_len);
        }
        /* ★ 2026-12-01：内置应用写 ROM 根（apps_rom），与用户安装的 DATA 根分离；
         *   同 id 时 DATA 覆盖 ROM（官方 SYSTEM/DATA shadow 语义）。 */
        if (mi_store_rom_save(b->id, b->version, b->name, "", b->start + start, net_len)) {
            ESP_LOGI(TAG, "installed builtin %s (%d B)", b->id, net_len);
            installed++;
        } else {
            ESP_LOGW(TAG, "install builtin %s failed", b->id);
        }
    }
    return installed;
}
