# components/ 自研可复用组件

这里放**不依赖本项目 `main/`**、可以整目录拖到其它 ESP-IDF 工程复用的组件。
vendor 组件（`esp_bt_audio`、`esp_xiaozhi`、`esp_littlefs`、`hand_detect`、`hand_gesture` 等）不在此表。

## P0（已抽取，2026-11-30）

| 组件 | class | 公共头 | 依赖 | host 测试 |
|---|---|---|---|---|
| `mcu_avi_mjpeg` | pure | `avi_mjpeg_muxer.h` / `avi_mjpeg_demuxer.h` | libc、stdio | `test/test_avi_roundtrip.c` |
| `mcu_breath_sync` | pure | `breath_sync.h` | 无（调用方给 UTC 微秒） | `test/test_breath_sync.c` |
| `mcu_text_paging` | pure | `text_paging.h` | 无（header-only） | `test/test_text_paging.c` |
| `mcu_rgb565_bmp` | pure | `mcu_rgb565_bmp.h` | 无（纯 BMP 编码） | `test/test_rgb565_bmp.c` |
| `mcu_ringbuf` | pure | `mcu_ringbuf.h` | 无（单生产/单消费） | `test/test_ringbuf.c` |
| `mcu_static_pool` | driver | `static_pool.h` | ESP-IDF（`esp_log`、FreeRTOS 堆） | `test/test_static_pool.c`（`test/stubs` 提供 host stub） |

> 组件 class 沿用 `docs/工程规范/01_工程分层架构.md` 的等级，不是新的一层。
> `pure` = 纯 C / 无硬件；`driver` = 允许直接吃 ESP-IDF 外设与 RTOS。

## 拖到别的工程怎么用

1. 复制整个组件目录，例如 `components/mcu_text_paging/`。
2. 在目标工程 `main/CMakeLists.txt` 加依赖：

```cmake
idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES mcu_text_paging
)
```

3. 代码里只 include 公共头：

```c
#include "text_paging.h"
```

组件使用 `INCLUDE_DIRS "include"` 导出公共头，`PRIV_REQUIRES` 只导出自己的私有依赖，不会把 `main/` 的头路径带过去。

## 约束

- 组件内**禁止** `#include "main/..."`、`"ui/..."`、`"middleware/..."`；`tools/layering/layer_guard.py` 的 G7 会报。
- 组件只能依赖同级或更低级组件；禁止反向依赖更高 class 的组件（由 G1 反向依赖检查覆盖）。
- `mcu_static_pool` 的 `STATIC_POOL_TOTAL` 可用 Kconfig `CONFIG_MCU_STATIC_POOL_TOTAL` 覆盖，默认 12288 字节；不同工程按自己的内部 RAM 预算改。
- `mcu_ringbuf` 源自 RT-Thread ringbuff，分发到外部项目前先确认上游许可证。
