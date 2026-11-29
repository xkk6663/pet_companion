"""v5：定位曝光封顶点 + 判定 0x3500 高 4 位是否参与。

判据：
  * 封顶点：曝光从 0x4000 逐档升到 0x7fff，看 μ 在哪一档后不再涨（= VTS 行数）。
  * 0x3500 是否参与：写 0x3500=0x01 + 低 16 位=0x0010（若参与 → 65552 行 → 亮到饱和；
    若被忽略 → 只剩 0x0010 → 基本全黑）。这是唯一能把"高 4 位无效"和"封顶截断"分开的实验。
"""
from __future__ import annotations

import json
import sys
import time
from io import BytesIO
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(r"C:\Users\xiao1\Desktop\esp32\pet_companion")
sys.path.insert(0, str(ROOT / "tools" / "iq_bench"))
from cis_client import CisClient  # noqa: E402

client = CisClient("10.115.126.252", timeout=40.0)
OUT = ROOT / "docs" / "CIS评估台" / "数据_20261125"


def grab(e20, gain=0, warmup=8):
    pairs = [(0x3503, 0x03),
             (0x3500, (e20 >> 16) & 0x0F), (0x3501, (e20 >> 8) & 0xFF), (0x3502, e20 & 0xFF),
             (0x350A, (gain >> 8) & 0x03), (0x350B, gain & 0xFF)]
    return client.grab(fmt="jpeg", quality=8, warmup=warmup, pairs=pairs)


def mu_of(d):
    rgb = np.asarray(Image.open(BytesIO(d)).convert("RGB"), dtype=np.float64)
    return float(rgb[120:280, 460:700, 1].mean())


rows = []
print("=== 封顶点 ===")
for e in (0x3400, 0x4000, 0x4800, 0x5000, 0x5800, 0x6000, 0x6800, 0x7000, 0x7FFF):
    t0 = time.time()
    d, h = grab(e)
    rows.append({"exp20": f"0x{e:04x}", "lines": round(e / 16, 1), "mu": mu_of(d),
                 "elapsed_ms": int(h.get("x-cis-elapsed-ms", 0)),
                 "frames": int(h.get("x-cis-frames", 0)),
                 "wall_ms": int((time.time() - t0) * 1000)})
    print(f"  0x{e:04x} ({e/16:7.1f} 行) μ={rows[-1]['mu']:6.2f} elapsed={rows[-1]['elapsed_ms']}ms")

print("\n=== 0x3500 高 4 位是否参与 ===")
for e20, tag in ((0x00010, "低16=0x0010，高4=0"), (0x10010, "低16=0x0010，高4=1"),
                 (0x20010, "低16=0x0010，高4=2")):
    try:
        d, h = grab(e20)
        m = mu_of(d)
        rows.append({"exp20": f"0x{e20:05x}", "tag": tag, "mu": m,
                     "elapsed_ms": int(h.get("x-cis-elapsed-ms", 0)), "frames": int(h.get("x-cis-frames", 0))})
        print(f"  {tag:22s} μ={m:6.2f} elapsed={rows[-1]['elapsed_ms']}ms")
    except Exception as exc:  # noqa: BLE001
        rows.append({"exp20": f"0x{e20:05x}", "tag": tag, "err": str(exc)})
        print(f"  {tag:22s} FAILED: {exc}")

(OUT / "F2_exp20_probe.json").write_text(json.dumps(rows, ensure_ascii=False, indent=1), encoding="utf-8")
print("\n→", OUT / "F2_exp20_probe.json")
