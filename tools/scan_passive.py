p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_passive.txt"
text = open(p, "rb").read().decode("utf-8", "replace")
lines = text.splitlines()
print("lines", len(lines))
for l in lines:
    if any(k in l for k in ("rst:", "SAFE", "self-heal", "MI_CAT", "MI_SCREEN", "catalog",
                            "miniapp_runtime", "boot done", "WEB:", "Guru", "panic", "abort")):
        print(l)
