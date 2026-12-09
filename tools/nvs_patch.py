import zlib, struct, shutil

src = r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_read.bin"
dst = r"C:\Users\xiao1\Desktop\esp32\pet_companion\nvs_patched.bin"
buf = bytearray(open(src, "rb").read())

def crc_of(entry):
    return zlib.crc32(bytes(entry[0:4]) + bytes(entry[8:32]), 0xFFFFFFFF) & 0xFFFFFFFF

# 校验算法：对已写条目逐个比对
mismatch = 0
checked = 0
for base in range(0, len(buf), 4096):
    for off in range(64, 4096, 32):
        e = buf[base + off: base + off + 32]
        if e[0] == 0xFF:
            continue
        stored = struct.unpack("<I", e[4:8])[0]
        checked += 1
        if crc_of(e) != stored:
            mismatch += 1
print("entries checked", checked, "mismatch", mismatch)

# 找到最新的 cnt 条目（offset 0x840, 值 0x63）
target = 0x840
e = bytearray(buf[target:target + 32])
assert e[8:11] == b"cnt", e[8:24]
print("before value", struct.unpack("<I", e[24:28])[0])
e[24:28] = struct.pack("<I", 0)
struct.pack_into("<I", e, 4, crc_of(e))
buf[target:target + 32] = e
e2 = buf[target:target + 32]
print("after value", struct.unpack("<I", e2[24:28])[0],
      "crc ok", crc_of(e2) == struct.unpack("<I", e2[4:8])[0])
open(dst, "wb").write(buf)
print("written", dst)
