"""Sessions over composed disks (doc/layered-volumes-design.md §3.6).

Delta file (big-endian): "AMICDLT1", the base image's content key (32 ASCII
hex digits), the sector size (u32), the number of sectors (u64), then per
sector its number (u64) and its bytes. It is loaded only onto the base it was
made for.
"""

import os
import struct

from ..blkdev import ImageFileBlkDev, OverlayBlockDevice
from .cache import build_cached, content_key
from .common import ComposeError
from .writeback import write_back

MAGIC = b"AMICDLT1"


def _copy_sparse(src, dst):
    with open(src, "rb") as a, open(dst, "wb") as b:
        while True:
            chunk = a.read(1 << 20)
            if not chunk:
                break
            if chunk.count(0) == len(chunk):
                b.seek(len(chunk), os.SEEK_CUR)
            else:
                b.write(chunk)
        b.truncate(a.tell())


class ComposedSession:
    """The cached base image, read-only, and the guest's writes over it. With
    the session policy "delta" an earlier delta file is loaded."""

    def __init__(self, spec, cache_dir=""):
        self.spec = spec
        self.key = content_key(spec)
        self.base_image = build_cached(spec, cache_dir)[0]
        self.device = OverlayBlockDevice(ImageFileBlkDev(self.base_image))
        self.restored_blocks = 0
        if spec.session == "delta" and os.path.isfile(self.delta_path()):
            try:
                self._load_delta(self.delta_path())
            except BaseException:
                self.close()
                raise

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        self.device.close()
        self.device.base.close()

    def _beside(self, suffix):
        if not self.spec.descriptor_path:
            raise ComposeError("no descriptor file to put the %s beside" % suffix)
        return self.spec.descriptor_path + suffix

    def delta_path(self):
        return self.spec.delta or self._beside(".delta")

    def flat_path(self):
        return self.spec.flat or self._beside(".flat.hdf")

    def _load_delta(self, path):
        with open(path, "rb") as fh:
            if fh.read(8) != MAGIC:
                raise ComposeError(path + ": not a delta file")
            key = fh.read(32).decode("latin-1")
            if key != self.key:
                raise ComposeError(
                    "%s was made for another base image (key %s, now %s): the layers changed; "
                    "flatten or remove it" % (path, key, self.key))
            head = fh.read(12)
            if len(head) != 12:
                raise ComposeError(path + ": truncated")
            size, count = struct.unpack(">IQ", head)
            if size != self.device.block_bytes:
                raise ComposeError("%s: sector size %d" % (path, size))
            for _ in range(count):
                record = fh.read(8 + size)
                if len(record) != 8 + size:
                    raise ComposeError(path + ": truncated")
                self.device.write(int.from_bytes(record[:8], "big"), record[8:])
        self.restored_blocks = count

    def save_delta(self, path):
        """All sectors of the session, a loaded delta included."""
        blocks = self.device.dirty_blocks()
        with open(path + ".tmp", "wb") as fh:
            fh.write(MAGIC + self.key.encode())
            fh.write(struct.pack(">IQ", self.device.block_bytes, len(blocks)))
            for lba in blocks:
                fh.write(struct.pack(">Q", lba) + self.device.read(lba))
        os.replace(path + ".tmp", path)

    def flatten(self, path):
        """Base and session as a new image."""
        if os.path.exists(path) and os.path.samefile(path, self.base_image):
            raise ComposeError(path + " is the base image itself")
        _copy_sparse(self.base_image, path)
        out = ImageFileBlkDev(path, read_only=False)
        try:
            self.device.commit(out)
        finally:
            out.close()

    def write_back(self, dry_run=False, journal=None, log=None):
        """The guest's changes into the writable layers."""
        if journal is None and self.spec.descriptor_path:
            journal = self._beside(".writeback.log")
        return write_back(self.spec, self.base_image, self.device, dry_run, journal, log)

    def finish(self):
        """What the policy says; returns the file written ("" for none)."""
        policy = self.spec.session
        if policy == "delta":
            self.save_delta(self.delta_path())
            return self.delta_path()
        if policy == "flat":
            self.flatten(self.flat_path())
            return self.flat_path()
        if policy == "writeback":
            self.write_back()
            return self._beside(".writeback.log") if self.spec.descriptor_path else ""
        return ""
