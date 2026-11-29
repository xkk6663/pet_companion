/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file page_main.h
 * @brief Main page: CALL / REC / SYS tab-view + pull-down wallpaper overlay.
 */

#pragma once

#include <stdbool.h>

#include "page_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const Page_t Page_Main;

/* Rebind the encoder group to the active tab (formerly set_tab_group). */
void page_main_refresh_group(void);

/**
 * @brief 播放 SD 卡音频并**自动切到 MUSIC tab**（tab_files 点 .mp3 时调用）。
 * @param path SD 卡绝对路径（如 /sdcard/music/a.mp3）
 * @note  必须在 LVGL 线程调用。内部会先切页（触发 FILES 页收尾停播）再起播，
 *        并加载同名 .lrc；找不到则歌词区显示"无"。
 */
void page_main_play_music(const char *path);

/**
 * @brief 临时接管/归还 SET 长按（≥3 s）通道（小应用页用）。
 *
 * 小应用页盖在 Main 之上时，SET 长按必须给"退出小应用"，不能同时拉起屏保；
 * 页面 create 里传 false、destroy 里传 true 即可恢复屏保入口。
 */
void page_main_enable_screensaver_key(bool on);

/**
 * @brief 小应用页独占前台时挂起/恢复 Main 页的后台轮询。
 *
 * 目前只关掉 Main 页自己的 100 ms 屏保轮询（timer）；屏保页/浮层不依赖它。
 * 必须在 LVGL 线程调用（page_miniapp 的 create/destroy）。
 */
void page_main_suspend(bool on);

/**
 * @brief 调试用：切到指定 tab（0=APPS）。只应在 LVGL 线程调用。
 */
/**
 * @brief 调试用：切到指定 tab（0=APPS）。只应在 LVGL 线程调用。
 */
void page_main_select_tab(int idx);

/** @brief 同上，但可从任意任务调用（内部 lv_async_call 投到 LVGL 线程）。 */
void page_main_request_tab(int idx);

#ifdef __cplusplus
}
#endif
