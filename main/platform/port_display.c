/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file port_display.c
 * @brief L1 平台层：显示端口的**唯一**实现（本文件是整工程里允许 include
 *        `bsp/esp-bsp.h` 的少数几个文件之一）
 *
 * 迁移来源：app/main.c 里那段"照抄 bsp_display_start() 默认 cfg，只覆盖
 * task_stack"的初始化块，逐字搬来，行为不变（初始化顺序对内存最敏感，
 * 这里只搬不改：同样在 bsp_i2c_init 之后、ui_binfont_attach 之前）。
 */

#include "platform/port_display.h"

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_lcd_panel_rgb.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "bsp/esp-bsp.h"

static const char *TAG = "PORT_DISP";

static lv_display_t *s_disp;

/* ★ 2026-12-09：触摸全屏失效的分诊工具。
 *  1) 上电先探 I²C：GT1151 正常在 0x5D；若只剩 0x14，说明面板被"软复位"锁到了备用地址；
 *  2) 给 LVGL indev 读回调套一层，state 变化就打日志，3s 一次心跳。
 *  这样即使没有局域网，只看串口就能判断"面板没读到"还是"读到了 UI 没响应"。 */
static lv_indev_read_cb_t s_touch_orig_read;
static lv_indev_t *s_touch_indev;
static int s_touch_last_state = -1;
static uint32_t s_touch_reads;
static uint32_t s_touch_presses;
static int64_t s_touch_last_log_us;

/* 裸 I²C 设备句柄（0x14）：在 disp_start 里建一次，之后诊断/裸驱动都用它，
 * 避免每次读寄存器都 add_device/rm_device。 */
static i2c_master_dev_handle_t s_gt_dev;

static void gt_dev_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL || s_gt_dev != NULL) {
        return;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x14,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(bus, &dev_cfg, &s_gt_dev) != ESP_OK) {
        s_gt_dev = NULL;
        ESP_LOGW(TAG, "gt dev add failed");
    }
}

static void touch_probe_bus(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        ESP_LOGW(TAG, "i2c bus not ready, skip touch probe");
        return;
    }
    const uint8_t addrs[] = {0x5D, 0x14, 0x38};
    for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++) {
        esp_err_t err = i2c_master_probe(bus, addrs[i], 20);
        ESP_LOGI(TAG, "touch i2c probe 0x%02X -> %s", addrs[i], esp_err_to_name(err));
    }
}

/* ---- 合成手势注入（局域网验收用）----
 * 普通 LVGL 页面没法用 /api/miniapp/touch 点/滑，只能靠真手指。这里在 indev
 * 读回调里造一段脚本化 press→move→release，配合 /api/ui/touch 就能远程
 * 点按和拖动列表，验收"商店能不能滑""退出后残留消没消"。 */
static volatile int s_gest_active;
static int s_gest_x0, s_gest_y0, s_gest_x1, s_gest_y1;
static int s_gest_steps, s_gest_i, s_gest_hold;

void disp_touch_gesture(int x0, int y0, int x1, int y1, int steps)
{
    if (steps < 0) {
        steps = 0;
    }
    s_gest_x0 = x0;
    s_gest_y0 = y0;
    s_gest_x1 = x1;
    s_gest_y1 = y1;
    s_gest_steps = steps;
    s_gest_i = 0;
    s_gest_hold = 0;
    s_gest_active = 1;
}

bool disp_touch_gesture_busy(void) { return s_gest_active != 0; }

