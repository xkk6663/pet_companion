/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * PC 单测：UTF-8 文本分页（components/mcu_text_paging/include/text_paging.h）
 *
 * 编译/运行：
 *   gcc -std=c11 -Wall -Wextra -I components/mcu_text_paging/include \
 *       components/mcu_text_paging/test/test_text_paging.c -o %TEMP%\text_paging_test.exe
 *   %TEMP%\text_paging_test.exe
 *
 * 只验证纯逻辑（分页边界/UTF-8 不劈字/拼接可还原），不依赖 LVGL。
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "text_paging.h"

#define MAX_UNITS_PER_PAGE (TEXT_PAGE_UNITS + 6)   /* 允许多带 1~2 个标点 */

static int page_units(const char *s, int start, int end)
{
    int u = 0;
    for (int p = start; p < end; p = text_paging_utf8_next(s, p)) {
        u += ((unsigned char)s[p] < 0x80) ? 1 : 2;
    }
    return u;
}

/* 逐页走一遍：非空、不劈 UTF-8、页内单位受控、能拼回原文 */
static int check_pages(const char *name, const char *s, int want_pages)
{
    int n = (int)strlen(s);
    int pos = 0, pages = 0;
    printf("[%s] bytes=%d\n", name, n);

    while (pos < n) {
        int end = text_paging_split(s, pos);
        assert(end > pos);
        assert(end <= n);
        if (end < n) {
            assert(((unsigned char)s[end] & 0xC0) != 0x80);   /* 下一页必须从字符首字节开始 */
        }
        int units = page_units(s, pos, end);
        assert(units <= MAX_UNITS_PER_PAGE);
        printf("  page %d: [%d,%d) units=%d\n", pages, pos, end, units);
        pages++;
        pos = end;
    }
    assert(pos == n);
    if (want_pages > 0) {
        assert(pages == want_pages);
    }
    return pages;
}

static void repeat_cat(char *dst, const char *unit, int times)
{
    for (int i = 0; i < times; i++) {
        strcat(dst, unit);
    }
}

int main(void)
{
    char buf[1024];

    /* 1. 短句：一页 */
    check_pages("short", "你好，世界", 1);

    /* 2. 100 个汉字、无标点：28/28/28/16，四页（每页 56 个半字单位） */
    buf[0] = '\0';
    repeat_cat(buf, "鲸", 100);
    check_pages("cjk-no-punct", buf, 4);

    /* 3. 300 个 ASCII：56×5 + 20，六页 */
    buf[0] = '\0';
    repeat_cat(buf, "a", 300);
    check_pages("ascii", buf, 6);

    /* 4. 50 个 ASCII + 全角逗号 + 50 个 ASCII：在后半页逗号处断，两页 */
    buf[0] = '\0';
    repeat_cat(buf, "a", 50);
    strcat(buf, "，");
    repeat_cat(buf, "a", 50);
    check_pages("comma-break", buf, 2);

    /* 5. 42 个汉字 + 句号（86 单位）：超过 56，硬切成两页 */
    buf[0] = '\0';
    repeat_cat(buf, "鲸", 42);
    strcat(buf, "。");
    int pages = check_pages("trailing-period", buf, 2);
    assert(pages == 2);

    /* 6. 多句文本：每 20 字一个句号，断点必须落在句号后 */
    buf[0] = '\0';
    for (int i = 0; i < 120; i++) {
        strcat(buf, "鲸");
        if ((i + 1) % 20 == 0) {
            strcat(buf, "。");
        }
    }
    {
        int n = (int)strlen(buf), pos = 0, count = 0;
        while (pos < n) {
            int end = text_paging_split(buf, pos);
            assert(end > pos);
            if (end < n) {
                assert(memcmp(buf + end - 3, "\xE3\x80\x82", 3) == 0);   /* 断在“。”之后 */
            }
            pos = end;
            count++;
        }
        printf("[multi-sentence] pages walk ok, bytes=%d pages=%d\n", n, count);
    }

    printf("ALL PASS\n");
    (void)pages;
    return 0;
}
