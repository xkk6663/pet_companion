/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "platform/port_sd.h"

#include "bsp/esp-bsp.h"

void port_sd_get_host(sdmmc_host_t *host)
{
    bsp_sdcard_get_sdmmc_host(SDMMC_HOST_SLOT_0, host);
}

void port_sd_get_slot(sdmmc_slot_config_t *slot)
{
    bsp_sdcard_sdmmc_get_slot(SDMMC_HOST_SLOT_0, slot);
}

esp_err_t port_sd_power_enable(bool enable)
{
    return bsp_feature_enable(BSP_FEATURE_SD, enable);
}
