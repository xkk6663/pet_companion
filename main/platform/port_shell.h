/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

/**
 * @brief 串口命令行（无局域网时的闭环调试通道）。
 *
 * UART0 只用来收，日志照旧从 UART0 发 —— 所以能"边看日志边下命令"。
 * 命令：help / mem / touch / wake / launch <id> / tap <x> <y> / key <k> <e>
 *      / back / fps / reboot
 */
void port_shell_init(void);
