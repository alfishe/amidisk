"""Disk image containers of emulators and virtual machines.

`open_container` recognizes a container by its signature and returns a block
device with the content of the disk, or None for anything else, which is then
a raw image. A known container that cannot be opened is an error: it must
never be taken for a raw disk.
"""

import os
import struct

from ..blkdev import BlockDeviceError
from .base import ContainerBlkDev, RawBacking

MAX_CHAIN = 64

# formats that are recognized in order to refuse them: (offset, bytes, name)
_REFUSED = (
    (0, b"QED\0", "QED"),
    (0, b"COWD", "VMDK (ESX sparse)"),
    (0, b"\xbe\xba\xfe\xca\0\0\0\0", "VMDK (SE sparse)"),
    (0, b"WithoutFreeSpace", "Parallels"),
    (0, b"WithouFreSpacExt", "Parallels"),
    (0, b"Bochs Virtual HD Image", "Bochs"),
    (0, b"LUKS\xba\xbe", "LUKS (encrypted)"),
    (0, b"sprs", "Apple sparse image"),
    (0, b"shdw", "Apple sparse image"),
    (0, b"EVF\x09\x0d\x0a\xff\0", "EnCase"),
    (0, b"AFF10\r\n", "AFF"),
    (0, b"UAE--ADF", "extended ADF"),
    (0, b"UAE-1ADF", "extended ADF"),
    (0, b"CAPS\0\0\0\x0c", "IPF"),
    (0, b"HXCPICFE", "HFE"),
    (0, b"HXCHFEV3", "HFE"),
    (0, b"PK\x03\x04", "zip archive"),
    (0, b"7z\xbc\xaf\x27\x1c", "7z archive"),
    (0, b"Rar!\x1a\x07", "RAR archive"),
    (0, b"\xfd7zXZ\0", "xz compressed"),
    (0, b"\x28\xb5\x2f\xfd", "zstd compressed"),
    (2, b"-lh5-", "LhA archive"),
    (2, b"-lh6-", "LhA archive"),
    (2, b"-lh7-", "LhA archive"),
)


def detect(path):
    """(format, name of an unsupported format). Both None: not a container."""
    with open(path, "rb") as fh:
        head = fh.read(512)
        size = fh.seek(0, os.SEEK_END)
        fh.seek(max(size - 512, 0))
        tail = fh.read(512)
        fh.seek(max(size - 511, 0))
        old_tail = fh.read(8)
    if head[:4] == b"QFI\xfb":
        version = struct.unpack_from(">I", head, 4)[0] if len(head) >= 8 else 0
        return ("qcow" if version == 1 else "qcow2"), None
    if head[:4] == b"KDMV" or head[:21] == b"# Disk DescriptorFile":
        return "vmdk", None
    if head[0x40:0x44] == b"\x7f\x10\xda\xbe":
        return "vdi", None
    if head[:8] == b"vhdxfile":
        return "vhdx", None
    if head[:8] == b"MComprHD":
        return "chd", None
    if head[:3] == b"\x1f\x8b\x08":
        return "gzip", None
    if head[:4] == b"DMS!":
        return "dms", None
    if len(tail) == 512 and tail[:8] == b"conectix":
        return "vhd", None
    for off, magic, name in _REFUSED:
        if head[off : off + len(magic)] == magic:
            return None, name
    if len(tail) == 512 and tail[:4] == b"koly":
        return None, "Apple disk image (UDIF)"
    if head[:8] == b"conectix" or old_tail == b"conectix":
        return None, "VHD without a valid footer at its end (truncated?)"
    return None, None


def open_container(path, read_only=True):
    return _open(path, read_only, None, ())


def _open(path, read_only, fmt, chain):
    if fmt is None:
        fmt, refused = detect(path)
        if refused:
            raise BlockDeviceError("%s: unsupported image format: %s" % (path, refused))
        if fmt is None:
            return None
    try:
        return _construct(path, read_only, fmt, _Opener(path, chain))
    except (struct.error, IndexError, OverflowError, MemoryError) as ex:
        raise BlockDeviceError("%s: damaged %s image: %s" % (path, fmt, ex)) from None


def _construct(path, read_only, fmt, opener):
    if fmt == "qcow2":
        from .qcow2 import Qcow2BlkDev
        return Qcow2BlkDev(path, read_only, opener)
    if fmt == "vhd":
        from .vhd import VHDBlkDev
        return VHDBlkDev(path, read_only, opener)
    if fmt == "vdi":
        from .vdi import VDIBlkDev
        return VDIBlkDev(path, read_only)
    if fmt == "vmdk":
        from .vmdk import VMDKBlkDev
        return VMDKBlkDev(path, read_only, opener)
    if fmt == "chd":
        from .chd import CHDBlkDev
        return CHDBlkDev(path, read_only)
    from . import readonly
    if fmt == "qcow":
        return readonly.QcowBlkDev(path, read_only, opener)
    if fmt == "vhdx":
        return readonly.VHDXBlkDev(path, read_only)
    if fmt == "gzip":
        return readonly.GzipBlkDev(path, read_only)
    return readonly.DMSBlkDev(path, read_only)


# names of formats as image headers give them
_FORMATS = {"raw": "raw", "qcow2": "qcow2", "qcow": "qcow", "vpc": "vhd", "vdi": "vdi",
            "vmdk": "vmdk", "vhdx": "vhdx"}


class _Opener:
    """Opens the image below an overlay: always read-only."""

    def __init__(self, path, chain):
        self.path = path
        self.chain = chain + (os.path.realpath(path),)

    def __call__(self, name, fmt):
        if fmt is not None and fmt not in _FORMATS:
            raise BlockDeviceError("%s: backing file format %r is not supported"
                                   % (self.path, fmt))
        if name.startswith("file:"):
            name = name[5:]
        elif name.startswith("json:") or "://" in name or name.startswith("nbd:"):
            raise BlockDeviceError("%s: the backing file %r is not a plain file"
                                   % (self.path, name))
        path = os.path.join(os.path.dirname(self.path), name)
        if not os.path.isfile(path):
            raise BlockDeviceError("%s: the backing file is missing: %s" % (self.path, path))
        if os.path.realpath(path) in self.chain or len(self.chain) >= MAX_CHAIN:
            raise BlockDeviceError("%s: the chain of backing files has a loop or is too long"
                                   % self.path)
        fmt = _FORMATS[fmt] if fmt else None
        if fmt == "raw":
            return RawBacking(path)
        found, _ = detect(path)
        if fmt is not None and found != fmt:
            raise BlockDeviceError("%s: the backing file %s is not a %s image"
                                   % (self.path, path, fmt))
        return _open(path, True, fmt, self.chain) or RawBacking(path)
