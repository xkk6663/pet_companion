import os, glob, time
root = r"C:\Users\xiao1\Desktop\esp32\pet_companion"
for line in open(os.path.join(root, "build_log_s17c.txt"), encoding="utf-8", errors="replace").read().splitlines()[-15:]:
    print("LOG", line)
print("--- bins ---")
for p in glob.glob(os.path.join(root, "build", "**", "*.bin"), recursive=True):
    sz = os.path.getsize(p)
    if sz > 100 * 1024:
        print(f"{sz/1024:>10.0f} KB  {os.path.relpath(p, root)}  mtime={time.strftime('%H:%M:%S', time.localtime(os.path.getmtime(p)))}")
