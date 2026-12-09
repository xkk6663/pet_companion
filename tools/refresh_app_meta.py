#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""刷新 static/apps 下已发布包的 launcher.json / _metadata.json。

用途：包元数据字段升级后（例如新增 runtime / requires），把历史包补齐。
只改 launcher.json 与 _metadata.json，不动 scripts/ 与 assets/，不改版本号。

用法：
    python tools/refresh_app_meta.py --root cloud/gateway/static/apps
    python tools/refresh_app_meta.py --root /opt/pet_gateway/static/apps
"""

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

MANIFEST_MAX = 4096
SUPPORTED_MODULES = {"screen", "input", "touch", "sound", "app",
                     "table", "string", "math", "utf8", "_G"}
REQ_RE = re.compile(r"""require\s*\(\s*['"]([^'"\s]+)['"]""")


def scan_requires(pkg: Path, man: dict) -> list:
    found = [r for r in (man.get("requires") or []) if isinstance(r, str)]
    cands = []
    entry = str(man.get("entry") or "")
    if entry:
        cands.append(pkg / entry)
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


def refresh(pkg: Path) -> str:
    man_path = pkg / "launcher.json"
    man = json.loads(man_path.read_text(encoding="utf-8"))
    man["runtime"] = man.get("runtime") or "claw-screen"
    man["requires"] = scan_requires(pkg, man)
    raw = (json.dumps(man, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    if len(raw) > MANIFEST_MAX:
        return f"skip {pkg.name}: launcher.json {len(raw)} B 超限"
    man_path.write_bytes(raw)

    files = [p for p in pkg.rglob("*") if p.is_file()
             and p.name not in ("_metadata.json",)]
    rels = sorted(p.relative_to(pkg).as_posix() for p in files)
    order = ["launcher.json"] + [r for r in rels if r != "launcher.json"]
    sizes = {r: (pkg / r).stat().st_size for r in order}
    meta = {
        "kind": "app",
        "name": pkg.name,
        "version": str(man.get("version") or "v1"),
        "schema_version": 1,
        "entry": man.get("entry"),
        "requires": man.get("requires") or [],
        "runtime": man.get("runtime"),
        "files": order,
        "file_meta": {r: {"size": sizes[r],
                          "md5": hashlib.md5((pkg / r).read_bytes()).hexdigest()}
                      for r in order},
        "total_size": sum(sizes.values()),
    }
    (pkg / "_metadata.json").write_text(
        json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")

    bad = [r for r in meta["requires"] if r not in SUPPORTED_MODULES]
    tail = f"  ⚠ 本机无 {bad}（设备会拒装）" if bad else ""
    return f"ok   {pkg.name}: runtime={meta['runtime']} requires={meta['requires']}{tail}"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="网关包目录（static/apps）")
    args = ap.parse_args()
    root = Path(args.root)
    if not root.is_dir():
        print(f"[FAIL] 目录不存在: {root}", file=sys.stderr)
        sys.exit(1)
    n = 0
    for pkg in sorted(root.iterdir()):
        if not pkg.is_dir() or pkg.name.startswith("."):
            continue
        if not (pkg / "launcher.json").is_file():
            continue
        try:
            print(refresh(pkg))
            n += 1
        except Exception as e:  # noqa: BLE001
            print(f"fail {pkg.name}: {e}", file=sys.stderr)
    print(f"\n完成：{n} 个包")


if __name__ == "__main__":
    main()
