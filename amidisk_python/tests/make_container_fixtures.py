#!/usr/bin/env python3
"""Makes the images in data/test/containers:  make_container_fixtures.py [OUT_DIR]

Needs qemu-img, qemu-io and chdman. The DMS file comes from the small packer
below, which uses every packing mode of the format.
"""

import gzip
import os
import shutil
import struct
import subprocess
import sys
import tempfile

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(TEST_DIR))
sys.path.insert(0, os.path.join(os.path.dirname(TEST_DIR), "src"))

from amidisk import open_image  # noqa: E402
from amidisk.cli import main as amidisk  # noqa: E402
from amidisk.containers import dms  # noqa: E402

TRACK = 11264


# ------------------------------------------------------------- DMS packer

class BitWriter:
    def __init__(self):
        self.value = self.count = 0

    def put(self, value, n):
        self.value = self.value << n | value
        self.count += n

    def bytes(self):
        pad = -self.count % 8
        return (self.value << pad).to_bytes((self.count + pad) // 8, "big")


def rle(data):
    out = bytearray()
    pos = 0
    while pos < len(data):
        run = 1
        while run < 0xFFFF and data[pos : pos + run + 1] == data[pos : pos + 1] * (run + 1):
            run += 1
        if run > 254:
            out += bytes([0x90, 0xFF, data[pos], run >> 8, run & 255])
        elif run > 3:
            out += bytes([0x90, run, data[pos]])
        else:
            run = 1
            out += b"\x90\0" if data[pos] == 0x90 else data[pos : pos + 1]
        pos += run
    return bytes(out)


def prefix(value):
    """Code of the upper six bits of a position: (bits, length)."""
    first = dms._D_CODE.index(value)
    n = dms._D_LEN[first]
    return first >> (8 - n), n


class Packer:
    """Greedy matching in the same window that the decoder uses."""

    def __init__(self, window, longest, reach):
        self.window, self.longest, self.reach = window, longest, reach
        self.seen = {}

    def tokens(self, data):
        w = self.window
        pos = 0
        while pos < len(data):
            key = data[pos : pos + 3]
            at = self.seen.get(key)
            self.seen[key] = w.loc
            count = distance = 0
            if at is not None and w.loc - at <= self.reach:
                distance = w.loc - at - 1
                text = {}
                while count < min(self.longest, len(data) - pos):
                    src = at + count
                    byte = text.get(src, w.text[src & w.mask])
                    if byte != data[pos + count]:
                        break
                    text[w.loc + count] = byte
                    count += 1
            if count >= 3:
                w.copy(distance, count, bytearray())
                yield count, distance
            else:
                count = 1
                w.put(data[pos], bytearray())
                yield 0, data[pos]
            pos += count


class DMSPacker:
    def __init__(self):
        self.decoders = dms._Decoders()
        self.decoders.deep = dms._Deep()
        self.quick = Packer(self.decoders.quick, 5, 0x100)
        self.medium = Packer(self.decoders.medium, 60, 0x3F00)
        self.deep = Packer(self.decoders.deep.window, 60, 0x3F00)
        self.heavy = Packer(self.decoders.heavy.window, 200, 0x0F00)
        self.last = 0

    def pack(self, mode, data):
        """(packed, size between the two steps, flags)"""
        if mode == 0:
            return data, len(data), 1
        middle = rle(data)
        if mode == 1:
            return middle, len(middle), 1
        out = BitWriter()
        if mode == 2:
            for count, value in self.quick.tokens(middle):
                if count:
                    out.put(count - 2, 3)
                    out.put(value, 8)
                else:
                    out.put(1 << 8 | value, 9)
            self.quick.window.loc += 5
        elif mode == 3:
            for count, value in self.medium.tokens(middle):
                if count:
                    out.put(0, 1)
                    out.put(*prefix(count - 3))
                    out.put(*prefix(value >> 8))
                    out.put(value & 255, 8)
                else:
                    out.put(1 << 8 | value, 9)
            self.medium.window.loc += 66
        elif mode == 4:
            tree = self.decoders.deep
            for count, value in self.deep.tokens(middle):
                symbol = count + 253 if count else value
                node, path = tree.parent[symbol + tree.T], []
                while node != tree.ROOT:
                    path.append(node - tree.son[tree.parent[node]])
                    node = tree.parent[node]
                for bit in reversed(path):
                    out.put(bit, 1)
                tree._update(symbol)
                if count:
                    out.put(*prefix(value >> 8))
                    out.put(value & 255, 8)
            self.deep.window.loc += 60
        else:
            self._heavy(mode == 6, middle, out)
        return out.bytes(), len(middle), 7 if mode >= 5 else 1

    def _heavy(self, big, data, out):
        self.heavy.window.mask = 0x1FFF if big else 0x0FFF
        chars = [8] * 2 + [9] * 508
        places = [3] + [4] * 14 if big else [3] * 2 + [4] * 12
        for lengths, count_bits, length_bits in ((chars, 9, 5), (places, 5, 4)):
            out.put(len(lengths), count_bits)
            for n in lengths:
                out.put(n, length_bits)

        def code(lengths, symbol):
            n = lengths[symbol]
            value = 0
            for k in range(1, n):
                value = (value + lengths.count(k)) << 1
            return value + lengths[:symbol].count(n), n

        for count, value in self.heavy.tokens(data):
            if not count:
                out.put(*code(chars, value))
                continue
            out.put(*code(chars, count + 253))
            if value == self.last:
                out.put(*code(places, len(places) - 1))
            else:
                n = value.bit_length()
                out.put(*code(places, n))
                if n > 1:
                    out.put(value & (1 << (n - 1)) - 1, n - 1)
                self.last = value


def make_dms(disk):
    packer = DMSPacker()
    body = bytearray()

    def track(number, data, mode, reset=False):
        packed, middle, flags = packer.pack(mode, data)
        if reset:
            flags &= ~1
        head = b"TR" + struct.pack(">HHHHHBBHH", number, 0, len(packed), middle, len(data), flags,
                                   mode, sum(data) & 0xFFFF, dms.crc16(packed))
        body.extend(head + struct.pack(">H", dms.crc16(head)) + packed)

    track(0xFFFF, b"a banner, not a part of the disk\n", 0)
    for i in range(80):
        reset = i % 20 == 19
        track(i, disk[i * TRACK : (i + 1) * TRACK], i % 7, reset)
        if reset:
            packer = DMSPacker()
    track(80, b"FILE_ID.DIZ text\n", 1)
    head = struct.pack(">4s4xIIHHIIHHIIIHHHHH", b"DMS!", 0, 0, 0, 79, len(body), len(disk),
                       0, 0, 0, 0, 0, 0, 111, 1, 6, 0)[:54]
    head = head.ljust(54, b"\0")
    return head + struct.pack(">H", dms.crc16(head[4:54])) + bytes(body)


# ------------------------------------------------------------- the disk

def make_disk(path):
    assert amidisk(["create", path, "--size", "3M", "--layout",
                    "DH0:1500K:ffs-intl:System:boot,DH1:*:ofs:Work"]) == 0
    with open_image(path, writable=True) as img:
        vol = img.get_volume("DH0").mount()
        vol.makedirs("docs")
        vol.write_file("docs/hello.txt", b"hello container\n")
        vol.write_file("docs/text", b"".join(b"line %d\n" % i for i in range(9000)))
        noise = b"".join(struct.pack("<I", i * 2654435761 & 0xFFFFFFFF) for i in range(5000))
        vol.write_file("noise", noise)


def main(out):
    os.makedirs(out, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="amidisk-fixtures-")

    def run(*args, check=True):
        subprocess.run(args, check=check, cwd=tmp, stdout=subprocess.DEVNULL)

    try:
        disk = os.path.join(tmp, "disk.hdf")
        make_disk(disk)
        convert = ("qemu-img", "convert", "-f", "raw", "disk.hdf", "-O")
        run(*convert, "qcow2", "-c", "-o", "cluster_size=16k,compat=0.10", "zlib.qcow2")
        run(*convert, "qcow2", "-c", "-o", "cluster_size=16k,compression_type=zstd", "zstd.qcow2")
        run(*convert, "vpc", "-o", "force_size=on", "dynamic.vhd")
        run(*convert, "vdi", "dynamic.vdi")
        run(*convert, "vmdk", "sparse.vmdk")
        run(*convert, "vmdk", "-o", "subformat=streamOptimized", "stream.vmdk")
        run(*convert, "vhdx", "-o", "block_size=1M", "dynamic.vhdx")
        # qemu-img 11.1 writes a good compressed qcow image and exits with 1
        run(*convert, "qcow", "-c", "v1.qcow", check=False)
        run("chdman", "createhd", "-i", "disk.hdf", "-o", "disk.chd", "-chs", "12,16,32")
        with open(disk, "rb") as fh:
            fh.seek(64 << 10)
            part = fh.read(256 << 10)
        with open(os.path.join(tmp, "part"), "wb") as fh:
            fh.write(part)
        # the overlay holds a part of the disk, the rest comes from disk.hdf
        run("qemu-img", "create", "-f", "qcow2", "-b", "disk.hdf", "-F", "raw", "overlay.qcow2")
        run("qemu-io", "-c", "write -s part 64k 256k", "overlay.qcow2")
        with open(os.path.join(REPO, "data", "test", "ffs-intl-amidisk.adf"), "rb") as fh:
            adf = fh.read()
        with open(os.path.join(tmp, "all-modes.dms"), "wb") as fh:
            fh.write(make_dms(adf))
        os.remove(os.path.join(tmp, "part"))
        for name in sorted(os.listdir(tmp)):
            with open(os.path.join(tmp, name), "rb") as fh:
                data = fh.read()
            with open(os.path.join(out, name + ".gz"), "wb") as fh:
                fh.write(gzip.compress(data, 9, mtime=0))
    finally:
        shutil.rmtree(tmp)


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "data", "test", "containers"))