static void touch_diag_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (s_touch_orig_read != NULL) {
        s_touch_orig_read(indev, data);
    }
    if (s_gest_active) {
        /* 每 3 次读推进一帧，形成连续的按下-拖动，LVGL 才认成滚动而不是点击 */
        if (++s_gest_hold >= 3) {
            s_gest_hold = 0;
            s_gest_i++;
        }
        if (s_gest_i > s_gest_steps) {
            data->state = LV_INDEV_STATE_RELEASED;
            data->point.x = s_gest_x1;
            data->point.y = s_gest_y1;
            s_gest_active = 0;
            ESP_LOGI(TAG, "gesture done (%d,%d)->(%d,%d) steps=%d",
                     s_gest_x0, s_gest_y0, s_gest_x1, s_gest_y1, s_gest_steps);
        } else {
            int i = s_gest_i;
            data->state = LV_INDEV_STATE_PRESSED;
            data->point.x = s_gest_x0 + (s_gest_x1 - s_gest_x0) * i / (s_gest_steps > 0 ? s_gest_steps : 1);
            data->point.y = s_gest_y0 + (s_gest_y1 - s_gest_y0) * i / (s_gest_steps > 0 ? s_gest_steps : 1);
        }
    }
    s_touch_reads++;
    if (data->state == LV_INDEV_STATE_PRESSED) {
        s_touch_presses++;
    }
    if ((int)data->state != s_touch_last_state) {
        s_touch_last_state = (int)data->state;
        ESP_LOGI(TAG, "touch state -> %d at (%d,%d) reads=%u presses=%u",
                 s_touch_last_state, (int)data->point.x, (int)data->point.y,
                 (unsigned)s_touch_reads, (unsigned)s_touch_presses);
    }
    int64_t now = esp_timer_get_time();
    if (now - s_touch_last_log_us > 3000000) {
        s_touch_last_log_us = now;
        ESP_LOGI(TAG, "touch heartbeat state=%d (%d,%d) reads=%u presses=%u",
                 (int)data->state, (int)data->point.x, (int)data->point.y,
                 (unsigned)s_touch_reads, (unsigned)s_touch_presses);
    }
}

lv_display_t *disp_start(void)
{
    if (s_disp != NULL) {
        return s_disp;
    }

    /* 照抄 bsp_display_start() 的默认 cfg（见 bsp_display.c），只覆盖 task_stack。
     * 指定初始化器里不能先整体初始化 .lvgl_port_cfg 再覆盖子成员（-Woverride-init）。 */
    bsp_display_cfg_t dsp_cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BOARD_LCD_H_RES * CONFIG_BSP_LCD_DRAW_BUF_HEIGHT,
#if CONFIG_BSP_LCD_DRAW_BUF_DOUBLE
        .double_buffer = 1,
#else
        .double_buffer = 0,
#endif
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
            .sw_rotate = false,
        }
    };
    dsp_cfg.lvgl_port_cfg.task_stack = BOARD_LVGL_TASK_STACK;
    s_disp = bsp_display_start_with_config(&dsp_cfg);
    if (s_disp == NULL) {
        ESP_LOGE(TAG, "display start failed");
    } else {
        touch_probe_bus();
        gt_dev_init();
        lv_indev_t *indev = bsp_display_get_input_dev();
        if (indev != NULL && lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            s_touch_indev = indev;
            s_touch_orig_read = lv_indev_get_read_cb(indev);
            lv_indev_set_read_cb(indev, touch_diag_read);
            ESP_LOGI(TAG, "touch diag hooked (orig=%p)", (void *)s_touch_orig_read);
        } else {
            ESP_LOGW(TAG, "no pointer indev from BSP");
        }
    }
    return s_disp;
}

bool disp_lock(void)
{
    return bsp_display_lock(0);
}

bool disp_lock_timeout(uint32_t timeout_ms)
{
    return bsp_display_lock(timeout_ms);
}

void disp_unlock(void)
{
    bsp_display_unlock();
}

esp_err_t disp_brightness_set(int percent)
{
    return bsp_display_brightness_set(percent);
}

lv_indev_t *disp_input_dev(void)
{
    return bsp_display_get_input_dev();
}

/* ── 触摸自检：直接读/写 GT1158 的寄存器（绕过 esp_lcd_touch 封装） ───────── */

