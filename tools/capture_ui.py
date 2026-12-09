import time, serial
ser = serial.Serial("COM9", 115200, timeout=0.3)
ser.dtr = False
ser.rts = False
time.sleep(0.3)
ser.rts = True
time.sleep(0.15)
ser.rts = False
path = r"C:\Users\xiao1\Desktop\esp32\pet_companion\ui_run.txt"
f = open(path, "wb")
t0 = time.time()
while time.time() - t0 < 240:
    d = ser.read(4096)
    if d:
        f.write(d)
        f.flush()
    else:
        time.sleep(0.05)
f.close()
ser.close()
print("done")
