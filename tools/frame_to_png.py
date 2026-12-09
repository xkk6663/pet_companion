"""把 /api/display/frame 的 RGB565 裸帧转成 PNG（8 字节头 + 480x800x2）。"""
import sys

import numpy as np
from PIL import Image

src = sys.argv[1] if len(sys.argv) > 1 else "frame_b.bin"
dst = sys.argv[2] if len(sys.argv) > 2 else "frame_b.png"
w, h = (int(x) for x in (sys.argv[3], sys.argv[4])) if len(sys.argv) > 4 else (800, 480)

raw = open(src, "rb").read()
pix = np.frombuffer(raw[-w * h * 2:], dtype=np.uint16).reshape(h, w)
r = ((pix >> 11) & 0x1F).astype(np.uint16) * 255 // 31
g = ((pix >> 5) & 0x3F).astype(np.uint16) * 255 // 63
b = (pix & 0x1F).astype(np.uint16) * 255 // 31
img = np.dstack([r, g, b]).astype(np.uint8)
Image.fromarray(img).save(dst)
print(dst, Image.open(dst).size)
