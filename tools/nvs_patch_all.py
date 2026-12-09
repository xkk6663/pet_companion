import zlib, struct
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_read2.bin"
buf = bytearray(open(p, "rb").read())

def crc_of(e):
    return zlib.crc32(bytes(e[0:4]) + bytes(e[8:32]), 0xFFFFFFFF) & 0xFFFFFFFF

patched = 0
latest = None
for base in range(0, len(buf), 4096):
    for off in range(64, 4096, 32):
        e = buf[base + off: base + off + 32]
        if e[0] == 0xFF:
            continue
        if e[0] == 8 and e[8:11] == b"cnt" and e[1] == 4:
            e = bytearray(e)
            e[24:28] = struct.pack("<I", 0)
            struct.pack_into("<I", e, 4, crc_of(e))
            buf[base + off: base + off + 32] = e
            patched += 1
            latest = (base + off, struct.unpack("<I", e[24:28])[0])
print("patched", patched, "last", latest)
open(r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_patched2.bin", "wb").write(buf)
