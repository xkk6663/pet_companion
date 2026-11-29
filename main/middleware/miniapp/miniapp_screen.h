/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_screen.h
 * @brief S12 A 阶段：小应用屏幕后端（场景模型 + LVGL 绘制回调）
 *
 * 借鉴 xiaoling 例程 miniapp_ui.cc 的做法，但保持纯 C、贴合本工程 page_manager：
 *
 *   · Lua 线程只往 **pending 场景** 追加图元（不加锁重绘、不碰 lv_*）；
 *   · present() 把 pending 快照成 visible（互斥量保护）；
 *   · 页面在自己的 LV_EVENT_DRAW_MAIN 里调 miniapp_screen_render() 画 visible；
 *   · 页面 30ms lv_timer 里查 miniapp_screen_frame_dirty()，有新帧才 invalidate。
 *
 * 相比旧的 canvas 方案：不再需要 750KB PSRAM 画布，也不再从独立任务抢
 * disp_lock 全屏重绘（那正是之前"闪一下就消失"、和 LVGL 互相饿死的根因）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MI_SCR_MAX_SHAPES  128   /* 一帧最多图元数（例程是 256，这里按 800x480 够用） */
#define MI_SCR_MAX_TEXTS   40    /* 一帧最多文本条数（2048 要 16 块数字 + 状态行 + 中文提示） */
#define MI_SCR_TEXT_MAX    127   /* 每条文本最大字节（中文按 UTF-8 3 字节算，够 40 字） */

/** 分配场景缓冲（幂等）。返回 false = PSRAM 不足。 */
bool miniapp_screen_init(void);

/** 开一帧：清空场景、背景置黑。 */
void miniapp_screen_begin(void);

void miniapp_screen_rect(int x, int y, int w, int h, uint32_t rgb);
void miniapp_screen_circle(int cx, int cy, int r, uint32_t rgb);
void miniapp_screen_line(int x1, int y1, int x2, int y2, uint32_t rgb, int width);
void miniapp_screen_arc(int cx, int cy, int r, int a0, int a1, uint32_t rgb, int width);

/**
 * 画一行文本。含非 ASCII 时自动换中文字体（lv_font_cn_20），纯 ASCII 用
 * montserrat_14。@param size 仅作 API 兼容，实际字号由字体决定。
 * @return 实际记录的字节数
 */
int miniapp_screen_text(int x, int y, const char *utf8, int size, uint32_t rgb);

/** 提交这一帧（pending → visible），由下一次页面 timer 触发重绘。 */
bool miniapp_screen_present(void);

/** 收帧：清 visible，屏幕交还系统 UI。 */
void miniapp_screen_hide(void);

/** 页面绘制回调里调：把 visible 场景画到 layer（坐标即页面左上角）。 */
void miniapp_screen_render(lv_layer_t *layer);

/** 有新帧待上屏则返回 true 并清标记（页面 lv_timer 里调）。 */
bool miniapp_screen_frame_dirty(void);

/**
 * 取走本帧脏区（页面 timer 里调，替代 frame_dirty 的全屏策略）。
 *
 * A 阶段原来是"只要有新帧就 invalidate 整屏 800x480"，实测单帧 52ms、
 * CPU 99%、19 FPS。这里改成 diff 场景求脏矩形：只有变化的图元/文本
 * 覆盖到的区域才重绘，大部分应用（进度条/时钟/tick 文本）每帧只脏一小块。
 *
 * @param area  输出脏区（full=true 时无意义）
 * @param full  输出 true 表示整屏脏（背景色变了 / 首帧 / 场景清空）
 * @return      false = 本帧与上一帧完全一致，不需要重绘
 */
bool miniapp_screen_take_dirty(lv_area_t *area, bool *full);

/**
 * 已真正画到屏上的帧数（每次 render 递增）。
 * 例程用 `miniapp_ui_wait_frame()` 做 FIFO 屏障确认"页面已开且首帧已应用"；
 * 本工程没有 UI 侧 FIFO，就用这个计数做等价的"首帧屏障"：
 * 安装回执前取一个基线，等计数增长，证明画面真的被 LVGL 画出来了。
 */
uint32_t miniapp_screen_draw_count(void);

#ifdef __cplusplus
}
#endif
