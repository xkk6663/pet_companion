import os
import time
import serial

port = "COM9"
out = r"C:\Users\xiao1\Desktop\esp32\pet_companion\serial_live.txt"
stop = r"C:\Users\xiao1\Desktop\esp32\pet_companion\serial_stop.flag"

if os.path.exists(stop):
    os.remove(stop)

ser = serial.Serial(port, 115200, timeout=0.2)
ser.dtr = False
ser.rts = False
time.sleep(0.3)
# 只复位这一次，之后 DTR/RTS 全程不再触碰
ser.rts = True
time.sleep(0.15)
ser.rts = False

t0 = time.time()
f = open(out, "wb", buffering=0)
while not os.path.exists(stop):
    data = ser.read(8192)
    if data:
        f.write(("[%7.2fs] " % (time.time() - t0)).encode())
        f.write(data.replace(b"\r\n", b"\n"))
ser.close()
f.close()
