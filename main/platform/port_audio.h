/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_audio.h
 * @brief L0 平台层：音频 codec 板级初始化（收口 BSP 依赖，L2 只认识本端口）。
 */

#pragma once

#include "esp_codec_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_codec_dev_handle_t port_audio_speaker_init(void);
esp_codec_dev_handle_t port_audio_microphone_init(void);

/** 按当前板型补默认 MCLK 倍频（非 TAB5 板 = 384fs）。 */
void port_audio_apply_board_mclk(esp_codec_dev_sample_info_t *fs);

#ifdef __cplusplus
}
#endif
