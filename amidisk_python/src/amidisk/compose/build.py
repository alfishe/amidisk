"""Build an image from a descriptor: format each partition with its file
system and write the merged tree through the engine."""

import os
import struct
from collections import deque

from ..blkdev import BlockDeviceError, open_blkdev
from ..fs.ffs import FSError
from ..fs.util import fixed_clock
from ..image import engine_for_dostype, open_image
from ..rdb.rdisk import RDisk, RDiskError
from .common import ComposeError, NameRules, join, shown, to_datetime
from .union import Sources, build_union


class BuildResult:
    def __init__(self, image_size):
        self.reports = []               # a UnionReport per partition
        self.image_size = image_size


def _read_file(path, size=None):
    try:
        with open(path, "rb") as fh:
            data = fh.read() if size is None else fh.read(size + 1)
    except OSError:
        raise ComposeError("cannot read " + path) from None
    if size is not None and len(data) != size:
        raise ComposeError(path + " changed size since the scan")
    return data


def _data_dir():
    """amidisk's data folder (boot blocks), of the repository or AMIDISK_DATA."""
    here = os.path.abspath(__file__)
    for _ in range(5):                  # REPO/amidisk_python/src/amidisk/compose/build.py
        here = os.path.dirname(here)
    return os.environ.get("AMIDISK_DATA") or os.path.join(here, "data")


def _write_bootblock(vol, part):
    """The two boot blocks of a DOS\\n volume: type, checksum, boot code."""
    if part.dos_type >> 8 != 0x444F53:
        raise ComposeError(part.name + ": a boot block is only written to DOS\\n volumes "
                                       "(the others keep their own first blocks)")
    path = part.bootblock
    if path in ("1x", "2x3x"):
        path = os.path.join(_data_dir(), "bootblocks", "std_boot_%s.bin" % path)
    code = _read_file(path)
    size = vol.dev.block_bytes * 2
    if len(code) > size - 12:
        raise ComposeError("%s: boot code too large (%d bytes)" % (part.name, len(code)))
    block = bytearray(size)
    struct.pack_into(">I", block, 0, part.dos_type)
    block[12:12 + len(code)] = code
    total = 0
    for word in struct.unpack(">%dI" % (size // 4), block):
        total += word
        if total > 0xFFFFFFFF:
            total = (total & 0xFFFFFFFF) + 1
    struct.pack_into(">I", block, 4, ~total & 0xFFFFFFFF)
    vol.dev.write(0, bytes(block))


def _fill(vol, root, part, report, sources, log):
    """Directories breadth-first, then files, each level byte-wise by name:
    the same inputs give the same block allocation."""
    queue, folders, files, links = deque([(root, b"")]), [], [], []
    while queue:
        node, path = queue.popleft()
        for child in node.ordered():
            p = join(path, child.name)
            if child.is_dir:
                vol.mkdir(p, protect=child.protect, comment=child.comment,
                          mtime=to_datetime(child.mtime))
                folders.append((child, p))
                queue.append((child, p))
            else:
                (links if child.softlink else files).append((child, p))

    def checked(path, action, *args, **kwargs):
        try:
            action(*args, **kwargs)
        except (FSError, BlockDeviceError) as ex:
            raise ComposeError("%s:%s: %s" % (part.name, shown(path), ex)) from ex

    for n, (node, p) in enumerate(files, 1):
        if node.src_path:
            data = b"".join(sources.volume(node.layer, part.layers[node.layer])
                            .read_file(node.src_path))
        else:
            data = _read_file(node.host_path, node.size)
        checked(p, vol.write_file, p, data, protect=node.protect, comment=node.comment,
                mtime=to_datetime(node.mtime))
        if log and n % 1000 == 0:
            log("%s: %d/%d files" % (part.name, n, len(files)))
    for node, p in links:
        if hasattr(vol, "make_softlink"):
            checked(p, vol.make_softlink, p, node.softlink)
        else:
            report.lines.append("skip %s:%s: a soft link, which %s cannot store here" % (
                part.name, shown(p), vol.dos_type_str()))
    # Folder dates last, deepest first: every write into a folder dated it
    # "now", as the handlers do.
    for node, p in reversed(folders):
        if node.mtime:
            vol.set_date(p, to_datetime(node.mtime))


def _fill_partition(make_volume, part, result, check, log):
    from ..cli import human_size

    make_volume().format(part.label, dos_type=part.dos_type)
    vol = make_volume().open()
    rules = NameRules(part.dos_type)
    rules.max_len = min(rules.max_len, vol.max_name_len)
    with Sources() as sources:
        root, report = build_union(part, rules, sources)
        with vol.bulk():
            if hasattr(vol, "batch"):
                with vol.batch():
                    _fill(vol, root, part, report, sources, log)
            else:
                _fill(vol, root, part, report, sources, log)
    if part.bootblock:
        _write_bootblock(vol, part)
    vol.dev.flush()
    if check:
        errors = make_volume().open().check()["errors"]
        if errors:
            raise ComposeError("%s: the built volume does not check: %s" % (part.name, errors[0]))
    if log:
        log("%s: %d files, %d folders, %s" % (
            part.name, report.files, report.dirs, human_size(report.bytes)))
    result.reports.append(report)


def _partition_table(spec, path):
    from ..cli import _embed_driver

    dev = open_blkdev(path, read_only=False)
    try:
        rdisk = RDisk.create(dev, sectors=spec.sectors, heads=spec.heads or None)
        for p in spec.partitions:
            try:
                rdisk.add_partition(p.name, size_bytes=p.size or None, dos_type=p.dos_type,
                                    sec_per_blk=p.block_size // 512, bootable=p.bootable,
                                    boot_pri=p.boot_pri)
            except RDiskError as ex:
                raise ComposeError("%s: does not fit: %s" % (p.name, ex)) from ex
        for p in spec.partitions:
            if p.fs_driver:
                try:
                    _embed_driver(rdisk, _read_file(p.fs_driver.path),
                                  p.fs_driver.dos_type or p.dos_type, p.fs_driver.version)
                except (FSError, RDiskError, ComposeError) as ex:
                    raise ComposeError("%s: fs_driver: %s" % (p.name, ex)) from ex
    except RDiskError as ex:
        raise ComposeError(str(ex)) from ex
    finally:
        dev.close()


def build_image(spec, path, force=False, check=True, log=None):
    """Write the disk to `path`; returns a BuildResult."""
    if os.path.exists(path) and not force:
        raise ComposeError(path + " exists (force to overwrite)")
    if spec.kind != "rdb" and spec.partitions[0].fs_driver:
        raise ComposeError("fs_driver needs an RDB disk (disk.kind rdb)")
    try:
        with open(path, "wb") as fh:
            fh.truncate(spec.size)      # sparse where the host supports it
    except OSError:
        raise ComposeError("cannot create " + path) from None

    result = BuildResult(spec.size)
    fixed = None if spec.fixed_time is None else to_datetime(spec.fixed_time or 1)
    with fixed_clock(fixed):
        if spec.kind == "rdb":
            _partition_table(spec, path)
            with open_image(path, writable=True) as img:
                for p in spec.partitions:
                    ref = img.get_volume(p.name)
                    _fill_partition(ref.raw_volume, p, result, check, log)
        else:
            dev = open_blkdev(path, read_only=False)
            try:
                p = spec.partitions[0]
                _fill_partition(lambda: engine_for_dostype(p.dos_type)(dev), p, result, check, log)
            finally:
                dev.close()
    return result
