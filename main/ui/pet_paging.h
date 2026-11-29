/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file pet_paging.h
 * @brief 桌宠长回复分页（例程 subtitle_pagination 的纯 C 移植）
 *
 * 只依赖 string.h / stdbool / stdint，既能在固件里用，也能在 PC 上单测
 * （tools/pet_paging_test.c）。规则：
 *   - 一行 ≈ 15 个汉字（气泡宽 420px / 28px 字），一页最多 2 行（字幕式滚动）；
 *   - 用“半字单位”计量：ASCII 计 1、非 ASCII 计 2 ⇒ 一页 56 单位（28 汉字）；
 *   - 切点优先句末（。！？；.!?;\n），其次停顿（，、：,: 空格 Tab），
 *     都没有才在第 56 个单位硬切；
 *   - 句末/停顿必须出现在本页后半段才采纳，避免把“好。”单独切一页；
 *   - 永远只在 UTF-8 字符边界切，不产生半个汉字。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PET_PAGE_UNITS 56

/* 下一个 UTF-8 字符的起点（越界/空串都安全返回原位置）。 */
static inline int pet_utf8_next(const char *s, int pos)
{
    unsigned char c = (unsigned char)s[pos];
    if (c == 0) {
        return pos;
    }
    int len = 1;
    if ((c & 0xE0) == 0xC0) {
        len = 2;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
    }
    int i = 1;
    while (i < len && s[pos + i] != '\0') {
        i++;
    }
    return pos + i;
}

/* pos 起是不是某个 3 字节中文标点；sentence 区分句末/停顿。 */
static inline bool pet_page_cjk_punct(const char *s, int pos, bool sentence)
{
    static const struct { const char *p; bool sent; } P[] = {
        { "\xE3\x80\x82", true },  /* 。 */
        { "\xEF\xBC\x81", true },  /* ！ */
        { "\xEF\xBC\x9F", true },  /* ？ */
        { "\xEF\xBC\x9B", true },  /* ； */
        { "\xEF\xBC\x8C", false }, /* ， */
        { "\xE3\x80\x81", false }, /* 、 */
        { "\xEF\xBC\x9A", false }, /* ： */
    };
    if (s[pos] == '\0' || s[pos + 1] == '\0' || s[pos + 2] == '\0') {
        return false;
    }
    for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
        if (P[i].sent == sentence && memcmp(s + pos, P[i].p, 3) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool pet_page_is_sentence_end(const char *s, int pos)
{
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) {
        return c == '.' || c == '!' || c == '?' || c == ';' || c == '\n';
    }
    return pet_page_cjk_punct(s, pos, true);
}

static inline bool pet_page_is_break(const char *s, int pos)
{
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) {
        return pet_page_is_sentence_end(s, pos) || c == ',' || c == ':' ||
               c == ' ' || c == '\t';
    }
    return pet_page_is_sentence_end(s, pos) || pet_page_cjk_punct(s, pos, false);
}

/**
 * @brief 返回从 start 开始的这一页的结束字节（不含）；到串尾返回 strlen(s)。
 *
 * @note 调用的前提是 start 落在 UTF-8 字符边界上（上一页的返回值天然满足）。
 */
static inline int pet_page_split(const char *s, int start)
{
    int n = (int)strlen(s);
    int p = start;
    int units = 0;
    int end = start;
    int last_sent = -1, sent_units = 0;
    int last_brk = -1, brk_units = 0;

    while (p < n) {
        int np = pet_utf8_next(s, p);
        unsigned char c = (unsigned char)s[p];
        units += (c < 0x80) ? 1 : 2;
        end = np;
        if (pet_page_is_break(s, p)) {
            if (pet_page_is_sentence_end(s, p)) {
                last_sent = np;
                sent_units = units;
            } else {
                last_brk = np;
                brk_units = units;
            }
        }
        p = np;
        if (units >= PET_PAGE_UNITS) {
            break;
        }
    }
    if (p >= n) {
        return n;
    }
    if (last_sent > start + 4 && sent_units >= PET_PAGE_UNITS / 2) {
        return last_sent;
    }
    if (last_brk > start + 4 && brk_units >= PET_PAGE_UNITS / 2) {
        return last_brk;
    }
    /* 硬切时把紧跟的标点带回本页，避免下一页以“。”或“，”开头。
     * 最多多带 2 个单位，不至于把页撑爆。 */
    for (int k = 0; k < 2 && end < n && pet_page_is_break(s, end); k++) {
        end = pet_utf8_next(s, end);
    }
    return end;
}

#ifdef __cplusplus
}
#endif
