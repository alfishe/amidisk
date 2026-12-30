"""VHD (Virtual PC / Hyper-V version 1): fixed and dynamic images read and
write, differencing images read-only."""

import array
import os
import struct
import sys

from ..blkdev import BlockDeviceError
from .base import BlockMappedBlkDev, HostFile

VHD_COOKIE = b"conectix"
VHD_DYN_COOKIE = b"cxsparse"
VHD_TYPE_FIXED = 2
VHD_TYPE_DYNAMIC = 3
VHD_TYPE_DIFF = 4
UNUSED = 0xFFFFFFFF


class VHDBlkDev(BlockMappedBlkDev):
    """Virtual Hard Disk container.

    A dynamic image grows by whole blocks: a sector bitmap and the data. New
    blocks take the place of the footer, which moves to the new end first; the
    table entry is written last. A process that is killed in between loses at
    most the new block.
    """

    container = "vhd"

    def __init__(self, path, read_only=True, opener=None):
        super().__init__(path, read_only)
        self.file = HostFile(path, writable=not read_only)
        try:
            self._open(opener)
        except BaseException:
            self.close()
            raise

    def _open(self, opener):
        file_size = self.file.size
        if file_size < 512:
            raise BlockDeviceError("file too small for VHD")
        footer = self.file.read(file_size - 512, 512)
        if footer[0:8] != VHD_COOKIE:
            raise BlockDeviceError("no VHD footer cookie")
        self.footer = footer
        self.footer_at = file_size - 512
        self.disk_type = struct.unpack_from(">I", footer, 0x3C)[0]
        self.current_size = struct.unpack_from(">Q", footer, 0x30)[0]
        self._set_size(self.current_size)
        if self.disk_type == VHD_TYPE_FIXED:
            # sanity: data region must fit before the footer
            if self.num_blocks * 512 > file_size - 512:
                self._set_size(file_size - 512)
        elif self.disk_type in (VHD_TYPE_DYNAMIC, VHD_TYPE_DIFF):
            if self.disk_type == VHD_TYPE_DIFF and not self.read_only:
                raise BlockDeviceError("differencing VHD images can only be read")
            self._parse_dynamic(opener)
        else:
            raise BlockDeviceError("unsupported VHD type %d" % self.disk_type)

    def _parse_dynamic(self, opener):
        data_offset = struct.unpack_from(">Q", self.footer, 0x10)[0]
        if data_offset + 1024 > self.file.size:
            raise self._bad("no dynamic header")
        dyn = self.file.read(data_offset, 1024)
        if dyn[0:8] != VHD_DYN_COOKIE:
            raise BlockDeviceError("no VHD dynamic header")
        self.table_offset = struct.unpack_from(">Q", dyn, 16)[0]
        max_entries, unit = struct.unpack_from(">II", dyn, 28)
        # the values come from the file: bound them before they size anything
        if not 512 <= unit <= 1 << 28 or unit & (unit - 1):
            raise self._bad("block size")
        if self.table_offset + max_entries * 4 > self.file.size:
            raise self._bad("block table larger than the file")
        if max_entries * unit < self.size:
            raise self._bad("block table too small")
        self.unit = self.dyn_block_size = unit
        self.bat = array.array("I", self.file.read(self.table_offset, max_entries * 4))
        if sys.byteorder == "little":
            self.bat.byteswap()
        # sector bitmap preceding each data block, padded to sectors
        self.bitmap_secs = (unit // 512 + 4095) // 4096
        if self.disk_type == VHD_TYPE_DIFF:
            self._open_parent(dyn, opener)

    def _open_parent(self, dyn, opener):
        names = []
        for i in range(8):
            code, _space, length, _, offset = struct.unpack_from(">4sIIIQ", dyn, 576 + i * 24)
            if code in (b"W2ru", b"W2ku") and length <= 4096:
                text = self.file.read(offset, length).decode("utf-16-le", "replace")
                names.append((code == b"W2ku", text.rstrip("\0").replace("\\", "/")))
        names.sort()        # relative names first
        plain = dyn[64:576].decode("utf-16-be", "replace").split("\0")[0].replace("\\", "/")
        candidates = [n[2:] if n.startswith("./") else n for _, n in names]
        candidates.append(plain.rsplit("/", 1)[-1])
        folder = os.path.dirname(self.path)
        for name in candidates:
            if name and os.path.isfile(os.path.join(folder, name)):
                break
        else:
            raise self._refuse("the parent of this differencing VHD was not found (%s)"
                               % (plain or "no name"))
        self.backing_name = name
        self.backing = opener(name, "vpc")
        if self.backing.footer[0x44:0x54] != dyn[40:56]:
            raise self._refuse("%s is not the parent of this differencing VHD" % name)

    def describe(self):
        if self.disk_type == VHD_TYPE_FIXED:
            return "vhd, fixed"
        text = "vhd, %s, %d KB blocks" % (
            "dynamic" if self.disk_type == VHD_TYPE_DYNAMIC else "differencing",
            self.unit // 1024)
        return text + (", backing file %s" % self.backing_name if self.backing else "")

    # -- fixed images are one run of data
    def _pread(self, off, n):
        if self.disk_type == VHD_TYPE_FIXED:
            return self.file.read(off, n)
        if self.disk_type == VHD_TYPE_DIFF:
            return self._pread_diff(off, n)
        return super()._pread(off, n)

    def _pwrite(self, off, data):
        if self.disk_type == VHD_TYPE_FIXED:
            self.file.write(off, data)
            return
        super()._pwrite(off, data)
        for index in range(off // self.unit, (off + len(data) - 1) // self.unit + 1):
            self._mark_written(index, off, off + len(data))

    # -- dynamic images
    def _map(self, index):
        entry = self.bat[index]
        return None if entry == UNUSED else (entry + self.bitmap_secs) * 512

    def _mark_written(self, index, start, end):
        """Sets the bits of the written sectors where they are clear."""
        entry = self.bat[index]
        if entry == UNUSED:
            return
        first = max(start - index * self.unit, 0) // 512
        last = (min(end - index * self.unit, self.unit) - 1) // 512
        at = entry * 512 + first // 8
        old = self.file.read(at, last // 8 - first // 8 + 1)
        new = bytearray(old)
        for s in range(first, last + 1):
            new[s // 8 - first // 8] |= 0x80 >> (s % 8)
        if new != old:
            self.file.write(at, new)

    def _allocate(self, index, data):
        at = self.footer_at
        if at % 512:
            raise self._bad("the footer is not at a sector boundary")
        size = self.bitmap_secs * 512 + self.unit
        if (at + size) // 512 >= UNUSED:
            raise self._refuse("the VHD image cannot grow any further")
        self.file.write(at + size, self.footer)
        self.footer_at = at + size
        self.file.write(at, b"\xff" * (self.bitmap_secs * 512) + bytes(data))
        self.bat[index] = at // 512
        self.file.write(self.table_offset + index * 4, struct.pack(">I", at // 512))

    # -- differencing images: the bitmap tells which sectors are here
    def _pread_diff(self, off, n):
        out = bytearray()
        while len(out) < n:
            index, inner = divmod(off + len(out), self.unit)
            run = min(n - len(out), self.unit - inner)
            entry = self.bat[index]
            if entry == UNUSED:
                out += self.backing.read_bytes(off + len(out), run)
                continue
            bitmap = self.file.read(entry * 512, self.bitmap_secs * 512)
            data = (entry + self.bitmap_secs) * 512
            stop = inner + run
            while inner < stop:
                here = bitmap[inner // 4096] >> (7 - inner // 512 % 8) & 1
                end = min(stop, (inner // 512 + 1) * 512)
                while end < stop and bitmap[end // 4096] >> (7 - end // 512 % 8) & 1 == here:
                    end = min(stop, end + 512)
                out += (self.file.read(data + inner, end - inner) if here
                        else self.backing.read_bytes(off + len(out), end - inner))
                inner = end
        return out
