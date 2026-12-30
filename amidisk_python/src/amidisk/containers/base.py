"""Common parts of the image containers: host file access, the block device
base class and the caches."""

import os
from collections import OrderedDict

from ..blkdev import BlockDevice, BlockDeviceError

CACHE_BYTES = 32 << 20      # bound of every table and cluster cache
WRITE_CHUNK = 16 << 20      # a larger write is split

_ZEROS = bytes(1 << 16)


def is_zero(data):
    """True if the buffer holds only zero bytes."""
    view = memoryview(data)
    for pos in range(0, len(view), len(_ZEROS)):
        part = view[pos : pos + len(_ZEROS)]
        if part != _ZEROS[: len(part)]:
            return False
    return True


class HostFile:
    """Positional access to a host file."""

    def __init__(self, path, writable=False):
        self.path = path
        self.writable = writable
        self.fh = open(path, "r+b" if writable else "rb", buffering=0)
        self.size = self.fh.seek(0, os.SEEK_END)

    def read(self, off, n):
        """Exactly n bytes, or an error."""
        if off < 0 or off + n > self.size:
            raise BlockDeviceError("%s: read past the end of the file (truncated image?)"
                                   % self.path)
        self.fh.seek(off)
        data = self.fh.read(n)
        while len(data) < n:  # huge reads can come back short
            more = self.fh.read(n - len(data))
            if not more:
                raise BlockDeviceError("%s: short read at offset %d" % (self.path, off))
            data += more
        return data

    def read_padded(self, off, n):
        """n bytes; what lies behind the end of the file reads as zeros."""
        avail = max(0, min(n, self.size - off))
        data = self.read(off, avail) if avail else b""
        return data + bytes(n - avail) if avail < n else data

    def write(self, off, data):
        if not self.writable:
            raise BlockDeviceError("%s is open read-only" % self.path)
        view = memoryview(data)
        self.fh.seek(off)
        while len(view):
            view = view[self.fh.write(view):]
        self.size = max(self.size, off + len(data))

    def flush(self):
        if self.writable:
            os.fsync(self.fh.fileno())

    def close(self):
        self.fh.close()


class Cache:
    """Least recently used entries up to a number of bytes."""

    def __init__(self, max_bytes=CACHE_BYTES):
        self.max_bytes = max_bytes
        self.used = 0
        self.items = OrderedDict()

    def get(self, key):
        item = self.items.get(key)
        if item is None:
            return None
        self.items.move_to_end(key)
        return item[0]

    def put(self, key, value, size):
        self.pop(key)
        self.items[key] = (value, size)
        self.used += size
        while self.used > self.max_bytes and len(self.items) > 1:
            self.used -= self.items.popitem(last=False)[1][1]

    def pop(self, key):
        item = self.items.pop(key, None)
        if item is not None:
            self.used -= item[1]


class RawBacking:
    """A raw file below an overlay: always read-only."""

    def __init__(self, path):
        self.file = HostFile(path)
        self.size = self.file.size

    def read_bytes(self, off, n):
        return self.file.read_padded(off, n)

    def close(self):
        self.file.close()


class ContainerBlkDev(BlockDevice):
    """Base of the containers. A subclass sets `size` (virtual bytes) and
    provides _pread(off, n) and, if it can write, _pwrite(off, data)."""

    block_bytes = 512
    container = "?"             # short name, first part of the image kind

    def __init__(self, path, read_only=True):
        self.path = path
        self.read_only = read_only
        self.size = 0
        self.file = None
        self.backing = None

    def _set_size(self, size):
        self.size = size
        self.num_blocks = size // 512

    def describe(self):
        return self.container

    def _bad(self, text):
        return BlockDeviceError("%s: damaged %s image: %s" % (self.path, self.container, text))

    def _refuse(self, text):
        return BlockDeviceError("%s: %s" % (self.path, text))

    # -- as a block device
    def read(self, lba, count=1):
        self._check_range(lba, count)
        return bytes(self._pread(lba * 512, count * 512))

    def write(self, lba, data):
        if self.read_only:
            raise BlockDeviceError("device is read-only")
        if len(data) % 512 != 0:
            raise BlockDeviceError("write size not sector aligned")
        self._check_range(lba, len(data) // 512)
        view = memoryview(data)
        for pos in range(0, len(view), WRITE_CHUNK):
            self._pwrite(lba * 512 + pos, view[pos : pos + WRITE_CHUNK])

    # -- as the backing of another image
    def read_bytes(self, off, n):
        avail = max(0, min(n, self.size - off))
        data = bytes(self._pread(off, avail)) if avail else b""
        return data + bytes(n - avail) if avail < n else data

    def _backing_read(self, off, n):
        return self.backing.read_bytes(off, n) if self.backing else bytes(n)

    def _pread(self, off, n):
        raise NotImplementedError

    def _pwrite(self, off, data):
        raise BlockDeviceError("device is read-only")

    def flush(self):
        if self.file is not None:
            self.file.flush()

    def close(self):
        if self.file is not None:
            self.file.close()
        if self.backing is not None:
            self.backing.close()


class BlockMappedBlkDev(ContainerBlkDev):
    """A container that maps fixed-size blocks to places in a file.

    A subclass sets `unit` and provides
      _map(index)         -> file offset, None (read the backing) or ZERO
      _load(index)        -> content of a packed block (offset PACKED)
      _allocate(index, data) stores a complete new block
    """

    unit = 0
    ZERO = -1
    PACKED = -2

    def _map(self, index):
        raise NotImplementedError

    def _load(self, index):
        raise NotImplementedError

    def _allocate(self, index, data):
        raise BlockDeviceError("device is read-only")

    def _data_file(self, index):
        return self.file

    def _pread(self, off, n):
        out = bytearray(n)
        unit = self.unit
        pos = 0
        while pos < n:
            index, inner = divmod(off + pos, unit)
            run = min(n - pos, unit - inner)
            where = self._map(index)
            if where is None:
                if self.backing:
                    out[pos : pos + run] = self.backing.read_bytes(off + pos, run)
            elif where >= 0:
                # neighbours in the guest are often neighbours in the file
                nxt = index + 1
                while pos + run < n and self._map(nxt) == where + (nxt - index) * unit:
                    run = min(n - pos, run + unit)
                    nxt += 1
                out[pos : pos + run] = self.file.read(where + inner, run)
            elif where == self.PACKED:
                out[pos : pos + run] = self._load(index)[inner : inner + run]
            pos += run
        return out

    def _pwrite(self, off, data):
        unit = self.unit
        pos = 0
        n = len(data)
        while pos < n:
            index, inner = divmod(off + pos, unit)
            run = min(n - pos, unit - inner)
            part = data[pos : pos + run]
            where = self._map(index)
            if where is not None and where >= 0:
                self.file.write(where + inner, part)
            else:
                zero = where == self.ZERO or (where is None and not self.backing)
                if not (zero and is_zero(part)):
                    block = bytearray(unit)
                    if not zero and run < unit:
                        start = index * unit
                        block[:] = self._backing_read(start, unit)
                    block[inner : inner + run] = part
                    self._allocate(index, block)
            pos += run
