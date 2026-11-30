# mcu_breath_sync

跨设备同相的“绝对时间呼吸灯”核心：亮度是 UTC 的纯函数，不是本机 uptime 的函数。

## 特性

- 只依赖 `<stdint.h>`，不依赖 Zephyr / ESP-IDF / GPIO / WS2812
- 两台设备只要 UTC 对齐，同一时刻算出的 RGB 逐字节相同
- 内置校时误差吸收/缓释/跳变三条路径，调用方只需喂“单调 UTC 估计”
- 包含规范 LUT，校验和必须为 `0x51521FF6`

## 拖入别的工程

1. 复制 `components/mcu_breath_sync/` 到目标工程
2. 把 `src/breath_sync.c` 加入构建，`include/` 加入头文件路径
3. 调用方负责：
   - 提供单调 UTC 微秒时间
   - 把 `breath_clock_level()` 的输出写到实际 LED
   - 在授时有效后调用 `breath_clock_observe()`

非 ESP-IDF / 裸机 / Zephyr 都可以直接用，组件本身不认识任何平台。

## 测试

`test/test_breath_sync.c` 校验 LUT 校验和与 12 条验收向量。根工程 host 测试直接编译 `src/breath_sync.c`。
