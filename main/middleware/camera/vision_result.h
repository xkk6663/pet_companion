/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file vision_result.h
 * @brief 视觉检测结果公共数据类型（drivers 层纯数据结构，无模型/服务依赖）。
 *
 * face_quality（drivers）与 face_service（services）共用，避免低层公共头反向
 * include 上层服务头（layer_guard G1）。
 */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VISION_MAX_RESULTS 4

typedef struct {
    int   x, y, w, h;
    float score;
    char  label[12];               /* HAND：手势名（one/ok/like...）；其余为空串 */
} vision_result_t;

#ifdef __cplusplus
}
#endif
