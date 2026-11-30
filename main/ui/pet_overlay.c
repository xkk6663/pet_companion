/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file pet_overlay.c
 * @brief 桌宠对话浮窗（借鉴小聆例程 home：角色舞台 + 分页字幕 + 对话流）
 *
 * 布局（内容区 776x456，坐标系相对 s_win 且已含 pad 12）：
 *
 * ┌──────────────────────────────────────────────┐
 * │ 大肥鱼 · 桌宠                   在线    [X]   │  y 0..52
 * ├───────────────┬──────────────────────────────┤
 * │               │  对话流（右列、可滚）          │
 * │  角色舞台      │  ┌──────────────┐            │  y 58..332
 * │  鲸鱼会呼吸    │  │ 大肥鱼：左卡片 │            │
 * │  待命/在想/说话 │  └──────────────┘            │
 * │  （表情载体）   │            ┌──────────────┐  │
 * │               │            │ 我：右青气泡  │  │
 * ├───────────────┴──────────────────────────────┤
 * │ [打卡][拍照][点歌][换壁纸]（整宽）              │  y 340..392
 * ├──────────────────────────────────────────────┤
 * │ [   按住说话   ]  [ 打字 ]  [ 清屏 ]           │  y 400..456
 * └──────────────────────────────────────────────┘
 *
 * ★ 角色舞台 188px：借例程“屏幕中央有张脸”的信息结构，把表情/状态放左边，
 *   右边留 578px 给对话。比早期 288px 的纯装饰鱼窄，气泡仍有 420px 上限。
 * ★ 长回复按 2 行/页切开（`text_paging_split()`），一页吐完再开下一条 —— 就是例程
 *   `subtitle_pagination` 的移植：优先在句号/问号处断；对话只留最近 8 条，
 *   越旧越淡，视觉上像字幕往上滚。
 *
 * ★ chips 的真相源已改为**固件自己的 `TOOLS[]`**（`ai_action_tool_label()`），
 *   不再吃云端下发的 `command_table` —— 那份是第二份真相，固件加动作时它不会跟着变。
 *
 * 线程纪律（F44 同族）：
 *   - xiaozhi 服务回调（WS/播放器任务上下文）：只把事件拷进队列；
 *   - 按键回调（iot_button 任务）：只置 volatile 标志 + 调服务 API；
 *   - LVGL 落笔**全部**在 50 ms lv_timer 里完成。
 */

#include <string.h>
#include <stdio.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "platform/port_display.h"
#include "lvgl.h"

#include "pet_overlay.h"
#include "overlay_manager.h"
#include "ui_theme.h"
#include "ui_binfont.h"
#include "text_paging.h"                /* 长回复分页（纯 C，见 components/mcu_text_paging） */
#include "middleware/ai/xiaozhi_service.h"
#include "middleware/ai/ai_action.h"
#include "middleware/ai/cloud_media_service.h"
#include "middleware/ai/ai_camera.h"
#include "middleware/periph/led_service.h"   /* ★ MODE 键（非对话界面）切 RGB 开关 */

LV_FONT_DECLARE(lv_font_cn_20);
/* S14 专用小字模：标题 40 / 状态与心情 20（解决“28px 一路到底”没有层级的问题） */
LV_FONT_DECLARE(lv_font_pet_title_40);
LV_FONT_DECLARE(lv_font_pet_ui_20);

static const char *TAG = "UI_PET";

#define PET_W    (BOARD_LCD_H_RES - 24)
#define PET_H    (BOARD_LCD_V_RES - 24)
#define PET_SLIDE_MS   300

#define PET_EVT_Q_DEPTH 16

/* 单条消息的硬上限：超出部分按 UTF-8 边界截断。
 * ★ 这个值只管"显示"，不再影响队列体积 —— 事件里的文本是**堆上拷贝**
 *   （见 on_xz_evt），队列里只放指针，所以放大它不占内部 RAM。
 *   旧版 160 B ≈ 53 个汉字，长句必被腰斩，这正是"我说话的文本显示不全"。 */
#define PET_TEXT_MAX    600
/* 本地提示 / 待发文字：静态缓冲（bss），保持小 */
#define PET_LINE_MAX    240

/* ---- 布局 ----
 * 纵向：顶栏 56 → 主体 58..332 → chips 340..392 → 按钮 400..456
 * 横向：角色舞台 0..188 → 间隔 10 → 对话列 198..776（578 宽）
 * ★ chip 高必须 >= bin 字体 line_height(52)，否则中文字上下被裁
 *   （用户报的"按键里显示不全"）。52 恰好贴边，靠中心对齐兜住。 */
#define TOPBAR_H    56
#define BAR_H       56
#define BAR_Y       (PET_H - BAR_H)            /* 400 */
#define CHIP_H      52
#define CHIP_Y      (BAR_Y - 8 - CHIP_H)       /* 340 */
#define STAGE_W     188
#define STAGE_GAP   10
#define STAGE_Y     (TOPBAR_H + 2)             /* 58  */
#define CHAT_X      (STAGE_W + STAGE_GAP)      /* 198 */
#define CHAT_W      (PET_W - CHAT_X)           /* 578 */
#define CHAT_Y      STAGE_Y
#define CHAT_H      (CHIP_Y - 8 - CHAT_Y)      /* 274 */
#define STAGE_H     CHAT_H

/* 气泡：最大宽 = 聊天列 3/4，最长一行 15 个汉字左右，读起来不费劲 */
#define CHAT_PAD    6
#define MSG_MAXW    (((CHAT_W - 2 * CHAT_PAD) * 3) / 4)
#define MSG_GAP     10
/* 对话只留最近 8 条（“两行字幕往上滚”，旧条目降透明度，不无限堆） */
#define MSG_MAX     8
#define MSG_FADE_MS 220

/* chips：槽位上限，实际个数由固件 TOOLS[] 决定（当前 4） */
#define PET_CHIPS   6

/* ---- 事件桥 ----
 * ★ text 是**堆上拷贝**的指针：WS 回调只做 malloc+memcpy，不阻塞；
 *   消费端（LVGL 线程）用完 free。这样消息长度与内部 RAM 无关
 *   （队列项从 520 B/条 降到 24 B/条）。 */
typedef struct {
    int   id;
    int   role;
    char *text;
} pet_evt_msg_t;

/* ---- 控件 ---- */
static lv_obj_t *s_win;
static lv_obj_t *s_status;
static lv_obj_t *s_status_pill;               /* 顶栏状态胶囊（底色 + 呼吸点 + 文字） */
static lv_obj_t *s_live_dot;                  /* 状态呼吸点：待命/在想/聆听/说话不同节奏 */
static lv_obj_t *s_mood;                     /* 角色舞台里的心情词（emotion 落点） */

/* 角色舞台：例程 home 的“屏幕中央有张脸”信息结构，这里收成左列 188px。
 * 鲸鱼全部由 LVGL 图元拼（无贴图/无 emoji 字库），颜色跟 emotion 走。 */
static lv_obj_t *s_stage;
static lv_obj_t *s_char;                     /* 呼吸位移作用在这一层 */
static lv_obj_t *s_char_body;
static lv_obj_t *s_char_belly;
static lv_obj_t *s_char_eye;
static lv_obj_t *s_char_mouth;
static lv_obj_t *s_char_tail_line;
static lv_obj_t *s_spout[3];                 /* 说话时头顶喷的三颗气泡 */
static lv_obj_t *s_think_dot[3];             /* 思考时头顶的三颗点 */
static lv_obj_t *s_wave[5];                  /* 底部 5 根声波柱：聆听/在想/说话时起伏 */
static lv_point_precise_t s_tail_pts[4];
static int32_t  s_char_base_y;
static uint8_t  s_mood_vis;                  /* 0 待命 / 1 在想 / 2 说话 */

static lv_obj_t *s_chat;                     /* 对话流容器（可滚动） */
static lv_obj_t *s_msg[MSG_MAX];             /* 气泡对象（满了删最旧） */
static int16_t   s_msg_dy[MSG_MAX];          /* 气泡高 + 间距 */
static int       s_msg_n;
static int32_t   s_chat_y;                   /* 下一个气泡的写入 y */

/* 打字机：整段文字逐字吐出（云端一次性下发，观感做成流式）。
 * 长回复按“2 行一页”切（见 text_paging_split）：一页吐完再开下一条，
 * 配合“只留 8 条 + 旧条目降透明度”，视觉上就是字幕往上滚。 */
static lv_obj_t *s_typing_bub, *s_typing_lb;
static char      s_typing_full[PET_TEXT_MAX];   /* 整轮回复原文 */
static char      s_typing_page[PET_TEXT_MAX];   /* 当前页原文 */
static char      s_typing_view[PET_TEXT_MAX];   /* 当前已吐出的前缀（给 label） */
static int       s_typing_pos;                  /* 当前页已吐字节 */
static int       s_page_start, s_page_end;      /* 当前页在 s_typing_full 里的范围 */
static bool      s_typing_on;

/* "正在想..." 占位（等 ASR/LLM 的那几秒必须让用户看见东西在动） */
static lv_obj_t *s_think_bub;
static uint32_t  s_think_tick;

static lv_obj_t *s_chip[PET_CHIPS];
static lv_obj_t *s_chip_lb[PET_CHIPS];
static lv_obj_t *s_ptt_btn, *s_ptt_lb;
static lv_obj_t *s_kb_btn, *s_clr_btn;

/* 图片卡 */
static lv_obj_t *s_img_box, *s_img, *s_img_cap;
static lv_image_dsc_t s_img_dsc;
static uint8_t *s_img_buf;
static int s_img_ttl;

/* 相机实时取景卡（打卡/拍照时由 ai_camera 单槽驱动） */
static lv_obj_t *s_pv_box, *s_pv_img;
static lv_image_dsc_t s_pv_dsc;
static uint8_t *s_pv_show;
static int s_pv_ttl;
static bool s_pv_video_prev;

/* 键盘层 */
static lv_obj_t *s_kb_root, *s_kb_ta, *s_kb;
/* 拼音 IME（把 s_kb 的按键转成汉字候选；候选条是它的子对象） */
static lv_obj_t *s_ime;

static lv_timer_t   *s_timer;
static QueueHandle_t s_evt_q;

/* 状态 */
static volatile bool s_visible;
static volatile bool s_set_req;
static volatile bool s_open_req;
static volatile bool s_hw_ptt_pending;
static volatile bool s_hw_ptt_ui;
static volatile bool s_touch_ptt_ui;
/* 屏幕按钮"想按住"但会话还没就绪：与硬件键共用 pending 槽，用这个标记
 * 决定会话就绪后把 PTT 归到哪个 UI 来源。 */
static volatile bool s_ptt_pending_touch;
static volatile bool s_kb_req;
/* ★ MODE 键当 RGB 开关时用的本地状态（只被 iot_button 任务写，读也只读它） */
static volatile bool s_rgb_on = true;
static char          s_local_say[PET_LINE_MAX];
/* 文字（命令 chip / 键盘）在会话未就绪时的暂存：懒会话就绪后由 drain 补发。
 * 只在 LVGL 线程读写（chip/kb 回调与 50ms 定时器同线程）⇒ 不需要锁。 */
static char          s_pending_text[PET_LINE_MAX];

static bool s_prev_ptt_vis;
static bool s_prev_chatting;
static bool s_tts_playing;          /* XZ_EVT_TTS_STATE role=1/0：云端这轮是否在出声 */
static char s_status_txt[24];       /* 上一次写进 s_status 的字，变化才落笔 */
static lv_font_t *s_font_cjk;

static uint32_t s_tick;

/* 键盘响应诊断（见 pet_timer_cb 顶部说明）：只统计 50 ms 定时器的实际间隔 */
#define PET_LAG_PROBE   1
#if PET_LAG_PROBE
static uint32_t s_lag_us;
static uint32_t s_lag_log_us;
#endif

/* ============================================================
 *  事件桥（服务/播放器任务上下文）：只拷贝 + 入队
 * ============================================================ */
