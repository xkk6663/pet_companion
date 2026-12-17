/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_ui.h
 * @brief 平台/中间层访问 UI 的依赖倒置桥。
 *
 * 分层约束：platform / middleware 不得直接 include ui/ 头（layer_guard G1/G4）。
 * 需要切页、注入小应用按键、让出相机或开关浮层的调试/串口入口，统一通过本头
 * 声明的接口调用；实现放在 UI 层（main/ui/ui_bridge.c）。
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 串口/HTTP 注入小应用按键（与真按键同路径，含 MODE 退出语义）。 */
void port_ui_miniapp_key_inject(int id, int evt);

/** 最近一个统计窗口内的小应用上屏帧率（0 = 尚未统计）。 */
int port_ui_miniapp_last_fps(void);

/**
 * @brief 返回上一层页面。
 * @return 1 = 已请求返回；0 = 当前已在主页。
 */
int port_ui_back(void);

/** 请求切到指定 tab（0=APPS），内部投递到 LVGL 线程。 */
void port_ui_request_tab(int idx);

/** 远程预览前让出相机（停 PREVIEW 流，内部持显示锁）。 */
bool port_ui_camera_yield(void);

/** 异步开关桌宠浮层（投递到 LVGL 线程）。 */
void port_ui_pet_overlay_async(bool open);

/** 确保当前页是小应用页（内部 PageManager_Load）；已在该页返回 false。 */
bool port_ui_miniapp_open(void);

/** 若当前是小应用页则返回上一页（空页回滚用）。 */
void port_ui_miniapp_close_if_open(void);

/** 取 UI 的中文字体句柄（opaque，调用方按 lv_font_t* 使用；未加载返回 NULL）。 */
void *port_ui_binfont_get(void);

/** 安装/确认抓屏 flush 钩子（调用方必须已持 LVGL 显示锁）。 */
void port_ui_screen_shot_hook(void);

/** 取最近一次整屏 flush 记录到的在屏缓冲（可能为 NULL）。 */
void *port_ui_screen_shot_on_screen_fb(void);

#ifdef __cplusplus
}
#endif
