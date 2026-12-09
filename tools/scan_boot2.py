p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_log.txt"
text = open(p, 'rb').read().decode('utf-8', 'replace')
lines = text.splitlines()
keys = ("MI_", "SAFE", "safe", "miniapp", "CAT", "page", "LVGL", "ui", "UI")
for l in lines:
    if any(k in l for k in ("MI_", "SAFE", "miniapp", "catalog", "CAT_", "panic", "Guru", "abort")):
        print(l)
print("---- last 15 ----")
print("\n".join(lines[-15:]))
