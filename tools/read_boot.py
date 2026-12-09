import time, sys
import serial

port = "COM9"
out = r"C:\Users\xiao1\Desktop\esp32\pet_companion\boot_log.txt"
ser = serial.Serial(port, 115200, timeout=0.2)
ser.dtr = False
ser.rts = False
time.sleep(0.3)
# 单次复位（拉低 EN），随后不再触碰 DTR/RTS
ser.rts = True
time.sleep(0.15)
ser.rts = False
t0 = time.time()
buf = []
while time.time() - t0 < 45:
    data = ser.read(4096)
    if data:
        buf.append(data)
    else:
        time.sleep(0.05)
ser.close()
raw = b"".join(buf)
open(out, "wb").write(raw)
print("bytes", len(raw))
