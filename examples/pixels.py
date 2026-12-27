# SPDX-License-Identifier: GPL-2.0-only
# In Usherb: python /root/pixels.py. Press Enter to return to Bash.
import mmap
import os

if os.uname().sysname != "Usherb":
    raise SystemExit("Run this example in the Usherb VM")

width, height = 800, 600
stride = width * 4
with open("/dev/fb0", "r+b", buffering=0) as device:
    with mmap.mmap(device.fileno(), height * stride, flags=mmap.MAP_SHARED,
                   prot=mmap.PROT_READ | mmap.PROT_WRITE) as screen:
        # A pixel is four bytes: blue, green, red, unused.
        for y in range(height):
            pixel = bytes((180, y * 255 // height, 24, 0))
            screen[y * stride:(y + 1) * stride] = pixel * width
        for y in range(250, 350):
            offset = y * stride + 350 * 4
            screen[offset:offset + 400] = b"\xff\xff\xff\x00" * 100
        assert screen[300 * stride + 400 * 4] == 255
        input()
