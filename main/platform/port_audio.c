/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "platform/port_audio.h"

#include "bsp/esp-bsp.h"

esp_codec_dev_handle_t port_audio_speaker_init(void)
{
    return bsp_audio_codec_speaker_init();
}

esp_codec_dev_handle_t port_audio_microphone_init(void)
{
    return bsp_audio_codec_microphone_init();
}

void port_audio_apply_board_mclk(esp_codec_dev_sample_info_t *fs)
{
#if !defined(BSP_BOARD_M5STACK_TAB5)
    if (fs != NULL) {
        fs->mclk_multiple = I2S_MCLK_MULTIPLE_384;
    }
#else
    (void)fs;
#endif
}
