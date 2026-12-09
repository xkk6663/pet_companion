/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_screen.h
 * @brief 小应用屏幕后端（场景模型 + LVGL 绘制回调）
 *
 *   · Lua 线程只往 **pending 场景** 追加图元（不加锁重绘、不碰 lv_*）；
 *   · present() 把 pending 快照成 visible（互斥量保护）；
 *   · 页面在自己的 LV_EVENT_DRAW_MAIN 里调 miniapp_screen_render() 画 visible；
 *   · 页面 timer 里查 miniapp_screen_take_dirty()，只有脏区才 invalidate。
 *
 * S17 扩展（生态包 = esp-claw display 语义）：
 *   · blit：RGB565 位图块，像素拷进双缓冲 arena（pending/visible 各 1 MB PSRAM）；
 *   · fill_triangle / 圆角矩形 / 弧 / 线宽：一个 RECT 图元 + flags 覆盖；
 *   · text_font：直接吃调用方给的 lv_font_t（DFN 字体由 mi_dfn 动态构造）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MI_SCR_W            800
#define MI_SCR_H            480

#define MI_SCR_MAX_SHAPES   1024  /* 生态游戏一帧图元多：snake 光网格点就 510 个 */
#define MI_SCR_MAX_TEXTS    96    /* 96 条；每条 127 B */
#define MI_SCR_TEXT_MAX     127

#define MI_SCR_ARENA_BYTES  (1024u * 1024u)  /* 每个场景 1 MB 位图像素池 */

/** 分配场景缓冲（幂等）。返回 false = PSRAM 不足。 */
bool miniapp_screen_init(void);

/**
 * 开始一帧。
 * clear=true  → 清空整块画布（对应 begin({clear=...})）
 * clear=false → 保留上一帧内容（生态 canvas 是持久画布，部分帧只重画变化区域）
 */
void miniapp_screen_begin(bool clear);

/** 场景裁剪：后续图元限制在这个矩形内（save/restore/clip 由 facade 维护）。 */
void miniapp_screen_clip(int x, int y, int w, int h);
void miniapp_screen_clip_reset(void);

void miniapp_screen_rect(int x, int y, int w, int h, uint32_t rgb);
void miniapp_screen_round_rect(int x, int y, int w, int h, int radius, uint32_t rgb, bool stroke);
void miniapp_screen_circle(int cx, int cy, int r, uint32_t rgb);
void miniapp_screen_circle_stroke(int cx, int cy, int r, uint32_t rgb);
void miniapp_screen_line(int x1, int y1, int x2, int y2, uint32_t rgb, int width);
void miniapp_screen_arc(int cx, int cy, int r, int a0, int a1, uint32_t rgb, int width);
void miniapp_screen_triangle(int x1, int y1, int x2, int y2, int x3, int y3, uint32_t rgb);

/**
 * 位图块（RGB565，小端；字节数必须 = w*h*2）。
 * 像素会拷进 pending 场景的 arena，调用方可以立刻复用源缓冲。
 * @return true = 已记录；false = 超容量/尺寸非法（不是致命错误）
 */
bool miniapp_screen_blit(int x, int y, int w, int h, const void *pixels, int len, int opa);

/**
 * 画一行文本。含非 ASCII 时自动换中文字体（ui_binfont / lv_font_cn_20），
 * 纯 ASCII 按 size 选 montserrat_14/20。
 * @return 实际记录的字节数
 */
int miniapp_screen_text(int x, int y, const char *utf8, int size, uint32_t rgb);

/** 用调用方给的字体画文本（DFN）；max_width<=0 表示到屏幕右缘。 */
int miniapp_screen_text_font(int x, int y, const char *utf8, const lv_font_t *font,
                             uint32_t rgb, int max_width);

/** 按字体度量算文本宽高（font=NULL 时按 UTF-8/ASCII 自动选）。 */
int miniapp_screen_measure_text(const lv_font_t *font, const char *utf8, int *w, int *h);

/** 提交这一帧（pending → visible），由下一次页面 timer 触发重绘。 */
bool miniapp_screen_present(void);

/** 收帧：清 visible，屏幕交还系统 UI。 */
void miniapp_screen_hide(void);

/** 页面绘制回调里调：把 visible 场景画到 layer（坐标即页面左上角）。 */
void miniapp_screen_render(lv_layer_t *layer);

/** 有新帧待上屏则返回 true 并清标记（页面 lv_timer 里调）。 */
bool miniapp_screen_frame_dirty(void);

/**
 * 取走本帧脏区（页面 timer 里调）。
 * @param area  输出脏区（full=true 时无意义）
 * @param full  输出 true 表示整屏脏（背景色变了 / 首帧 / 场景清空）
 * @return      false = 本帧与上一帧完全一致，不需要重绘
 */
bool miniapp_screen_take_dirty(lv_area_t *area, bool *full);

/** 已真正画到屏上的帧数。 */
uint32_t miniapp_screen_draw_count(void);

/** 最近一帧脏区的像素数（诊断"整屏重绘"用）。 */
uint32_t miniapp_screen_last_dirty_px(void);

/** 当前可见场景的图元数量（诊断每帧绘制量用）。 */
int miniapp_screen_shape_count(void);

/** 最近一次 draw 回调里实际下发的图元数（== scene 图元数说明整屏画；明显偏小说明被脏区剔除） */
int miniapp_screen_last_drawn(void);

/** ★ 2026-12-10 分段耗时（us，自上次调用清零）：擦底色 / 图元重放 / 文本。
 *  用来判断帧时间是花在"每个图元的 LVGL 开销"还是"填充像素本身"。 */
void miniapp_screen_take_draw_us(int64_t *bg, int64_t *shapes, int64_t *text);

/** 最近一次 draw 回调使用的权威裁剪区（LVGL 本次刷新区域；诊断"画面被擦空"用）。 */
void miniapp_screen_last_clip(int *x1, int *y1, int *x2, int *y2);

/** 最近一次 draw 回调里 LVGL 给的 buf_area（诊断"为什么只刷了一小块"用）。 */
void miniapp_screen_last_buf(int *x1, int *y1, int *x2, int *y2);

/** present 累计次数 / tick 已消化的序号（诊断"游戏有没有实时上屏"用）。 */
uint32_t miniapp_screen_present_count(void);
uint32_t miniapp_screen_taken_count(void);

/** 本帧 arena 已用字节（调试/预算用）。 */
uint32_t miniapp_screen_arena_used(void);

#ifdef __cplusplus
}
#endif
