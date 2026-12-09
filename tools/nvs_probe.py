import zlib, struct
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_read.bin"
data = bytearray(open(p, "rb").read())
print("size", len(data))

def entries(buf):
    page_sz = 4096
    for base in range(0, len(buf), page_sz):
        for off in range(64, page_sz, 32):
            e = buf[base + off: base + off + 32]
            if len(e) < 32:
                continue
            if e[0] == 0xFF:
                continue
            yield base + off, e

for off, e in entries(data):
    if b"bootg" in e or b"cnt" in e:
        ns, typ, span, chunk = e[0], e[1], e[2], e[3]
        crc = struct.unpack("<I", e[4:8])[0]
        key = e[8:24].split(b"\x00")[0]
        val = e[24:32]
        print(hex(off), "ns", hex(ns), "type", hex(typ), "span", span, "key", key, "val", val.hex(), "crc", hex(crc))
        for label, c in [
            ("init0", zlib.crc32(bytes(e[4:32])) & 0xFFFFFFFF),
            ("initFF", (zlib.crc32(bytes(e[4:32]), 0xFFFFFFFF) ^ 0xFFFFFFFF) & 0xFFFFFFFF),
            ("initFFplain", zlib.crc32(bytes(e[4:32]), 0xFFFFFFFF) & 0xFFFFFFFF),
            ("full", zlib.crc32(bytes(e)) & 0xFFFFFFFF),
        ]:
            print("   ", label, hex(c), "MATCH" if c == crc else "")
