"""2026-11-25 补测 v4：三件收尾。

F. 20-bit 曝光：0x3500 高 4 位到底有没有用；曝光超过 VTS 时帧长是否自动延长（看 elapsed）。
E. 同亮度换增益：把 gain 0xf8 的曝光调到与 gain 0 同亮度，比时间噪声 → "增益换曝光"的 SNR 代价。
C2. 频闪：同一批帧同时拟合 100 Hz（≈196 行）与 50 Hz（≈392 行）分量。
"""
from __future__ import annotations

import csv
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

HOST = "10.115.126.252"
OUT = ROOT / "docs" / "CIS评估台" / "数据_20261125"
client = CisClient(HOST, timeout=35.0)

T_ROW_US = 51.1
P100 = 10000.0 / T_ROW_US      # 195.6 行
P50 = 20000.0 / T_ROW_US       # 391.2 行


def exp_pairs20(e20):
    """e20 = {0x3500[3:0],0x3501,0x3502} 的 20 bit 原值（单位 1/16 行）。"""
    return [(0x3500, (e20 >> 16) & 0x0F), (0x3501, (e20 >> 8) & 0xFF), (0x3502, e20 & 0xFF)]


def gain_pairs(g):
    return [(0x350A, (g >> 8) & 0x03), (0x350B, g & 0xFF)]


def grab(e20, gain=0, fmt="jpeg", warmup=8, quality=8):
    pairs = [(0x3503, 0x03)] + exp_pairs20(e20) + gain_pairs(gain)
    last = None
    for _ in range(3):
        try:
            d, h = client.grab(fmt=fmt, quality=quality if fmt == "jpeg" else None,
                               warmup=warmup, pairs=pairs)
            return d, h
        except Exception as exc:  # noqa: BLE001
            last = exc
            time.sleep(0.5)
    raise RuntimeError(f"fail e=0x{e20:05x} g=0x{gain:04x}: {last}")


def rgb(d):
    return np.asarray(Image.open(BytesIO(d)).convert("RGB"), dtype=np.float64)


def patch_stats(rgbimg, p):
    x, y, w, h = p
    g = rgbimg[y:y + h, x:x + w, 1]
    return float(g.mean()), float(g.std())


def fit_sine(res, period):
    n = res.size
    idx = np.arange(n)
    w = 2 * np.pi / period
    A = np.c_[np.sin(w * idx), np.cos(w * idx), np.ones(n), idx - n / 2]
    c, *_ = np.linalg.lstsq(A, res, rcond=None)
    return float(np.hypot(c[0], c[1]))


