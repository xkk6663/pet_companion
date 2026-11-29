/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ai_miniapp.h
 * @brief L4 业务：小应用（云端下发 Lua）工具注册入口
 *
 * ★ M0 阶段只落地工具与协议（caps 可见、参数校验、回执），Lua 运行时在
 *   main/middleware/miniapp/ 内实现（见 docs/开发文档/S12_..._可行性计划.md）。
 *   加工具只改本模块 + xiaozhi_service.c 的 attach 表，ai_action.c 与云端零改动。
 */

#pragma once

#include "esp_err.h"
#include "esp_mcp_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 注册小应用工具。由 tools_attach_once() 调用，mcp 不能为 NULL。 */
esp_err_t ai_miniapp_attach(esp_mcp_t *mcp);

#ifdef __cplusplus
}
#endif
