p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_log.txt"
text = open(p, "rb").read().decode("utf-8", "replace")
lines = text.splitlines()
print("lines", len(lines))
keys = ("rst:", "SAFE", "self-heal", "fail_count", "marked ready", "MI_CAT", "MI_SCREEN",
        "catalog init", "miniapp", "MINIAPP", "boot done", "WEB:", "Guru", "panic", "abort",
        "MONITOR", "UI ready", "page")
for l in lines:
    if any(k in l for k in keys):
        print(l)
