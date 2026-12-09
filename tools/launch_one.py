import base64, io, json, time, urllib.request

IP = "10.115.126.252"
AUTH = "Basic " + base64.b64encode(b"admin:800180Xiao").decode()

def before():
    return len(io.open("serial_live.txt", "rb").read().decode("utf-8", "ignore").splitlines())

n = before()
r = urllib.request.Request("http://%s/api/miniapp/launch?id=snake_game" % IP, method="POST")
r.add_header("Authorization", AUTH)
try:
    print("resp", urllib.request.urlopen(r, timeout=8).read()[:80])
except Exception as e:
    print("launch err", e)
time.sleep(10)
t = io.open("serial_live.txt", "rb").read().decode("utf-8", "ignore").splitlines()
new = t[n:]
io.open("launch_new.txt", "w", encoding="utf-8").write("\n".join(new[-120:]))
print("new lines", len(new))
try:
    d = json.loads(urllib.request.urlopen(
        urllib.request.Request("http://%s/api/miniapp/list" % IP,
                               headers={"Authorization": AUTH}), timeout=6).read())
    print("current=%r keys=%d touch=%d" % (d["current"], d["keys"], d["touch"]))
except Exception as e:
    print("list err", e)
