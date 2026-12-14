#!/usr/bin/env python3
# Scratch disks for QEMU, laid out as kernel/include/block.h describes.
#
#   scripts/scratch-disk.py make <image> [tag]
#       a fresh 1 MiB disk: sector 0 holds BLOCK_TEST_MAGIC, then `tag`
#       (so `disk read` can tell two apart); sector s >= 1 holds the 32-bit
#       little-endian words s * 128 + i, i = 0..127
#   scripts/scratch-disk.py check <image> [first count]
#       exit 0 if every sector s >= 1 still holds that pattern, but for
#       `count` sectors from `first` on, which must hold its bitwise NOT
#       (what the KTEST writes); else name the sectors that don't
import struct
import sys

MAGIC = b"myos test disk: the kernel's KTESTs write to it\n"
SECTORS = 2048


def words(s, inverted=False):
    return [(~(s * 128 + i) if inverted else s * 128 + i) & 0xFFFFFFFF for i in range(128)]


def main():
    cmd, path = sys.argv[1], sys.argv[2]
    if cmd == "make":
        tag = sys.argv[3].encode() if len(sys.argv) > 3 else b""
        with open(path, "wb") as f:
            f.write((MAGIC + tag).ljust(512, b"\0"))
            for s in range(1, SECTORS):
                f.write(struct.pack("<128I", *words(s)))
        return 0
    if cmd == "check":
        first, count = (int(sys.argv[3]), int(sys.argv[4])) if len(sys.argv) > 4 else (0, 0)
        data = open(path, "rb").read()
        bad = [s for s in range(1, SECTORS)
               if struct.unpack_from("<128I", data, s * 512) != tuple(words(s, first <= s < first + count))]
        if bad:
            print(f"sectors {bad[:20]}{' ...' if len(bad) > 20 else ''} of {path} are wrong")
            return 1
        return 0
    sys.exit(f"usage: {sys.argv[0]} make <image> [tag] | check <image> [first count]")


sys.exit(main())
