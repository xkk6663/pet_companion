/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mi_disp_rawp.c
 * @brief RAW 上屏通道实现（S18 §4.2）—— 见头文件的"Why 能零拷贝"三段说明
 *
 * 上屏策略（按优先级）：
 *   ① 零拷贝：`frame_buffer` 落在面板 fb 区间内 → 每帧只做一次全屏 `disp_panel_show()`
 *      （切 cur_fb_index + msync 整帧）。同一帧里后续脏矩形的 submit 直接跳过
 *      （像素早就在那块 fb 里，重复切没有意义）。
 *   ② 保底：落不进面板 fb（外部注入没生效 / 面板只有 1 块 fb）→ 逐矩形
 *      `disp_panel_blit()`，由驱动 CPU 拷进当前 fb。能出画面，快速动画可能撕裂。
 *
 * 日志口径（与旧 `fps= seg[]` 对齐，M5 验收就靠它）：
 *   `[raw] fps=%.1f frames=%u submit=%.1fms/frame fb=零拷贝|copy dirty=%u/%u`
 */

#include "mi_disp_rawp.h"

#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "platform/board_map.h"
#include "platform/port_display.h"

static const char *TAG = "MI_RAWP";

static uint8_t *s_fb[2];
static size_t s_fb_bytes;
static uint8_t s_fb_count;
static volatile bool s_active;
static int s_last_shown = -1;      /* 面板当前显示的是哪块（本通道视角） */

/* 诊断窗口 */
static uint32_t s_frames;
static uint32_t s_submit_us;
static int64_t s_win_start_us;
static uint32_t s_copy_rects;      /* 本窗口内走了保底拷贝的矩形数 */
static uint32_t s_dropped;         /* 退出竞态下被丢弃的提交数（正常应为 0~1） */

static int fb_index_of(const void *p)
{
    if (p == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < s_fb_count; ++i) {
        const uint8_t *base = s_fb[i];
        if (base != NULL && (const uint8_t *)p >= base && (const uint8_t *)p < base + s_fb_bytes) {
            return (int)i;
        }
    }
    return -1;
}

/* 一次性带宽基准（诊断用）：搞清"帧慢"到底是 PSRAM 写带宽，还是光栅化算法。
 *   ① memset 整帧 = 纯写带宽（相当于不透明清屏的理想上限）
 *   ② 读-改-写整帧 = alpha 混合的下限模型（每像素先读后写，cache 行必然 miss）
 * 结论直接对得上 display_core 的 draw= 数字。 */
static void bench_bandwidth_once(uint8_t *fb)
{
    size_t n = s_fb_bytes;
    int64_t t0 = esp_timer_get_time();
    memset(fb, 0, n);
    int64_t t1 = esp_timer_get_time();
    uint32_t *w = (uint32_t *)fb;
    size_t words = n / 4;
    for (size_t i = 0; i < words; ++i) {
        uint32_t v = w[i];
        w[i] = (v >> 2) | 0x1084U;
    }
    int64_t t2 = esp_timer_get_time();
    ESP_LOGI(TAG, "[bench] %u KB: memset=%.1fms (%.0f MB/s) | rmw=%.1fms (%.0f MB/s)",
             (unsigned)(n / 1024), (double)(t1 - t0) / 1000.0,
             (double)n * 1000.0 / (double)(t1 - t0) / 1024.0,
             (double)(t2 - t1) / 1000.0, (double)n * 1000.0 / (double)(t2 - t1) / 1024.0);
}

