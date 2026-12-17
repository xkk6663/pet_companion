/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "platform/port_adc.h"

#include "bsp/esp-bsp.h"

esp_err_t port_adc_init(void)
{
    return bsp_adc_initialize();
}

adc_oneshot_unit_handle_t port_adc_get_handle(void)
{
    return bsp_adc_get_handle();
}
