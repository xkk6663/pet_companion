p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_log.txt"
text = open(p, "rb").read().decode("utf-8", "replace")
lines = text.splitlines()
print("lines", len(lines))
keys = ("rst:", "BOOT_GUARD", "SAFE", "UI_BINFONT", "MI_", "catalog", "CAT", "miniapp",
        "TAB_APPS", "PageManager", "boot done", "WEB:", "wifi", "Guru", "panic", "abort",
        "LVGL", "UI ")
for l in lines:
    if any(k in l for k in keys):
        print(l)
print("--- tail ---")
print("\n".join(lines[-20:]))
