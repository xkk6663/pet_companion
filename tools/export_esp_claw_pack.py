#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把云端网关发布的 App 包导出成 ESP-Claw Skills Lab 可提交的目录。

网关产物（static/apps/<id>/）本身已经是官方包结构：
    launcher.json + scripts/ + assets/ + _metadata.json
本工具做三件事：
  1. 按官方 app-package-spec.md 校验（schema_version/id/entry/icon/args/order/visible + 4096B）；
  2. 补齐商店需要的 catalog（description/category/tags），缺 icon 时给出提示但不阻断；
  3. 生成 README.md，并输出到 <out>/apps/<id>/（skills-lab 仓库的 apps/ 目录结构）。

用法：
    python tools/export_esp_claw_pack.py --src cloud/gateway/static/apps --out build/skillslab
    python tools/export_esp_claw_pack.py --src cloud/gateway/static/apps --out build/skillslab --id pomodoro
"""

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,63}$")
MANIFEST_MAX = 4096
# 本机固件真正注册的模块（screen/input/touch/sound/app + 标准库）
SUPPORTED_MODULES = {"screen", "input", "touch", "sound", "app",
                     "table", "string", "math", "utf8", "_G"}
REQ_RE = re.compile(r"""require\s*\(\s*['"]([^'"\s]+)['"]""")


def scan_requires(pkg: Path, man: dict) -> list:
    """把 requires 写准：清单里声明的 + 脚本里实际 require 的合并。"""
    found = [r for r in (man.get("requires") or []) if isinstance(r, str)]
    entry = str(man.get("entry") or "")
    cands = [pkg / entry] if entry else []
    cands += sorted((pkg / "scripts").glob("*.lua"))
    for p in cands:
        if not p.is_file():
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        for m in REQ_RE.finditer(text):
            name = m.group(1)
            if name not in found:
                found.append(name)
    return found


def die(msg: str) -> None:
    print(f"[FAIL] {msg}", file=sys.stderr)
    sys.exit(1)


def load_manifest(pkg: Path) -> dict:
    man_path = pkg / "launcher.json"
    if not man_path.is_file():
        die(f"{pkg.name}: 缺 launcher.json")
    raw = man_path.read_bytes()
    if len(raw) > MANIFEST_MAX:
        die(f"{pkg.name}: launcher.json {len(raw)} B 超过 {MANIFEST_MAX} B")
    try:
        man = json.loads(raw.decode("utf-8"))
    except Exception as e:  # noqa: BLE001
        die(f"{pkg.name}: launcher.json 不是合法 JSON: {e}")
    if not isinstance(man, dict):
        die(f"{pkg.name}: launcher.json 必须是对象")
    if man.get("schema_version") != 1:
        die(f"{pkg.name}: schema_version 必须为 1")
    if not ID_RE.match(str(man.get("id") or "")):
        die(f"{pkg.name}: id 不合法（1-63，[A-Za-z0-9_-]）")
    if man["id"] != pkg.name:
        die(f"{pkg.name}: id ({man['id']}) 与目录名不一致")
    entry = str(man.get("entry") or "")
    if not entry.endswith(".lua") or not (pkg / entry).is_file():
        die(f"{pkg.name}: entry 不合法或文件不存在: {entry!r}")
    if ".." in entry or entry.startswith("/") or "\\" in entry:
        die(f"{pkg.name}: entry 必须是包内相对路径")
    icon = man.get("icon")
    if icon and not (pkg / icon).is_file():
        print(f"[WARN] {pkg.name}: icon {icon} 不在包内，官方会回退默认图标")
    if not isinstance(man.get("args", {}), dict):
        die(f"{pkg.name}: args 必须是对象")
    if "order" in man and not isinstance(man["order"], int):
        die(f"{pkg.name}: order 必须是整数")
    if "visible" in man and not isinstance(man["visible"], bool):
        die(f"{pkg.name}: visible 必须是布尔")
    if not isinstance(man.get("catalog", {}), dict):
        print(f"[WARN] {pkg.name}: catalog 不是对象，商店页会缺描述")
    if man.get("requires") is not None and not isinstance(man["requires"], list):
        die(f"{pkg.name}: requires 必须是数组")
    return man


def ensure_catalog(man: dict) -> dict:
    cat = man.get("catalog")
    if isinstance(cat, dict) and cat.get("description"):
        return man
    desc = f"{man.get('display_name') or man['id']}：运行在 ESP32 桌面宠物上的 Lua 小应用。"
    man["catalog"] = {
        "description": desc,
        "description_i18n": {"zh-cn": desc},
        "author": "pet_companion",
        "category": ["utility"],
        "tags": [],
        "peripherals": ["display", "speaker", "button"],
    }
    return man


def readme(man: dict) -> str:
    cat = man.get("catalog") or {}
    desc = cat.get("description") or man.get("display_name") or man["id"]
    tags = "、".join(cat.get("tags") or []) or "—"
    return f"""# {man.get('display_name') or man['id']}

{desc}

## 运行环境

- 设备：ESP32-S31（800×480 触摸屏、四键 SET/MODE/VOL-/VOL+、扬声器）
- 运行时：`screen` / `input` / `touch` / `sound` / `app`（无 lvgl / network / storage）
- 每 20 ms 调用一次 `on_tick(dt)`；首帧必须 `screen.present()`

## 操作

- SET：暂停/继续
- MODE：退出（`app.exit()`）
- VOL- / VOL+：系统音量（应用不占用）
- 触摸：主要交互

## 包信息

| 字段 | 值 |
|---|---|
| id | `{man['id']}` |
| version | `{man.get('version', '')}` |
| entry | `{man['entry']}` |
| icon | `{man.get('icon') or '（无）'}` |
| order | `{man.get('order', 0)}` |
| runtime | `{man.get('runtime', 'claw-screen')}` |
| requires | `{', '.join(man.get('requires') or []) or '—'}` |
| tags | {tags} |

## 兼容性

- 本包使用 `{', '.join(man.get('requires') or []) or 'screen'}`，**不含** `lvgl / storage / json / thread`，
  因此在 pet_companion 固件上可直接运行。
- 官方生态里依赖 `lvgl` 的包需要设备具备 LVGL 运行时；pet_companion 没有该模块，
  安装阶段会被 `unsupported_module` 拒绝（格式能装，运行不了）。
"""


def export_pkg(src: Path, out_root: Path, app_id: str) -> None:
    pkg = src / app_id
    if not pkg.is_dir():
        die(f"{app_id}: 源目录不存在 {pkg}")

    man = ensure_catalog(load_manifest(pkg))
    # ★ 生态互通标注：runtime + requires 写准（官方规范"未知字段忽略"，不会拒包）
    man["runtime"] = man.get("runtime") or "claw-screen"
    man["requires"] = scan_requires(pkg, man)
    missing = [r for r in man["requires"] if r not in SUPPORTED_MODULES]
    if missing:
        print(f"[WARN] {app_id}: requires {missing} 本机没有，装到 pet_companion 会被 "
              f"unsupported_module 拒绝；目标是官方 ESP-Claw 设备时可忽略")

    dst = out_root / "apps" / app_id
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(pkg, dst, ignore=shutil.ignore_patterns("_metadata.json"))
    (dst / "launcher.json").write_text(
        json.dumps(man, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    (dst / "README.md").write_text(readme(man), encoding="utf-8")

    total = sum(p.stat().st_size for p in dst.rglob("*") if p.is_file())
    print(f"[OK] {app_id}: -> {dst} ({total} B, entry={man['entry']})")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="网关包目录（static/apps）")
    ap.add_argument("--out", required=True, help="输出根（会生成 <out>/apps/<id>/）")
    ap.add_argument("--id", action="append", default=None, help="只导出指定 id，可重复")
    args = ap.parse_args()

    src = Path(args.src)
    out = Path(args.out)
    if not src.is_dir():
        die(f"源目录不存在: {src}")
    out.mkdir(parents=True, exist_ok=True)

    ids = args.id or sorted(
        p.name for p in src.iterdir()
        if p.is_dir() and not p.name.startswith(".") and (p / "launcher.json").is_file())
    if not ids:
        die(f"{src} 下没有可导出的包（需要 launcher.json）")
    for app_id in ids:
        export_pkg(src, out, app_id)
    print(f"\n完成：{len(ids)} 个包 -> {out / 'apps'}")


if __name__ == "__main__":
    main()
