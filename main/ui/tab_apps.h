/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tab_apps.h
 * @brief S12 B1：APPS tab —— Lua 小应用区入口
 *
 * 定位：把"AI 对话"从主界面主角位置让出去，主 tab 里给 Lua 小应用一块
 * 固定地盘：显示当前装了什么应用、一键进入宿主页；对话仍走 pet_overlay 浮窗
 * （SET 键），本 tab 不碰任何对话/音频资源。
 */

#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 在 tab 页里建 UI（page_main 建 tab 后立刻调）。 */
void tab_apps_create(lv_obj_t *parent);

/** tab 是否活跃：活跃才跑 500 ms 状态刷新，切走即停。 */
void tab_apps_set_active(bool active);

/** Main 页销毁时调用（撤定时器）。 */
void tab_apps_destroy(void);

/** 主动刷新一次状态（安装完成时可用于即时更新）。 */
void tab_apps_refresh(void);

#ifdef __cplusplus
}
#endif
