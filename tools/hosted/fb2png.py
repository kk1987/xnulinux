#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Convert the hosted macOS's screen (raw 32-bit BGRA rows) to a PNG.

    fb2png.py /dev/xnu-fb OUT.png    the live framebuffer (fki.ko; root: the device is 0600)
    fb2png.py DUMP OUT.png           xnu.ko's fb_dump

The dump is the raw 32-bit BGRA rows of the display's mode, and ends with 16 bytes: a 64-bit counter, odd while xnu.ko
writes the rows, then the mode's width and height.
"""
import mmap, os, stat, struct, sys, zlib

FKI_FB_MAGIC, INFO = 0x62664b46, struct.Struct('<6IQ')	# struct fki_fb_info (fki-ko/fki.h)
src, out = sys.argv[1], sys.argv[2]
fd = os.open(src, os.O_RDONLY)
if stat.S_ISCHR(os.fstat(fd).st_mode):
    magic, w, h, stride, _fmt, _, size = INFO.unpack(os.read(fd, INFO.size))
    if magic != FKI_FB_MAGIC:
        sys.exit(f'{src}: magic {magic:#x}, expected {FKI_FB_MAGIC:#x}')
    d = mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ)
    if len(d) < stride * h:
        sys.exit(f'{src}: {len(d)} bytes, expected {stride * h}')
else:
    os.close(fd)
    for _ in range(100):
        d = open(src, 'rb').read()
        if len(d) < 16:
            sys.exit(f'{src}: {len(d)} bytes, no frame')
        seq, w, h = struct.unpack('<QII', d[-16:])
        if not w or not h or w * h * 4 > len(d) - 16:
            sys.exit(f'{src}: no frame of {w} x {h} in {len(d)} bytes')
        with open(src, 'rb') as f:
            f.seek(len(d) - 16)
            after = f.read(8)
        if not seq & 1 and after == d[-16:-8]:
            break
    else:
        sys.exit(f'{src}: no whole frame in 100 reads')
    stride = w * 4
rows = bytearray()
for y in range(h):
    row = d[y * stride:y * stride + w * 4]
    rgb = bytearray(w * 3)
    rgb[0::3] = row[2::4]   # R
    rgb[1::3] = row[1::4]   # G
    rgb[2::3] = row[0::4]   # B
    rows += b'\0' + rgb
def chunk(t, b):
    return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b'')
open(out, 'wb').write(png)
