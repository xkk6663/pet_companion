"""2026-11-25 补测 v3：把亮度/增益/频闪/SNR 全部换到 JPEG 720p（8 bit）口径。

v2 的教训：
  * RGB565 的 G 只有 6 bit（台阶 4 DN），低照度下逐行中位数会把量化台阶当成条带 → 频闪判据全假；
  * 0x0400 曝光在暗场景下几乎贴黑电平，减 5.7 的比值算出负数 → 增益比值失效。

v3 做法：
  * 亮度类指标：JPEG 720p q8 的 G 通道 ROI 均值（8 bit，1 DN 台阶；AWB 不动 G）；
  * 频闪：不跨帧平均（纹波相位随机，平均会自己抹掉），改成"每帧 - 全帧中位剖面"取残差，
    再对 100 Hz 纹波周期（≈196 行，720 行窗口内 3.7 个周期）做正弦拟合；
  * 增益：先测黑电平 pedestal，再按 (μ-μ_ped) 求倍数。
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
client = CisClient(HOST, timeout=30.0)

VTS_SRC = 0x030F
T_ROW_US = 51.1                      # v2 S0 实测（25 fps @ 783 行）
RIPPLE_100HZ = 10000.0 / T_ROW_US    # ≈195.6 行


def exp_pairs(e):
    return [(0x3500, (e >> 16) & 0x0F), (0x3501, (e >> 8) & 0xFF), (0x3502, e & 0xFF)]


def gain_pairs(g):
    return [(0x350A, (g >> 8) & 0x03), (0x350B, g & 0xFF)]


def grab_jpeg(e, gain=0, warmup=8, quality=8):
    pairs = [(0x3503, 0x03)] + exp_pairs(e) + gain_pairs(gain)
    last = None
    for _ in range(3):
        try:
            d, h = client.grab(fmt="jpeg", quality=quality, warmup=warmup, pairs=pairs)
            if not d.startswith(b"\xff\xd8"):
                raise RuntimeError("not jpeg")
            return d, h
        except Exception as exc:  # noqa: BLE001
            last = exc
            time.sleep(0.4)
    raise RuntimeError(f"grab fail e=0x{e:04x} g=0x{gain:04x}: {last}")


def jpeg_rgb(d):
    return np.asarray(Image.open(BytesIO(d)).convert("RGB"), dtype=np.float64)


def roi_stats(rgb, x, y, w, h):
    g = rgb[y:y + h, x:x + w, 1]
    return {"mu": float(g.mean()), "sigma_spatial": float(g.std()),
            "r": float(rgb[y:y + h, x:x + w, 0].mean()),
            "b": float(rgb[y:y + h, x:x + w, 2].mean())}


def pick_patch(rgb, size=(160, 240), lo=25, hi=150):
    """找一块既平又处在中间调的区域（避免纯黑/过曝、也避开贴边暗角），返回 (x,y,w,h)。"""
    H, W = rgb.shape[:2]
    ph, pw = size
    g = rgb[:, :, 1]
    best = None
    for y in range(80, H - ph - 60 + 1, 40):
        for x in range(100, W - pw - 100 + 1, 40):
            blk = g[y:y + ph, x:x + pw]
            m, s = float(blk.mean()), float(blk.std())
            if lo <= m <= hi and (best is None or s < best[0]):
                best = (s, x, y, m)
    if best is None:
        best = (0.0, 500, 200, 90.0)
    return (int(best[1]), int(best[2]), int(pw), int(ph))


# ---------------------------------------------- A. 曝光上限（8 bit 口径）
def a_ceiling(patch):
    print("\n=== A 曝光上限（JPEG G 通道 ROI，gain 0）===")
    rows = []
    for e in (0x2000, 0x2800, 0x2C00, 0x3000, 0x3040, 0x3080, 0x30C0, 0x3100, 0x3400, 0x7FFF):
        d, _ = grab_jpeg(e)
        st = roi_stats(jpeg_rgb(d), *patch)
        st.update(exp_raw=f"0x{e:04x}", exp_lines=round(e / 16.0, 1), vts_src=f"0x{VTS_SRC:04x}")
        rows.append(st)
        print(f"  exp=0x{e:04x} ({e/16:6.1f}行) μ={st['mu']:6.2f}")
    return rows


# ---------------------------------------------- B. 增益倍数（先测黑电平）
def b_gain(patch):
    print("\n=== B 增益有效倍数（JPEG ROI，exp=0x0800）===")
    d, _ = grab_jpeg(0x0010, 0)
    ped = roi_stats(jpeg_rgb(d), *patch)["mu"]
    print(f"  pedestal(exp=0x0010) μ={ped:.2f}")
    base = None
    rows = []
    for g in (0x0000, 0x0010, 0x0020, 0x0030, 0x0040, 0x0060, 0x0080, 0x00A0, 0x00C0,
              0x00F8, 0x00FF):
        d, h = grab_jpeg(0x0800, g)
        st = roi_stats(jpeg_rgb(d), *patch)
        st.update(exp_raw="0x0800", gain_raw=f"0x{g:04x}", gain_ds=round(g / 16.0, 3),
                  pedestal=ped, regs=h.get("x-cis-regs", ""))
        if g == 0:
            base = st["mu"]
            st["meas_ratio"] = 1.0
        else:
            st["meas_ratio"] = round((st["mu"] - ped) / (base - ped), 2)
        rows.append(st)
        print(f"  gain=0x{g:04x} ds={g/16:6.3f}x μ={st['mu']:6.2f} 实测={st['meas_ratio']:6.2f}x "
              f"regs={st['regs'][:40]}")
    return rows


# ---------------------------------------------- C. 频闪（逐帧残差 + 正弦拟合）
def fit_period(res, period_rows):
    """在残差上拟合一条正弦（给定周期），返回 (幅度, 相位)。"""
    n = res.size
    idx = np.arange(n)
    w = 2 * np.pi / period_rows
    A = np.c_[np.sin(w * idx), np.cos(w * idx), np.ones(n), idx - n / 2]
    coef, *_ = np.linalg.lstsq(A, res, rcond=None)
    amp = float(np.hypot(coef[0], coef[1]))
    return amp


def c_banding():
    print("\n=== C 频闪条带（JPEG 720p，20 帧，逐帧残差 + 正弦拟合）===")
    rows = []
    for e in (0x0800, 0x0C00, 0x1000):
        rgbs = []
        for _ in range(20):
            d, _h = grab_jpeg(e)
            rgbs.append(jpeg_rgb(d))
        stack = np.stack(rgbs)                       # (20,H,W,3)
        g = stack[:, :, :, 1]
        # 只用中间调列，排除纯黑与过曝
        col_mean = g.mean(axis=(0, 1))
        cols = np.where((col_mean > 30) & (col_mean < 200))[0]
        if cols.size < 100:
            cols = np.argsort(np.abs(col_mean - 90))[:400]
        prof = g[:, :, cols].mean(axis=2)            # (20,H) 每帧逐行剖面
        static = np.median(prof, axis=0)             # 场景结构（纹波相位随机→被中位数压掉）
        resid = prof - static
        amps, pps = [], []
        for i in range(resid.shape[0]):
            r = resid[i]
            r = r - r.mean()
            amps.append(fit_period(r, RIPPLE_100HZ) / max(static.mean(), 1e-6) * 100)
            pps.append((r.max() - r.min()) / max(static.mean(), 1e-6) * 100)
        # 对照：随机周期（位置错开的同一拟合，作为噪声底）
        off = [fit_period(resid[i] - resid[i].mean(), RIPPLE_100HZ * 1.37) / max(static.mean(), 1e-6) * 100
               for i in range(resid.shape[0])]
        st = {"exp_raw": f"0x{e:04x}", "exp_lines": e / 16, "mean": float(static.mean()),
              "cols": int(cols.size), "amp_100hz_pct": float(np.median(amps)),
              "amp_100hz_pct_max": float(np.max(amps)),
              "amp_ctrl_pct": float(np.median(off)),
              "pp_pct": float(np.median(pps)),
              "verdict": "BANDING" if np.median(amps) > 3 * np.median(off) and np.median(amps) > 2 else "no"}
        rows.append(st)
        print(f"  exp=0x{e:04x} ({e/16:5.0f}行) 静态μ={static.mean():5.1f} "
              f"100Hz幅度={st['amp_100hz_pct']:.2f}% (对照{st['amp_ctrl_pct']:.2f}%) "
              f"峰峰={st['pp_pct']:.2f}% → {st['verdict']}")
    return rows


# ---------------------------------------------- D. SNR（同 patch + 同亮度换增益）
def d_snr(patch):
    print("\n=== D 同 patch SNR（JPEG 720p q8，20 帧/条件）===")
    conds = [("g0_e0800", 0x0800, 0x0000), ("g0_e3000", 0x3000, 0x0000),
             ("gf8_e0316", 0x0316, 0x00F8)]     # 与 e3000 同亮度的短曝光+高增益，用来比噪声
    rows = []
    for name, e, g in conds:
        arrs = []
        for _ in range(20):
            d, _h = grab_jpeg(e, g)
            arrs.append(jpeg_rgb(d)[:, :, 1])
        a = np.stack(arrs)
        blk = a[:, patch[1]:patch[1] + patch[3], patch[0]:patch[0] + patch[2]].reshape(a.shape[0], -1)
        mu = float(blk.mean())
        sigma_t = float(blk.std(axis=0, ddof=1).mean())
        sp = float(np.mean([f[patch[1]:patch[1] + patch[3], patch[0]:patch[0] + patch[2]].std()
                            for f in a]))
        rows.append({"cond": name, "exp_raw": f"0x{e:04x}", "gain_raw": f"0x{g:04x}",
                     "patch": f"{patch[0]},{patch[1]},{patch[2]},{patch[3]}",
                     "mu": mu, "sigma_t": sigma_t, "sigma_spatial": sp,
                     "snr_db": 20 * np.log10(mu / sigma_t),
                     "frames": a.shape[0]})
        print(f"  {name}: μ={mu:6.2f} σ_t={sigma_t:5.3f} SNR={20*np.log10(mu/sigma_t):6.2f} dB")
    return rows


def write_csv(name, rows):
    if not rows:
        return
    keys = sorted({k for r in rows for k in r})
    with (OUT / name).open("w", newline="", encoding="utf-8-sig") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        for r in rows:
            w.writerow({k: r.get(k, "") for k in keys})
    print(f"  → {name}")


def main():
    t0 = time.time()
    d, _ = grab_jpeg(0x0C00)
    rgb = jpeg_rgb(d)
    patch = pick_patch(rgb)
    st0 = roi_stats(rgb, *patch)
    print(f"参考帧 720p，ROI patch: x={patch[0]} y={patch[1]} {patch[2]}x{patch[3]} "
          f"空间σ={st0['sigma_spatial']:.2f} μ={st0['mu']:.1f}")

    res = {}
    res["A_ceiling"] = a_ceiling(patch)
    res["B_gain"] = b_gain(patch)
    res["C_banding"] = c_banding()
    res["D_snr"] = d_snr(patch)
    for k, v in res.items():
        write_csv(f"{k}.csv", v)
    (OUT / "retest_v3.json").write_text(json.dumps(
        {"when": time.strftime("%Y-%m-%d %H:%M:%S"), "elapsed_s": round(time.time() - t0, 1),
         "patch": patch, "vts_src": VTS_SRC, "t_row_us": T_ROW_US,
         "ripple_rows": RIPPLE_100HZ, "results": res}, ensure_ascii=False, indent=1),
        encoding="utf-8")
    print(f"\n完成 {time.time()-t0:.0f}s → {OUT}")


if __name__ == "__main__":
    main()
