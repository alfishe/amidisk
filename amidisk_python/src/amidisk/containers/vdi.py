"""VDI (VirtualBox): dynamic and fixed images, read and write."""

import array
import struct
import sys

from .base import BlockMappedBlkDev, HostFile

SIGNATURE = 0xBEDA107F
FREE = 0xFFFFFFFF
ZEROED = 0xFFFFFFFE


class VDIBlkDev(BlockMappedBlkDev):
    container = "vdi"

    def __init__(self, path, read_only=True):
        super().__init__(path, read_only)
        self.file = HostFile(path, writable=not read_only)
        try:
            self._open()
        except BaseException:
            self.close()
            raise

    def _open(self):
        if self.file.size < 512:
            raise self._bad("no header")
        head = self.file.read(0, 512)
        signature, version = struct.unpack_from("<II", head, 0x40)
        if signature != SIGNATURE:
            raise self._bad("no header")
        if version != 0x00010001:
            raise self._refuse("VDI version %d.%d is not supported"
                               % (version >> 16, version & 0xFFFF))
        self.kind = struct.unpack_from("<I", head, 0x4C)[0]
        if self.kind not in (1, 2):
            raise self._refuse(
                "%s are not supported"
                % ("differencing VDI images" if self.kind == 4 else "VDI images of type %d" % self.kind))
        if any(head[0x1A8:0x1B8]):
            raise self._refuse("VDI images with a parent are not supported")
        self.map_offset, self.data_offset = struct.unpack_from("<II", head, 0x154)
        size, self.unit, extra, blocks, self.allocated = struct.unpack_from("<QIIII", head, 0x170)
        self.stride = self.unit + extra
        self.extra = extra
        if not 512 <= self.unit <= 1 << 28 or self.unit & (self.unit - 1) or extra % 512 or extra > self.unit:
            raise self._bad("block size")
        if self.map_offset % 512 or self.data_offset % 512:
            raise self._bad("offsets are not aligned")
        if (self.map_offset + blocks * 4 > min(self.file.size, self.data_offset)
                or blocks * self.unit < size or self.allocated > blocks):
            raise self._bad("block map")
        self._set_size(size)
        self.map = array.array("I", self.file.read(self.map_offset, blocks * 4))
        if sys.byteorder == "big":
            self.map.byteswap()

    def describe(self):
        return "vdi, %s, %d KB blocks" % (
            "dynamic" if self.kind == 1 else "fixed", self.unit // 1024)

    def _map(self, index):
        entry = self.map[index]
        if entry == FREE:
            return None
        if entry == ZEROED:
            return self.ZERO
        if entry >= self.allocated:
            raise self._bad("block %d is not allocated" % entry)
        return self.data_offset + entry * self.stride + self.extra

    def _allocate(self, index, data):
        place = self.allocated
        self.file.write(self.data_offset + place * self.stride, bytes(self.extra) + bytes(data))
        self.allocated += 1
        self.file.write(0x184, struct.pack("<I", self.allocated))
        self.map[index] = place
        self.file.write(self.map_offset + index * 4, struct.pack("<I", place))
