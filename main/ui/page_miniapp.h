/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file page_miniapp.h
 * @brief S12 A 阶段：小应用宿主页面（单应用独占）
 *
 * 一个页面同时承担三件事：
 *   · 宿主：全屏根对象 + LV_EVENT_DRAW_MAIN 里画场景（不再用 canvas 位图）；
 *   · 上屏节拍：30ms lv_timer 查 miniapp_screen_frame_dirty()，有新帧才 invalidate；
 *   · 退出：SET 按住 ≥3s 弹栈回 Main（期间摘掉屏保长按通道，避免双重语义）。
 *
 * 与运行时分工：Lua 只在 miniapp_task 里跑，从不碰 LVGL；本页面只在 LVGL 线程里
 * 画"已提交的那一帧"。两边只通过 miniapp_screen 的互斥场景缓冲交接。
 */

#pragma once

#include "page_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const Page_t Page_Miniapp;

/** 最近一个 2s 统计窗口内的上屏帧率（0 = 还没测过）。串口自检用。 */
int page_miniapp_last_fps(void);

/** 串口注入按键：与真按键走同一条路径（含"生态包 MODE = 退出"）。id/evt 同 miniapp_input_push。 */
void page_miniapp_key_inject(int id, int evt);

#ifdef __cplusplus
}
#endif