def main():
    t0 = time.time()
    res = {}

    # ---------------- F 20-bit
    print("\n=== F 20-bit 曝光 / 超 VTS 是否延长帧 ===")
    rows = []
    for e20, tag in ((0x03000, "0x03000 (768 行)"), (0x07FFF, "0x07FFF"),
                     (0x10000 + 0x0FF, "0x100FF (0x3500=0x01)"),
                     (0x30000 + 0x0FF, "0x300FF (0x3500=0x03)"),
                     (0x3FFFF, "0x3FFFF (0x3500=0x03)")):
        d, h = grab(e20)
        m, s = patch_stats(rgb(d), (460, 120, 240, 160))
        rows.append({"exp20": f"0x{e20:05x}", "tag": tag, "mu": m, "sigma": s,
                     "elapsed_ms": int(h.get("x-cis-elapsed-ms", 0)),
                     "frames": int(h.get("x-cis-frames", 0))})
        print(f"  {tag:22s} μ={m:6.2f} elapsed={rows[-1]['elapsed_ms']:5d}ms frames={rows[-1]['frames']}")
    res["F_exp20"] = rows

    # ---------------- E 同亮度换增益
    print("\n=== E 同亮度：gain 0 vs gain 0xf8（先把亮度对齐）===")
    rows = []
    target = 58.9
    best = None
    for e in (0x0300, 0x0316, 0x0330, 0x0350):
        d, h = grab(e, 0x00F8)
        m, _ = patch_stats(rgb(d), (460, 120, 240, 160))
        print(f"  试探 exp=0x{e:04x} gain=f8 → μ={m:.2f} (目标 {target})")
        if best is None or abs(m - target) < abs(best[1] - target):
            best = (e, m)
    e_f8 = best[0]
    print(f"  选 exp=0x{e_f8:04x}（μ={best[1]:.2f}）")
    for name, e, g in (("g0_e3000", 0x3000, 0x0000), (f"gf8_e{e_f8:04x}", e_f8, 0x00F8)):
        arrs = []
        for _ in range(20):
            d, _h = grab(e, g)
            arrs.append(rgb(d)[:, :, 1])
        a = np.stack(arrs)
        blk = a[:, 120:120 + 160, 460:460 + 240].reshape(a.shape[0], -1)
        mu = float(blk.mean())
        sig = float(blk.std(axis=0, ddof=1).mean())
        snr = 20 * np.log10(mu / sig)
        rows.append({"cond": name, "exp_raw": f"0x{e:04x}", "gain_raw": f"0x{g:04x}",
                     "mu": mu, "sigma_t": sig, "snr_db": snr, "frames": 20})
        print(f"  {name}: μ={mu:6.2f} σ_t={sig:5.3f} SNR={snr:6.2f} dB")
    res["E_equal_bright"] = rows

    # ---------------- C2 频闪 50/100 Hz
    print("\n=== C2 频闪（50Hz/100Hz 双拟合，15 帧/档）===")
    rows = []
    for e in (0x0800, 0x1000):
        frames = [rgb(grab(e)[0]) for _ in range(15)]
        g = np.stack(frames)[:, :, :, 1]
        colm = g.mean(axis=(0, 1))
        cols = np.where((colm > 30) & (colm < 200))[0]
        if cols.size < 100:
            cols = np.argsort(np.abs(colm - 90))[:500]
        prof = g[:, :, cols].mean(axis=2)
        static = np.median(prof, axis=0)
        base = max(float(static.mean()), 1e-6)
        a100 = [fit_sine(p - static, P100) / base * 100 for p in prof]
        a50 = [fit_sine(p - static, P50) / base * 100 for p in prof]
        ctl = [fit_sine(p - static, P100 * 1.43) / base * 100 for p in prof]
        st = {"exp_raw": f"0x{e:04x}", "exp_lines": e / 16, "static_mu": float(static.mean()),
              "cols": int(cols.size),
              "amp_100hz_pct": float(np.median(a100)), "amp_50hz_pct": float(np.median(a50)),
              "amp_ctrl_pct": float(np.median(ctl)),
              "verdict": "BANDING" if min(np.median(a100), np.median(a50)) > 2.0 else "no"}
        rows.append(st)
        print(f"  exp=0x{e:04x} 静态μ={static.mean():5.1f} 100Hz={st['amp_100hz_pct']:.2f}% "
              f"50Hz={st['amp_50hz_pct']:.2f}% 对照={st['amp_ctrl_pct']:.2f}% → {st['verdict']}")
    res["C2_banding_50_100"] = rows

    for k, v in res.items():
        if not isinstance(v, list):
            continue
        keys = sorted({kk for r in v for kk in r})
        with (OUT / f"{k}.csv").open("w", newline="", encoding="utf-8-sig") as f:
            w = csv.DictWriter(f, fieldnames=keys)
            w.writeheader()
            [w.writerow({kk: r.get(kk, "") for kk in keys}) for r in v]
    (OUT / "retest_v4.json").write_text(json.dumps(
        {"when": time.strftime("%Y-%m-%d %H:%M:%S"), "elapsed_s": round(time.time() - t0, 1),
         "results": res}, ensure_ascii=False, indent=1), encoding="utf-8")
    print(f"\n完成 {time.time()-t0:.0f}s")


if __name__ == "__main__":
    main()