esp_err_t mi_disp_rawp_get_fb(void *fb[], uint8_t max, uint8_t *count)
{
    if (fb == NULL || count == NULL || max == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;
    if (!s_active) {
        return ESP_ERR_INVALID_STATE;
    }
    for (uint8_t i = 0; i < s_fb_count && i < max; ++i) {
        fb[i] = s_fb[i];
        (*count)++;
    }
    return ESP_OK;
}

esp_err_t mi_disp_rawp_enter(void)
{
    if (s_active) {
        return ESP_OK;
    }

    void *f0 = NULL;
    void *f1 = NULL;
    esp_err_t err = disp_fb_get(&f0, &f1);
    if (err != ESP_OK || f0 == NULL) {
        ESP_LOGW(TAG, "enter failed: no panel fb (%s)", esp_err_to_name(err));
        return (err != ESP_OK) ? err : ESP_ERR_NOT_SUPPORTED;
    }
    s_fb[0] = (uint8_t *)f0;
    s_fb[1] = (uint8_t *)f1;
    s_fb_count = (f1 != NULL) ? 2 : 1;
    s_fb_bytes = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;

    /* 冻结 LVGL：它的 flush 从此只回 ready，不往面板 fb 拷像素 */
    if (!disp_lock_timeout(2000)) {
        ESP_LOGE(TAG, "enter: LVGL lock timeout");
        s_fb_count = 0;
        return ESP_ERR_TIMEOUT;
    }
    disp_flush_freeze(true);
    disp_unlock();

    /* 清屏：两块都清黑。清完先显示 fb0，小应用第一帧画在 fb1 上，
     * 保证首帧不会画在正在扫描的那块。 */
    for (uint8_t i = 0; i < s_fb_count; ++i) {
        memset(s_fb[i], 0, s_fb_bytes);
    }
    {
        static bool s_bench_done;
        if (!s_bench_done) {
            s_bench_done = true;
            bench_bandwidth_once(s_fb[1] != NULL ? s_fb[1] : s_fb[0]);
            memset(s_fb[1] != NULL ? s_fb[1] : s_fb[0], 0, s_fb_bytes);
        }
    }
    err = disp_panel_show(s_fb[0]);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "enter: panel show failed: %s", esp_err_to_name(err));
        (void)mi_disp_rawp_exit();
        return err;
    }
    s_last_shown = 0;
    s_active = true;
    s_frames = 0;
    s_submit_us = 0;
    s_copy_rects = 0;
    s_dropped = 0;
    s_win_start_us = esp_timer_get_time();
    ESP_LOGI(TAG, "RAW enter: fb=%u bytes=%u frozen=1", (unsigned)s_fb_count, (unsigned)s_fb_bytes);
    return ESP_OK;
}

esp_err_t mi_disp_rawp_exit(void)
{
    if (!s_active) {
        return ESP_OK;
    }
    s_active = false;
    s_last_shown = -1;
    if (!disp_lock_timeout(2000)) {
        ESP_LOGE(TAG, "exit: LVGL lock timeout, flush left frozen");
        return ESP_ERR_TIMEOUT;
    }
    disp_flush_freeze(false);
    /* 让 LVGL 立刻整屏重画一次（否则主 UI 要等下一次 invalidate 才回来） */
    lv_obj_invalidate(lv_screen_active());
    disp_unlock();
    ESP_LOGI(TAG, "RAW exit: frames=%u submit=%.1fms/frame copy_rects=%u dropped=%u",
             (unsigned)s_frames, s_frames ? (double)s_submit_us / 1000.0 / s_frames : 0.0,
             (unsigned)s_copy_rects, (unsigned)s_dropped);
    return ESP_OK;
}

bool mi_disp_rawp_active(void)
{
    return s_active;
}

esp_err_t mi_disp_rawp_submit(const display_service_raw_blit_t *blit)
{
    if (!s_active) {
        /* 唯一的到达方式：用户按 MODE 退出，通道已关、Lua 脚本还来得及再交一帧。
         * 此时没有任何上屏目标，静默丢弃 + 计数即可 —— 早先返回 INVALID_STATE
         * 会让 display_core 打一行 ERROR，属验收日志噪音。 */
        s_dropped++;
        return ESP_OK;
    }
    if (blit == NULL || blit->frame_buffer == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    int idx = fb_index_of(blit->frame_buffer);
    int64_t t0 = esp_timer_get_time();

    if (idx >= 0) {
        /* 零拷贝路径：一块 fb = 一帧。同帧的后续矩形不必重复提交 */
        if (idx == s_last_shown) {
            return ESP_OK;
        }
        esp_err_t err = disp_panel_show(s_fb[idx]);
        if (err != ESP_OK) {
            return err;
        }
        s_last_shown = idx;
    } else {
        /* 保底路径：自持 fb，逐矩形让驱动拷进当前显示 fb */
        esp_err_t err = disp_panel_blit(blit->x_start, blit->y_start, blit->x_end, blit->y_end,
                                        blit->frame_buffer);
        if (err != ESP_OK) {
            return err;
        }
        s_copy_rects++;
    }

    s_frames++;
    s_submit_us += (uint32_t)(esp_timer_get_time() - t0);
    int64_t now = esp_timer_get_time();
    if (s_win_start_us == 0) {
        s_win_start_us = now;
    } else if (now - s_win_start_us >= 2000000) {
        double secs = (double)(now - s_win_start_us) / 1000000.0;
        ESP_LOGI(TAG, "[raw] fps=%.1f frames=%u submit=%.1fms/frame last_rect=%ux%u mode=%s copy_rects=%u",
                 (double)s_frames / secs, (unsigned)s_frames,
                 s_frames ? (double)s_submit_us / 1000.0 / s_frames : 0.0,
                 (unsigned)(blit->x_end - blit->x_start), (unsigned)(blit->y_end - blit->y_start),
                 s_copy_rects ? "copy" : "zerocopy", (unsigned)s_copy_rects);
        s_frames = 0;
        s_submit_us = 0;
        s_copy_rects = 0;
        s_win_start_us = now;
    }
    return ESP_OK;
}
