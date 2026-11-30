# mcu_rgb565_bmp

RGB565 帧到 24-bit BMP 的纯 C 编码器。

## 特性

- 只依赖 `string.h` / `stdint.h`
- 负责 BMP 头、4 字节行跨度、逐行 RGB565 → BGR888
- 不负责 framebuffer 获取、LVGL 锁、HTTP 发送；这些由调用方决定

## 拖入别的工程

复制 `components/mcu_rgb565_bmp/`，声明依赖：

```cmake
idf_component_register(... PRIV_REQUIRES mcu_rgb565_bmp)
```

```c
#include "mcu_rgb565_bmp.h"

uint8_t hdr[MCU_RGB565_BMP_HDR];
mcu_rgb565_bmp_header(hdr, w, h);
const size_t stride = mcu_rgb565_bmp_stride(w);
for (int y = 0; y < h; y++) {
    mcu_rgb565_bmp_row(rgb565, w, y, row);
    fwrite(row, 1, w * 3, f);      // 行尾 padding 由调用方补
}
```

## 测试

`test/test_rgb565_bmp.c` 校验 54 字节头、行跨度对齐、红/绿/蓝/黑/白五种像素的 BGR 输出。
