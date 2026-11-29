/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file miniapp_builtin.h
 * @brief S12 M2-2：内置示例应用（编译期嵌入，开机时装进仓库）
 *
 * 为什么内嵌而不是从 SD/云端下发：
 *   · 出厂即可用（不依赖网络、不依赖用户先拷卡）；
 *   · 源码 KB 级，塞 flash 成本可忽略；
 *   · 已经在 miniapp_store 里，和"下载安装"的应用同一生命周期，
 *     可以直接被「删除」（删了下次开机又会补回来，等同恢复出厂示例）。
 *
 * 线程纪律：装包要写 littlefs（cache-disabled 段），**不能**在 UI 任务里跑；
 *           正常路径用 miniapp_builtin_sync_async()（开机时起一次性任务）。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 同步安装（阻塞，调用方必须提供内部 RAM 栈，禁止 UI 任务直接调）。 */
int miniapp_builtin_sync(void);

/** 异步安装：起一个一次性任务装缺失的内置应用（幂等，boot 内只跑一次）。 */
esp_err_t miniapp_builtin_sync_async(void);

/** 内置应用条数（给 UI 显示"示例 x/y"用）。 */
int miniapp_builtin_count(void);

#ifdef __cplusplus
}
#endif
