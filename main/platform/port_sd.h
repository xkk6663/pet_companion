/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_sd.h
 * @brief L0 平台层：SDMMC host/slot 参数与 SD 电源使能（BSP 依赖收口）。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"

#ifdef __cplusplus
extern "C" {
#endif

void port_sd_get_host(sdmmc_host_t *host);
void port_sd_get_slot(sdmmc_slot_config_t *slot);
esp_err_t port_sd_power_enable(bool enable);

#ifdef __cplusplus
}
#endif