static void on_xz_evt(const xiaozhi_evt_t *evt)
{
    if (s_evt_q == NULL || evt == NULL) {
        return;
    }
    pet_evt_msg_t m = { .id = (int)evt->id, .role = evt->role, .text = NULL };
    if (evt->text && evt->text[0]) {
        size_t len = strlen(evt->text);
        if (len > PET_TEXT_MAX - 1) {
            len = PET_TEXT_MAX - 1;
            /* 回退到 UTF-8 字符首字节：text[len] 是续字节说明这个字被切断，
             * 整个丢掉 —— 否则尾部半个汉字会渲染成乱码/空白。 */
            while (len > 0 && ((unsigned char)evt->text[len] & 0xC0) == 0x80) {
                len--;
            }
        }
        size_t n = len + 1;
        /* 优先 PSRAM：内部 RAM 只剩几 KB（F35 家族），长文本不该去抢 */
        m.text = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (m.text == NULL) {
            m.text = malloc(n);
        }
        if (m.text == NULL) {
            ESP_LOGW(TAG, "evt drop (oom, %u B)", (unsigned)n);
            return;
        }
        memcpy(m.text, evt->text, n - 1);
        m.text[n - 1] = '\0';
    }
    if (xQueueSend(s_evt_q, &m, 0) != pdPASS) {
        free(m.text);
        ESP_LOGW(TAG, "evt queue full (id=%d)", m.id);
    }
}

/* ============================================================
 *  对话流（消息气泡）
 *
 *  ★ 手工布局，不依赖 LVGL 的 flex/align 二次计算：
 *    每条气泡的尺寸用 `lv_txt_get_size()` 两遍算准，再自己摆 x/y。
 *    两遍的意义：第一遍按最大宽量出"实际需要多宽"，第二遍**用这个宽**
 *    重新量高度 —— 只用一遍的话，标签实际宽度与测量宽差几个像素，
 *    换行就多出一行，气泡高度不够 ⇒ 底部文字被裁（旧版"显示不全"之一）。
 * ============================================================ */

typedef enum {
    MSG_AI = 0,     /* 大肥鱼：左侧卡片气泡 */
    MSG_ME,         /* 用户：右侧青色气泡 */
    MSG_SYS,        /* 系统提示：居中灰字，无底 */
} msg_role_t;

static void mood_set(const char *name);   /* 定义在后面（角色舞台一节） */

static const lv_font_t *pet_font(void)
{
    return s_font_cjk ? s_font_cjk : &lv_font_cn_20;
}

