import os, re
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\ui_run.txt"
if not os.path.exists(p):
    print("NO LOG"); raise SystemExit
raw = open(p, "rb").read()
text = raw.decode("utf-8", "replace")
lines = text.splitlines()
print("bytes", len(raw), "lines", len(lines))
keys = ("MINIAPP_RT", "MI_MODULES", "MI_SCREEN", "MI_CAT", "MI_STORE", "Guru", "panic",
        "abort", "no_entry", "failed", "error", "not found", "PAGE_STORE", "STORE")
for l in lines:
    if any(k in l for k in keys):
        print(l)
print("--- tail ---")
print("\n".join(lines[-25:]))
