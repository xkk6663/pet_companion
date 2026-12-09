import base64, hashlib, sys, time, urllib.request

AUTH = 'Basic ' + base64.b64encode(b'admin:800180Xiao').decode()
BASE = 'http://10.115.126.252'


def get_frame(tag):
    req = urllib.request.Request(BASE + '/api/display/frame', headers={'Authorization': AUTH})
    data = urllib.request.urlopen(req, timeout=30).read()
    open('frame_%s.bin' % tag, 'wb').write(data)
    return len(data), hashlib.md5(data).hexdigest(), data[:8].hex(' ')


a = get_frame('a')
time.sleep(2.0)
b = get_frame('b')
print('f1', a)
print('f2', b)
print('DIFF' if a[1] != b[1] else 'SAME')
