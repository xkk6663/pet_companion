/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "platform/port_camera.h"

#include "bsp/esp32_s31_korvo_1.h"

esp_err_t port_camera_start(void)
{
    bsp_camera_cfg_t cfg = {0};
    return bsp_camera_start(&cfg);
}
