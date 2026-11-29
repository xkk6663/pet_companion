"""v6：定帧时序（t_frame→t_ROW→VTS）并重做频闪（不假设工频周期，扫周期找峰）。

为什么必须重做：
  v3 频闪拟合用的纹波周期是按 t_ROW=51.1us（VTS=783）算的 195.6 行；
  但 v5 实测曝光封顶在 1280 行附近，说明运行态 VTS≈1280，t_ROW 根本不是 51us。
  按错周期去拟合，等于在错误的频率上找条带 → 结论不可用。

做法：
  1) 同一曝光（0x1000，远低于封顶）用 warmup=0 与 warmup=30 的 elapsed 差求 t_frame；
  2) 分别测 240x240 RGB565（20M 输入）与 720p JPEG（10M 输入），得到各自 t_ROW；
  3) 频闪：不假设 50/100Hz，扫 40–600 行的周期，取最大正弦幅度，再折算成 Hz。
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


def grab(fmt, e=0x1000, gain=0, warmup=10, vts=None, quality=8):
    pairs = [(0x3503, 0x03), (0x3500, 0), (0x3501, (e >> 8) & 0xFF), (0x3502, e & 0xFF),
             (0x350A, (gain >> 8) & 0x03), (0x350B, gain & 0xFF)]
    if vts is not None:
        pairs += [(0x380E, (vts >> 8) & 0xFF), (0x380F, vts & 0xFF)]
    return client.grab(fmt=fmt, quality=quality if fmt == "jpeg" else None,
                       warmup=warmup, pairs=pairs)


def t_frame_of(fmt, vts=None):
    out = {}
    for w in (0, 30):
        t0 = time.time()
        d, h = grab(fmt, warmup=w, vts=vts)
        out[w] = dict(elapsed=int(h.get("x-cis-elapsed-ms", 0)),
                      frames=int(h.get("x-cis-frames", 0)),
                      wall=int((time.time() - t0) * 1000))
    dt = (out[30]["elapsed"] - out[0]["elapsed"]) / 30.0
    return dt, out


print("=== 帧时序（exp=0x1000，远低于封顶）===")
timing = {}
for fmt, vts, tag in (("rgb565", None, "rgb565 默认VTS"),
                      ("jpeg", None, "jpeg720p 默认VTS"),
                      ("rgb565", 0x0600, "rgb565 VTS=0x0600"),
                      ("rgb565", 0x0C00, "rgb565 VTS=0x0C00")):
    dt, out = t_frame_of(fmt, vts)
    timing[tag] = {"t_frame_ms": dt, "raw": {str(k): v for k, v in out.items()}}
    print(f"  {tag:18s} t_frame={dt:7.2f}ms → {1000/dt:5.2f} fps"
          f"  (w0={out[0]['elapsed']}ms w30={out[30]['elapsed']}ms)")

# 由 VTS 比例关系反推默认 VTS：t_frame ∝ VTS
base = timing["rgb565 默认VTS"]["t_frame_ms"]
r6 = timing["rgb565 VTS=0x0600"]["t_frame_ms"] / base
vts_default = 1536 / r6
timing["_derived"] = {"vts_default_est": vts_default, "ratio_0x0600": r6}
print(f"  用 VTS=0x0600(1536) 的帧时比 {r6:.3f} 反推默认 VTS ≈ {vts_default:.0f} 行")

t_row_240 = base * 1000 / vts_default          # us/行（240x240 档）
t_row_720 = timing["jpeg720p 默认VTS"]["t_frame_ms"] * 1000 / vts_default
timing["_derived"].update(t_row_240_us=t_row_240, t_row_720_us=t_row_720)
print(f"  t_ROW: 240x240≈{t_row_240:.1f}us   720p≈{t_row_720:.1f}us")

# ---------------- 频闪：扫周期
print("\n=== 频闪（720p，15 帧/档，扫 40–600 行周期）===")


def fit_amp(res, period):
    n = res.size
    idx = np.arange(n)
    w = 2 * np.pi / period
    A = np.c_[np.sin(w * idx), np.cos(w * idx), np.ones(n), idx - n / 2]
    c, *_ = np.linalg.lstsq(A, res, rcond=None)
    return float(np.hypot(c[0], c[1]))


rows = []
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
    base_mu = max(float(static.mean()), 1e-6)

    periods = np.arange(40, 601, 2.0)
    per_frame_best = []
    for p in prof:
        res = p - static
        res = res - res.mean()
        amps = np.array([fit_amp(res, P) for P in periods]) / base_mu * 100
        i = int(np.argmax(amps))
        per_frame_best.append((periods[i], amps[i]))
    best_p = float(np.median([b[0] for b in per_frame_best]))
    best_a = float(np.median([b[1] for b in per_frame_best]))
    # 对照：帧间打乱的同一帧（破坏周期性）作为噪声底
    ctrl = []
    for i in range(min(5, prof.shape[0])):
        shuf = prof[i].copy()
        np.random.shuffle(shuf)
        res = shuf - shuf.mean()
        amps = np.array([fit_amp(res, P) for P in periods]) / base_mu * 100
        ctrl.append(float(amps.max()))
    freq = 1e6 / (best_p * t_row_720) if best_p else 0
    st = {"exp_raw": f"0x{e:04x}", "static_mu": base_mu, "best_period_rows": best_p,
          "amp_pct": best_a, "ctrl_amp_pct": float(np.median(ctrl)),
          "freq_hz": freq, "verdict": "BANDING" if best_a > 2.0 and best_a > 2 * np.median(ctrl) else "no"}
    rows.append(st)
    print(f"  exp=0x{e:04x} 静态μ={base_mu:5.1f} 最强周期={best_p:5.0f}行 "
          f"幅度={best_a:.2f}% 对照={st['ctrl_amp_pct']:.2f}% ≈{freq:5.1f}Hz → {st['verdict']}")

(OUT / "F3_timing_banding.json").write_text(
    json.dumps({"timing": timing, "banding": rows}, ensure_ascii=False, indent=1), encoding="utf-8")
print("\n→ F3_timing_banding.json")
