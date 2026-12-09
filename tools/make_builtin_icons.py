"""内置应用 64x64 封面生成（家族式风格：深色圆角底 + 单色霓虹主体）。

输出：main/miniapps/icons/icon_<id>.jpg（64x64, JPEG q88, 4:4:4）
先按 512 画再 LANCZOS 缩到 64，边缘才干净。
"""
import os
from PIL import Image, ImageDraw

S = 512
BG = (16, 24, 40)
EDGE = (36, 48, 70)
OUT_DIR = os.path.join(os.path.dirname(__file__), "..", "main", "miniapps", "icons")


def base(accent):
    im = Image.new("RGB", (S, S), BG)
    d = ImageDraw.Draw(im)
    # 底：略亮的竖渐变 + 圆角描边
    for y in range(S):
        t = y / (S - 1)
        c = tuple(int(BG[i] + (8 * (1 - t))) for i in range(3))
        d.line([(0, y), (S, y)], fill=c)
    d.rounded_rectangle([10, 10, S - 11, S - 11], radius=84, outline=EDGE, width=6)
    d.rounded_rectangle([14, 14, S - 15, S - 15], radius=80, outline=accent, width=3)
    return im, d


def snake():
    im, d = base((61, 220, 132))
    # 淡网格
    for g in range(40, S, 64):
        d.line([(g, 40), (g, S - 40)], fill=(28, 40, 60))
        d.line([(40, g), (S - 40, g)], fill=(28, 40, 60))
    cell = 64
    ox, oy = 96, 224
    body = [(0, 2), (1, 2), (2, 2), (2, 1), (2, 0), (3, 0)]
    for i, (cx, cy) in enumerate(body):
        x, y = ox + cx * cell, oy + cy * cell
        shade = (61, 220, 132) if i % 2 == 0 else (44, 196, 116)
        d.rounded_rectangle([x + 3, y + 3, x + cell - 3, y + cell - 3], radius=12, fill=shade)
    hx, hy = ox + 3 * cell, oy + 0 * cell          # 头
    d.rounded_rectangle([hx + 3, hy + 3, hx + cell - 3, hy + cell - 3], radius=14, fill=(120, 255, 180))
    d.ellipse([hx + 30, hy + 18, hx + 42, hy + 30], fill=BG)   # 眼
    fx, fy = ox + 4 * cell, oy + 1 * cell           # 食物
    d.ellipse([fx + 8, fy + 8, fx + cell - 8, fy + cell - 8], fill=(255, 92, 92))
    im.save(os.path.join(OUT_DIR, "icon_snake.jpg"), quality=88, subsampling=0)


def g2048():
    im, d = base((242, 179, 61))
    pad, gap = 40, 12
    board = [pad, pad, S - pad, S - pad]
    d.rounded_rectangle(board, radius=28, fill=(24, 34, 52))
    cell = (S - 2 * pad - 3 * gap) // 4
    tiles = {(0, 0): (60, 76, 102), (1, 0): (60, 76, 102), (2, 0): (60, 76, 102),
             (3, 0): (60, 76, 102), (0, 1): (60, 76, 102), (1, 1): (242, 179, 61),
             (2, 1): (60, 76, 102), (0, 2): (60, 76, 102), (1, 2): (60, 76, 102)}
    for cx in range(4):
        for cy in range(4):
            x = pad + cx * (cell + gap)
            y = pad + cy * (cell + gap)
            col = tiles.get((cx, cy), (32, 44, 64))
            d.rounded_rectangle([x, y, x + cell, y + cell], radius=12, fill=col)
    # 高亮块：纯亮色 + 左下小数字感方块（64px 下写字不可读，用形）
    x = pad + 1 * (cell + gap)
    y = pad + 1 * (cell + gap)
    d.rounded_rectangle([x, y, x + cell, y + cell], radius=12, fill=(255, 206, 100))
    d.rounded_rectangle([x + 14, y + cell - 34, x + cell - 14, y + cell - 14], radius=5,
                        fill=(255, 250, 240))
    im.save(os.path.join(OUT_DIR, "icon_g2048.jpg"), quality=88, subsampling=0)


def breakout():
    im, d = base((94, 176, 255))
    rows = [(255, 96, 120), (255, 176, 80), (94, 176, 255)]
    bw, bh, gap = 104, 40, 14
    x0, y0 = 40, 74
    for r, col in enumerate(rows):
        for c in range(4):
            x = x0 + c * (bw + 10)
            y = y0 + r * (bh + gap)
            d.rounded_rectangle([x, y, x + bw, y + bh], radius=10, fill=col)
    d.rounded_rectangle([140, S - 108, S - 140, S - 84], radius=12, fill=(235, 244, 255))
    d.ellipse([236, 250, 286, 300], fill=(255, 236, 120))
    im.save(os.path.join(OUT_DIR, "icon_breakout.jpg"), quality=88, subsampling=0)


def probe():
    im, d = base((168, 130, 255))
    # 触点涟漪 + 指尖圆
    for r, w in ((150, 5), (110, 4), (70, 3)):
        d.ellipse([256 - r, 232 - r, 256 + r, 232 + r], outline=(120, 96, 190), width=w)
    d.ellipse([256 - 44, 232 - 44, 256 + 44, 232 + 44], fill=(168, 130, 255))
    d.ellipse([256 - 20, 232 - 20, 256 + 20, 232 + 20], fill=(238, 230, 255))
    # 下方 "日志行"，暗示输入探针
    for i, w in enumerate((300, 240, 270)):
        y = 372 + i * 30
        d.rounded_rectangle([100, y, 100 + w, y + 14], radius=7, fill=(64, 82, 118))
    im.save(os.path.join(OUT_DIR, "icon_probe.jpg"), quality=88, subsampling=0)


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    for fn in (snake, g2048, breakout, probe):
        fn()
    for name in sorted(os.listdir(OUT_DIR)):
        if not name.endswith(".jpg"):
            continue
        p = os.path.join(OUT_DIR, name)
        big = Image.open(p)
        big.resize((64, 64), Image.LANCZOS).save(p, quality=88, subsampling=0)
        print(name, os.path.getsize(p), "B")


if __name__ == "__main__":
    main()
