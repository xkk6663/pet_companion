/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_camera.h
 * @brief L0 平台层：摄像头板级上电/启动（BSP 依赖收口）。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动板级摄像头（BSP 默认配置）；成功返回 ESP_OK。 */
esp_err_t port_camera_start(void);

#ifdef __cplusplus
}
#endif
