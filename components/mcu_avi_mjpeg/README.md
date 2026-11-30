# mcu_avi_mjpeg

把一串 JPEG 帧封装成可播放、可拖进度条的 AVI(MJPG) 文件，并提供顺序解复用。

## 特性

- 纯 C99，只依赖 `stdio.h` / `stdint.h` / `stddef.h` / `stdlib.h`
- 不依赖 ESP-IDF、LVGL、RTOS，可脱离 IDF 在 PC 上编译和单测
- 流式写盘，常驻内存为 0；`idx1` 在 close 时重扫文件生成，不占大缓冲
- 支持调用方注入临时批缓冲分配器（ESP32 可换成 PSRAM 分配器）

## 拖入别的工程

1. 复制整个 `components/mcu_avi_mjpeg/` 到目标工程的 `components/`
2. 目标组件声明依赖：
   ```cmake
   idf_component_register(... PRIV_REQUIRES mcu_avi_mjpeg)
   ```
3. 源文件 include：
   ```c
   #include "avi_mjpeg_muxer.h"
   #include "avi_mjpeg_demuxer.h"
   ```
4. 非 ESP-IDF 工程直接把 `src/*.c` 加入自己的构建，`include/` 加入头文件路径即可。

## 关键约束

- `avi_muxer_add_jpeg()` 接收完整 JPEG 码流（含 SOI/EOI），不解析、不改写
- 路径必须是目标平台 VFS 能解析的，例如 `/sdcard/VID_xxx.avi`
- `avi_muxer_close()` 返回 `AVI_OK` 才代表文件完整；`avi_muxer_abort()` 只保证关闭文件，不生成索引
- 输入帧数据生命周期由调用方负责，函数返回时已写入 stdio 缓冲

## 测试

`test/test_avi_roundtrip.c` 是 host 侧字节级回环测试：写一个 AVI，再解复用，校验帧数、JPEG 字节和索引。根工程的 `tests/host/test_c_modules.py` 会直接编译 `src/` 下的同一份实现，不复制代码。
