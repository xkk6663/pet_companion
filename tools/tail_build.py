import os
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\build_detached.log"
if not os.path.exists(p):
    print("NO LOG")
else:
    lines = open(p, encoding="utf-8", errors="replace").read().splitlines()
    print("lines", len(lines))
    print("\n".join(lines[-12:]))
