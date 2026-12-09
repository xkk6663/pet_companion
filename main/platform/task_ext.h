#pragma once
/* =============================================================================
 * task_ext.h —— 把任务栈申请到 PSRAM，只把 TCB（~100 B）留在内部 RAM。
 *
 * ★ 为什么要有这个文件
 *   本工程内部 RAM 被 Wi-Fi 缓冲、LVGL 条带缓冲、RGB 面板 DMA 吃得只剩几 KB。
 *   而内部 RAM 里最大的一笔"可动资产"就是各任务栈（20+ 个任务，合计 8 万字节级）。
 *   已确认崩溃点（2026-12-09）：Page_Main 装载前 largest 只剩 3.4 KB → SW_CPU_RESET。
 *
 * ★ 什么任务**可以**用 PSRAM 栈（判据，2026-12-10 用一次真机断言换来的）
 *   该任务**永不触碰 flash 设备**——**读、写都算**：
 *     · 写：fopen("w")/fwrite/fatfs/nvs/littlefs 写、esp_ota、unmount、format；
 *     · 读：**esp_partition_read / littlefs 读**（launcher、脚本、字库全走这条）。
 *   为什么"读"也炸：本工程 littlefs 的读路径就是 `esp_partition_read`，它要先
 *   `spi_flash_disable_interrupts_caches_and_other_cpu()` 关 cache；关 cache 的那一刻
 *   IDF 断言"当前任务的栈必须在内部 RAM"
 *   （`cache_utils.c:114  esp_task_stack_is_sane_cache_disabled()`）。
 *   2026-12-10 实证：miniapp 栈搬到 PSRAM 后开机正常，执行
 *   `launch clock_dial_demo` 立刻硬断言死机——只因为它读了 littlefs 里的 launcher/脚本。
 *   ⚠ 本文件旧版写过"读 flash 走 cache、不受影响"，那句**已被实测推翻**，别再照它判。
 *   ⚠ SD 卡 FATFS 的普通 fread 不走这条关 cache 路径，但为一致性仍建议内部栈。
 *
 * ★ 什么任务**必须**留在内部栈（F35 铁律，本项目已逐条核对）
 *   taskLVGL / ai_action / mi_builtin / mi_cat / miniapp / fmgr / wp_svc / rec_task /
 *   recvid / shell（launch 读盘、且带写盘分支）/ cam（拍照落盘）/
 *   slice_up / slice_retry（fwrite+unlink）/ pet_svc（保守）/ 任何 httpd 落盘回调。
 *
 * ★ 用法
 *     #include "task_ext.h"
 *     TaskHandle_t h = task_ext_create(fn, "name", 3072, arg, 5, core);
 *     if (h == NULL) { 处理失败 }
 *   返回 NULL 表示 PSRAM 与内部都拿不到（内部只留最后退路：PSRAM 失败会回退内部）。
 * ========================================================================== */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static inline TaskHandle_t task_ext_create(void (*fn)(void *), const char *name,
                                           size_t stack_bytes, void *arg,
                                           unsigned prio, int core)
{
    if (stack_bytes < 1024) stack_bytes = 1024;
    stack_bytes = (stack_bytes + 15u) & ~(size_t)15u;

    /* TCB 留在内部：调度器每次切换都要碰它，且只有 ~100 B */
    StaticTask_t *tcb = (StaticTask_t *)heap_caps_malloc(sizeof(StaticTask_t),
                                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (tcb == NULL) {
        ESP_LOGE("task_ext", "%s: tcb alloc failed", name);
        return NULL;
    }

    StackType_t *stk = (StackType_t *)heap_caps_aligned_alloc(16, stack_bytes,
                                                              MALLOC_CAP_SPIRAM);
    const char *where = "PSRAM";
    if (stk == NULL) {
        stk = (StackType_t *)heap_caps_aligned_alloc(16, stack_bytes, MALLOC_CAP_INTERNAL);
        where = "INTERNAL";
        ESP_LOGW("task_ext", "%s: PSRAM stack failed, fallback INTERNAL", name);
    }
    if (stk == NULL) {
        ESP_LOGE("task_ext", "%s: stack alloc failed (%u B)", name, (unsigned)stack_bytes);
        heap_caps_free(tcb);
        return NULL;
    }
    memset(stk, 0, stack_bytes);

    TaskHandle_t h = xTaskCreateStaticPinnedToCore(fn, name, stack_bytes / sizeof(StackType_t),
                                                   arg, prio, stk, tcb, core);
    if (h == NULL) {
        ESP_LOGE("task_ext", "%s: xTaskCreateStatic failed", name);
        heap_caps_free(stk);
        heap_caps_free(tcb);
        return NULL;
    }
    ESP_LOGI("task_ext", "%s: %u B stack in %s (internal saved)", name,
             (unsigned)stack_bytes, where);
    return h;
}

/* =============================================================================
 * ★ 2026-12-10 静态栈版：栈直接放 .bss，运行时**一次 heap 分配都不做**。
 *
 * 用途：必须留内部 RAM、开机就建、活到关机的任务（fmgr / mi_cat / pet_svc /
 *       slice_up / slice_retry …）。
 * 好处：① 不再向堆要 4~5 KB 连续块 ⇒ 堆里少几个大坑，largest_free_block 不会
 *        被它们切碎（这正是 Page_Main 装载前 largest 只剩 3.4 KB 的成因）；
 *       ② 建任务不会因碎片失败，行为确定；
 *       ③ 栈地址固定，栈溢出时 panic 地址能直接反查是哪个任务。
 * 代价：.bss 永久占同样多的 DRAM —— 总量不变，只是从"运行时堆"提前到"链接期"。
 *
 * 用法（声明与创建放同一文件）：
 *     TASK_INT_STATIC(s_fmgr, 4608);
 *     ...
 *     s_task = task_int_create_static(files_task, "fmgr", 4608, NULL, 4, 1,
 *                                     &s_fmgr_tcb, s_fmgr_stack);
 * ========================================================================== */
#define TASK_INT_STATIC(id, bytes)                                  \
    static StaticTask_t id##_tcb;                                   \
    static StackType_t  id##_stack[((bytes) + sizeof(StackType_t) - 1) / sizeof(StackType_t)]

static inline TaskHandle_t task_int_create_static(void (*fn)(void *), const char *name,
                                                  size_t stack_bytes, void *arg,
                                                  unsigned prio, int core,
                                                  StaticTask_t *tcb, StackType_t *stack)
{
    if (tcb == NULL || stack == NULL) {
        ESP_LOGE("task_ext", "%s: static storage missing", name);
        return NULL;
    }
    memset(stack, 0, stack_bytes);
    TaskHandle_t h = xTaskCreateStaticPinnedToCore(fn, name, stack_bytes / sizeof(StackType_t),
                                                   arg, prio, stack, tcb, core);
    if (h == NULL) {
        ESP_LOGE("task_ext", "%s: xTaskCreateStatic failed", name);
        return NULL;
    }
    ESP_LOGI("task_ext", "%s: %u B stack in BSS (no heap, no fragmentation)",
             name, (unsigned)stack_bytes);
    return h;
}

