/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_display.h
 * @brief L1 平台层：显示端口（**UI / 业务层碰显示的唯一入口**）
 *
 * 为什么要有它（分层结论，见 docs/项目规划/分层解耦评估与优化方案_2026-11-20.md）：
 *   UI 曾经 15 个文件直接 include `bsp/esp-bsp.h`，拿了 71 处 BSP_LCD_H_RES/V_RES
 *   和 bsp_display_lock —— 换一块屏要改 28 处，且 UI 与"厂商板级包"硬绑死。
 *   现在 UI 只认识本头文件里的 6 个函数 + board_map.h 里的 2 个宏：
 *     换屏  → 只改 board_map.h 的两个宏（几何）+ 本层实现（时序）
 *     换板  → 只改本层的 port_display.c
 *
 * 纪律：
 *   · 所有返回 LVGL 对象的接口（disp_start / disp_input_dev）只允许 LVGL 线程
 *     或已持 disp_lock 的调用方使用；
 *   · 任何 lv_* 调用前必须 disp_lock()（LVGL 非线程安全，工程铁律）；
 *   · 本层**不**提供任何业务语义（不画水印、不管页面栈），只有"屏"的物理能力。
 */
#pragma once

#include "platform/board_map.h"

#include "lvgl.h"
#include "esp_err.h"

/** 启动显示 + LVGL（内部 lv_init）。返回 LVGL display；重复调用返回同一句柄。
 *  必须早于任何 ui_* 调用；栈大小由 board_map.h 的 BOARD_LVGL_TASK_STACK 决定。 */
lv_display_t *disp_start(void);

/** 取 LVGL 互斥锁（永久等待）。返回 false = 还没初始化（bsp 尚未起 LVGL）。 */
bool disp_lock(void);

/** 带超时取锁（screen_shot 之类"宁愿失败也不卡死 httpd"的场景用）。 */
bool disp_lock_timeout(uint32_t timeout_ms);

/** 还锁。必须与 disp_lock/disp_lock_timeout 成对。 */
void disp_unlock(void);

/** 背光亮度 0~100（-1 = 不支持的板）。 */
esp_err_t disp_brightness_set(int percent);

/** 输入设备句柄（编码器/触摸），page_main 用它判断是否需要手柄焦点组。 */
lv_indev_t *disp_input_dev(void);

/**
 * 取面板两块 framebuffer（LVGL DIRECT 模式下它们就是 draw buffer，
 * 持 disp_lock 期间内容一致）。供 screen_shot 直读"在屏像素"。
 * @return ESP_OK / ESP_ERR_NOT_SUPPORTED（非 RGB 面板）
 */
esp_err_t disp_fb_get(void **fb0, void **fb1);

/* ── RAW 小应用独占通道（S18）──────────────────────────────────── */

/**
 * @brief 全屏零拷贝上屏：把面板切到指定 framebuffer
 *
 * `fb` 必须是 `disp_fb_get()` 拿到的那两块之一。ESP-IDF RGB 驱动在
 * `esp_lcd_panel_draw_bitmap()` 里会比对指针是否落在面板 fb 区间内：
 * 命中则**不拷像素**，只切 `cur_fb_index` 并对该区域做 cache msync（v6.1
 * `esp_lcd_panel_rgb.c:758-773`）。落外才会 CPU 拷贝进当前 fb。
 *
 * 只允许在 RAW 小应用持有面板期间调用（此时 LVGL flush 已被冻结）。
 */
esp_err_t disp_panel_show(void *fb);

/**
 * @brief 面板当前正在扫描的那块 framebuffer（不知道就返回 NULL）
 *
 * 每次全屏 `disp_panel_show()` 命中面板 fb 时更新。抓帧必须用它：RAW 独占
 * 期间 LVGL 根本不 flush，`screen_shot` 里"最后一次 flush 的缓冲"会一直停在
 * 旧的那一块，抓到的是应用没在显示的画面（实测会抓到只有背景的半成品帧）。
 */
void *disp_panel_current_fb(void);

/**
 * @brief 合成一段触摸手势（press → 沿直线拖动 → release）
 *
 * @param steps  中间移动的帧数；0 = 原地点击。每帧之间隔 3 次 indev 读。
 *
 * 普通 LVGL 页面（商店、设置）没法用 `/api/miniapp/touch` 驱动，验收时靠这个
 * 从局域网注入，等价于手指点一下或滑一下。
 */
void disp_touch_gesture(int x0, int y0, int x1, int y1, int steps);
bool disp_touch_gesture_busy(void);

/**
 * @brief 区域上屏（**保底路径**，会拷像素）：给"自持 fb"的小应用用
 *
 * @param x_start,y_start  左上角（含）
 * @param x_end,y_end      右下角（**不含**，内部转成驱动的含端点坐标）
 * @param pixels           该区域的紧凑像素（stride = 区域宽 × bpp）
 *
 * 只有当 `display` 核心没拿到面板 fb（外部注入失败）时才会走到这里：
 * 驱动会把这块像素拷进当前显示中的 fb —— 能出画面，但快速动画可能轻微撕裂。
 */
esp_err_t disp_panel_blit(int x_start, int y_start, int x_end, int y_end, const void *pixels);

/**
 * @brief 冻结/恢复 LVGL 上屏（RAW 期间 LVGL 不得再把像素拷进面板 fb）
 *
 * 冻结 = 换一个 flush guard：只调 `lv_display_flush_ready()`，不做
 * `esp_lcd_panel_draw_bitmap()`。主 UI 正常期间是原回调，零影响。
 * 幂等；必须在 LVGL 线程或持 `disp_lock()` 的上下文里调用。
 */
esp_err_t disp_flush_freeze(bool frozen);

/** 当前是否处于冻结态（给 rawp 做状态自检）。 */
bool disp_flush_frozen(void);

/* ── 触摸自检（串口 shell / 无线时用） ───────────────────────────── */

/** indev 已读到的次数（>0 说明 LVGL 确实在读触摸，0 说明读这条链断了）。 */
uint32_t port_display_touch_reads(void);

/** 打印触摸控制器寄存器（0x8140 产品 ID / 0x814E 状态 / 0x8040 命令），
 *  用于分辨"面板没上报"和"I²C 读失败"。 */
void port_display_touch_dump(void);

/** 给触摸控制器发"退出睡眠/恢复扫描"（0x8040=0 + 清 0x814E），
 *  用于面板被前一次异常掉电/半复位锁住后原地恢复。 */
void port_display_touch_wake(void);

/** 读配置区 0x8047..0x8100：版本/分辨率/触点数/校验和/0x8100 生效标志。
 *  产品 ID 能读、状态恒 0 时，先看这里判断配置区是否加载。 */
void port_display_touch_cfg(void);

/** 高频轮询 0x814E 共 ms 毫秒（真人按住屏幕时跑），返回命中（有点）帧数。 */
uint32_t port_display_touch_scan(int ms);

/** 裸驱动开关：绕过 esp_lcd_touch，直接把 0x814E/0x8150 的点喂 LVGL。
 *  用来把"面板没报点"与"驱动层丢了点"分开。 */
void port_display_touch_raw(bool on);
