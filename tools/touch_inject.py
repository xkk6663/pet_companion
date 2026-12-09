"""通过局域网注入触摸：tap / down / move / up。用法:
py tools/touch_inject.py tap 400 240
py tools/touch_inject.py swipe 600 300 200 300
"""
import base64
import sys
import time
import urllib.request

AUTH = "Basic " + base64.b64encode(b"admin:800180Xiao").decode()
BASE = "http://10.115.126.252"


def send(x, y, e):
    req = urllib.request.Request(
        "%s/api/miniapp/touch?x=%d&y=%d&e=%d" % (BASE, x, y, e),
        headers={"Authorization": AUTH},
    )
    try:
        urllib.request.urlopen(req, timeout=5).read()
    except Exception as exc:  # 接口会挂住，超时正常
        print("touch", x, y, e, "->", exc)


cmd = sys.argv[1]
if cmd == "tap":
    x, y = int(sys.argv[2]), int(sys.argv[3])
    send(x, y, 0)
    time.sleep(0.06)
    send(x, y, 2)
elif cmd == "swipe":
    x1, y1, x2, y2 = (int(v) for v in sys.argv[2:6])
    send(x1, y1, 0)
    steps = 6
    for i in range(1, steps + 1):
        send(x1 + (x2 - x1) * i // steps, y1 + (y2 - y1) * i // steps, 1)
        time.sleep(0.02)
    send(x2, y2, 2)
print("done")
