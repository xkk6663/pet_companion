import base64, hashlib, json, sys, time, urllib.request

IP = "10.115.126.252"
AUTH = "Basic " + base64.b64encode(b"admin:800180Xiao").decode()

def get(path, timeout=8):
    r = urllib.request.Request("http://%s%s" % (IP, path))
    r.add_header("Authorization", AUTH)
    return urllib.request.urlopen(r, timeout=timeout).read()

app = sys.argv[1] if len(sys.argv) > 1 else "snake_game"

def snap(tag):
    b = get("/api/display/frame", timeout=8)
    h = hashlib.md5(b).hexdigest()[:8]
    open("frame_%s.bin" % tag, "wb").write(b)
    return h

t0 = time.time()
print("before", snap("before"))
try:
    r = urllib.request.Request("http://%s/api/miniapp/launch?id=%s" % (IP, app), method="POST")
    r.add_header("Authorization", AUTH)
    print("launch", urllib.request.urlopen(r, timeout=20).read()[:120])
except Exception as e:
    print("launch err", e)
for i in range(8):
    time.sleep(1.2)
    try:
        d = json.loads(get("/api/miniapp/list", timeout=6))
        print("%.1fs current=%r keys=%d touch=%d frame=%s" %
              (time.time() - t0, d["current"], d["keys"], d["touch"], snap("t%d" % i)))
    except Exception as e:
        print("%.1fs err %s" % (time.time() - t0, e))
        break
