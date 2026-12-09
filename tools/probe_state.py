import base64, hashlib, json, time, urllib.request

AUTH = 'Basic ' + base64.b64encode(b'admin:800180Xiao').decode()
BASE = 'http://10.115.126.252'


def get(path, timeout=25):
    req = urllib.request.Request(BASE + path, headers={'Authorization': AUTH})
    return urllib.request.urlopen(req, timeout=timeout).read()


def main():
    d = json.loads(get('/api/miniapp/list'))
    print('current=', repr(d.get('current')), 'n=', d.get('n'), 'touch=', d.get('touch'))
    a = get('/api/display/frame')
    time.sleep(2)
    b = get('/api/display/frame')
    print('frame', len(a), hashlib.md5(a).hexdigest()[:10], hashlib.md5(b).hexdigest()[:10],
          'DIFF' if a != b else 'SAME')
    open('frame_a.bin', 'wb').write(a)


main()
