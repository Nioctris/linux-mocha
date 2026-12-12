"""Pack a mocha Android boot image v0 for `fastboot boot` (no template needed).

Usage: python3 pack_bootimg.py zImage DTB RAMDISK OUT.img
Kernel = zImage + appended DTB. Header geometry as in every working image
since speaker3 (#137, #142): page 2048, kernel 0x10008000, ramdisk 0x12000000,
second 0, tags 0x10000100, empty cmdline (bootargs come from the DTB).
Same output as experiments/pack_mocha_boot.py but without its OneDrive
template; repacking #142 from its own parts reproduces it byte for byte.
tools/unpack_bootimg.py is the inverse.
"""
import hashlib
import struct
import sys

zimage, dtb, ramdisk, out = sys.argv[1:5]
k = open(zimage, "rb").read() + open(dtb, "rb").read()
rd = open(ramdisk, "rb").read()
ps = 2048
pad = lambda b: b + b"\0" * ((-len(b)) % ps)
hdr = bytearray(ps)
hdr[0:8] = b"ANDROID!"
struct.pack_into("<8I", hdr, 8, len(k), 0x10008000, len(rd), 0x12000000,
                 0, 0, 0x10000100, ps)
# id as in experiments/pack_mocha_boot.py (the packer of all lab images):
# SHA1 over kernel, ramdisk and the three size fields
sha = hashlib.sha1()
sha.update(k)
sha.update(rd)
sha.update(struct.pack("<3I", len(k), len(rd), 0))
hdr[576:596] = sha.digest()
img = bytes(hdr) + pad(k) + pad(rd)
open(out, "wb").write(img)
print(out, len(img), hashlib.sha256(img).hexdigest())
