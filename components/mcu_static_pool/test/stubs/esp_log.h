/* Host 侧最小 stub：让 mcu_static_pool 脱离 ESP-IDF 也能跑单测。
 * 只服务 test/，不进固件。 */
#pragma once
#include <stddef.h>

static inline void esp_log_stub(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}

#define ESP_LOGE(tag, fmt, ...) esp_log_stub(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) esp_log_stub(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) esp_log_stub(tag, fmt, ##__VA_ARGS__)
