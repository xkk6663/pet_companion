#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把旧的单文件小应用（static/miniapps/<id>-<ver>.lua）迁移成 ESP-Claw 官方目录包。

旧布局：  static/miniapps/<id>-<ver>.lua
新布局：  static/apps/<id>/launcher.json
                        /scripts/main.lua
                        /_metadata.json

幂等：目标包已存在时跳过（--force 覆盖）。旧文件保留不删，便于回滚。

用法：
    python3 tools/migrate_legacy_miniapps.py --static /opt/pet_gateway/static
    python3 tools/migrate_legacy_miniapps.py --static /opt/pet_gateway/static --dry-run
"""

import argparse
import hashlib
import json
import re
import shutil
import sys
from pathlib import Path

ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
DEFAULT_NAMES = {
    "cloud_catch": "接方块",
    "cloud_whack": "打地鼠",
    "counter": "计数器",
    "demo_clock": "时钟",
    "test_pipe": "自检",
}
HIDDEN = {"test_pipe"}          # 探针类不显示在 APPS 列表


def build_meta(app_id: str, version: str, man: dict, files: dict) -> dict:
    return {
        "kind": "app",
        "name": app_id,
        "version": version,
        "schema_version": 1,
        "total_size": sum(len(v) for v in files.values()),
        "entry": man["entry"],
        "requires": man.get("requires") or ["screen", "touch", "input", "sound"],
        "files": ["launcher.json"] + sorted(p for p in files if p != "launcher.json"),
        "file_meta": {p: {"size": len(v), "md5": hashlib.md5(v).hexdigest()}
                      for p, v in files.items()},
    }


def migrate_one(src: Path, apps: Path, force: bool, dry: bool) -> bool:
    stem = src.stem
    if "-" in stem:
        app_id, version = stem.rsplit("-", 1)
    else:
        app_id, version = stem, "v1"
    app_id = re.sub(r"[^a-z0-9_-]+", "-", app_id.lower()).strip("-")
    if not ID_RE.match(app_id):
        print(f"[SKIP] {src.name}: id 非法（{app_id}）")
        return False

    target = apps / app_id
    if target.exists() and not force:
        print(f"[SKIP] {app_id}: 已存在")
        return False

    code = src.read_bytes()
    name = DEFAULT_NAMES.get(app_id, app_id)
    man = {
        "schema_version": 1,
        "id": app_id,
        "display_name": name,
        "version": version,
        "entry": "scripts/main.lua",
        "args": {},
        "order": 10,
        "visible": app_id not in HIDDEN,
        "builtin": False,
        "requires": ["screen", "touch", "input", "sound"],
        "catalog": {
            "description": f"{name}：迁移自旧版单文件小应用。",
            "description_i18n": {"zh-cn": f"{name}：迁移自旧版单文件小应用。"},
            "author": "pet_companion",
            "category": ["utility"],
            "tags": [],
            "peripherals": ["display", "speaker", "button"],
        },
    }
    man_raw = (json.dumps(man, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    files = {"launcher.json": man_raw, "scripts/main.lua": code}
    meta = build_meta(app_id, version, man, files)

    print(f"[MIGRATE] {src.name} -> apps/{app_id}/ (name={name}, {len(code)} B)")
    if dry:
        return True

    if target.exists():
        shutil.rmtree(target)
    (target / "scripts").mkdir(parents=True, exist_ok=True)
    # 官方发布顺序：先脚本，最后 launcher.json
    (target / "scripts" / "main.lua").write_bytes(code)
    (target / "launcher.json").write_bytes(man_raw)
    (target / "_metadata.json").write_text(
        json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return True


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--static", default="/opt/pet_gateway/static")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    static = Path(args.static)
    old = static / "miniapps"
    apps = static / "apps"
    if not old.is_dir():
        print(f"[FAIL] 旧目录不存在: {old}", file=sys.stderr)
        sys.exit(1)
    apps.mkdir(parents=True, exist_ok=True)

    n = 0
    for f in sorted(old.glob("*.lua")):
        if migrate_one(f, apps, args.force, args.dry_run):
            n += 1
    print(f"\n完成：{n} 个包迁到 {apps}")


if __name__ == "__main__":
    main()
