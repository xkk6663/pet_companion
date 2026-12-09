p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_log.txt"
data = open(p, 'rb').read()
print("size", len(data))
try:
    text = data.decode('utf-8', 'replace')
except Exception as e:
    text = repr(e)
lines = text.splitlines()
print("lines", len(lines))
keys = ("MI_CAT", "catalog", "miniapp", "MI_MOD", "panic", "abort", "Guru", "boot done",
        "web_server", "wifi", "got ip", "rst:", "Boot")
hits = [l for l in lines if any(k in l for k in keys)]
print("hits", len(hits))
print("\n".join(hits[:80]))
print("---- tail ----")
print("\n".join(lines[-30:]))
