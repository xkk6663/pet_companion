/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 业务层网页端点（打卡/壁纸）+ 上传校验回调登记；须在 web_server_init 之前调用。 */
esp_err_t web_business_endpoints_init(void);

#ifdef __cplusplus
}
#endif
