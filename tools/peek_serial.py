import time, serial
ser = serial.Serial("COM9", 115200, timeout=0.2)
ser.dtr = False
ser.rts = False
t0 = time.time()
out = []
while time.time() - t0 < 70:
    d = ser.read(4096)
    if d:
        out.append(d)
    else:
        time.sleep(0.05)
ser.close()
raw = b"".join(out)
open(r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_passive.txt", "wb").write(raw)
print("bytes", len(raw))
