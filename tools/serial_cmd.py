"""串口命令探针：不开 DTR/RTS（不复位），按脚本发命令并抓回显。

用法：
  py -3 tools/serial_cmd.py "help" "touch" --wait 3
  py -3 tools/serial_cmd.py --seq "3:launch snake_game" "6:tap 400 240" --total 30

输出同时写 serial_cmd.txt。
"""
import argparse
import time
import serial

PORT = "COM9"
OUT = r"C:\Users\xiao1\Desktop\esp32\pet_companion\serial_cmd.txt"

p = argparse.ArgumentParser()
p.add_argument("plain", nargs="*", help="立即发送的命令（依次 1s 间隔）")
p.add_argument("--seq", nargs="*", default=[], help="定时命令，格式 秒:命令")
p.add_argument("--total", type=float, default=12.0, help="总监听秒数")
p.add_argument("--wait", type=float, default=1.5, help="两条 plain 命令间隔")
p.add_argument("--gate", default="", help="等到设备打印该串后再发命令（避开开机期）")
a = p.parse_args()

seq = []
t = 0.0
for c in a.plain:
    t += a.wait
    seq.append((t, c))
for s in a.seq:
    sec, _, cmd = s.partition(":")
    seq.append((float(sec), cmd))
seq.sort(key=lambda x: x[0])

ser = serial.Serial(PORT, 115200, timeout=0.2)
ser.dtr = False
ser.rts = False
time.sleep(0.3)

f = open(OUT, "wb", buffering=0)
t0 = time.time()
idx = 0
gate_at = 0.0
seen = ""
buf_all = b""
try:
    while time.time() - t0 < a.total:
        now = time.time() - t0
        data = ser.read(8192)
        if data:
            f.write(("[%7.2fs] " % now).encode())
            f.write(data.replace(b"\r\n", b"\n"))
            if a.gate and gate_at == 0.0:
                buf_all = (buf_all + data)[-4096:]
                if a.gate.encode() in buf_all:
                    gate_at = now
                    f.write(b">>> gate matched, commands start now\n")
        if a.gate and gate_at == 0.0:
            continue
        ref = gate_at if a.gate else 0.0
        while idx < len(seq) and (now - ref) >= seq[idx][0]:
            cmd = seq[idx][1]
            f.write((">>> %s\n" % cmd).encode())
            ser.write((cmd + "\r\n").encode())
            idx += 1
finally:
    ser.close()
    f.close()
print(open(OUT, "rb").read().decode("utf-8", "replace")[-8000:])
