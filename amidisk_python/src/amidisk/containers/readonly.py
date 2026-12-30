"""Containers that are only read: qcow (version 1), VHDX and compressed
floppy and hard disk files (.adz, .hdz, .dms)."""

import array
import struct
import sys
import tempfile
import zlib

from ..blkdev import BlockDeviceError
from . import dms
from .base import BlockMappedBlkDev, Cache, ContainerBlkDev, HostFile, is_zero


def _no_writing(dev, what):
    if not dev.read_only:
        raise dev._refuse("%s can only be read" % what)


# ------------------------------------------------------------- qcow1

class QcowBlkDev(BlockMappedBlkDev):
    container = "qcow"

    def __init__(self, path, read_only=True, opener=None):
        super().__init__(path, read_only)
        _no_writing(self, "qcow version 1 images")
        self.file = HostFile(path)
        try:
            self._open(opener)
        except BaseException:
            self.close()
            raise

    def _open(self, opener):
        head = self.file.read_padded(0, 48)
        _magic, version, back_off, back_len, _mtime, size, bits, l2_bits, _, crypt, l1_off = \
            struct.unpack(">4sIQIIQBBHIQ", head)
        if version != 1 or self.file.size < 48:
            raise self._bad("no header")
        if crypt:
            raise self._refuse("encrypted qcow images are not supported")
        if not 9 <= bits <= 16 or not 6 <= l2_bits <= 13 or size >= 1 << 62:
            raise self._bad("header")
        self.bits = bits
        self.unit = 1 << bits
        self.per_table = 1 << l2_bits
        self._set_size(size)
        tables = -(-size // (self.unit * self.per_table))
        if l1_off + tables * 8 > self.file.size:
            raise self._bad("L1 table")
        self.l1 = self._words(l1_off, tables)
        self._tables = Cache()
        self._unpacked = Cache()
        self.backing_name = None
        if back_off:
            if back_len > 1023:
                raise self._bad("name of the backing file")
            self.backing_name = self.file.read(back_off, back_len).decode(
                "utf-8", "surrogateescape")
            self.backing = opener(self.backing_name, None)

    def _words(self, off, count):
        out = array.array("Q", self.file.read(off, count * 8))
        if sys.byteorder == "little":
            out.byteswap()
        return out

    def describe(self):
        return "qcow v1, %d byte clusters" % self.unit + (
            ", backing file %s" % self.backing_name if self.backing else "")

    def _entry(self, index):
        number, slot = divmod(index, self.per_table)
        off = self.l1[number]
        if not off:
            return 0
        table = self._tables.get(off)
        if table is None:
            table = self._words(off, self.per_table)
            self._tables.put(off, table, self.per_table * 8)
        return table[slot]

    def _map(self, index):
        entry = self._entry(index)
        if not entry:
            return None
        return self.PACKED if entry >> 63 else entry

    def _load(self, index):
        entry = self._entry(index)
        data = self._unpacked.get(entry)
        if data is None:
            size = entry >> (63 - self.bits) & (self.unit - 1)
            packed = self.file.read(entry & ((1 << (63 - self.bits)) - 1), size)
            try:
                data = zlib.decompressobj(-15).decompress(packed, self.unit)
            except zlib.error as ex:
                raise self._bad("compressed cluster: %s" % ex) from None
            if len(data) != self.unit:
                raise self._bad("compressed cluster is too short")
            self._unpacked.put(entry, data, self.unit)
        return data


# ------------------------------------------------------------- VHDX

def _guid(text):
    a, b, c, d, e = text.split("-")
    return struct.pack("<IHH", int(a, 16), int(b, 16), int(c, 16)) + bytes.fromhex(d + e)


REGION_BAT = _guid("2DC27766-F623-4200-9D64-115E9BFD4A08")
REGION_METADATA = _guid("8B7CA206-4790-4B9A-B8FE-575F050F886E")
ITEM_FILE = _guid("CAA16737-FA36-4D43-B3B6-33F0AA44E76B")
ITEM_SIZE = _guid("2FA54224-CD1B-4876-B211-5DBED83BF4B8")
ITEM_SECTOR = _guid("8141BF1D-A96F-4709-BA47-F233A8FAAB5F")
ITEM_PHYSICAL = _guid("CDA348C7-445D-4471-9CC9-E9885251C556")
ITEM_PAGE83 = _guid("BECA12AB-B2E6-4523-93EF-C309E000C746")
KNOWN_ITEMS = (ITEM_FILE, ITEM_SIZE, ITEM_SECTOR, ITEM_PHYSICAL, ITEM_PAGE83)


def _crc32c_table():
    table = []
    for i in range(256):
        for _ in range(8):
            i = i >> 1 ^ (0x82F63B78 if i & 1 else 0)
        table.append(i)
    return table


def _checksum_ok(raw):
    """CRC-32C of a structure whose own field (bytes 4..7) counts as zero."""
    table = _crc32c_table()
    crc = 0xFFFFFFFF
    for byte in raw[:4] + bytes(4) + raw[8:]:
        crc = crc >> 8 ^ table[(crc ^ byte) & 255]
    return crc ^ 0xFFFFFFFF == struct.unpack_from("<I", raw, 4)[0]


class VHDXBlkDev(BlockMappedBlkDev):
    container = "vhdx"

    def __init__(self, path, read_only=True):
        super().__init__(path, read_only)
        _no_writing(self, "VHDX images")
        self.file = HostFile(path)
        try:
            self._open()
        except BaseException:
            self.close()
            raise

    def _open(self):
        best = None
        for at in (64 << 10, 128 << 10):
            raw = self.file.read_padded(at, 4096)
            if raw[:4] == b"head" and _checksum_ok(raw):
                sequence = struct.unpack_from("<Q", raw, 8)[0]
                if best is None or sequence > best[0]:
                    best = (sequence, raw)
        if best is None:
            raise self._bad("no valid header")
        raw = best[1]
        if struct.unpack_from("<H", raw, 66)[0] != 1:
            raise self._refuse("this VHDX version is not supported")
        if any(raw[48:64]):
            raise self._refuse("the VHDX image was not closed properly and has a log to replay "
                               "('qemu-img check -r all' does that)")
        regions = self._regions()
        if REGION_BAT not in regions or REGION_METADATA not in regions:
            raise self._bad("region table")
        self._metadata(*regions[REGION_METADATA])
        chunk = (self.sector << 23) // self.unit
        blocks = -(-self.size // self.unit)
        entries = blocks + (blocks - 1) // chunk if blocks else 0
        bat_at, bat_len = regions[REGION_BAT]
        if entries * 8 > bat_len or bat_at + entries * 8 > self.file.size:
            raise self._bad("block table")
        self.bat = array.array("Q", self.file.read(bat_at, entries * 8))
        if sys.byteorder == "big":
            self.bat.byteswap()
        self.chunk = chunk

    def _regions(self):
        for at in (192 << 10, 256 << 10):
            raw = self.file.read_padded(at, 64 << 10)
            count = struct.unpack_from("<I", raw, 8)[0]
            if raw[:4] != b"regi" or count > 2047 or not _checksum_ok(raw):
                continue
            out = {}
            for i in range(count):
                guid, off, length, required = struct.unpack_from("<16sQII", raw, 16 + i * 32)
                if guid in (REGION_BAT, REGION_METADATA):
                    out[guid] = (off, length)
                elif required & 1:
                    raise self._refuse("the VHDX image uses an unknown required region")
            return out
        raise self._bad("no valid region table")

    def _metadata(self, at, length):
        raw = self.file.read(at, 64 << 10)
        count = struct.unpack_from("<H", raw, 10)[0]
        if raw[:8] != b"metadata" or count > 2047:
            raise self._bad("metadata table")
        items = {}
        for i in range(count):
            guid, off, size, flags = struct.unpack_from("<16sIII", raw, 32 + i * 32)
            if guid in KNOWN_ITEMS:
                if size < 4 or size > 64 or off + size > length:
                    raise self._bad("metadata item")
                items[guid] = self.file.read(at + off, size)
            elif flags & 4 and not flags & 1:
                if guid == _guid("A8D35F2D-B30B-454D-ABF7-D3D84834AB0C"):
                    continue        # parent locator, refused below
                raise self._refuse("the VHDX image uses an unknown required metadata item")
        try:
            self.unit, flags = struct.unpack("<II", items[ITEM_FILE])
            size = struct.unpack("<Q", items[ITEM_SIZE])[0]
            self.sector = struct.unpack("<I", items[ITEM_SECTOR])[0]
        except (KeyError, struct.error):
            raise self._bad("metadata") from None
        if flags & 2:
            raise self._refuse("differencing VHDX images are not supported")
        if (not 1 << 20 <= self.unit <= 256 << 20 or self.unit & (self.unit - 1)
                or self.sector not in (512, 4096) or size > 64 << 40):
            raise self._bad("metadata")
        self.fixed = bool(flags & 1)
        self._set_size(size)

    def describe(self):
        return "vhdx, %s, %d MB blocks" % ("fixed" if self.fixed else "dynamic", self.unit >> 20)

    def _map(self, index):
        entry = self.bat[index + index // self.chunk]
        state = entry & 7
        if state in (0, 1, 2, 3):
            return None
        if state != 6:
            raise self._bad("block state %d" % state)
        return entry >> 20 << 20


# ------------------------------------------------------------- compressed files

class UnpackedBlkDev(ContainerBlkDev):
    """A compressed image, unpacked when it is opened: up to RAM_BYTES in
    memory, a larger one in a temporary file that vanishes on close."""

    RAM_BYTES = 64 << 20

    def __init__(self, path, read_only=True):
        super().__init__(path, read_only)
        _no_writing(self, "compressed images")
        self.store = tempfile.SpooledTemporaryFile(max_size=self.RAM_BYTES,
                                                   prefix="amidisk-unpacked-")
        try:
            size = 0
            for part in self._unpack():
                size += len(part)
                if is_zero(part):
                    self.store.seek(len(part), 1)       # stays sparse
                else:
                    self.store.write(part)
            if size:
                self.store.seek(size - 1)
                last = self.store.read(1)
                self.store.seek(size - 1)
                self.store.write(last or b"\0")
            self._set_size(size)
        except BaseException:
            self.close()
            raise

    def _pread(self, off, n):
        self.store.seek(off)
        data = self.store.read(n)
        if len(data) != n:
            raise BlockDeviceError("%s: short read" % self.path)
        return data

    def close(self):
        self.store.close()
        super().close()


class GzipBlkDev(UnpackedBlkDev):
    container = "gzip"

    def _unpack(self):
        chunk = 1 << 20
        with open(self.path, "rb") as fh:
            decoder = zlib.decompressobj(31)
            data = fh.read(chunk)
            try:
                while True:
                    part = decoder.decompress(data, chunk)
                    if part:
                        yield part
                    if decoder.eof:
                        # further members and zero padding may follow
                        data = decoder.unused_data.lstrip(b"\0")
                        while not data:
                            data = fh.read(chunk)
                            if not data:
                                return
                            data = data.lstrip(b"\0")
                        decoder = zlib.decompressobj(31)
                        continue
                    data = decoder.unconsumed_tail
                    if not data:
                        data = fh.read(chunk)
                        if not data and not part:
                            raise self._bad("truncated")
            except zlib.error as ex:
                raise self._bad(str(ex)) from None


class DMSBlkDev(UnpackedBlkDev):
    container = "dms"

    def _unpack(self):
        with open(self.path, "rb") as fh:
            data = fh.read(64 << 20)
        try:
            yield from dms.unpack(data)
        except dms.DMSError as ex:
            raise self._refuse(str(ex)) from None
