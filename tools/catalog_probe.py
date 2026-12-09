"""Download only script files of Skills Lab apps and list `require` targets.

Usage: py -3 tools/catalog_probe.py > catalog_requires.txt
"""
import json, os, re, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CAT = os.path.join(ROOT, "catalog_pc.json")
BASE = "https://skills-lab.esp-claw.com/raw/apps"
OUT = os.path.join(ROOT, "app_scripts_probe")
os.makedirs(OUT, exist_ok=True)

apps = json.load(open(CAT, encoding="utf-8"))
rows = []
for a in apps:
    aid = a["id"]
    mods = set()
    for f in a.get("files", []):
        if not (f.endswith(".lua") or f == "launcher.json"):
            continue
        url = f"{BASE}/{aid}/{f}"
        dst = os.path.join(OUT, aid + "_" + f.replace("/", "_"))
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
            with urllib.request.urlopen(req, timeout=20) as r:
                data = r.read().decode("utf-8", "ignore")
            open(dst, "w", encoding="utf-8").write(data)
        except Exception as e:
            rows.append((aid, f, "ERR:" + str(e), ""))
            continue
        for m in re.finditer(r'require\s*\(?\s*["\']([\w./-]+)["\']', data):
            mods.add(m.group(1))
    rows.append((aid, "", "", sorted(mods)))

with open(os.path.join(ROOT, "catalog_requires.txt"), "w", encoding="utf-8") as f:
    for aid, fail, err, mods in rows:
        if fail:
            f.write(f"{aid} {fail} {err}\n")
        else:
            f.write(f"{aid}: {', '.join(mods) if mods else '(none)'}\n")
print("done")
