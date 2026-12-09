import time
import serial

port = "COM9"
out = r"C:\Users\xiao1\Desktop\esp32\pet_companion\ui_tap.txt"
ser = serial.Serial(port, 115200, timeout=0.2)
ser.dtr = False
ser.rts = False
time.sleep(0.3)
# 单次复位，之后不再触碰 DTR/RTS
ser.rts = True
time.sleep(0.15)
ser.rts = False
t0 = time.time()
f = open(out, "wb", buffering=0)
while time.time() - t0 < 200:
    data = ser.read(4096)
    if data:
        f.write(("[%6.2fs] " % (time.time() - t0)).encode())
        f.write(data.replace(b"\r\n", b"\n"))
ser.close()
f.close()
print("done", time.time() - t0)