#define GT_REG_PRODUCT_ID   0x8140
#define GT_REG_STATUS       0x814E
#define GT_REG_COMMAND      0x8040
#define GT_I2C_ADDR         0x14

static esp_err_t gt_bus_xfer(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len)
{
    if (s_gt_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_gt_dev, tx, tx_len, rx, rx_len, 50);
}

static esp_err_t gt_read_reg(uint16_t reg, uint8_t *buf, size_t len)
{
    uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    return gt_bus_xfer(addr, 2, buf, len);
}

static esp_err_t gt_write_reg(uint16_t reg, uint8_t val)
{
    uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), val };
    return gt_bus_xfer(buf, 3, NULL, 0);
}

uint32_t port_display_touch_reads(void)
{
    return s_touch_reads;
}

void port_display_touch_dump(void)
{
    uint8_t id[5] = { 0 };
    uint8_t status = 0xFF;
    uint8_t cmd = 0xFF;

    esp_err_t e1 = gt_read_reg(GT_REG_PRODUCT_ID, id, 4);
    esp_err_t e2 = gt_read_reg(GT_REG_STATUS, &status, 1);
    esp_err_t e3 = gt_read_reg(GT_REG_COMMAND, &cmd, 1);

    ESP_LOGI(TAG, "touch dump: id=%02X%02X%02X%02X(%s) status(0x814E)=0x%02X(%s) cmd(0x8040)=0x%02X(%s)",
             id[0], id[1], id[2], id[3], esp_err_to_name(e1),
             status, esp_err_to_name(e2), cmd, esp_err_to_name(e3));
    ESP_LOGI(TAG, "touch dump: indev reads=%u presses=%u state=%d",
             (unsigned)s_touch_reads, (unsigned)s_touch_presses, s_touch_last_state);
}

void port_display_touch_wake(void)
{
    uint8_t cmd = 0xFF;
    if (gt_read_reg(GT_REG_COMMAND, &cmd, 1) == ESP_OK) {
        ESP_LOGI(TAG, "touch wake: cmd reg before=0x%02X", cmd);
    }
    esp_err_t e1 = gt_write_reg(GT_REG_STATUS, 0x00);   /* 清状态位 */
    esp_err_t e2 = gt_write_reg(GT_REG_COMMAND, 0x00);  /* 0 = normal / 恢复扫描 */
    ESP_LOGI(TAG, "touch wake: clear-status=%s cmd0=%s", esp_err_to_name(e1), esp_err_to_name(e2));
}

/* ── 配置区取证：GT9xx 若"产品 ID 能读、状态恒 0"，最常见是配置区没加载 ─────
 *  0x8047 = 配置版本号，0x8048/0x8049 = X 分辨率，0x804A/0x804B = Y 分辨率，
 *  0x804C 低 4 位 = 支持触点数，0x80FF = 校验和，0x8100 = 1 表示配置"待生效/无效"。
 *  正常芯片：0x8100 读回 0，分辨率等于屏分辨率，版本号非 0。 */
void port_display_touch_cfg(void)
{
    uint8_t blob[186] = { 0 };   /* 0x8047 .. 0x8100（含两端） */
    esp_err_t err = gt_read_reg(0x8047, blob, sizeof(blob));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch cfg read failed: %s", esp_err_to_name(err));
        return;
    }
    uint16_t xmax = (uint16_t)(blob[1] | ((uint16_t)blob[2] << 8));
    uint16_t ymax = (uint16_t)(blob[3] | ((uint16_t)blob[4] << 8));
    uint8_t  tnum = blob[5] & 0x0F;
    uint8_t  csum = blob[0xB8];   /* 0x80FF */
    uint8_t  flag = blob[0xB9];   /* 0x8100 */
    ESP_LOGI(TAG, "touch cfg: ver=%u xmax=%u ymax=%u touches=%u csum=0x%02X flag(0x8100)=%u",
             blob[0], xmax, ymax, tnum, csum, flag);
    ESP_LOGI(TAG, "touch cfg: raw[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X",
             blob[0], blob[1], blob[2], blob[3], blob[4], blob[5], blob[6], blob[7]);
    ESP_LOGI(TAG, "touch cfg: 判定 -> %s",
             (blob[0] == 0 || xmax == 0 || ymax == 0) ? "配置区无效/未加载（触摸不会扫描）"
             : (flag != 0 ? "配置待生效(flag=1)，需软复位" : "配置正常"));
}

