/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "boot_guard.h"

#include <stdint.h>

#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

#define TAG "BOOT_GUARD"

#define BOOT_GUARD_NS      "bootg"
#define BOOT_GUARD_KEY_CNT "cnt"
#define BOOT_GUARD_LIMIT   3u
#define BOOT_GUARD_MAX     99u

/* ★ 为什么用 NVS 而不是 RTC_NOINIT：
 *   本板实测每次复位 esp_reset_reason() 都是 POWERON(1)，RTC_NOINIT 里的
 *   计数在复位后读到的是初值（prev_ready 永远 0），计数根本累不起来 ——
 *   安全模式永远进不去（2026-11-19 实机验证）。NVS 跨 panic/WDT/软复位/
 *   断电都保留，代价是每次启动 2 次小 commit（启动不频繁，可接受）。
 *   计数语义：启动即 +1，走完正常流程归 0；连续 ≥3 次未归零 = 安全模式。 */

static bool s_safe_mode;
static uint32_t s_count;
static bool s_store_broken;   /* 计数写不进 NVS（分区写满/坏）时置位：一律不进安全模式 */

static esp_err_t nvs_open_retry(nvs_handle_t *out)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* 分区被写坏/版本变了：擦一次重建。仅重启期做，不会打断业务。 */
        ESP_LOGW(TAG, "nvs init failed (%s), erase + retry", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    return nvs_open(BOOT_GUARD_NS, NVS_READWRITE, out);
}

static void store_count(uint32_t cnt)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open_retry(&h);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed (%s), failure counter not persisted",
                 esp_err_to_name(e));
        return;
    }
    /* ★ 2026-12-09：以前不查返回值 —— NVS 写满（分区只有 24 KB，Wi-Fi/设置/计数
     *   都在里面）时 set/commit 静默失败，计数永远停在旧值，于是
     *   /api/recovery/clear 表面上返回 ok、重启后仍旧进安全模式（实机踩到，
     *   表现为"清不掉、开机黑屏卡死"）。这里必须把失败暴露出来。 */
    esp_err_t es = nvs_set_u32(h, BOOT_GUARD_KEY_CNT, cnt);
    esp_err_t ec = (es == ESP_OK) ? nvs_commit(h) : es;
    if (es != ESP_OK || ec != ESP_OK) {
        ESP_LOGE(TAG, "nvs write failed (set=%s commit=%s) -> counter NOT saved, "
                 "NVS likely full; treat counter as unreliable",
                 esp_err_to_name(es), esp_err_to_name(ec));
        s_store_broken = true;
    } else if (cnt == 0) {
        s_store_broken = false;
    }
    nvs_close(h);
}

void boot_guard_init(void)
{
    uint32_t cnt = 0;
    nvs_handle_t h;

    if (nvs_open_retry(&h) == ESP_OK) {
        nvs_get_u32(h, BOOT_GUARD_KEY_CNT, &cnt);
        if (cnt < BOOT_GUARD_MAX) {
            cnt++;
        }
        /* 读回来再写：失败就说明 NVS 已经写不进去了（分区满），
         * 此时"计数"不可信，宁可正常开机也不要把人锁在黑屏安全模式里。 */
        esp_err_t es = nvs_set_u32(h, BOOT_GUARD_KEY_CNT, cnt);
        esp_err_t ec = (es == ESP_OK) ? nvs_commit(h) : es;
        if (es != ESP_OK || ec != ESP_OK) {
            ESP_LOGE(TAG, "nvs write failed (set=%s commit=%s): failure counter is "
                     "unreliable -> skip safe mode this boot",
                     esp_err_to_name(es), esp_err_to_name(ec));
            s_store_broken = true;
        }
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "nvs unavailable: safe mode disabled this boot");
        s_store_broken = true;
    }

    s_count = cnt;
    s_safe_mode = (!s_store_broken) && (cnt >= BOOT_GUARD_LIMIT);

    ESP_LOGW(TAG, "reset_reason=%d fail_count=%u safe_mode=%d store_broken=%d",
             (int)esp_reset_reason(), (unsigned)s_count, (int)s_safe_mode,
             (int)s_store_broken);
}

bool boot_guard_should_enter_safe_mode(void)
{
    return s_safe_mode;
}

void boot_guard_mark_ready(void)
{
    s_count = 0;
    s_safe_mode = false;
    store_count(0);
    ESP_LOGI(TAG, "marked ready (failure counter cleared)");
}

void boot_guard_clear(void)
{
    s_count = 0;
    s_safe_mode = false;
    store_count(0);
    ESP_LOGW(TAG, "failure counter cleared by user");
}

uint32_t boot_guard_failure_count(void)
{
    return s_count;
}
