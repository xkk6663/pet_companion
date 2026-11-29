"""v8 判别实验：曝光请求超过 VTS 后多出来的亮度，是积分还是增益？

判据：
  * 真·更长积分 → 信号↑、噪声占比↓（SNR 变好，σ_t 相对不变或下降）；
  * 偷偷加增益  → 信号↑、噪声同步↑（SNR 基本不变或变差）。
在同一个 patch、同一场景、同一帧时长（40.0ms）下比 exp=0x3000 / 0x5000 / 0x7fff。
"""
from __future__ import annotations

import json
import sys
from io import BytesIO
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(r"C:\Users\xiao1\Desktop\esp32\pet_companion")
sys.path.insert(0, str(ROOT / "tools" / "iq_bench"))
from cis_client import CisClient  # noqa: E402

c = CisClient("10.115.126.252", timeout=40.0)
P = (460, 120, 240, 160)


def grab(e):
    pairs = [(0x3503, 0x03), (0x3500, (e >> 16) & 0x0F),
             (0x3501, (e >> 8) & 0xFF), (0x3502, e & 0xFF),
             (0x350A, 0x00), (0x350B, 0x00)]
    import time
    last = None
    for _ in range(4):
        try:
            return c.grab(fmt="jpeg", quality=8, warmup=8, pairs=pairs)
        except Exception as exc:  # noqa: BLE001
            last = exc
            time.sleep(1.0)
    raise last


rows = []
for e in (0x5000, 0x7FFF):
    fr = []
    for _ in range(20):
        d, _h = grab(e)
        fr.append(np.asarray(Image.open(BytesIO(d)).convert("RGB"), dtype=np.float64)[:, :, 1])
    a = np.stack(fr)
    x, y, w, h = P
    blk = a[:, y:y + h, x:x + w].reshape(a.shape[0], -1)
    mu = float(blk.mean())
    sig = float(blk.std(axis=0, ddof=1).mean())
    snr = 20 * np.log10(mu / sig)
    rows.append({"exp_raw": f"0x{e:04x}", "lines": e / 16, "mu": mu, "sigma_t": sig, "snr_db": snr})
    print(f"  exp=0x{e:04x} ({e/16:6.1f}行) μ={mu:6.2f} σ_t={sig:5.3f} SNR={snr:5.2f} dB")

Path(ROOT / "docs/CIS评估台/数据_20261125/H1_noise_vs_exp.json").write_text(
    json.dumps(rows, ensure_ascii=False, indent=1), encoding="utf-8")
print("\n→ H1_noise_vs_exp.json")