/* ── 高频扫描：真人在按的时候跑，判定"面板到底有没有报点" ───────────────── */
uint32_t port_display_touch_scan(int ms)
{
    if (ms < 200) {
        ms = 200;
    }
    int64_t t0 = esp_timer_get_time();
    int64_t t1 = t0 + (int64_t)ms * 1000;
    uint32_t frames = 0, hits = 0;
    uint8_t max_st = 0;
    uint16_t last_x = 0, last_y = 0;
    while (esp_timer_get_time() < t1) {
        uint8_t st = 0;
        if (gt_read_reg(GT_REG_STATUS, &st, 1) == ESP_OK) {
            frames++;
            if (st > max_st) {
                max_st = st;
            }
            uint8_t cnt = st & 0x0F;
            if (cnt > 0 && cnt <= 10) {
                uint8_t p[8] = { 0 };
                hits++;
                if (gt_read_reg(0x8150, p, 8) == ESP_OK) {
                    last_x = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
                    last_y = (uint16_t)(p[3] | ((uint16_t)p[4] << 8));
                }
                gt_write_reg(GT_REG_STATUS, 0x00);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGI(TAG, "touch scan %dms: frames=%u hits=%u max_status=0x%02X last=(%u,%u)",
             ms, (unsigned)frames, (unsigned)hits, max_st, last_x, last_y);
    return hits;
}

/* ── 裸驱动：完全绕过 esp_lcd_touch，自己读 0x814E/0x8150 喂 LVGL ─────────
 *  目的：把"面板没报点"和"驱动/校验丢了点"分开。开了之后 LVGL 的读回调直接
 *  换成这个，用的还是同一个 indev，不会出现双指针。 */
static uint32_t s_raw_reads;
static uint32_t s_raw_hits;
static int s_raw_last_cnt;

static void gt_raw_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->state = LV_INDEV_STATE_RELEASED;
    s_raw_reads++;

    uint8_t st = 0;
    if (gt_read_reg(GT_REG_STATUS, &st, 1) != ESP_OK) {
        return;
    }
    uint8_t cnt = st & 0x0F;
    s_raw_last_cnt = (int)cnt;
    if (cnt == 0 || cnt > 10) {
        return;
    }

    uint8_t p[8] = { 0 };
    if (gt_read_reg(0x8150, p, 8) != ESP_OK) {
        return;
    }
    uint16_t x = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
    uint16_t y = (uint16_t)(p[3] | ((uint16_t)p[4] << 8));
    if (x >= BOARD_LCD_H_RES) {
        x = BOARD_LCD_H_RES - 1;
    }
    if (y >= BOARD_LCD_V_RES) {
        y = BOARD_LCD_V_RES - 1;
    }
    data->point.x = x;
    data->point.y = y;
    data->state = LV_INDEV_STATE_PRESSED;
    s_raw_hits++;
    gt_write_reg(GT_REG_STATUS, 0x00);
}

void port_display_touch_raw(bool on)
{
    if (s_touch_indev == NULL) {
        ESP_LOGW(TAG, "touch raw: no indev");
        return;
    }
    if (!disp_lock_timeout(300)) {
        ESP_LOGW(TAG, "touch raw: lvgl lock timeout");
        return;
    }
    lv_indev_set_read_cb(s_touch_indev, on ? gt_raw_read_cb : touch_diag_read);
    disp_unlock();
    ESP_LOGI(TAG, "touch raw %s (raw reads=%u hits=%u last_cnt=%d)",
             on ? "ON" : "OFF", (unsigned)s_raw_reads, (unsigned)s_raw_hits, s_raw_last_cnt);
}

esp_err_t disp_fb_get(void **fb0, void **fb1)
{
    if (fb0 == NULL || fb1 == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *fb0 = NULL;
    *fb1 = NULL;

    esp_lcd_panel_handle_t panel = bsp_display_get_panel();
    ESP_LOGI(TAG, "disp_fb_get: panel=%p", (void *)panel);   /* 抓帧排查：确认句柄是否为空 */
    if (panel == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    void *f0 = NULL;
    void *f1 = NULL;
    esp_err_t err = esp_lcd_rgb_panel_get_frame_buffer(panel, 2, &f0, &f1);
    if (err != ESP_OK || f0 == NULL) {
        ESP_LOGE(TAG, "get_frame_buffer failed: %s", esp_err_to_name(err));
        return (err != ESP_OK) ? err : ESP_ERR_NOT_SUPPORTED;
    }
    *fb0 = f0;
    *fb1 = f1;
    return ESP_OK;
}

/* ============================================================
 *  RAW 小应用独占通道（S18 移植）
 * ============================================================ */

static lv_display_flush_cb_t s_flush_orig;      /* 冻结前的 LVGL flush 回调 */
static volatile bool s_flush_frozen;

/* guard：RAW 期间 LVGL 的 flush 一律"只回 ready、不画"。这样哪怕别的页面
 * 在这期间 invalidate，也绝不会把像素拷进我们正在写的那块面板 fb。 */
static void raw_flush_guard(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;
    lv_display_flush_ready(disp);
}

esp_err_t disp_flush_freeze(bool frozen)
{
    if (s_disp == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frozen) {
        if (s_flush_frozen) {
            return ESP_OK;
        }
        s_flush_orig = lv_display_get_flush_cb(s_disp);
        lv_display_set_flush_cb(s_disp, raw_flush_guard);
        s_flush_frozen = true;
        ESP_LOGI(TAG, "LVGL flush frozen (orig=%p)", (void *)s_flush_orig);
        return ESP_OK;
    }
    if (!s_flush_frozen) {
        return ESP_OK;
    }
    lv_display_set_flush_cb(s_disp, s_flush_orig != NULL ? s_flush_orig : raw_flush_guard);
    s_flush_frozen = false;
    ESP_LOGI(TAG, "LVGL flush restored (orig=%p)", (void *)s_flush_orig);
    return ESP_OK;
}

bool disp_flush_frozen(void)
{
    return s_flush_frozen;
}

static void *s_cur_panel_fb;      /* 全屏 show 过后，面板当前扫描的那块 fb */

esp_err_t disp_panel_show(void *fb)
{
    if (fb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_lcd_panel_handle_t panel = bsp_display_get_panel();
    if (panel == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, fb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel show failed: %s", esp_err_to_name(err));
    } else {
        s_cur_panel_fb = fb;
    }
    return err;
}

void *disp_panel_current_fb(void)
{
    return s_cur_panel_fb;
}

esp_err_t disp_panel_blit(int x_start, int y_start, int x_end, int y_end, const void *pixels)
{
    if (pixels == NULL || x_end <= x_start || y_end <= y_start) {
        return ESP_ERR_INVALID_ARG;
    }
    if (x_start < 0 || y_start < 0 || x_end > BOARD_LCD_H_RES || y_end > BOARD_LCD_V_RES) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_lcd_panel_handle_t panel = bsp_display_get_panel();
    if (panel == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* 驱动的 x_end/y_end 是**含端点**坐标 */
    return esp_lcd_panel_draw_bitmap(panel, x_start, y_start, x_end - 1, y_end - 1, pixels);
}
