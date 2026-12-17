/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_disp_rawp.h
 * @brief RAW 上屏通道（S18 §4.2）：把小应用画好的像素零拷贝切到面板
 *
 * 设计要点（为什么能零拷贝、为什么不会撕裂）：
 *   1. 小应用 `display` 核心画的那块缓冲**就是面板 framebuffer**（由
 *      `display_service_session_get_framebuffers()` 借给它）。ESP-IDF RGB 驱动在
 *      `esp_lcd_panel_draw_bitmap()` 检测到指针落在面板 fb 区间内时**不拷像素**，
 *      只切 `cur_fb_index` 并 msync（v6.1 `esp_lcd_panel_rgb.c:758-773`）。
 *   2. 核心内部维持双缓冲（请求 1 块也会升到 2 块），每帧在"上一帧正在显示的另一块"
 *      上画；`display_begin()` 会把上一帧脏区同步到该块，所以两块内容始终一致。
 *      present 时我们把面板切过去 —— 数学上不会写正在扫描的那块，无撕裂。
 *   3. LVGL 在小应用独占期间被 `disp_flush_freeze(true)` 冻结：它的 flush 只回
 *      `flush_ready`，绝不往面板 fb 拷像素，所以不存在"LVGL 抢 fb"。
 *
 * 与页面生命周期：`display.open()` 成功 → enter；`display` 会话关闭 / 页面销毁 →
 * exit（幂等，页面销毁会强制 exit 兜底，避免 MODE 退出后主 UI 卡在冻结态）。
 */
#pragma once

#include "esp_err.h"
#include "display_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 进入 RAW：取两块面板 fb、冻结 LVGL、清屏并先显示一块（幂等）。 */
esp_err_t mi_disp_rawp_enter(void);

/** 退出 RAW：恢复 LVGL flush + 整屏 invalidate（幂等；页面销毁时兜底调用）。 */
esp_err_t mi_disp_rawp_exit(void);

/** 当前是否处于 RAW 独占（诊断用）。 */
bool mi_disp_rawp_active(void);

/** 一帧里的提交（`display_service_session_raw_blit` 转进来）。 */
esp_err_t mi_disp_rawp_submit(const display_service_raw_blit_t *blit);

/** 把面板 fb 借给 display 核心（0 块 = 只能用自持 fb）。 */
esp_err_t mi_disp_rawp_get_fb(void *fb[], uint8_t max, uint8_t *count);

#ifdef __cplusplus
}
#endif
