#!/usr/bin/env python3
"""Seed corpus for the fuzzers:  make_seeds.py <out_dir>."""

import gzip
import io
import os
import random
import struct
import sys
import zipfile


def write(directory, name, data):
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, name), "wb") as f:
        f.write(data)


def block(longs, size=512, check=2):
    raw = bytearray(size)
    for i, v in longs.items():
        struct.pack_into(">I", raw, i * 4, v & 0xFFFFFFFF)
    total = sum(struct.unpack(">%dI" % (size // 4), raw))
    struct.pack_into(">I", raw, check * 4, -total & 0xFFFFFFFF)
    return raw


def rdb_image():
    img = bytearray(256 * 512)
    rdsk = {0: 0x5244534B, 1: 64, 3: 7, 4: 512, 5: 0x17, 6: 0xFFFFFFFF, 7: 1, 8: 0xFFFFFFFF,
            9: 0xFFFFFFFF, 16: 8, 17: 32, 18: 1, 32: 0, 33: 15, 34: 1, 35: 7}
    img[0:512] = block(rdsk)
    part = {0: 0x50415254, 1: 64, 3: 7, 4: 0xFFFFFFFF, 32: 16, 33: 128, 35: 1, 36: 1, 37: 32,
            38: 2, 41: 1, 42: 7, 48: 0x444F5303}
    raw = block(part)
    raw[36:40] = b"\x03DH0"
    struct.pack_into(">I", raw, 8, 0)
    struct.pack_into(">I", raw, 8, -sum(struct.unpack(">128I", raw)) & 0xFFFFFFFF)
    img[512:1024] = raw
    return bytes(img)


def tar_file():
    out = bytearray()
    for name, data, kind in (("d/", b"", b"5"), ("d/a.txt", b"hello", b"0"), ("d/e/b", b"x" * 900, b"0")):
        h = bytearray(512)
        h[0:len(name)] = name.encode()
        h[124:135] = b"%011o" % len(data)
        h[156:157] = kind
        out += h + data + bytes(-len(data) % 512)
    return bytes(out + bytes(1024))


def zip_file(method):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", method) as z:
        z.writestr("d/", b"")
        z.writestr("d/a.txt", b"hello " * 100)
        z.writestr("d/e/b", bytes(range(256)) * 3)
    return buf.getvalue()


def container_seeds(out):
    """Images and packed data for fuzz_container: the first byte is the mode."""
    folder = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                          "..", "..", "data", "test", "containers")
    for name in sorted(os.listdir(folder)):
        with gzip.open(os.path.join(folder, name)) as fh:
            data = fh.read()
        # the metadata is at the front in most formats; whole files are slow
        write(out, name[:-3] + "-ro", b"\x05" + data[: 256 << 10])
        write(out, name[:-3] + "-rw", b"\x06" + data[: 256 << 10])
        if name.startswith(("zstd", "disk.chd", "all-modes")):
            for mode in range(5):
                write(out, "%s-part%d" % (name[:-3], mode), bytes([mode | 0x38]) + data[4096:12000])
    header = struct.pack(">4sIQIIQIIQQIIQQQQII", b"QFI\xfb", 3, 0, 0, 9, 1 << 20, 0, 32, 1024, 512, 1,
                         0, 0, 0, 0, 0, 4, 104)
    write(out, "tiny-qcow2", b"\x06" + header.ljust(512, b"\0") + struct.pack(">Q", 1536).ljust(512, b"\0")
          + struct.pack(">Q", 1 << 63 | 2048).ljust(512, b"\0") + b"\0\1" * 6 + bytes(500)
          + struct.pack(">Q", 1 << 63 | 2560).ljust(512, b"\0") + b"d" * 512)


def main(out):
    container_seeds(os.path.join(out, "container"))
    # fuzz_input: the first byte selects the mode (value % 7)
    for name, method in (("zip-stored", zipfile.ZIP_STORED), ("zip-deflated", zipfile.ZIP_DEFLATED)):
        write(os.path.join(out, "input"), name, bytes([3]) + zip_file(method))
    for i, data in enumerate((b"", b"abc" * 400, bytes(range(256)) * 20)):
        write(os.path.join(out, "input"), "gzip%d" % i, bytes([6]) + gzip.compress(data, mtime=0))
    rnd = random.Random(1)
    for i in range(200):
        write(os.path.join(out, "fs"), "r%03d" % i, bytes(rnd.randrange(256) for _ in range(rnd.randrange(8, 200))))
    for mode in range(3):
        write(os.path.join(out, "image"), "rdb%d" % mode, bytes([mode]) + rdb_image())
    footer = bytearray(512)
    footer[:8] = b"conectix"
    struct.pack_into(">Q", footer, 0x30, 4096)
    struct.pack_into(">I", footer, 0x3C, 2)
    write(os.path.join(out, "image"), "vhd_fixed", b"\x03" + bytes(4096) + footer)
    struct.pack_into(">Q", footer, 0x10, 512)
    struct.pack_into(">I", footer, 0x3C, 3)
    dyn = bytearray(1024)
    dyn[:8] = b"cxsparse"
    struct.pack_into(">Q", dyn, 16, 1536)
    struct.pack_into(">II", dyn, 28, 2, 2048)
    write(os.path.join(out, "image"), "vhd_dynamic",
          b"\x03" + bytes(512) + dyn + struct.pack(">II", 4, 0xFFFFFFFF) + bytes(504) + bytes(2560) + footer)
    listings = {
        0: b"PERMSSN    UID  GID      SIZE  RATIO     STAMP           NAME\n----------\n[generic] 12 100.0% Jan  1 2020 a/b\n----------\n",
        1: b"-------\n    ..A....       12       12 100%  2020-01-01 10:00  ABCD  a/b\n-------\n",
        2: b"----------\nPath = a/b\nSize = 12\nAttributes = D\n\n",
        3: b"  Length      Date    Time    Name\n---------  ---------- -----   ----\n       12  2020-01-01 10:00   a/b\n---------\n",
        4: b"ffs-intl 12M \xc3\xa9\xc3.info",
    }
    for mode, text in listings.items():
        write(os.path.join(out, "input"), "list%d" % mode, bytes([mode]) + text)
    write(os.path.join(out, "input"), "tar", b"\x05" + tar_file())
    write(os.path.join(out, "input"), "tar_sfs", b"\x0c" + tar_file())


if __name__ == "__main__":
    main(sys.argv[1])
