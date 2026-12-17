/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_shell.c
 * @brief UART0 命令行 —— 没有局域网时唯一的"闭环"入口。
 *
 * 设计约束：
 *  · 日志仍由 esp_rom_printf 直写 UART0，uart_driver_install 只装 RX，
 *    所以"边看日志边敲命令"不会互相吞字节；
 *  · 命令执行放在独立任务（4 KB 栈、Core0），绝不在 LVGL 线程里做；
 *  · launch 只调 miniapp_runtime_launch_async（本来就有队列语义），
 *    tap/key 只写运行时环形缓冲，都不碰 LVGL；
 *  · 唯一碰 LVGL 的是 back —— 走 PageManager，内部自己取显示锁。
 */

#include "platform/port_shell.h"

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "middleware/miniapp/miniapp_runtime.h"
#include "middleware/miniapp/miniapp_catalog.h"
#include "ui/ui_manager/page_manager.h"
#include "ui/page_main.h"
#include "ui/page_miniapp.h"
#include "platform/port_display.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static const char *TAG = "SHELL";

#define SHELL_UART      UART_NUM_0
#define SHELL_RX_BUF    1024
#define SHELL_STACK     4096   /* 必须在内部 RAM：launch 要读 littlefs/SD（flash 操作会断言 PSRAM 栈） */
#define SHELL_PRIO      3

static void reply(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        printf("%s\r\n", buf);
    }
}

static void cmd_help(void)
{
    reply("cmds: help | mem | touch | tcfg | tscan <ms> | traw on|off | wake");
    reply("      launch <id> | tap <x> <y> | key <k> <e> | back | tab <0..3> | fps | reboot");
}

static void cmd_mem(void)
{
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t big_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t free_ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    reply("INT free=%u largest=%u | DMA free=%u | PSRAM free=%u",
          (unsigned)free_int, (unsigned)big_int, (unsigned)free_dma, (unsigned)free_ps);
}

static void cmd_touch(void)
{
    int keys = 0, touches = 0;
    miniapp_input_stats(&keys, &touches);
    reply("indev: %s | injected keys=%d touches=%d",
          port_display_touch_reads() ? "reading" : "NOT reading", keys, touches);
    port_display_touch_dump();   /* 寄存器级证据，日志行里看 */
}

static void cmd_tap(int x, int y)
{
    if (x < 0 || x >= 800 || y < 0 || y >= 480) {
        reply("tap: x 0..799 y 0..479");
        return;
    }
    miniapp_touch_push(x, y, MI_TOUCH_DOWN);
    vTaskDelay(pdMS_TO_TICKS(40));
    miniapp_touch_push(x, y, MI_TOUCH_UP);
    reply("tap %d,%d pushed (cur=%s)", x, y,
          miniapp_runtime_current_id()[0] ? miniapp_runtime_current_id() : "-");
}

