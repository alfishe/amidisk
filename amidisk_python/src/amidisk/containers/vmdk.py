"""VMDK (VMware): sparse and flat images in one or several files, read and
write; stream-optimized images read-only.

The layout follows VMware's "Virtual Disk Format" note: a descriptor lists
extents, a sparse extent maps grains through a grain directory and grain
tables.
"""

import array
import os
import random
import re
import struct
import sys
import zlib

from ..blkdev import BlockDeviceError
from .base import BlockMappedBlkDev, Cache, ContainerBlkDev, HostFile

MAGIC = b"KDMV"
FLAG_REDUNDANT, FLAG_ZERO_GTE = 2, 4
FLAG_COMPRESSED, FLAG_MARKERS = 1 << 16, 1 << 17
AT_END = 0xFFFFFFFFFFFFFFFF
MAX_DESCRIPTOR = 1 << 20

_EXTENT = re.compile(r'^(RW|RDONLY|NOACCESS)\s+(\d+)\s+([A-Z0-9]+)(?:\s+"([^"]*)"(?:\s+(\d+))?)?')


def _words(raw):
    out = array.array("I", bytes(raw))
    if sys.byteorder == "big":
        out.byteswap()
    return out


class SparseExtent(BlockMappedBlkDev):
    """One file with grain tables."""

    container = "vmdk"

    def __init__(self, path, read_only=True):
        super().__init__(path, read_only)
        self.file = HostFile(path, writable=not read_only)
        try:
            self._open()
        except BaseException:
            self.close()
            raise

    def _open(self):
        head = self._header(0)
        if head[8] == AT_END:       # stream-optimized: the real header is at the end
            if self.file.size < 1536:
                raise self._bad("no footer")
            head = self._header(self.file.size - 1024)
            if head[8] == AT_END:
                raise self._bad("no grain directory")
        (version, flags, capacity, grain, desc_off, desc_len, gte_per_gt,
         rgd, gd, unclean, compression) = head
        if version not in (1, 2, 3):
            raise self._refuse("VMDK version %d is not supported" % version)
        self.compressed = bool(flags & FLAG_COMPRESSED)
        self.zero_grains = bool(flags & FLAG_ZERO_GTE)
        if self.compressed and compression != 1:
            raise self._refuse("VMDK compression type %d is not supported" % compression)
        if not self.read_only:
            if self.compressed:
                raise self._refuse("stream-optimized VMDK images can only be read")
            if version == 3:
                raise self._refuse("VMDK version 3 images can only be read")
            if unclean:
                raise self._refuse("the VMDK image was not closed properly, "
                                   "it can only be read")
        if not 1 <= grain <= 1 << 15 or grain & (grain - 1):
            raise self._bad("grain size")
        if not 1 <= gte_per_gt <= 4096 or capacity >= 1 << 50:
            raise self._bad("grain tables")
        self.unit = grain * 512
        self.per_table = gte_per_gt
        self._set_size(capacity * 512)
        self.descriptor_at, self.descriptor_len = desc_off * 512, desc_len * 512
        tables = -(-capacity // (grain * gte_per_gt))
        if gd * 512 + tables * 4 > self.file.size:
            raise self._bad("grain directory behind the end of the file")
        self.gd = _words(self.file.read(gd * 512, tables * 4))
        self.rgd = None
        if flags & FLAG_REDUNDANT and rgd and not self.read_only:
            if rgd * 512 + tables * 4 > self.file.size:
                raise self._bad("redundant grain directory behind the end of the file")
            self.rgd = _words(self.file.read(rgd * 512, tables * 4))
        self._tables = Cache()
        self._unpacked = Cache()

    def _header(self, at):
        if self.file.size < at + 512:
            raise self._bad("no header")
        raw = self.file.read(at, 512)
        if raw[:4] != MAGIC:
            raise self._bad("no header")
        version, flags, capacity, grain, desc_off, desc_len, per_gt, rgd, gd, _overhead, unclean = \
            struct.unpack_from("<IIQQQQIQQQB", raw, 4)
        return (version, flags, capacity, grain, desc_off, desc_len, per_gt, rgd, gd, unclean,
                struct.unpack_from("<H", raw, 77)[0])

    def descriptor(self):
        if not self.descriptor_at or self.descriptor_len > MAX_DESCRIPTOR:
            return b""
        return self.file.read(self.descriptor_at, self.descriptor_len)

    def _table(self, index):
        table = self._tables.get(index)
        if table is None:
            at = self.gd[index]
            if not at:
                return None
            table = _words(self.file.read(at * 512, self.per_table * 4))
            self._tables.put(index, table, self.per_table * 4)
        return table

    def _entry(self, index):
        table = self._table(index // self.per_table)
        return table[index % self.per_table] if table is not None else 0

    def _map(self, index):
        entry = self._entry(index)
        if entry == 0:
            return None
        if entry == 1 and self.zero_grains:
            return self.ZERO
        return self.PACKED if self.compressed else entry * 512

    def _load(self, index):
        at = self._entry(index) * 512
        data = self._unpacked.get(at)
        if data is not None:
            return data
        _lba, size = struct.unpack("<QI", self.file.read(at, 12))
        if size > 2 * self.unit + 1024:
            raise self._bad("size of a compressed grain")
        try:
            data = zlib.decompressobj().decompress(self.file.read(at + 12, size), self.unit)
        except zlib.error as ex:
            raise self._bad("compressed grain: %s" % ex) from None
        # the last grain of a disk can be shorter
        if len(data) < min(self.unit, self.size - index * self.unit):
            raise self._bad("compressed grain is too short")
        data += bytes(self.unit - len(data))
        self._unpacked.put(at, data, self.unit)
        return data

    def _allocate(self, index, data):
        number, slot = divmod(index, self.per_table)
        table = self._table(number)
        if table is None or (self.rgd is not None and not self.rgd[number]):
            raise self._refuse("the VMDK image has no grain table for this place")
        at = -(-self.file.size // self.unit) * self.unit
        if at // 512 >= 0xFFFFFFFF:
            raise self._refuse("the VMDK extent cannot grow any further")
        self.file.write(at, data)
        raw = struct.pack("<I", at // 512)
        if self.rgd is not None:
            self.file.write(self.rgd[number] * 512 + slot * 4, raw)
        self.file.write(self.gd[number] * 512 + slot * 4, raw)
        table[slot] = at // 512


class FlatExtent:
    def __init__(self, path, read_only, offset, size):
        self.file = HostFile(path, writable=not read_only)
        self.offset = offset
        self.size = size
        if offset + size > self.file.size:
            self.close()
            raise BlockDeviceError("%s: VMDK extent is shorter than the descriptor says" % path)

    def _pread(self, off, n):
        return self.file.read(self.offset + off, n)

    def _pwrite(self, off, data):
        self.file.write(self.offset + off, data)

    def flush(self):
        self.file.flush()

    def close(self):
        self.file.close()


class ZeroExtent:
    def __init__(self, size):
        self.size = size

    def _pread(self, off, n):
        return bytes(n)

    def _pwrite(self, off, data):
        raise BlockDeviceError("a ZERO extent of a VMDK image cannot be written")

    def flush(self):
        pass

    def close(self):
        pass


class VMDKBlkDev(ContainerBlkDev):
    container = "vmdk"

    def __init__(self, path, read_only=True, opener=None):
        super().__init__(path, read_only)
        self.extents = []           # (first byte, extent)
        self.cid_at = None          # (file, offset) of the content id
        self.backing_name = None
        try:
            self._open(opener)
        except BaseException:
            self.close()
            raise

    def _open(self, opener):
        with open(self.path, "rb") as fh:
            sparse = fh.read(4) == MAGIC
            text = b"" if sparse else fh.read(MAX_DESCRIPTOR)
        if sparse:
            single = SparseExtent(self.path, self.read_only)
            self._add(single)
            text = single.descriptor()
            self._descriptor_file, self._descriptor_at = single.file, single.descriptor_at
        else:
            text = b"# Di" + text
        fields = self._parse(text)
        self.kind = fields.get("createtype", "monolithicSparse")
        self._open_parent(fields, opener)
        if sparse:
            if not self.read_only and self.kind in ("streamOptimized",):
                raise self._refuse("stream-optimized VMDK images can only be read")
        else:
            if not self.read_only:
                self.file = HostFile(self.path, writable=True)
            self._descriptor_file, self._descriptor_at = self.file, 0
            self._open_extents()
        self._set_size(sum(e.size for _, e in self.extents))
        match = re.search(rb"(?m)^CID\s*=\s*([0-9a-fA-F]{8})\s*$", text.split(b"\0")[0])
        self.content_id = match.group(1).decode().lower() if match else None
        if match:
            self.cid_at = self._descriptor_at + match.start(1)

    def _add(self, extent):
        start = sum(e.size for _, e in self.extents)
        self.extents.append((start, extent))

    def _parse(self, raw):
        fields = {}
        self._lines = []
        for line in raw.split(b"\0")[0].decode("utf-8", "surrogateescape").splitlines():
            line = line.strip()
            if _EXTENT.match(line):
                self._lines.append(line)
            elif "=" in line and not line.startswith("#"):
                key, _, value = line.partition("=")
                fields[key.strip().lower()] = value.strip().strip('"')
        return fields

    def _open_parent(self, fields, opener):
        parent = fields.get("parentcid", "ffffffff").lower()
        if parent == "ffffffff":
            return
        if not self.read_only:
            raise self._refuse("VMDK images with a parent can only be read")
        name = fields.get("parentfilenamehint")
        if not name:
            raise self._refuse("the VMDK image does not name its parent")
        self.backing_name = name
        self.backing = opener(name, "vmdk")
        if self.backing.content_id != parent:
            raise self._refuse("%s changed after this VMDK image was made from it" % name)

    def _open_extents(self):
        if not self._lines:
            raise self._bad("no extents in the descriptor")
        if len(self._lines) > 4096:
            raise self._bad("too many extents")
        folder = os.path.dirname(self.path)
        for line in self._lines:
            access, sectors, kind, name, offset = _EXTENT.match(line).groups()
            size = int(sectors) * 512
            if kind == "ZERO":
                self._add(ZeroExtent(size))
                continue
            if access == "NOACCESS" or kind not in ("SPARSE", "FLAT") or name is None:
                raise self._refuse("VMDK extents of type %s %s are not supported"
                                   % (access, kind))
            if not self.read_only and (access != "RW" or re.search(r"[/\\:]", name)):
                # do not let a descriptor choose a file somewhere else
                raise self._refuse("the VMDK extent %s can only be read" % name)
            path = os.path.join(folder, name)
            if not os.path.isfile(path):
                raise self._refuse("the VMDK extent %s is missing" % name)
            if kind == "FLAT":
                self._add(FlatExtent(path, self.read_only, int(offset or 0) * 512, size))
            else:
                extent = SparseExtent(path, self.read_only)
                self._add(extent)
                if extent.size < size:
                    raise self._bad("extent %s is smaller than the descriptor says" % name)
                extent.size = size

    def describe(self):
        text = "vmdk, %s" % self.kind
        if len(self.extents) > 1:
            text += ", %d extents" % len(self.extents)
        return text + (", backing file %s" % self.backing_name if self.backing else "")

    def _parts(self, off, n):
        """Yields (extent, offset in it, position, length)."""
        pos = 0
        for start, extent in self.extents:
            if pos < n and start <= off + pos < start + extent.size:
                inner = off + pos - start
                run = min(n - pos, extent.size - inner)
                yield extent, inner, pos, run
                pos += run

    def _pread(self, off, n):
        if len(self.extents) == 1:
            self._share_backing(self.extents[0][1], 0)
            return self.extents[0][1]._pread(off, n)
        out = bytearray(n)
        for extent, inner, pos, run in self._parts(off, n):
            self._share_backing(extent, off + pos - inner)
            out[pos : pos + run] = extent._pread(inner, run)
        return out

    def _share_backing(self, extent, start):
        if self.backing and isinstance(extent, SparseExtent) and extent.backing is None:
            extent.backing = _Window(self.backing, start)

    def _pwrite(self, off, data):
        if self.cid_at is not None:
            # a new content id tells images made from this one that it changed
            old = self.content_id
            while self.content_id == old or self.content_id == "ffffffff":
                self.content_id = "%08x" % random.getrandbits(32)
            self._descriptor_file.write(self.cid_at, self.content_id.encode())
            self.cid_at = None
        for extent, inner, pos, run in self._parts(off, len(data)):
            extent._pwrite(inner, data[pos : pos + run])

    def flush(self):
        for _, extent in self.extents:
            extent.flush()
        super().flush()

    def close(self):
        for _, extent in self.extents:
            if isinstance(extent, SparseExtent):
                extent.backing = None       # closed below, once
            extent.close()
        super().close()


class _Window:
    """The part of the backing image that lies under one extent."""

    def __init__(self, backing, start):
        self.backing, self.start = backing, start

    def read_bytes(self, off, n):
        return self.backing.read_bytes(self.start + off, n)

    def close(self):
        pass
