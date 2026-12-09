import zlib, struct
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_read.bin"
buf = open(p, "rb").read()

def variants(e):
    body = bytes(e[0:4]) + bytes(e[8:32])
    b2 = bytes(e[8:32])
    b3 = bytes(e[4:32])
    out = {}
    for name, b in (("head+tail", body), ("tail", b2), ("from4", b3), ("all", bytes(e))):
        out[name + "/0"] = zlib.crc32(b) & 0xFFFFFFFF
        out[name + "/FF"] = (zlib.crc32(b, 0xFFFFFFFF) ^ 0xFFFFFFFF) & 0xFFFFFFFF
    return out

# 用若干真实条目反推
samples = [0x40, 0x60, 0x840, 0x4160, 0x3be0]
for off in samples:
    e = buf[off:off+32]
    crc = struct.unpack("<I", e[4:8])[0]
    print(hex(off), "type", hex(e[1]), "stored", hex(crc))
    for k, v in variants(e).items():
        if v == crc:
            print("   MATCH", k)