static void handle_line(char *line)
{
    /* 去掉行尾空白 */
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' ')) {
        line[--n] = '\0';
    }
    if (n == 0) {
        return;
    }

    char *save = NULL;
    char *cmd = strtok_r(line, " ", &save);
    if (cmd == NULL) {
        return;
    }
    ESP_LOGI(TAG, "$ %s", cmd);

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        cmd_help();
    } else if (strcmp(cmd, "mem") == 0) {
        cmd_mem();
    } else if (strcmp(cmd, "touch") == 0) {
        cmd_touch();
    } else if (strcmp(cmd, "tcfg") == 0) {
        port_display_touch_cfg();
        reply("tcfg done (看日志行)");
    } else if (strcmp(cmd, "tscan") == 0) {
        char *s = strtok_r(NULL, " ", &save);
        int ms = s ? atoi(s) : 5000;
        if (ms > 10000) {
            ms = 10000;
        }
        reply("tscan %d ms: 现在按住屏幕别松", ms);
        uint32_t hits = port_display_touch_scan(ms);
        reply("tscan: %u frames with points", (unsigned)hits);
    } else if (strcmp(cmd, "traw") == 0) {
        char *s = strtok_r(NULL, " ", &save);
        if (s == NULL) {
            reply("traw on|off");
        } else {
            bool on = (strcmp(s, "on") == 0);
            port_display_touch_raw(on);
            reply("touch raw %s", on ? "ON (裸驱动接管)" : "OFF (回到 BSP 驱动)");
        }
    } else if (strcmp(cmd, "wake") == 0) {
        port_display_touch_wake();
        reply("wake sent (reg 0x8040=0, 0x814E cleared)");
    } else if (strcmp(cmd, "launch") == 0) {
        char *id = strtok_r(NULL, " ", &save);
        if (id == NULL) {
            reply("launch <id>  (e.g. launch snake_game)");
        } else if (miniapp_runtime_launch_async(id) == ESP_OK) {
            reply("launch %s queued", id);
        } else {
            reply("launch %s FAILED (runtime busy)", id);
        }
    } else if (strcmp(cmd, "tap") == 0) {
        char *sx = strtok_r(NULL, " ", &save);
        char *sy = strtok_r(NULL, " ", &save);
        if (!sx || !sy) {
            reply("tap <x> <y>");
        } else {
            cmd_tap(atoi(sx), atoi(sy));
        }
    } else if (strcmp(cmd, "key") == 0) {
        char *sk = strtok_r(NULL, " ", &save);
        char *se = strtok_r(NULL, " ", &save);
        if (!sk) {
            reply("key <0..3> [evt]");
        } else {
            int e = se ? atoi(se) : 2;
            page_miniapp_key_inject(atoi(sk), e);
            reply("key %s evt=%d pushed", sk, e);
        }
    } else if (strcmp(cmd, "back") == 0) {
        if (PageManager_GetCurrent() == &Page_Main) {
            reply("already at main page");
        } else {
            PageManager_Back();
            reply("back requested");
        }
    } else if (strcmp(cmd, "tab") == 0) {
        char *s = strtok_r(NULL, " ", &save);
        if (s == NULL) {
            reply("tab <0=APPS 1=CALL 2=REC 3=SYS>");
        } else {
            int idx = atoi(s);
            page_main_request_tab(idx);
            reply("tab %d requested", idx);
        }
    } else if (strcmp(cmd, "cat") == 0) {
        /* 商店目录自检（不碰 LVGL，纯网络/解析）：cat / cat refresh */
        char *s = strtok_r(NULL, " ", &save);
        if (s != NULL && strcmp(s, "refresh") == 0) {
            reply("catalog refresh -> %s", mi_catalog_refresh_async() ? "started" : "rejected(busy)");
        } else {
            reply("catalog state=%d count=%d msg=%s", (int)mi_catalog_state(),
                  mi_catalog_count(), mi_catalog_message());
        }
    } else if (strcmp(cmd, "fps") == 0) {
        reply("miniapp fps(last window)=%d", page_miniapp_last_fps());
    } else if (strcmp(cmd, "reboot") == 0) {
        reply("rebooting...");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
    } else {
        reply("unknown '%s' (try help)", cmd);
    }
}

static void shell_task(void *arg)
{
    char line[96];
    size_t n = 0;

    reply("shell ready: type 'help'");
    for (;;) {
        char c = 0;
        int r = uart_read_bytes(SHELL_UART, &c, 1, pdMS_TO_TICKS(20));
        if (r <= 0) {
            continue;
        }
        if (c == '\n' || c == '\r') {
            if (n > 0) {
                line[n] = '\0';
                handle_line(line);
                n = 0;
            }
            continue;
        }
        if (!isprint((unsigned char)c)) {
            continue;
        }
        if (n < sizeof(line) - 1) {
            line[n++] = c;
        } else {
            n = 0;   /* 溢出丢弃整行 */
        }
    }
}

static esp_timer_handle_t s_defer_timer;

static void shell_start_cb(void *arg)
{
    (void)arg;
    BaseType_t ok = xTaskCreatePinnedToCore(shell_task, "shell", SHELL_STACK, NULL,
                                            SHELL_PRIO, NULL, 0);
    if (ok != pdPASS) {
        /* 开机早期内部堆碎片化，4 KB 连续块可能还拿不到：5 s 后再试一次。 */
        ESP_LOGW(TAG, "shell task create failed, retry in 5s");
        if (s_defer_timer != NULL) {
            esp_timer_start_once(s_defer_timer, 5 * 1000 * 1000);
        }
    }
}

void port_shell_init(void)
{
    esp_err_t err = uart_driver_install(SHELL_UART, SHELL_RX_BUF, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart rx not installed (%s), shell disabled", esp_err_to_name(err));
        return;
    }
    /* 开机那一刻内部 RAM 只剩 6 KB（largest 3.3 KB），此时建 4 KB 任务必然失败；
     * 延后 5 s，等主页面/图标都装完再建。 */
    esp_timer_create_args_t targs = {
        .callback = shell_start_cb,
        .name = "shell_defer",
    };
    if (esp_timer_create(&targs, &s_defer_timer) == ESP_OK) {
        esp_timer_start_once(s_defer_timer, 5 * 1000 * 1000);
    } else {
        ESP_LOGW(TAG, "shell timer create failed");
    }
}