static void chat_scroll_bottom(void)
{
    if (s_chat) {
        lv_obj_update_layout(s_chat);
        lv_obj_scroll_to_y(s_chat, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* 从顶部依次重排 y。删过旧消息/占位后必须调用，否则顶部会留空洞。 */
static void chat_relayout(void)
{
    int32_t y = 4;
    for (int i = 0; i < s_msg_n; i++) {
        if (s_msg[i]) {
            lv_obj_set_y(s_msg[i], y);
        }
        y += s_msg_dy[i];
    }
    s_chat_y = y;
}

static void chat_trim(void)
{
    if (s_msg_n < MSG_MAX) {
        return;
    }
    while (s_msg_n >= MSG_MAX) {
        lv_obj_t *old = s_msg[0];
        if (old != NULL) {
            /* ★ 被裁掉的可能正好是“正在想/正在吐字”那条：先摘指针，
             *   否则后续 chat_think_end()/typing_tick() 会摸到已释放对象。 */
            if (old == s_think_bub) {
                s_think_bub = NULL;
            }
            if (old == s_typing_bub) {
                s_typing_bub = NULL;
                s_typing_lb = NULL;
                s_typing_on = false;
            }
            lv_obj_del(old);
        }
        memmove(&s_msg[0], &s_msg[1], sizeof(s_msg[0]) * (MSG_MAX - 1));
        memmove(&s_msg_dy[0], &s_msg_dy[1], sizeof(s_msg_dy[0]) * (MSG_MAX - 1));
        s_msg_n--;
    }
    s_msg[s_msg_n] = NULL;
    chat_relayout();
}

/* 旧消息按“离最新一条的距离”降透明度：最新 100%，越往上越淡。
 * 这就是字幕上滚的视觉：视线永远落在最亮的那条，历史退到背景里。 */
static lv_opa_t msg_opa_for(int age)
{
    static const uint8_t T[MSG_MAX] = { 255, 225, 190, 160, 132, 108, 88, 72 };
    if (age < 0) {
        age = 0;
    }
    if (age >= MSG_MAX) {
        age = MSG_MAX - 1;
    }
    return (lv_opa_t)T[age];
}

static void anim_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void msg_fade_in(lv_obj_t *obj, lv_opa_t to)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, 0, to);
    lv_anim_set_time(&a, MSG_FADE_MS);
    lv_anim_set_exec_cb(&a, anim_opa_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void chat_restyle(void)
{
    for (int i = 0; i < s_msg_n; i++) {
        if (s_msg[i]) {
            lv_obj_set_style_opa(s_msg[i], msg_opa_for(s_msg_n - 1 - i), 0);
        }
    }
}

/* 加一条消息。stream_out=true 时文字先留空，由 typing_tick() 逐字填。
 * ★ S14 改成“字幕”样式：AI 透明底 + 左侧 3px 青条，我右对齐青色字，
 *   系统提示居中灰字；不再是一条条实心气泡，长对话看起来像字幕流。 */
static lv_obj_t *chat_add(msg_role_t role, const char *text, bool stream_out)
{
    if (s_chat == NULL || text == NULL || text[0] == '\0') {
        return NULL;
    }
    chat_trim();

    const lv_font_t *f = pet_font();
    int32_t maxw = (role == MSG_SYS) ? (CHAT_W - 48) : MSG_MAXW;

    lv_point_t sz = { 0, 0 };
    lv_txt_get_size(&sz, text, f, 0, 0, maxw, LV_TEXT_FLAG_NONE);

    /* 第二遍：用"真实标签宽"重算高度（+3 是给末字留的舍入余量） */
    int32_t inner = sz.x + 3;
    if (inner > maxw) {
        inner = maxw;
    }
    lv_point_t sz2 = { 0, 0 };
    lv_txt_get_size(&sz2, text, f, 0, 0, inner, LV_TEXT_FLAG_NONE);

    int32_t padx = (role == MSG_SYS) ? 0 : ((role == MSG_AI) ? 14 : 8);
    int32_t pady = (role == MSG_SYS) ? 0 : 4;
    int32_t bw = inner + ((role == MSG_AI) ? 18 : ((role == MSG_ME) ? 12 : 0));
    int32_t bh = sz2.y + 2 * pady;

    lv_obj_t *bub = lv_obj_create(s_chat);
    lv_obj_set_size(bub, bw, bh);
    lv_obj_set_scrollable(bub, false);
    lv_obj_set_style_pad_all(bub, 0, 0);
    lv_obj_set_style_radius(bub, 10, 0);
    lv_obj_set_style_border_width(bub, 0, 0);
    lv_obj_set_style_bg_opa(bub, LV_OPA_TRANSP, 0);   /* 字幕：不要实心底 */

    int32_t x = (role == MSG_ME) ? (CHAT_W - CHAT_PAD - bw)
              : (role == MSG_SYS) ? ((CHAT_W - bw) / 2)
              : CHAT_PAD;
    lv_obj_set_pos(bub, x, s_chat_y);

    /* ★ 文字 label 必须是第 0 个子对象：chat_think_tick()/typing_page_begin()
     *   都用 lv_obj_get_child(bub, 0) 取它。v2 曾先建左侧青条，导致把青条
     *   当 label 调 lv_label_set_text()，首条 AI 回复直接踩内存重启。 */
    lv_obj_t *lb = lv_label_create(bub);
    lv_obj_set_size(lb, inner, sz2.y);
    lv_label_set_long_mode(lb, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(lb, f, 0);
    lv_obj_set_style_text_color(lb, (role == MSG_ME) ? COL_CYAN
                                 : (role == MSG_SYS) ? COL_SUBTEXT : COL_TEXT, 0);
    lv_obj_set_pos(lb, padx, pady);
    if (!stream_out) {
        lv_label_set_text(lb, text);
    }

    /* AI：左侧细青条当“说话人”；我：右对齐，靠颜色区分。
     * 青条最后建，保证 label 仍是 child 0。 */
    if (role == MSG_AI) {
        lv_obj_t *bar = lv_obj_create(bub);
        lv_obj_set_size(bar, 3, bh - 8);
        lv_obj_set_pos(bar, 0, 4);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, COL_CYAN, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_70, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_scrollable(bar, false);
    }

    s_msg[s_msg_n] = bub;
    s_msg_dy[s_msg_n] = (int16_t)(bh + MSG_GAP);
    s_msg_n++;
    s_chat_y += bh + MSG_GAP;

    /* 新条目 220ms 淡入；其余按年龄降透明度（历史退到背景） */
    chat_restyle();
    msg_fade_in(bub, msg_opa_for(0));

    chat_scroll_bottom();
    return bub;
}

/* 从消息表里摘掉一个气泡（占位用），不留空洞 */
static void chat_remove(lv_obj_t *bub)
{
    if (bub == NULL) {
        return;
    }
    for (int i = 0; i < s_msg_n; i++) {
        if (s_msg[i] == bub) {
            lv_obj_del(bub);
            memmove(&s_msg[i], &s_msg[i + 1], sizeof(s_msg[0]) * (s_msg_n - i - 1));
            memmove(&s_msg_dy[i], &s_msg_dy[i + 1], sizeof(s_msg_dy[0]) * (s_msg_n - i - 1));
            s_msg_n--;
            break;
        }
    }
    chat_relayout();
    chat_restyle();
    chat_scroll_bottom();
}

static void chat_think_begin(void)
{
    if (s_think_bub != NULL || s_chat == NULL) {
        return;
    }
    mood_set("thinking");
    s_think_bub = chat_add(MSG_AI, "正在想...", false);
    s_think_tick = s_tick;
}

static void chat_think_end(void)
{
    if (s_think_bub == NULL) {
        return;
    }
    lv_obj_t *b = s_think_bub;
    s_think_bub = NULL;
    chat_remove(b);
    if (!s_typing_on) {
        mood_set("idle");
    }
}

/* 点数动画：正在想 → 正在想. → 正在想.. → 正在想... */
static void chat_think_tick(void)
{
    if (s_think_bub == NULL) {
        return;
    }
    static const char *k_text[4] = { "正在想", "正在想.", "正在想..", "正在想..." };
    lv_obj_t *lb = lv_obj_get_child(s_think_bub, 0);
    if (lb) {
        lv_label_set_text(lb, k_text[(s_tick / 8) % 4]);
    }
}

static void chat_clear(void)
{
    for (int i = 0; i < s_msg_n; i++) {
        if (s_msg[i]) {
            lv_obj_del(s_msg[i]);
        }
        s_msg[i] = NULL;
    }
    s_msg_n = 0;
    s_chat_y = 4;
    s_think_bub = NULL;
    s_typing_bub = NULL;
    s_typing_lb = NULL;
    s_typing_on = false;
    s_page_start = 0;
    s_page_end = 0;
    s_typing_pos = 0;
    mood_set("idle");
}

/* ============================================================
 *  打字机：整段文字逐字吐出（云端一次性下发，观感做成流式）
 *  分页规则在 text_paging.h（纯函数，PC 上可单测）
 * ============================================================ */
/* 立刻把当前页补完整（新消息到达时，别让它半句卡着）。
 * 分页后的剩余页不追补 —— 新消息已经抢了话，追着吐旧页只会更乱。 */
static void typing_flush(void)
{
    if (!s_typing_on) {
        return;
    }
    s_typing_on = false;
    if (s_typing_lb) {
        lv_label_set_text(s_typing_lb, s_typing_page);
    }
    s_typing_bub = NULL;
    s_typing_lb = NULL;
}

/* 开下一页：切出 page、建气泡（尺寸按整页文本算，label 先空着）、重置游标。
 * 返回 false 表示没有内容或建控件失败。 */
static bool typing_page_begin(void)
{
    int n = (int)strlen(s_typing_full);
    if (s_page_start >= n) {
        return false;
    }
    s_page_end = text_paging_split(s_typing_full, s_page_start);
    int len = s_page_end - s_page_start;
    if (len <= 0) {
        return false;
    }
    if (len >= (int)sizeof(s_typing_page)) {
        len = (int)sizeof(s_typing_page) - 1;
        while (len > 0 && ((unsigned char)s_typing_full[s_page_start + len] & 0xC0) == 0x80) {
            len--;
        }
        s_page_end = s_page_start + len;
    }
    memcpy(s_typing_page, s_typing_full + s_page_start, len);
    s_typing_page[len] = '\0';
    s_typing_pos = 0;

    lv_obj_t *bub = chat_add(MSG_AI, s_typing_page, true);
    if (bub == NULL) {
        return false;
    }
    s_typing_bub = bub;
    s_typing_lb = lv_obj_get_child(bub, 0);
    s_typing_on = (s_typing_lb != NULL);
    if (s_typing_on) {
        lv_label_set_text(s_typing_lb, "");
    }
    return s_typing_on;
}

/* 大肥鱼说话：开第一条气泡，之后按节奏吐字；一页吐完自动开下一页 */
static void chat_say_stream(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    typing_flush();
    chat_think_end();
    mood_set("speaking");

    /* ★ 有界拷贝，不用 snprintf("%s")：源串长度编译期未知，且此处上限
     *   （PET_TEXT_MAX+32，见 evt_drain 的 clean）本来就比目标大，
     *   -Wformat-truncation 会直接判死（本工程 -Werror）。截断点回退到
     *   UTF-8 字符边界，别把最后一个汉字劈成半个（会渲染成乱码）。 */
    size_t tl = strlen(text);
    if (tl >= sizeof(s_typing_full)) {
        tl = sizeof(s_typing_full) - 1;
        while (tl > 0 && ((unsigned char)text[tl] & 0xC0) == 0x80) {
            tl--;
        }
    }
    memcpy(s_typing_full, text, tl);
    s_typing_full[tl] = '\0';
    s_page_start = 0;
    s_page_end = 0;
    s_typing_pos = 0;
    if (!typing_page_begin()) {
        s_typing_on = false;
        s_typing_bub = NULL;
        s_typing_lb = NULL;
    }
}

static void typing_tick(void)
{
    if (!s_typing_on || s_typing_lb == NULL) {
        return;
    }
    int plen = s_page_end - s_page_start;
    if (s_typing_pos >= plen) {
        /* 当前页已完整；还有后文就接着开下一页，否则这一轮结束 */
        lv_label_set_text(s_typing_lb, s_typing_page);
        int total = (int)strlen(s_typing_full);
        if (s_page_end < total) {
            s_page_start = s_page_end;
            if (typing_page_begin()) {
                chat_scroll_bottom();
                return;
            }
        }
        s_typing_on = false;
        s_typing_bub = NULL;
        s_typing_lb = NULL;
        mood_set("idle");
        return;
    }

    /* 长页一次多吐几个字：50 ms/字 对 200 字要 10 s，太磨人 */
    int remain = plen - s_typing_pos;
    int step = (remain > 300) ? 6 : (remain > 150) ? 4 : (remain > 60) ? 2 : 1;
    while (step-- > 0 && s_typing_pos < plen) {
        s_typing_pos = text_paging_utf8_next(s_typing_page, s_typing_pos);
    }

    /* 只把"本页已吐出的前缀"交给 label，不动 page 原文 */
    int vlen = s_typing_pos < plen ? s_typing_pos : plen;
    memcpy(s_typing_view, s_typing_page, vlen);
    s_typing_view[vlen] = '\0';
    lv_label_set_text(s_typing_lb, s_typing_view);
}

/* 系统提示（灰字居中小条） */
static void chat_sys(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    typing_flush();
    chat_add(MSG_SYS, text, false);
}

/* ============================================================
 *  图片卡 / 相机取景卡
 * ============================================================ */
/* 云端 emotion 名 → 中文心情词 + 舞台配色。
 * 表情载体从"删掉的那条鱼"挪到左列角色舞台：情绪名只改鲸鱼颜色，
 * 三态（待命/在想/说话）看 mood_vis，骨架不跟着情绪变。
 * 未知名字**不显示**，避免英文原样丢屏上。 */
static const char *mood_zh(const char *name)
{
    static const struct { const char *k, *v; uint32_t c; } M[] = {
        { "idle",      "待命", 0x94A3B8 },
        { "thinking",  "在想", 0x22D3EE },
        { "speaking",  "说话", 0x34D399 },
        { "happy",     "开心", 0x34D399 },
        { "excited",   "兴奋", 0x34D399 },
        { "love",      "喜欢", 0xF472B6 },
        { "shy",       "害羞", 0xF472B6 },
        { "surprised", "惊讶", 0x22D3EE },
        { "confused",  "疑惑", 0x22D3EE },
        { "sad",       "难过", 0x94A3B8 },
        { "cry",       "委屈", 0x94A3B8 },
        { "sleepy",    "困了", 0x94A3B8 },
        { "angry",     "生气", 0xF87171 },
        { "neutral",   "平静", 0x94A3B8 },
    };
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(M) / sizeof(M[0]); i++) {
        if (strcmp(M[i].k, name) == 0) {
            lv_color_t c = lv_color_hex(M[i].c);
            if (s_mood) {
                lv_obj_set_style_text_color(s_mood, c, 0);
            }
            if (s_char_body) {
                lv_obj_set_style_bg_color(s_char_body, c, 0);
            }
            if (s_char_belly) {
                lv_obj_set_style_bg_color(s_char_belly, c, 0);
            }
            if (s_char_tail_line) {
                lv_obj_set_style_line_color(s_char_tail_line, c, 0);
            }
            /* 三态：thinking→头顶点，speaking→喷气泡+张嘴，其余→待命。
             * 情绪名再多也只改颜色，不改骨架，避免每种情绪都要一套图。 */
            s_mood_vis = (strcmp(name, "thinking") == 0) ? 1
                       : (strcmp(name, "speaking") == 0) ? 2 : 0;
            return M[i].v;
        }
    }
    return NULL;
}

static void mood_set(const char *name)
{
    if (s_mood == NULL) {
        return;
    }
    const char *zh = mood_zh(name);
    if (zh == NULL) {
        return;
    }
    lv_label_set_text(s_mood, zh);
}

/* ---- 角色舞台（例程 home 的“脸”收成左列）---- */
/* 舞台柔光：两层低透明度圆叠出“聚光”感（LVGL 无径向渐变样式，用同心圆近似）。
 * 必须画在 s_stage 之前 ⇒ 躲在卡片后面，只在边缘露出一圈。 */
static void glow_build(lv_obj_t *parent)
{
    static const struct { int32_t sz, x, y; uint8_t opa; } G[] = {
        { 240, 0, 72, 14 },    /* 大圈 5.5%：铺一圈冷光 */
        { 160, 12, 112, 26 },  /* 小圈 10%：靠近鲸鱼，形成中心亮 */
    };
    for (size_t i = 0; i < sizeof(G) / sizeof(G[0]); i++) {
        lv_obj_t *g = lv_obj_create(parent);
        lv_obj_set_size(g, G[i].sz, G[i].sz);
        lv_obj_set_pos(g, G[i].x, G[i].y);
        lv_obj_set_style_radius(g, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(g, COL_CYAN, 0);
        lv_obj_set_style_bg_opa(g, (lv_opa_t)G[i].opa, 0);
        lv_obj_set_style_border_width(g, 0, 0);
        lv_obj_set_style_pad_all(g, 0, 0);
        lv_obj_set_scrollable(g, false);
        lv_obj_set_clickable(g, false);
    }
}

static void stage_build(lv_obj_t *parent)
{
    s_stage = lv_obj_create(parent);
    lv_obj_set_pos(s_stage, 0, STAGE_Y);
    lv_obj_set_size(s_stage, STAGE_W, STAGE_H);
    lv_obj_set_scrollable(s_stage, false);
    lv_obj_set_style_pad_all(s_stage, 0, 0);
    lv_obj_set_style_radius(s_stage, 18, 0);
    /* 卡片做成上亮下暗的竖向渐变，比一整块纯色更有体积 */
    lv_obj_set_style_bg_color(s_stage, COL_CARD, 0);
    lv_obj_set_style_bg_grad_color(s_stage, lv_color_hex(0x142A46), 0);
    lv_obj_set_style_bg_grad_dir(s_stage, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(s_stage, LV_OPA_60, 0);
    lv_obj_set_style_border_color(s_stage, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_stage, 1, 0);
    lv_obj_set_style_border_opa(s_stage, LV_OPA_60, 0);

    /* 顶部 2px 高光：给卡片一道“被打亮”的边 */
    lv_obj_t *top_hl = lv_obj_create(s_stage);
    lv_obj_set_size(top_hl, 156, 2);
    lv_obj_set_pos(top_hl, 16, 10);
    lv_obj_set_style_radius(top_hl, 1, 0);
    lv_obj_set_style_bg_color(top_hl, COL_CYAN, 0);
    lv_obj_set_style_bg_opa(top_hl, LV_OPA_30, 0);
    lv_obj_set_style_border_width(top_hl, 0, 0);
    lv_obj_set_scrollable(top_hl, false);
    lv_obj_set_clickable(top_hl, false);

    s_char = lv_obj_create(s_stage);
    lv_obj_set_size(s_char, STAGE_W, 168);
    lv_obj_set_pos(s_char, 0, 18);
    lv_obj_set_scrollable(s_char, false);
    lv_obj_set_style_bg_opa(s_char, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_char, 0, 0);
    lv_obj_set_style_pad_all(s_char, 0, 0);
    s_char_base_y = 18;

    /* 身体（椭圆）+ 腹部浅色 + 尾鳍（折线）+ 眼睛 + 嘴 + 腮红 */
    s_char_body = lv_obj_create(s_char);
    lv_obj_set_size(s_char_body, 112, 66);
    lv_obj_set_pos(s_char_body, 26, 50);
    lv_obj_set_style_radius(s_char_body, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_char_body, COL_CYAN, 0);
    lv_obj_set_style_bg_opa(s_char_body, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_char_body, 0, 0);

    s_char_belly = lv_obj_create(s_char);
    lv_obj_set_size(s_char_belly, 88, 28);
    lv_obj_set_pos(s_char_belly, 38, 78);
    lv_obj_set_style_radius(s_char_belly, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_char_belly, COL_CYAN, 0);
    lv_obj_set_style_bg_opa(s_char_belly, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_char_belly, 0, 0);

    s_tail_pts[0] = (lv_point_precise_t){ 142, 82 };
    s_tail_pts[1] = (lv_point_precise_t){ 172, 56 };
    s_tail_pts[2] = (lv_point_precise_t){ 172, 108 };
    s_tail_pts[3] = (lv_point_precise_t){ 142, 82 };
    s_char_tail_line = lv_line_create(s_char);
    lv_line_set_points(s_char_tail_line, s_tail_pts, 4);
    lv_obj_set_style_line_color(s_char_tail_line, COL_CYAN, 0);
    lv_obj_set_style_line_width(s_char_tail_line, 7, 0);
    lv_obj_set_style_line_rounded(s_char_tail_line, true, 0);

    s_char_eye = lv_obj_create(s_char);
    lv_obj_set_size(s_char_eye, 9, 9);
    lv_obj_set_pos(s_char_eye, 112, 68);
    lv_obj_set_style_radius(s_char_eye, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_char_eye, COL_DARK, 0);
    lv_obj_set_style_bg_opa(s_char_eye, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_char_eye, 0, 0);

    lv_obj_t *hl = lv_obj_create(s_char);
    lv_obj_set_size(hl, 3, 3);
    lv_obj_set_pos(hl, 115, 70);
    lv_obj_set_style_radius(hl, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(hl, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(hl, LV_OPA_80, 0);
    lv_obj_set_style_border_width(hl, 0, 0);

    s_char_mouth = lv_obj_create(s_char);
    lv_obj_set_size(s_char_mouth, 14, 6);
    lv_obj_set_pos(s_char_mouth, 104, 92);
    lv_obj_set_style_radius(s_char_mouth, 3, 0);
    lv_obj_set_style_bg_color(s_char_mouth, COL_DARK, 0);
    lv_obj_set_style_bg_opa(s_char_mouth, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_char_mouth, 0, 0);
    lv_obj_set_hidden(s_char_mouth, true);

    lv_obj_t *cheek = lv_obj_create(s_char);
    lv_obj_set_size(cheek, 14, 7);
    lv_obj_set_pos(cheek, 86, 88);
    lv_obj_set_style_radius(cheek, 4, 0);
    lv_obj_set_style_bg_color(cheek, lv_color_hex(0xF472B6), 0);
    lv_obj_set_style_bg_opa(cheek, LV_OPA_30, 0);
    lv_obj_set_style_border_width(cheek, 0, 0);

    /* 说话：头顶喷泡；思考：头顶三个点（同一片区域，互斥显示） */
    for (int i = 0; i < 3; i++) {
        s_spout[i] = lv_obj_create(s_char);
        lv_obj_set_style_radius(s_spout[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_spout[i], COL_CYAN, 0);
        lv_obj_set_style_bg_opa(s_spout[i], LV_OPA_60, 0);
        lv_obj_set_style_border_width(s_spout[i], 0, 0);
        lv_obj_set_hidden(s_spout[i], true);

        s_think_dot[i] = lv_obj_create(s_char);
        lv_obj_set_size(s_think_dot[i], 8, 8);
        lv_obj_set_pos(s_think_dot[i], 64 + i * 20, 30);
        lv_obj_set_style_radius(s_think_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_think_dot[i], COL_CYAN, 0);
        lv_obj_set_style_bg_opa(s_think_dot[i], LV_OPA_70, 0);
        lv_obj_set_style_border_width(s_think_dot[i], 0, 0);
        lv_obj_set_hidden(s_think_dot[i], true);
    }
    lv_obj_set_size(s_spout[0], 8, 8);
    lv_obj_set_pos(s_spout[0], 62, 26);
    lv_obj_set_size(s_spout[1], 11, 11);
    lv_obj_set_pos(s_spout[1], 80, 14);
    lv_obj_set_size(s_spout[2], 7, 7);
    lv_obj_set_pos(s_spout[2], 100, 22);

    /* 声波 5 根：贴在鲸鱼下方、心情词上方。
     * 只在聆听/在想/说话时出现，高度随 s_tick 起伏 —— 这就是“活人感”的承担者。 */
    for (int i = 0; i < 5; i++) {
        s_wave[i] = lv_obj_create(s_stage);
        lv_obj_set_size(s_wave[i], 4, 8);
        lv_obj_set_pos(s_wave[i], 74 + i * 10, 220);
        lv_obj_set_style_radius(s_wave[i], 2, 0);
        lv_obj_set_style_bg_color(s_wave[i], COL_CYAN, 0);
        lv_obj_set_style_bg_opa(s_wave[i], LV_OPA_60, 0);
        lv_obj_set_style_border_width(s_wave[i], 0, 0);
        lv_obj_set_scrollable(s_wave[i], false);
        lv_obj_set_clickable(s_wave[i], false);
        lv_obj_set_hidden(s_wave[i], true);
    }

    s_mood = lv_label_create(s_stage);
    lv_obj_set_width(s_mood, STAGE_W);
    lv_label_set_text_static(s_mood, "待命");
    lv_obj_set_style_text_align(s_mood, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_mood, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(s_mood, &lv_font_pet_ui_20, 0);
    lv_obj_align(s_mood, LV_ALIGN_BOTTOM_MID, 0, -8);

    s_mood_vis = 0;
}

/* 每 50 ms：呼吸上下浮动 + 三态切换（只动小区域，不整屏重画） */
static void stage_tick(void)
{
    if (s_char == NULL) {
        return;
    }
    static const int8_t k_breath[16] = { 0, 1, 2, 3, 3, 2, 1, 0, 0, -1, -2, -3, -3, -2, -1, 0 };
    int32_t dy = k_breath[(s_tick / 5) % 16];
    /* 关键帧之间不逐帧改 y，减小脏区；说话时节奏快一倍更有“在讲”的感觉 */
    if ((s_tick % 3) == 0 || s_mood_vis == 2) {
        lv_obj_set_y(s_char, s_char_base_y + dy);
    }

    bool talk = (s_mood_vis == 2);
    bool think = (s_mood_vis == 1);
    static const int16_t k_spout_y[3] = { 26, 14, 22 };
    if (s_char_mouth) {
        lv_obj_set_hidden(s_char_mouth, !talk);
    }
    for (int i = 0; i < 3; i++) {
        if (s_spout[i]) {
            bool on = talk && (((s_tick / 2) + i) % 3) != 2;
            lv_obj_set_hidden(s_spout[i], !on);
            if (on) {
                lv_obj_set_y(s_spout[i], k_spout_y[i] - (int32_t)((s_tick / 3 + i) % 4));
            }
        }
        if (s_think_dot[i]) {
            bool on = think && (((s_tick / 3) + i) % 4) < 3;
            lv_obj_set_hidden(s_think_dot[i], !on);
        }
    }

    /* 声波柱：聆听（3）> 说话（2）> 在想（1）> 待命（0，隐藏）。
     * 每 2 tick 调一次高度/位置，脏区只有 5×（4px×28px），不会拖垮刷屏。 */
    static uint8_t wm_last = 0;
    uint8_t wm = (s_hw_ptt_ui || s_touch_ptt_ui) ? 3 : talk ? 2 : think ? 1 : 0;
    if (wm != wm_last) {
        wm_last = wm;
        lv_color_t wc = (wm == 3) ? COL_RED : (wm == 2) ? COL_GREEN : COL_CYAN;
        for (int i = 0; i < 5; i++) {
            if (s_wave[i]) {
                lv_obj_set_style_bg_color(s_wave[i], wc, 0);
                lv_obj_set_hidden(s_wave[i], wm == 0);
            }
        }
    }
    if (wm != 0 && (s_tick % 2) == 0) {
        int32_t amp = (wm == 3) ? 4 : (wm == 2) ? 3 : 2;
        for (int i = 0; i < 5; i++) {
            if (s_wave[i] == NULL) {
                continue;
            }
            int32_t v = k_breath[(s_tick / 2 + i * 3) % 16];   /* -3..3 */
            int32_t h = 4 + (v + 3) * amp;                     /* 聆听 4..28 */
            if (h < 4) {
                h = 4;
            }
            lv_obj_set_height(s_wave[i], h);
            lv_obj_set_y(s_wave[i], 228 - h);
        }
    }
}

static void image_poll(void)
{
    if (s_img_ttl > 0 && --s_img_ttl == 0) {
        lv_obj_set_hidden(s_img_box, true);
        if (s_img_buf) {
            heap_caps_free(s_img_buf);
            s_img_buf = NULL;
        }
        return;
    }
    uint8_t *buf = NULL;
    int w = 0, h = 0, stride = 0;
    char cap[CLOUD_MEDIA_CAPTION_MAX];
    if (!cloud_media_service_take(&buf, &w, &h, &stride, cap, sizeof(cap))) {
        return;
    }
    if (s_img_buf) {
        heap_caps_free(s_img_buf);          /* 新图顶掉旧图 */
    }
    s_img_buf = buf;
    lv_memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.w = (uint32_t)w;
    s_img_dsc.header.h = (uint32_t)h;
    s_img_dsc.header.stride = (uint32_t)stride;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.data = buf;
    s_img_dsc.data_size = (uint32_t)stride * (uint32_t)h;
    lv_image_set_src(s_img, &s_img_dsc);
    lv_label_set_text(s_img_cap, cap[0] ? cap : "");
    lv_obj_set_hidden(s_img_box, false);
    lv_obj_move_foreground(s_img_box);
    s_img_ttl = 160;                        /* 8 s */
    ESP_LOGI(TAG, "image shown %dx%d (stride %d)", w, h, stride);
}

/* 相机实时取景：ai_camera 单槽 → 50 ms 轮询取走（连续换帧，
 * 静态照片卡 3 s 后消失）。 */
static void preview_poll(void)
{
    bool video = ai_camera_preview_video_get();
    if (s_pv_video_prev && !video) {
        s_pv_video_prev = false;
        s_pv_ttl = 0;
        lv_obj_set_hidden(s_pv_box, true);
        if (s_pv_show) {
            heap_caps_free(s_pv_show);
            s_pv_show = NULL;
        }
        return;
    }
    s_pv_video_prev = video;

    if (s_pv_ttl > 0) {
        if (--s_pv_ttl == 0) {
            lv_obj_set_hidden(s_pv_box, true);
            if (s_pv_show) {
                heap_caps_free(s_pv_show);
                s_pv_show = NULL;
            }
        }
    }

    uint8_t *buf = NULL;
    int w = 0, h = 0;
    if (!ai_camera_preview_take(&buf, &w, &h)) {
        return;
    }
    if (s_pv_show) {
        heap_caps_free(s_pv_show);
    }
    s_pv_show = buf;
    lv_memset(&s_pv_dsc, 0, sizeof(s_pv_dsc));
    s_pv_dsc.header.w = (uint32_t)w;
    s_pv_dsc.header.h = (uint32_t)h;
    s_pv_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_pv_dsc.data = buf;
    s_pv_dsc.data_size = (uint32_t)w * (uint32_t)h * 2u;
    lv_image_set_src(s_pv_img, &s_pv_dsc);
    lv_obj_set_hidden(s_pv_box, false);
    lv_obj_move_foreground(s_pv_box);
    s_pv_ttl = video ? 0 : 60;      /* 视频流：常显；静态帧：3 s */
    ESP_LOGI(TAG, "camera preview %dx%d (%s)", w, h, video ? "live" : "still");
}

/* ============================================================
 *  50 ms 定时器：唯一落笔点
 * ============================================================ */
static void evt_drain(void)
{
    pet_evt_msg_t m;
    /* ★★ 云端文本在进 LVGL 之前先过一遍 ui_binfont_text_fit()：
     *   bin 字表实测 11 段 / 32,955 字形（ui_binfont.h，§25）。**缺的是**
     *   Emoji、○●■▽★☆♪♫♥♡、→←、变体选择符 U+FE0F 等符号；
     *   中文 / 假名 / 韩文 / “”‘’——… ·×÷° 都**有字形，原样保留**
     *   （§22.5 曾按"只有四段"的错误前提把它们降级成 ASCII，§25 已撤回）。
     *   表外码点原样丢给 lv_label 会表现为"句子里凭空少几个字"，
     *   所以命中映射表的换成等价 ASCII 颜文字，其余丢弃。
     *   +32 B 余量：替换串可能比原码点长（✅ → "[OK]"）。
     *   只在 LVGL 线程用，栈上一次性 632 B（任务栈 9728，实测 hwm 富余）。 */
    char clean[PET_TEXT_MAX + 32];

    while (s_evt_q && xQueueReceive(s_evt_q, &m, 0) == pdPASS) {
        const char *txt = m.text;
        if (txt != NULL) {
            ui_binfont_text_fit(m.text, clean, sizeof(clean));
            txt = clean;
        }
        switch ((xiaozhi_evt_id_t)m.id) {
        case XZ_EVT_TEXT:
            if (m.role == 0) {
                /* 语音识别结果（云端回吐的"你说的"）——右侧我的气泡 */
                chat_think_end();
                chat_add(MSG_ME, txt, false);
            } else {
                /* 大肥鱼的回答：逐字吐，观感是流式 */
                chat_say_stream(txt);
            }
            break;
        case XZ_EVT_EMOJI:
            /* 表情落到左列角色舞台：改鲸鱼配色 + 心情词，再切三态。
             * ★ 云端在“最后一句入队”时就发 idle，但音频往往还在播 ——
             *   出声期间忽略 idle，别让鲸鱼提前闭嘴；TTS stop 会统一收尾。 */
            ESP_LOGD(TAG, "emotion: %s", m.text ? m.text : "");
            if (m.text && strcmp(m.text, "idle") == 0 && s_tts_playing) {
                break;
            }
            mood_set(m.text);
            break;
        case XZ_EVT_TTS_STATE:
            /* role=1 start / role=0 stop：云端这轮是否在出声。
             * ★ 状态胶囊和声波靠它区分“在线”与“说话中”，不只靠气泡文字。 */
            if (m.role == 1) {
                s_tts_playing = true;
                chat_think_end();
                if (!s_typing_on) {
                    mood_set("speaking");
                }
            } else {
                s_tts_playing = false;
                if (!s_typing_on) {
                    mood_set("idle");
                }
            }
            break;
        case XZ_EVT_ERROR:
            if (txt && txt[0]) {
                /* ★ 错误必须进对话流：只写后台日志的话，用户看到的就是"按了没反应" */
                chat_think_end();
                chat_sys(txt);
            }
            break;
        case XZ_EVT_LINK:
            /* 链路事件不占对话流（顶栏状态已经表达），只留串口 */
            ESP_LOGI(TAG, "link: %s", m.text ? m.text : "");
            break;
        default:
            break;
        }
        if (m.text) {
            free(m.text);
        }
    }
}

static void key_req_drain(void)
{
    if (s_set_req) {
        s_set_req = false;
        if (!s_visible) {
            /* ★★ SET 只负责"打开桌宠面板"，**不建会话**。
             *
             * 会话 = 借 codec + 起 recorder + 占内存，本身不计费，但它是一切
             * 上行的前提：一旦会话在，任何自动逻辑都可能把语音送上去（ASR /
             * LLM / TTS 三项都按量计费）。所以把会话推迟到**按住录音键**那一刻
             * 才建 —— 用户没开口，云端一个字节都收不到（S9 token 纪律）。 */
            overlay_open(OVERLAY_PET);
            ESP_LOGI(TAG, "SET: panel open (session lazy - waiting for PTT)");
        } else {
            /* 再按 = 收起面板；会话由 pet_overlay_hide() 统一收（codec 归还） */
            overlay_close(OVERLAY_PET);
        }
    }
    if (s_open_req) {
        s_open_req = false;
        if (!s_visible) {
            overlay_open(OVERLAY_PET);
        }
    }
    if (s_kb_req) {
        s_kb_req = false;
        lv_obj_move_foreground(s_kb_root);
        lv_obj_set_hidden(s_kb_root, false);
        lv_textarea_set_text(s_kb_ta, "");
        lv_keyboard_set_textarea(s_kb, s_kb_ta);
        /* 上一次可能停在"拼音打了一半"的状态：候选条残留旧字，先收起。
           （IME 内部的输入缓存只有入口 Enter 才会清，残留最多是选字时多删几个字符，无副作用） */
        if (s_ime) {
            lv_obj_set_hidden(lv_ime_pinyin_get_cand_panel(s_ime), true);
        }
    }
    if (s_local_say[0]) {
        char tmp[PET_LINE_MAX];
        snprintf(tmp, sizeof(tmp), "%s", s_local_say);
        s_local_say[0] = '\0';
        chat_add(MSG_AI, tmp, false);
        if (!s_visible) {
            overlay_open(OVERLAY_PET);
        }
    }
    /* 懒会话就绪后补发暂存的文字（命令 chip / 键盘输入，见 submit_text） */
    if (s_pending_text[0] && xiaozhi_service_get_state() == XZ_STATE_CHATTING) {
        if (xiaozhi_service_send_text(s_pending_text) != ESP_OK) {
            chat_think_end();
            chat_sys("发送失败，请再说一次。");
        }
        ESP_LOGI(TAG, "pending text sent: %.48s", s_pending_text);
        s_pending_text[0] = '\0';
    }
    /* 按住录音键（硬件 MODE 或屏幕按钮）但会话还没就绪：CHATTING 后补一票。
     * ★ 这一支同时覆盖 PREPARING 窗口（start 后约 0.5 s）：用户在窗口内
     *   按下时两个入口都只置 pending，由这里补发 —— 否则"第一次按没反应"。 */
    if (s_hw_ptt_pending && xiaozhi_service_get_state() == XZ_STATE_CHATTING) {
        s_hw_ptt_pending = false;
        if (xiaozhi_service_ptt_start() == ESP_OK) {
            if (s_ptt_pending_touch) {
                s_ptt_pending_touch = false;
                s_touch_ptt_ui = true;
            } else {
                s_hw_ptt_ui = true;
            }
        } else {
            s_ptt_pending_touch = false;
        }
    }
}

static void pet_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_tick++;

    /* 键盘层是全屏不透明的：它盖住的东西再怎么动用户也看不见。
     * 但 esp_lvgl_port 的 RGB **direct 模式每刷一帧都要把整屏 800x480（768 KB）
     * 搬一次**（esp_lvgl_port_disp.c 的 flush：`lv_disp_flush_is_last()` 为真时
     * 直接 `esp_lcd_panel_draw_bitmap(0, 0, H, V)` 并等 VSYNC），而打字机动画
     * 50 ms 吐一次字 ⇒ 每秒 20 次全屏搬运。再叠上点按键产生的刷新，PSRAM 带宽
     * 与 LVGL 线程都会被吃掉：用户看到的就是"打字时偶尔点不动 + 屏闪"。
     * ⇒ 键盘打开期间跳过这些**看不见的**动画，收起时一次性补齐（kb_close_ui）。 */
    bool kb_open = (s_kb_root != NULL) && !lv_obj_is_hidden(s_kb_root);

#if PET_LAG_PROBE
    /* 诊断：正常情况下这个 50 ms 定时器间隔 ≈50 ms；>150 ms 说明 LVGL 线程被
     * 长任务占住（全屏搬运等 VSYNC、音频/TTS 高优先级任务抢占、I2C 触摸读被锁），
     * 触摸采样跟着变稀 ⇒ "点了没反应"。3 s 最多打一条；定位后把宏改 0。 */
    uint32_t now_us = (uint32_t)esp_timer_get_time();
    if (s_lag_us != 0) {
        uint32_t gap_ms = (now_us - s_lag_us) / 1000;
        if (gap_ms > 150 && (now_us - s_lag_log_us) > 3000000) {
            s_lag_log_us = now_us;
            ESP_LOGW(TAG, "lvgl lag %ums (kb=%d)", (unsigned)gap_ms, (int)kb_open);
        }
    }
    s_lag_us = now_us;
#endif

    evt_drain();
    key_req_drain();
    image_poll();
    preview_poll();
    if (!kb_open) {
        typing_tick();
        chat_think_tick();
        if (s_visible) {
            stage_tick();   /* 面板收起时在屏外，别做无意义的脏区 */
        }
    }

    /* 思考占位超时兜底：云端 30 s 没有任何回包（断链 / ASR 空 / 队列丢）时，
     * 别让"正在想"永远挂着 —— 那看起来就是"死机"。 */
    if (s_think_bub != NULL && (s_tick - s_think_tick) > 600) {
        chat_think_end();
        chat_sys("没收到回复，请再说一次。");
    }

    /* PTT 视觉：屏幕按钮 OR 硬件 MODE 键。
     * ★ 这里**不能**再拼 LV_SYMBOL_AUDIO：bin 字体没有 FontAwesome 私用区字形，
     *   图标会和中文同框 ⇒ 按钮里出现"方框"。 */
    bool ptt_vis = (s_hw_ptt_ui || s_touch_ptt_ui);
    if (ptt_vis != s_prev_ptt_vis) {
        if (ptt_vis) {
            lv_label_set_text_static(s_ptt_lb, "正在听，松手发送");
            lv_obj_set_style_bg_color(s_ptt_btn, COL_RED, 0);
        } else {
            lv_label_set_text_static(s_ptt_lb, "按住说话");
            lv_obj_set_style_bg_color(s_ptt_btn, COL_CYAN, 0);
            /* 松手 = 已上送，等 ASR/LLM（8~18 s）。挂个占位，别让用户干瞪眼。
             * ★ 放在边沿统一处理，硬件 MODE 与屏幕按钮两条路都覆盖。 */
            chat_think_begin();
        }
        s_prev_ptt_vis = ptt_vis;
    }

    /* 状态行（20px 小字 + 呼吸点）：把云端状态机 / TTS / 链路 / 本地 PTT 合成一个
     * 用户看得懂的词。优先级：聆听 > 说话 > 在想 > 在线 > 启动/休眠 > 待命/离线。
     * ★ 只在文字变化时落笔（s_status_txt 缓存），避免每 50ms 重排顶栏。 */
    xiaozhi_state_t st = xiaozhi_service_get_state();
    bool chatting = (st == XZ_STATE_CHATTING);
    bool listen = (s_hw_ptt_ui || s_touch_ptt_ui);
    bool speak = (s_tts_playing || s_mood_vis == 2);
    bool think = (s_think_bub != NULL || s_mood_vis == 1);
    if (!kb_open && ((s_tick % 5) == 0)) {
        const char *txt;
        lv_color_t col;
        bool live = false;
        if (listen) {
            txt = "聆听中"; col = COL_RED; live = true;
        } else if (speak) {
            txt = "说话中"; col = COL_GREEN; live = true;
        } else if (think) {
            txt = "在想"; col = COL_CYAN; live = true;
        } else if (chatting) {
            if (xiaozhi_service_link_up()) {
                txt = "在线"; col = COL_GREEN;
            } else {
                txt = "连接中"; col = COL_CYAN; live = true;
            }
        } else if (st == XZ_STATE_PREPARING) {
            txt = "启动中"; col = COL_SUBTEXT; live = true;
        } else if (st == XZ_STATE_RELEASING) {
            txt = "准备休眠"; col = COL_SUBTEXT;
        } else {
            txt = xiaozhi_service_link_up() ? "待命" : "离线";
            col = xiaozhi_service_link_up() ? COL_CYAN : COL_RED;
        }
        if (strcmp(s_status_txt, txt) != 0) {
            size_t n = strlen(txt);
            if (n >= sizeof(s_status_txt)) {
                n = sizeof(s_status_txt) - 1;
            }
            memcpy(s_status_txt, txt, n);
            s_status_txt[n] = '\0';
            lv_label_set_text(s_status, txt);
            lv_obj_set_style_text_color(s_status, col, 0);
            if (s_live_dot) {
                lv_obj_set_style_bg_color(s_live_dot, col, 0);
            }
            if (s_status_pill) {
                lv_obj_set_style_border_color(s_status_pill, col, 0);
            }
        }
        /* 呼吸点：活跃态 110..230 起伏，静止态 70；比整块动画便宜得多 */
        if (s_live_dot) {
            int32_t p = (int32_t)((s_tick / 2) % 16);
            int32_t d = (p < 8) ? p : 15 - p;          /* 0..7..0 */
            lv_opa_t opa = live ? (lv_opa_t)(110 + d * 15) : LV_OPA_70;
            lv_obj_set_style_bg_opa(s_live_dot, opa, 0);
        }
        s_prev_chatting = chatting;
    }
}

/* ============================================================
 *  交互回调
 * ============================================================ */

/* 文字发送统一入口（命令 chip 与键盘共用）。
 *
 * ★ 懒会话：SET 不再建会话，所以用户直接点命令词/打字时会话可能是 IDLE。
 *   这里是**用户主动发起**（不是后台自动），符合"用户动作才花钱"的纪律：
 *   就地建会话，把文字挂 pending，CHATTING 后由 drain 补发。
 * ★ 只在 LVGL 线程调用（两个回调与 50ms 定时器同线程）⇒ s_pending_text 无需锁。 */
static void submit_text(const char *txt)
{
    if (txt == NULL || txt[0] == '\0') {
        return;
    }
    if (xiaozhi_service_get_state() == XZ_STATE_CHATTING &&
        xiaozhi_service_send_text(txt) == ESP_OK) {
        chat_add(MSG_ME, txt, false);
        chat_think_begin();
        return;
    }
    snprintf(s_pending_text, sizeof(s_pending_text), "%s", txt);
    chat_add(MSG_ME, txt, false);
    chat_think_begin();
    if (xiaozhi_service_get_state() == XZ_STATE_IDLE &&
        xiaozhi_service_start() != ESP_OK) {
        s_pending_text[0] = '\0';
        chat_think_end();
        chat_sys("麦克风被占用，稍后再试。");
    }
}

static void chip_cb(lv_event_t *e)
{
    /* ★ user_data 存的是**索引**（事件注册时固定），文字现取固件表 ——
     *   与 F41-A 同族纪律：不要把指针塞进 user_data。 */
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    submit_text(ai_action_tool_label(idx));
}

static void ptt_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        xiaozhi_state_t st = xiaozhi_service_get_state();
        if (st != XZ_STATE_CHATTING) {
            /* 会话没就绪（IDLE / PREPARING）：挂 pending，就绪后由 drain 补发。
             * ★ token 纪律：IDLE 时**按录音键**才是第一次建会话（SET 只开面板）。 */
            if (st == XZ_STATE_IDLE) {
                if (xiaozhi_service_start() != ESP_OK) {
                    chat_sys("麦克风被占用，稍后再试。");
                    return;
                }
            }
            s_hw_ptt_pending = true;
            s_ptt_pending_touch = true;
            return;
        }
        if (xiaozhi_service_ptt_start() != ESP_OK) {
            s_touch_ptt_ui = false;
            return;
        }
        s_touch_ptt_ui = true;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        /* 松手必须清 pending：否则会话刚就绪就凭空开录（白占麦） */
        s_hw_ptt_pending = false;
        s_ptt_pending_touch = false;
        if (s_touch_ptt_ui) {
            xiaozhi_service_ptt_stop();
            s_touch_ptt_ui = false;
        }
    }
}

/* 收起键盘层。
 * ★ 键盘打开期间打字机动画被跳过（pet_timer_cb 的 kb_open 分支），这里必须
 *   把攒下的整句一次吐完，否则一关键盘又要当着用户面慢慢吐一遍。 */
static void kb_close_ui(void)
{
    lv_obj_set_hidden(s_kb_root, true);
    typing_flush();
}

static void kb_ready_cb(lv_event_t *e)
{
    (void)e;
    const char *txt = lv_textarea_get_text(s_kb_ta);
    if (txt && txt[0]) {
        submit_text(txt);
    }
    kb_close_ui();
}

static void kb_cancel_cb(lv_event_t *e)
{
    (void)e;
    kb_close_ui();
}

static void kb_btn_cb(lv_event_t *e)
{
    (void)e;
    s_kb_req = true;
}

static void clear_btn_cb(lv_event_t *e)
{
    (void)e;
    chat_clear();
    chat_sys("已清屏。按住说话，松手发送。");
}

static void close_btn_cb(lv_event_t *e)
{
    (void)e;
    overlay_close(OVERLAY_PET);
}

/* ============================================================
 *  动画骨架
 * ============================================================ */
static void anim_y_cb(void *obj, int32_t v)
{
    lv_obj_set_y(obj, v);
}

static void pet_animate_to(int32_t target_y)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_win);
    lv_anim_set_values(&a, lv_obj_get_y(s_win), target_y);
    lv_anim_set_time(&a, PET_SLIDE_MS);
    lv_anim_set_exec_cb(&a, anim_y_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    /* 滑入/滑出同时淡入淡出：只滑不淡会很“硬”，两段叠起来才有完成度。
     * 显示 = 0→255；收起 = 当前→0（时长略短，别拖住 SET 的响应感）。 */
    lv_anim_t o;
    lv_anim_init(&o);
    lv_anim_set_var(&o, s_win);
    if (target_y == 0) {
        lv_obj_set_style_opa(s_win, LV_OPA_TRANSP, 0);
        lv_anim_set_values(&o, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_time(&o, PET_SLIDE_MS);
    } else {
        lv_anim_set_values(&o, lv_obj_get_style_opa(s_win, LV_PART_MAIN), LV_OPA_TRANSP);
        lv_anim_set_time(&o, 260);
    }
    lv_anim_set_exec_cb(&o, anim_opa_cb);
    lv_anim_set_path_cb(&o, lv_anim_path_ease_out);
    lv_anim_start(&o);
}

/* ============================================================
 *  构建
 * ============================================================ */
static lv_obj_t *mk_btn(lv_obj_t *parent, int w, int h, lv_color_t bg, bool filled)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, bg, 0);
    if (filled) {
        lv_obj_set_style_border_width(b, 0, 0);
    } else {
        lv_obj_set_style_border_color(b, COL_BORDER, 0);
        lv_obj_set_style_border_width(b, 1, 0);
    }
    return b;
}

/* chips 的文字来自固件自己的动作表（唯一真相） */
static void chips_build(lv_obj_t *parent)
{
    int n = ai_action_tool_count();
    if (n > PET_CHIPS) {
        n = PET_CHIPS;
    }
    int32_t cw = (n > 0) ? (PET_W - (n - 1) * 8) / n : PET_W;

    for (int i = 0; i < PET_CHIPS; i++) {
        const char *lb = (i < n) ? ai_action_tool_label(i) : NULL;

        s_chip[i] = mk_btn(parent, cw, CHIP_H, COL_CARD, false);
        lv_obj_set_style_bg_opa(s_chip[i], LV_OPA_60, 0);
        lv_obj_set_style_border_opa(s_chip[i], LV_OPA_50, 0);
        lv_obj_set_pos(s_chip[i], i * (cw + 8), CHIP_Y);
        lv_obj_set_style_pad_all(s_chip[i], 0, 0);
        lv_obj_add_event_cb(s_chip[i], chip_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        s_chip_lb[i] = lv_label_create(s_chip[i]);
        lv_label_set_text(s_chip_lb[i], lb ? lb : "");
        lv_obj_set_width(s_chip_lb[i], LV_PCT(100));
        /* 超宽循环滚动：宁可滚一下，也不要把 4 个中文字裁掉半个 */
        lv_label_set_long_mode(s_chip_lb[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(s_chip_lb[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(s_chip_lb[i], COL_TEXT, 0);
        lv_obj_set_style_text_font(s_chip_lb[i], pet_font(), 0);
        lv_obj_center(s_chip_lb[i]);
        if (!lb) {
            lv_obj_set_hidden(s_chip[i], true);
        }
    }
    ESP_LOGI(TAG, "chips: %d from firmware TOOLS[]", n);
}

void pet_overlay_init(void)
{
    s_font_cjk = ui_binfont_get();

    lv_obj_t *top = lv_layer_top();
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollable(top, false);

    s_win = lv_obj_create(top);
    lv_obj_set_size(s_win, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_pos(s_win, 0, BOARD_LCD_V_RES);
    lv_obj_set_scrollable(s_win, false);
    /* 底：上冷蓝下深海的竖向渐变，比一整块 COL_BG 更有纵深 */
    lv_obj_set_style_bg_color(s_win, lv_color_hex(0x11294B), 0);
    lv_obj_set_style_bg_grad_color(s_win, lv_color_hex(0x07101F), 0);
    lv_obj_set_style_bg_grad_dir(s_win, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_border_width(s_win, 0, 0);
    lv_obj_set_style_radius(s_win, 0, 0);
    lv_obj_set_style_pad_all(s_win, 12, 0);

    /* 舞台背后的两圈柔光（先建 ⇒ 在卡片下面） */
    glow_build(s_win);

    /* ---- 顶栏：强调条 + 标题 + 状态胶囊 + 关闭 ---- */
    lv_obj_t *accent = lv_obj_create(s_win);
    lv_obj_set_size(accent, 4, 32);
    lv_obj_set_pos(accent, 0, 12);
    lv_obj_set_style_bg_color(accent, COL_CYAN, 0);
    lv_obj_set_style_bg_opa(accent, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(accent, 2, 0);
    lv_obj_set_style_border_width(accent, 0, 0);
    lv_obj_set_scrollable(accent, false);

    lv_obj_t *title = lv_label_create(s_win);
    lv_label_set_text_static(title, "大肥鱼");
    lv_obj_set_style_text_color(title, COL_CYAN, 0);
    lv_obj_set_style_text_font(title, &lv_font_pet_title_40, 0);
    lv_obj_set_pos(title, 14, 2);

    /* 标题旁的小字：全 ASCII，用 Montserrat 14；给 40px 中文标题做层级陪衬 */
    lv_obj_t *kicker = lv_label_create(s_win);
    lv_label_set_text_static(kicker, "DESKTOP PET");
    lv_obj_set_style_text_color(kicker, COL_SUBTEXT, 0);
    lv_obj_set_style_text_opa(kicker, LV_OPA_70, 0);
    lv_obj_set_style_text_font(kicker, UI_FONT, 0);
    lv_obj_set_style_text_letter_space(kicker, 1, 0);
    lv_obj_set_pos(kicker, 146, 22);

    /* 状态胶囊：呼吸点 + 20px 状态字（“云端状态反馈”的落点） */
    s_status_pill = lv_obj_create(s_win);
    lv_obj_set_size(s_status_pill, 114, 34);
    lv_obj_align(s_status_pill, LV_ALIGN_TOP_RIGHT, -72, 11);
    lv_obj_set_style_radius(s_status_pill, 17, 0);
    lv_obj_set_style_bg_color(s_status_pill, COL_CARD, 0);
    lv_obj_set_style_bg_opa(s_status_pill, LV_OPA_40, 0);
    lv_obj_set_style_border_color(s_status_pill, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_status_pill, 1, 0);
    lv_obj_set_style_border_opa(s_status_pill, LV_OPA_40, 0);
    lv_obj_set_style_pad_all(s_status_pill, 0, 0);
    lv_obj_set_scrollable(s_status_pill, false);
    lv_obj_set_clickable(s_status_pill, false);

    s_live_dot = lv_obj_create(s_status_pill);
    lv_obj_set_size(s_live_dot, 8, 8);
    lv_obj_set_pos(s_live_dot, 12, 13);
    lv_obj_set_style_radius(s_live_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_live_dot, COL_GREEN, 0);
    lv_obj_set_style_bg_opa(s_live_dot, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_live_dot, 0, 0);
    lv_obj_set_scrollable(s_live_dot, false);
    lv_obj_set_clickable(s_live_dot, false);

    s_status = lv_label_create(s_status_pill);
    lv_label_set_text_static(s_status, "离线");
    lv_obj_set_style_text_color(s_status, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(s_status, &lv_font_pet_ui_20, 0);
    lv_obj_set_pos(s_status, 26, 7);

    lv_obj_t *xbtn = mk_btn(s_win, 58, 34, COL_CARD, false);
    lv_obj_align(xbtn, LV_ALIGN_TOP_RIGHT, 0, 11);
    lv_obj_set_style_radius(xbtn, 10, 0);
    lv_obj_add_event_cb(xbtn, close_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *xlb = lv_label_create(xbtn);
    lv_label_set_text_static(xlb, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_color(xlb, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(xlb, UI_FONT, 0);
    lv_obj_center(xlb);

    /* 顶栏分隔线：视觉上把"对话"和"标题"分开，比描边整屏更轻 */
    lv_obj_t *sep = lv_obj_create(s_win);
    lv_obj_set_size(sep, PET_W, 1);
    lv_obj_set_pos(sep, 0, TOPBAR_H);
    lv_obj_set_style_bg_color(sep, COL_BORDER, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_60, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_set_scrollable(sep, false);

    /* ---- 角色舞台（左列）：鲸鱼 + 心情词，例程 home 的“脸” ---- */
    stage_build(s_win);

    /* ---- 对话流（右列、透明底：气泡自己带底，容器别再套一层）---- */
    s_chat = lv_obj_create(s_win);
    lv_obj_set_pos(s_chat, CHAT_X, CHAT_Y);
    lv_obj_set_size(s_chat, CHAT_W, CHAT_H);
    lv_obj_set_style_bg_opa(s_chat, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_chat, 0, 0);
    lv_obj_set_style_pad_all(s_chat, 0, 0);
    lv_obj_set_scroll_dir(s_chat, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_chat, LV_SCROLLBAR_MODE_AUTO);
    /* ★ 不设 flex/align：气泡的 x/y 全由 chat_add() 算好 */

    /* 命令词 chips：文字来自固件 TOOLS[]（加动作只改固件） */
    chips_build(s_win);

    /* ---- 底部按钮行：按住说话（宽） + 打字 + 清屏 ---- */
    s_ptt_btn = mk_btn(s_win, 490, BAR_H, COL_CYAN, true);
    lv_obj_set_pos(s_ptt_btn, 0, BAR_Y);
    lv_obj_add_event_cb(s_ptt_btn, ptt_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_ptt_btn, ptt_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_ptt_btn, ptt_cb, LV_EVENT_PRESS_LOST, NULL);

    s_ptt_lb = lv_label_create(s_ptt_btn);
    lv_label_set_text_static(s_ptt_lb, "按住说话");
    lv_obj_set_style_text_color(s_ptt_lb, COL_DARK, 0);
    lv_obj_set_style_text_font(s_ptt_lb, pet_font(), 0);
    lv_obj_center(s_ptt_lb);

    s_kb_btn = mk_btn(s_win, 150, BAR_H, COL_CARD, false);
    lv_obj_set_style_bg_opa(s_kb_btn, LV_OPA_60, 0);
    lv_obj_set_pos(s_kb_btn, 498, BAR_Y);
    lv_obj_add_event_cb(s_kb_btn, kb_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *klb = lv_label_create(s_kb_btn);
    lv_label_set_text_static(klb, "打字");
    lv_obj_set_style_text_color(klb, COL_TEXT, 0);
    lv_obj_set_style_text_font(klb, pet_font(), 0);
    lv_obj_center(klb);

    s_clr_btn = mk_btn(s_win, 120, BAR_H, COL_CARD, false);
    lv_obj_set_style_bg_opa(s_clr_btn, LV_OPA_60, 0);
    lv_obj_set_pos(s_clr_btn, 656, BAR_Y);
    lv_obj_add_event_cb(s_clr_btn, clear_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clb = lv_label_create(s_clr_btn);
    lv_label_set_text_static(clb, "清屏");
    lv_obj_set_style_text_color(clb, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(clb, pet_font(), 0);
    lv_obj_center(clb);

    /* 图片卡（最后创建 = 最上层；浮在对话流之上，8 s 自动消失） */
    s_img_box = lv_obj_create(s_win);
    lv_obj_set_size(s_img_box, 300, 236);
    lv_obj_set_pos(s_img_box, CHAT_X + CHAT_W - 304, CHAT_Y + 4);
    lv_obj_set_style_bg_color(s_img_box, COL_DARK, 0);
    lv_obj_set_style_border_color(s_img_box, COL_CYAN, 0);
    lv_obj_set_style_border_width(s_img_box, 1, 0);
    lv_obj_set_style_radius(s_img_box, 10, 0);
    lv_obj_set_style_pad_all(s_img_box, 4, 0);
    lv_obj_set_scrollable(s_img_box, false);
    lv_obj_set_hidden(s_img_box, true);

    s_img = lv_image_create(s_img_box);
    lv_obj_set_size(s_img, 288, 200);
    lv_image_set_inner_align(s_img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_align(s_img, LV_ALIGN_TOP_MID, 0, 0);

    s_img_cap = lv_label_create(s_img_box);
    lv_label_set_text_static(s_img_cap, "");
    lv_obj_set_width(s_img_cap, 284);
    lv_label_set_long_mode(s_img_cap, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(s_img_cap, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(s_img_cap, pet_font(), 0);
    lv_obj_align(s_img_cap, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* 相机取景卡（打卡 / 拍照期间显示；与图片卡同区域，后创建者在上） */
    s_pv_box = lv_obj_create(s_win);
    lv_obj_set_size(s_pv_box, 216, 126);
    lv_obj_set_pos(s_pv_box, CHAT_X + CHAT_W - 220, CHAT_Y + 4);
    lv_obj_set_style_bg_color(s_pv_box, COL_DARK, 0);
    lv_obj_set_style_border_color(s_pv_box, COL_CYAN, 0);
    lv_obj_set_style_border_width(s_pv_box, 1, 0);
    lv_obj_set_style_radius(s_pv_box, 8, 0);
    lv_obj_set_style_pad_all(s_pv_box, 3, 0);
    lv_obj_set_scrollable(s_pv_box, false);
    lv_obj_set_hidden(s_pv_box, true);

    s_pv_img = lv_image_create(s_pv_box);
    lv_obj_set_size(s_pv_img, 208, 118);
    lv_image_set_inner_align(s_pv_img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_center(s_pv_img);

    /* ---- 键盘层（默认隐藏；覆盖全屏避免和气泡抢触摸）---- */
    s_kb_root = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_kb_root, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_pos(s_kb_root, 0, 0);
    lv_obj_set_style_bg_color(s_kb_root, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_kb_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_kb_root, 0, 0);
    lv_obj_set_style_pad_all(s_kb_root, 12, 0);
    /* ★ 键盘层必须**不可滚动**：标题为视觉居中放在 y=-6（52 行高 > 48 工具行），
     *   内容会比容器高 6 px ⇒ lv_obj_create 默认带的 LV_OBJ_FLAG_SCROLLABLE 会把
     *   手指在按键上的轻微拖动判成"滚动"：整层上下窜几像素（看着像频闪），
     *   同时按键的 CLICKED 被滚动取消（"偶尔点了没反应"）。 */
    lv_obj_set_scrollable(s_kb_root, false);
    lv_obj_set_scrollbar_mode(s_kb_root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_hidden(s_kb_root, true);

    /* ---- 顶部工具行：标题在左，「取消 / 发送」在右，同一行 ----
     * ★ 旧版标题 y=0、输入框 y=34，而 bin 字体 line_height()=52 ⇒ 标题框（52 高）
     *   直接压到输入框上沿，看起来"几样东西粘在一起"（用户反馈）。
     *   现在改成明确的三段式（坐标相对 pad 12 后的内容区，共 776x456）：
     *     工具行 0..48 → 输入框 56..120 → 提示 124..176
     *     → 候选条 190..238 → 键盘 246..456
     *   每一段都留 >=8 px 的呼吸位，任何字号（含 52 行高）都不会互相压。 */
    lv_obj_t *kbtitle = lv_label_create(s_kb_root);
    lv_label_set_text_static(kbtitle, "文字输入");
    lv_obj_set_style_text_color(kbtitle, COL_TEXT, 0);
    lv_obj_set_style_text_font(kbtitle, pet_font(), 0);
    /* 52 行高 > 48 工具行：上移 6 px，让 28 px 字形在行内视觉居中 */
    lv_obj_align(kbtitle, LV_ALIGN_TOP_LEFT, 2, -6);

    lv_obj_t *ok = mk_btn(s_kb_root, 96, 44, COL_GREEN, true);
    lv_obj_align(ok, LV_ALIGN_TOP_RIGHT, -104, 2);
    lv_obj_add_event_cb(ok, kb_ready_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *okl = lv_label_create(ok);
    lv_label_set_text_static(okl, "发送");
    lv_obj_set_style_text_color(okl, COL_DARK, 0);
    lv_obj_set_style_text_font(okl, pet_font(), 0);
    lv_obj_center(okl);

    lv_obj_t *cancel = mk_btn(s_kb_root, 96, 44, COL_CARD, false);
    lv_obj_align(cancel, LV_ALIGN_TOP_RIGHT, 0, 2);
    lv_obj_add_event_cb(cancel, kb_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clbl = lv_label_create(cancel);
    lv_label_set_text_static(clbl, "取消");
    lv_obj_set_style_text_color(clbl, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(clbl, pet_font(), 0);
    lv_obj_center(clbl);

    /* ---- 输入框：整宽 + 深色卡片风（默认浅色主题是白底黑字，在深蓝上像膏药）---- */
    s_kb_ta = lv_textarea_create(s_kb_root);
    lv_obj_set_size(s_kb_ta, 776, 64);
    lv_obj_align(s_kb_ta, LV_ALIGN_TOP_MID, 0, 56);
    lv_textarea_set_one_line(s_kb_ta, true);
    lv_textarea_set_max_length(s_kb_ta, 120);
    /* ★ 占位符必须全 ASCII：字体在 binfont 缺失时会回退 cn_20（小字表），
     *   中文占位符可能出方框；ASCII 在任何一档都有。 */
    lv_textarea_set_placeholder_text(s_kb_ta, "Type here ...");
    /* 输入框要能显示中文 ⇒ 用全 CJK 的 pet_font()，不能用 UI_FONT_BIG（montserrat）。 */
    lv_obj_set_style_text_font(s_kb_ta, pet_font(), 0);
    lv_obj_set_style_bg_color(s_kb_ta, COL_CARD, 0);
    lv_obj_set_style_bg_opa(s_kb_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_kb_ta, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_kb_ta, 1, 0);
    lv_obj_set_style_radius(s_kb_ta, 14, 0);
    lv_obj_set_style_pad_left(s_kb_ta, 14, 0);
    lv_obj_set_style_pad_right(s_kb_ta, 14, 0);
    lv_obj_set_style_pad_top(s_kb_ta, 6, 0);
    lv_obj_set_style_pad_bottom(s_kb_ta, 6, 0);
    lv_obj_set_style_text_color(s_kb_ta, COL_TEXT, 0);
    lv_obj_set_style_text_color(s_kb_ta, COL_SUBTEXT, LV_PART_TEXTAREA_PLACEHOLDER);
    /* 光标用青色，聚焦时描边变青，提示"这里可以打字" */
    lv_obj_set_style_bg_color(s_kb_ta, COL_CYAN, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(s_kb_ta, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_set_style_border_color(s_kb_ta, COL_CYAN, LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(s_kb_ta, 2, LV_STATE_FOCUSED);

    /* ---- 输入提示（放在输入框和候选条之间，说明怎么打中文）---- */
    lv_obj_t *kbhint = lv_label_create(s_kb_root);
    lv_label_set_text_static(kbhint, "英文可直接发送；中文先打拼音，再点候选字");
    lv_obj_set_style_text_color(kbhint, COL_SUBTEXT, 0);
    lv_obj_set_style_text_font(kbhint, pet_font(), 0);
    lv_obj_align(kbhint, LV_ALIGN_TOP_LEFT, 2, 124);

    /* ---- 键盘：略矮一点（240→210）给顶部腾出间距 ----
     * 默认浅色主题的按键是白底黑字，这里统一改成 COL_CARD 深卡片风，
     * 按下闪边、选中（如 abc 切换）用青色高亮，和候选条保持同一套配色。 */
    s_kb = lv_keyboard_create(s_kb_root);
    lv_obj_set_size(s_kb, 776, 210);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_kb, COL_TABBAR, 0);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_kb, 0, 0);
    lv_obj_set_style_radius(s_kb, 14, 0);
    lv_obj_set_style_pad_all(s_kb, 6, 0);
    lv_obj_set_style_pad_row(s_kb, 4, 0);
    lv_obj_set_style_pad_column(s_kb, 4, 0);
    lv_obj_set_style_bg_color(s_kb, COL_CARD, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, COL_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, COL_BORDER, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_kb, COL_CYAN, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(s_kb, COL_DARK, LV_PART_ITEMS | LV_STATE_CHECKED);
    /* 同上：buttonmatrix 默认也带 SCROLLABLE，行高/间距取整后哪怕溢出 1 px，
     * 手指在按键上的拖动就会被当成滚动并吃掉 CLICKED ⇒ 关掉。 */
    lv_obj_set_scrollable(s_kb, false);
    lv_keyboard_set_textarea(s_kb, s_kb_ta);
    lv_obj_add_event_cb(s_kb, kb_ready_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, kb_cancel_cb, LV_EVENT_CANCEL, NULL);

    /* ★ 中文输入：LVGL 自带拼音 IME（26 键 + 候选条），挂在键盘上。
     *   要点：
     *   1) 候选条是 IME 的子对象，由 lv_ime_pinyin_set_keyboard() 挂到键盘
     *      的父对象并对齐到键盘上方 —— 所以必须**先**有 s_kb 再 binding。
     *   2) 字体必须用 pet_font()（ui_binfont 全 CJK 字表）。默认 montserrat /
     *      cn_20 都不含候选汉字，用它们候选条全是方框。给 IME 设字体会触发
     *      LV_EVENT_STYLE_CHANGED，LVGL 内部据此把字体同步到候选条。
     *   3) 候选条默认高 5%（480 屏只有 24 px），装不下 28 px 的汉字，需显式改尺寸。 */
    s_ime = lv_ime_pinyin_create(s_kb_root);
    lv_ime_pinyin_set_keyboard(s_ime, s_kb);
    /* ★ 简体候选表（2026-11-12 扩容）：LVGL 自带的 lv_ime_pinyin_def_dict 是繁体，
     *   且每个音节只有 1~10 个字、大量音节根本没有条目 —— 用户实测"能打的字太少"。
     *   这里换成 g_pinyin_dict_simp：GB2312 全集 6763 汉字 × 405 个音节，
     *   字内按词频排序（第一页就是高频字），多音字按现代汉语读音挂到多个音节。
     *   注意：set_dict 只存指针不拷贝，数组必须是静态只读且活到 UI 销毁之后。 */
    {
        extern const lv_pinyin_dict_t g_pinyin_dict_simp[];
        lv_ime_pinyin_set_dict(s_ime, (lv_pinyin_dict_t *)g_pinyin_dict_simp);
    }
    lv_obj_set_style_text_font(s_ime, pet_font(), 0);
    lv_obj_t *cand = lv_ime_pinyin_get_cand_panel(s_ime);
    /* 和键盘等宽、贴着键盘上沿 8 px；高 48 才能放下 28 px 汉字 */
    lv_obj_set_size(cand, 776, 48);
    lv_obj_align_to(cand, s_kb, LV_ALIGN_OUT_TOP_MID, 0, -8);
    lv_obj_set_style_text_font(cand, pet_font(), 0);
    /* 候选条也是 buttonmatrix（默认 SCROLLABLE）：手指点候选字时带一点点拖动
     * 就会被判成滚动，候选条的 VALUE_CHANGED 不触发 ⇒ "候选点了没反应"。 */
    lv_obj_set_scrollable(cand, false);
    /* ★★ 候选字颜色必须设在 **LV_PART_ITEMS**，设在 part 0 上等于没设
     *   （用户报的"候选文字黑色的看不清"就是这一条）：
     *   候选条本体是 `lv_buttonmatrix`，它在
     *   `lv_buttonmatrix.c:671/749` 用
     *   `lv_obj_init_draw_label_dsc(obj, LV_PART_ITEMS, ...)` 取字色；
     *   而 `lv_obj_get_style_prop_internal()`（lv_obj_style.c:1544）的查找顺序是
     *   「ITEMS → （仅当 ITEMS 没设这个 **inheritable** 属性时才回退）MAIN → 父链」。
     *   本工程**没开** `CONFIG_LV_THEME_DEFAULT_DARK` ⇒ 默认浅色主题给
     *   buttonmatrix 的 LV_PART_ITEMS 挂了 `styles.btn`，其 text_color =
     *   `theme->color_text`（近黑，lv_theme_default.c:291）⇒ 命中即止，
     *   永远轮不到我们写在 MAIN 上的 COL_TEXT。
     *   （对照：字体能生效是因为 btn 样式**没设** text_font，才回退到 MAIN。）
     *   同时 IME 源码把候选条 MAIN/ITEMS 的 bg_opa 都置 0（透明），透出的是
     *   COL_BG 深蓝底 ⇒ 近黑字 + 深蓝底 = 看不见。这里一并补上底色。 */
    lv_obj_set_style_bg_color(cand, COL_CARD, 0);
    lv_obj_set_style_bg_opa(cand, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cand, 10, 0);
    lv_obj_set_style_border_width(cand, 0, 0);

    lv_obj_set_style_text_color(cand, COL_TEXT, LV_PART_ITEMS);
    /* 选中项：青底 + 深字。buttonmatrix 逐项绘制时会临时把 obj->state 设成
     * 该项的状态（lv_buttonmatrix.c:744），所以这里的 CHECKED 选择器是**按下标**
     * 生效的，不是整条候选条一起变。 */
    lv_obj_set_style_bg_color(cand, COL_CYAN, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(cand, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(cand, COL_DARK, LV_PART_ITEMS | LV_STATE_CHECKED);
    /* 按下瞬间的同色反馈（否则按下时只剩主题的浅色 pressed 样式，会"闪白"） */
    lv_obj_set_style_bg_color(cand, COL_BORDER, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(cand, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);

    /* ---- 事件队列 + 轮询 + 按键注册 ---- */
    s_evt_q = xQueueCreate(PET_EVT_Q_DEPTH, sizeof(pet_evt_msg_t));
    s_timer = lv_timer_create(pet_timer_cb, 50, NULL);

    /* ★ 触摸采样提速：LVGL 的 indev 读定时器周期默认 = LV_DEF_REFR_PERIOD（33 ms）
     *   （lv_indev.c:105）。而 RGB direct 模式每刷一帧要整屏搬 768 KB 并等 VSYNC，
     *   LVGL 线程偶尔被占住 100~200 ms ⇒ 一次 60 ms 的快点可能**整个落在两次采样
     *   之间**，用户看到的就是"点了没反应"。这里把采样提到 ~15 ms（66 Hz），
     *   I2C 读一次 <0.5 ms，代价可忽略。 */
    for (lv_indev_t *ind = lv_indev_get_next(NULL); ind != NULL; ind = lv_indev_get_next(ind)) {
        lv_timer_t *rt = lv_indev_get_read_timer(ind);
        if (rt) {
            lv_timer_set_period(rt, 15);
        }
    }

    xiaozhi_service_set_evt_cb(on_xz_evt);
    button_service_set_evt_cb(pet_overlay_key_feed);

    s_visible = false;
    s_prev_ptt_vis = false;
    s_prev_chatting = false;
    s_tick = 0;
    s_chat_y = 4;

    /* 开场白走消息流（中文；不带 LV_SYMBOL，bin 字体会把它画成方框） */
    chat_add(MSG_AI, "嗨，我是大肥鱼。想聊天、点歌、拍照，直接说就行。", false);

    ESP_LOGI(TAG, "pet overlay ready (%dx%d, chat %dx%d, chips=%d)",
             BOARD_LCD_H_RES, BOARD_LCD_V_RES, CHAT_W, CHAT_H, ai_action_tool_count());
}

void pet_overlay_deinit(void)
{
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (s_img_buf) {
        heap_caps_free(s_img_buf);
        s_img_buf = NULL;
    }
    if (s_pv_show) {
        heap_caps_free(s_pv_show);
        s_pv_show = NULL;
    }
    if (s_evt_q) {
        /* 队列里可能还有没消费的文本指针，先释放再删队列 */
        pet_evt_msg_t m;
        while (xQueueReceive(s_evt_q, &m, 0) == pdPASS) {
            free(m.text);
        }
        vQueueDelete(s_evt_q);
        s_evt_q = NULL;
    }
    xiaozhi_service_set_evt_cb(NULL);
    button_service_set_evt_cb(NULL);
    if (s_kb_root) {
        lv_obj_del(s_kb_root);   /* 连带 s_kb / s_ime / 候选条一起删 */
        s_kb_root = NULL;
        s_kb = NULL;
        s_kb_ta = NULL;
        s_ime = NULL;
    }
    if (s_win) {
        lv_obj_del(s_win);
        s_win = NULL;
    }
    s_visible = false;
    s_chat = NULL;
    s_msg_n = 0;
    s_chat_y = 0;
    s_typing_on = false;
    s_typing_bub = NULL;
    s_typing_lb = NULL;
    s_think_bub = NULL;
    s_stage = NULL;
    s_char = NULL;
    s_char_body = NULL;
    s_char_belly = NULL;
    s_char_eye = NULL;
    s_char_mouth = NULL;
    s_char_tail_line = NULL;
    s_mood = NULL;
    s_mood_vis = 0;
    s_status = NULL;
    s_status_pill = NULL;
    s_live_dot = NULL;
    for (int i = 0; i < 5; i++) {
        s_wave[i] = NULL;
    }
    s_tts_playing = false;
    s_status_txt[0] = '\0';
}

/* ============================================================
 *  overlay_manager 钩子
 * ============================================================ */
void pet_overlay_show(void)
{
    if (s_win) {
        pet_animate_to(0);
        s_visible = true;
    }
}

void pet_overlay_set_suspend(bool on)
{
    /* 只在 LVGL 线程调用（page_miniapp 的 create/destroy 里）。 */
    if (s_timer == NULL) {
        return;
    }
    if (on) {
        lv_timer_pause(s_timer);
    } else {
        lv_timer_resume(s_timer);
    }
}

void pet_overlay_hide(void)
{
    if (s_win) {
        pet_animate_to(BOARD_LCD_V_RES);
        s_visible = false;
        s_hw_ptt_pending = false;
        s_ptt_pending_touch = false;
        s_pending_text[0] = '\0';   /* 关窗即作废：别让下次会话凭空冒出一句话 */
        if (s_hw_ptt_ui) {
            xiaozhi_service_ptt_stop();
            s_hw_ptt_ui = false;
        }
        if (s_touch_ptt_ui) {
            xiaozhi_service_ptt_stop();
            s_touch_ptt_ui = false;
        }
        if (s_kb_root) {
            lv_obj_set_hidden(s_kb_root, true);
        }
        /* ★ 关面板 = 结束这轮对话：把会话收掉，codec 立刻还给系统
         *   （否则用户关窗后 recorder 还在跑，录音/视频页会抢不到麦）。
         *   **WS 长连接不动** —— 它不属于会话，断了云端就推不到设备。
         *   IDLE 时 stop 返回 INVALID_STATE，无害。 */
        (void)xiaozhi_service_stop();

        /* 收起 = 这轮结束：把没吐完的字补完、思考点撤掉、鲸鱼回到待命，
         * 下次打开不带着上次的“说话”状态。 */
        typing_flush();
        chat_think_end();
        mood_set("idle");
    }
}

bool pet_overlay_is_visible(void)
{
    return s_visible;
}

void pet_overlay_say_local(const char *text)
{
    if (text == NULL) {
        return;
    }
    snprintf(s_local_say, sizeof(s_local_say), "%s", text);
}

/* ============================================================
 *  硬件按键入口（iot_button 任务上下文：无 LVGL）
 * ============================================================ */
void pet_overlay_key_feed(btn_id_t id, btn_evt_t evt)
{
    if (id == BTN_ID_SET) {
        if (evt == BTN_EVT_SINGLE_CLICK) {
            s_set_req = true;
        }
        return;
    }
    if (id == BTN_ID_MODE) {
        if (evt == BTN_EVT_PRESS_DOWN) {
            /* ★★ 2026-11-19（用户定案）：**不在 AI 对话界面**时，MODE 键改成 RGB 开关。
             *   动机："有时候觉得 RGB 很烦"，但为了关个灯去开对话面板太重。
             *   · 面板没开（非对话界面）⇒ 按下即翻转 LED 总开关，**不建会话、不开面板**；
             *   · 面板开着 ⇒ 保持原来的"按住说话（PTT）"语义，一个字都不改。
             *   ★ 想说话还是能说：SET 键开面板（overlay_open），进面板后 MODE 就是 PTT。
             *   ★ 只在 PRESS_DOWN 翻一次：一次按下只切一次，不会因为长按被反复切。 */
            if (!s_visible) {
                s_rgb_on = !s_rgb_on;
                led_service_set_on(s_rgb_on);
                ESP_LOGI(TAG, "MODE: RGB %s (chat panel closed)", s_rgb_on ? "ON" : "OFF");
                return;
            }
            xiaozhi_state_t st = xiaozhi_service_get_state();
            if (st == XZ_STATE_CHATTING) {
                s_hw_ptt_ui = (xiaozhi_service_ptt_start() == ESP_OK);
            } else if (st == XZ_STATE_IDLE) {
                /* ★ 语音链路的唯一入口：**按下录音键**才建会话（SET 不建）。
                 *   start 是异步投队列，会话就绪由 drain 里 pending 补发 PTT。 */
                if (!s_visible) {
                    s_open_req = true;      /* 没开面板就直接说话：顺手打开 */
                }
                if (xiaozhi_service_start() != ESP_OK) {
                    ESP_LOGW(TAG, "mode: start failed (mic busy?)");
                    return;
                }
                s_hw_ptt_pending = true;
                s_ptt_pending_touch = false;
            } else if (st == XZ_STATE_PREPARING) {
                /* 建链窗口里又按了一次：记下来，就绪后立刻开录 */
                s_hw_ptt_pending = true;
                s_ptt_pending_touch = false;
            }
            /* RELEASING：正在拆会话（几十 ms），忽略；松手重按即可 */
        } else if (evt == BTN_EVT_PRESS_UP || evt == BTN_EVT_PRESS_END) {
            s_hw_ptt_pending = false;
            s_ptt_pending_touch = false;
            if (s_hw_ptt_ui) {
                xiaozhi_service_ptt_stop();
                s_hw_ptt_ui = false;
            }
        }
    }
}
