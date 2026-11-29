"""v7：长曝光下帧时长是否延长 + 频闪扫描（720p，正确 t_ROW）。

已知（v6 实测）：
  VTS 默认 783 行；rgb565 240x240 帧时 40.13ms → t_ROW≈51.3us；720p 帧时 114.87ms → t_ROW≈146.7us。
  写 VTS=0x0600(1536) 后帧时 78.5ms（×1.96）⇒ 帧时 ∝ VTS 成立。

要回答：
  1) 曝光 0x5000(1280 行) 时帧时长会不会跟着变长（→ 说明允许曝光>VTS，靠延长帧实现）；
  2) 720p 上扫 40–600 行周期，看有没有 >2% 的周期性条带（换算成 Hz）。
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

client = CisClient("10.115.126.252", timeout=45.0)
OUT = ROOT / "docs" / "CIS评估台" / "数据_20261125"
VTS = 783
T_ROW_720 = 146.7   # us
T_ROW_240 = 51.3


def grab(fmt, e=0x1000, gain=0, warmup=10):
    pairs = [(0x3503, 0x03), (0x3500, (e >> 16) & 0x0F),
             (0x3501, (e >> 8) & 0xFF), (0x3502, e & 0xFF),
             (0x350A, (gain >> 8) & 0x03), (0x350B, gain & 0xFF)]
    return client.grab(fmt=fmt, quality=8 if fmt == "jpeg" else None,
                       warmup=warmup, pairs=pairs)


def t_frame(fmt, e):
    el = {}
    for w in (0, 30):
        d, h = grab(fmt, e=e, warmup=w)
        el[w] = int(h.get("x-cis-elapsed-ms", 0))
    return (el[30] - el[0]) / 30.0, el


print("=== 长曝光下帧时长 ===")
tres = {}
for e in (0x1000, 0x3000, 0x5000, 0x7FFF):
    dt, el = t_frame("rgb565", e)
    tres[f"0x{e:04x}"] = {"t_frame_ms": dt, "fps": 1000 / dt, "elapsed": el,
                          "lines": e / 16, "expect_ms_if_extend": e / 16 * T_ROW_240 / 1000}
    print(f"  0x{e:04x} ({e/16:6.1f}行) t_frame={dt:6.1f}ms ({1000/dt:5.2f}fps)；"
          f"若按整段时间延长应为 {e/16*T_ROW_240/1000:6.1f}ms")

print("\n=== 频闪扫描（720p，15 帧/档，40–600 行）===")


def fit_amp(res, period):
    n = res.size
    idx = np.arange(n)
    w = 2 * np.pi / period
    A = np.c_[np.sin(w * idx), np.cos(w * idx), np.ones(n), idx - n / 2]
    c, *_ = np.linalg.lstsq(A, res, rcond=None)
    return float(np.hypot(c[0], c[1]))


rows = []
periods = np.arange(40, 601, 2.0)
for e in (0x0800, 0x1000):
    fr = []
    for _ in range(15):
        d, _h = grab("jpeg", e=e)
        fr.append(np.asarray(Image.open(BytesIO(d)).convert("RGB"), dtype=np.float64)[:, :, 1])
    g = np.stack(fr)
    colm = g.mean(axis=(0, 1))
    cols = np.where((colm > 30) & (colm < 200))[0]
    if cols.size < 100:
        cols = np.argsort(np.abs(colm - 90))[:500]
    prof = g[:, :, cols].mean(axis=2)
    static = np.median(prof, axis=0)
    mu = max(float(static.mean()), 1e-6)

    best = []
    for p in prof:
        res = p - static
        res -= res.mean()
        amps = np.array([fit_amp(res, P) for P in periods]) / mu * 100
        i = int(np.argmax(amps))
        best.append((periods[i], amps[i]))
    ctrl = []
    rng = np.random.default_rng(7)
    for p in prof[:5]:
        shuf = p.copy()
        rng.shuffle(shuf)
        res = shuf - shuf.mean()
        ctrl.append(float(np.max([fit_amp(res, P) for P in periods]) / mu * 100))
    bp = float(np.median([b[0] for b in best]))
    ba = float(np.median([b[1] for b in best]))
    st = {"exp_raw": f"0x{e:04x}", "static_mu": mu, "period_rows": bp, "amp_pct": ba,
          "ctrl_pct": float(np.median(ctrl)), "freq_hz": 1e6 / (bp * T_ROW_720),
          "verdict": "BANDING" if (ba > 2.0 and ba > 2 * np.median(ctrl)) else "no"}
    rows.append(st)
    print(f"  exp=0x{e:04x} 静态μ={mu:5.1f} 最强周期={bp:5.0f}行 ={st['freq_hz']:6.1f}Hz "
          f"幅度={ba:.2f}% 对照={st['ctrl_pct']:.2f}% → {st['verdict']}")

(OUT / "G1_longexp_and_banding.json").write_text(
    json.dumps({"timing": tres, "banding": rows}, ensure_ascii=False, indent=1), encoding="utf-8")
print("\n→ G1_longexp_and_banding.json")
