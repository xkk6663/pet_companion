/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_runtime.h
 * @brief S12 M1：Lua 小应用运行时（下载 / 校验 / 候选 VM / 20ms 节拍）
 *
 * 线程模型（关键，别改坏）：
 *   · 只有一个 `miniapp_task` 摸 Lua 状态机（**8KB 栈必须在内部 RAM**：
 *     任务会 fopen/fwrite 落盘 littlefs，PSRAM 栈会命中 cache_disable 断言）；
 *   · 任务在 `app_main` 末尾、UI 装好之后提前创建（`miniapp_runtime_start()`）：
 *     那时 internal largest 还有 ~19KB；等用户点 APPS 再建，AFE/WiFi 已把内部堆
 *     切碎，8KB 连续块经常拿不到 → task create failed，所有小应用都打不开；
 *   · MCP 引擎线程调 `miniapp_runtime_install()` 只是把请求塞队列、
 *     等 `s_done` 信号量，**不自己跑 Lua** —— 引擎栈只有几 KB，
 *     在里面做 lua load/GC 会直接爆栈；
 *   · 安装期间旧应用暂停 tick（同一任务串行做下载/校验/切换），
 *     失败则旧 VM 与旧源码原样保留（候选 VM 语义）。
 *
 * 失败理由与云端插件约定保持一致：
 *   bad_url / http_fail / bad_size / bad_hash / too_large /
 *   bad_source（Lua 编译失败）/ no_frame（有屏必须提交首帧）/ oom / busy
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 起运行时任务（幂等）。没有屏也不影响；首次 install 时才建 canvas。 */
esp_err_t miniapp_runtime_start(void);

/**
 * @brief 安装并切换到一个小应用（同步等回执）
 * @param verdict 输出 JSON：`{"ok":true,...}` 或 `{"ok":false,"reason":"..."}`
 * @param timeout_ms 等运行时任务的总超时（默认 15000，必须 < MCP 动作超时 20s）
 */
esp_err_t miniapp_runtime_install(const char *id, const char *version,
                                  const char *name, const char *url,
                                  int size, const char *hash,
                                  char *verdict, size_t verdict_cap,
                                  uint32_t timeout_ms);

/**
 * @brief v2：按 ESP-Claw 官方 App 包格式安装（清单 + 逐文件 + staging）
 *
 * base_url 指向包根目录（例如 http://host/static/apps/<id>），运行时先取
 * `_metadata.json`，再逐个 GET files[] 到 staging，校验后原子切换；坏包不进仓库。
 * 兼容官方商店包（无 file_meta 时退化为下载成功 + 清单校验）。
 *
 * @param total_size manifest 里的 total_size（0 表示不预检）
 * @param timeout_ms 默认 25000（多文件公网下载比单文件慢）
 */
esp_err_t miniapp_runtime_install_pkg(const char *id, const char *version,
                                      const char *name, const char *base_url,
                                      int total_size,
                                      char *verdict, size_t verdict_cap,
                                      uint32_t timeout_ms);

/** 当前是否有应用在跑（给 UI/日志用）。 */
bool miniapp_runtime_is_active(void);

/**
 * @brief M2-1：从本地仓库离线启动一个已安装应用（不联网）
 *
 * 与 install 的区别：源码来自 /littlefs/apps/<id>/（miniapp_store，按 launcher.json 的
 * entry 定位），直接编译试跑 + 压宿主页 + 首帧屏障；适合 APPS tab 点选、"重启后继续用"。
 */
esp_err_t miniapp_runtime_launch(const char *id, char *verdict, size_t verdict_cap,
                                 uint32_t timeout_ms);

/**
 * @brief 异步版：只入队，不等结果（LVGL 线程用这个，别阻塞 UI）。
 * 启动成功后宿主页由运行时任务自己压栈。
 */
esp_err_t miniapp_runtime_launch_async(const char *id);

/** 当前应用 id（无应用返回空串）。 */
const char *miniapp_runtime_current_id(void);

/* ============================================================
 *  按键输入通道（M2）：宿主页把按键事件投给正在跑的应用
 * ============================================================ */

/** 投一个按键事件（iot_button 回调线调用；只写环形缓冲，不会阻塞）。 */
void miniapp_input_push(int id, int evt);

/** 丢弃所有未消费事件（切应用/退出时调）。 */
void miniapp_input_flush(void);

/** 待消费事件数量。 */
int miniapp_input_count(void);

/* ============================================================
 *  触摸输入通道（M2+）：LVGL 线程投点，Lua 侧 touch.pop() 取
 *  板子本来就有触摸屏（disp_input_dev），不限于四个硬件键。
 * ============================================================ */

#define MI_TOUCH_DOWN  0
#define MI_TOUCH_MOVE  1
#define MI_TOUCH_UP    2

/** 投一个触点事件（LVGL 线程调用；只写环形缓冲）。 */
void miniapp_touch_push(int x, int y, int evt);

/** 丢弃未消费触点（切应用/退出时调）。 */
void miniapp_touch_flush(void);

/** 待消费触点数。 */
int miniapp_touch_count(void);

/** 诊断：累计收到的按键 / 触点事件数（自检端点用）。 */
void miniapp_input_stats(int *keys, int *touches);

/* ============================================================
 *  S17：生态包（claw 模式）支持
 * ============================================================ */

/** true = 正在跑的应用是“自持主循环”的生态包（display facade 那套）。 */
bool miniapp_runtime_is_claw_mode(void);

/** true = 宿主页已请求退出，Lua 侧的 delay/screen 应尽快抛 "stopped"。 */
bool miniapp_runtime_stop_requested(void);

/** 当前应用所在目录（SD 包就是 /sdcard/apps/<id>；无应用返回 NULL）。 */
const char *miniapp_runtime_app_dir(void);

/**
 * 触点快照（display:touch() 用）：每个 id 只回最后一个坐标。
 * @return 有效点数（≤ max）
 */
int miniapp_runtime_touch_snapshot(int ids[], int xs[], int ys[], int max);

/* ============================================================
 *  应用主动退出（Lua: app.exit()）——宿主页注册一个"请求退出"回调
 *  运行时只置标志，真正切页面由 LVGL 线程做（线程纪律）。
 * ============================================================ */
void miniapp_runtime_set_exit_cb(void (*cb)(void));

/**
 * @brief 请求退出当前小应用（软停）——任意任务可调，不阻塞
 *
 * 与 MODE 键同一条语义：宿主页注册了 exit_cb 就走那条（切回主界面）；
 * 没有宿主页时退化为置 `stop_req`，下一轮 tick 回收 VM。
 * `display` 模块的 exit-gesture（`cap_lua_stop_job`）就落在这里。
 */
void miniapp_runtime_request_exit(void);

/** 音效自检：成功/失败次数（/api/miniapp/list 的 snd 字段）。 */
void miniapp_sound_stats(int *ok, int *fail);

/** 自检用：直接放一声（任意任务可调，内部排队不阻塞）。 */
void miniapp_sound_test(int freq, int ms);

/**
 * @brief 宿主页面已关闭（page_miniapp 的 destroy 里调）
 *
 * 只置标志，真正的 VM 回收在 miniapp_task 里做 —— LVGL 线程不碰 Lua。
 */
void miniapp_runtime_page_closed(void);

#ifdef __cplusplus
}
#endif
