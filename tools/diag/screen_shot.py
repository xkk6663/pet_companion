#!/usr/bin/env python3
"""从设备抓取 LVGL 真实渲染界面（局域网 HTTP）。

数据源是 RGB 面板的 framebuffer（见 main/middleware/net/screen_shot.c），
不是 PC 仿真，也不是 lv_snapshot 的重新渲染，所以抓到的就是屏幕正在
扫描输出的像素。设计与移植说明见 docs/开发文档/S15_设备屏幕抓图_局域网调试与移植指南.md。

用法：
  python tools/diag/screen_shot.py --host 192.168.4.1
  python tools/diag/screen_shot.py --host 10.115.126.252 --pet --output pet.png
  python tools/diag/screen_shot.py --host 10.115.126.252 --fmt jpg --scale 2 --count 5 --interval 1
  python tools/diag/screen_shot.py --host 192.168.4.1 --out .screenshots

默认输出到仓库根目录的 .screenshots/；--output 可指定单个文件，后缀 .png 时自动转 PNG。
"""
from __future__ import annotations

import argparse
import datetime as dt
import io
import pathlib
import sys
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
MAGIC = {"bmp": b"BM", "jpg": b"\xff\xd8"}
# 局域网设备不应该走系统代理
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def normalize_base(value: str) -> str:
    value = value.strip().rstrip("/")
    if not value.startswith(("http://", "https://")):
        value = "http://" + value
    return value


def http_get(url: str, timeout: float) -> bytes:
    req = urllib.request.Request(url, headers={"Cache-Control": "no-store"})
    with OPENER.open(req, timeout=timeout) as resp:
        if resp.status != 200:
            raise RuntimeError(f"HTTP {resp.status}")
        return resp.read()


def grab(host: str, fmt: str, scale: int, quality: int, timeout: float) -> bytes:
    base = normalize_base(host)
    url = f"{base}/api/display/shot?fmt={fmt}&scale={scale}&q={quality}"
    return http_get(url, timeout)


def convert_png(data: bytes, path: pathlib.Path) -> None:
    try:
        from PIL import Image  # type: ignore
    except ImportError as exc:
        raise RuntimeError("输出 .png 需要 Pillow：pip install pillow") from exc
    with open(path, "wb") as f:
        Image.open(io.BytesIO(data)).save(f, format="PNG")


def main() -> int:
    ap = argparse.ArgumentParser(description="抓取设备端真实屏幕（RGB framebuffer）")
    ap.add_argument("host", nargs="?", default="",
                    help="设备 IP（也可用 --host；默认 AP 模式 192.168.4.1）")
    ap.add_argument("--host", dest="host_opt", default="192.168.4.1",
                    help="设备 IP 或 base URL（AP 模式 192.168.4.1；STA 模式填路由器分配地址）")
    ap.add_argument("--fmt", choices=["bmp", "jpg"], default="bmp",
                    help="bmp = 无损；jpg = 体积小（设备端软编，较慢）")
    ap.add_argument("--scale", type=int, choices=[1, 2], default=1,
                    help="1 = 800x480；2 = 400x240（2x2 抽样）")
    ap.add_argument("--quality", "--q", type=int, default=80, help="JPEG 质量 1~100")
    ap.add_argument("--out", default=".screenshots", help="输出目录")
    ap.add_argument("-o", "--output", default="", help="指定单个输出文件；.png 需 Pillow")
    ap.add_argument("--count", type=int, default=1, help="连续抓取张数")
    ap.add_argument("--interval", type=float, default=1.0, help="连续抓取间隔（秒）")
    ap.add_argument("--timeout", type=float, default=30.0, help="单次 HTTP 超时")
    ap.add_argument("--pet", action="store_true", help="先打开大肥鱼浮窗（仅 pet_companion）")
    args = ap.parse_args()

    host = args.host or args.host_opt
    base = normalize_base(host)
    if args.pet:
        try:
            http_get(f"{base}/api/ui/pet?open=1", args.timeout)
            time.sleep(0.8)
        except Exception as exc:  # noqa: BLE001
            print(f"[WARN] open pet failed: {exc}", file=sys.stderr)

    ext = "jpg" if args.fmt == "jpg" else "bmp"
    outdir = pathlib.Path(args.out)
    if not outdir.is_absolute():
        outdir = ROOT / outdir
    outdir.mkdir(parents=True, exist_ok=True)

    for i in range(max(1, args.count)):
        try:
            data = grab(host, args.fmt, args.scale, args.quality, args.timeout)
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", "replace")
            print(f"[FAIL] HTTP {e.code}: {body}", file=sys.stderr)
            return 1
        except Exception as e:                      # 连接失败/超时
            print(f"[FAIL] {host}: {e}", file=sys.stderr)
            return 1

        if not data.startswith(MAGIC[args.fmt]):
            print(f"[FAIL] 返回内容不是 {args.fmt}: {data[:64]!r}", file=sys.stderr)
            return 1

        if args.output:
            path = pathlib.Path(args.output)
            if not path.is_absolute():
                path = ROOT / path
            if max(1, args.count) > 1:
                stem, suffix = path.stem, path.suffix
                path = path.with_name(f"{stem}_{i:02d}{suffix}")
        else:
            stamp = dt.datetime.now().strftime("%Y%m%d_%H%M%S")
            name = (f"screen_{stamp}_{i:02d}.{ext}" if max(1, args.count) > 1
                    else f"screen_{stamp}.{ext}")
            path = outdir / name
        path.parent.mkdir(parents=True, exist_ok=True)

        if path.suffix.lower() == ".png":
            try:
                convert_png(data, path)
            except RuntimeError as exc:
                print(f"[FAIL] {exc}", file=sys.stderr)
                return 1
            print(f"[OK] {path} ({path.stat().st_size} B)")
        else:
            path.write_bytes(data)
            print(f"[OK] {path} ({len(data)} B)")

        if i + 1 < max(1, args.count):
            time.sleep(args.interval)
    return 0


if __name__ == "__main__":
    sys.exit(main())
