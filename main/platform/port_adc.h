/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_adc.h
 * @brief L0 平台层：按键 ADC 初始化（BSP 依赖收口）。
 */

#pragma once

#include "esp_err.h"
#include "esp_adc/adc_oneshot.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t port_adc_init(void);
adc_oneshot_unit_handle_t port_adc_get_handle(void);

#ifdef __cplusplus
}
#endif
