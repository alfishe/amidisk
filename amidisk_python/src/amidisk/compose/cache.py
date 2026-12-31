"""Content keys and the cache of built images."""

import hashlib
import os

from ..blkdev import ImageFileBlkDev, OverlayBlockDevice
from .build import build_image
from .common import CACHE_FOLDER, TRASH_FOLDER, WHITEOUT_FILE, raw_bytes

# Bumped with the C++ tool's kComposeFormat: both share cache folders.
FORMAT = "amicompose-1"
KINDS = {"rdb": 0, "single": 1, "adf": 2}


def _stat(path, with_size=True):
    try:
        st = os.stat(path)
    except OSError:
        return None
    date = st.st_mtime_ns // 10**9
    return " %d %d" % (st.st_size, date) if with_size else " %d" % date


def _scan_folder(out, folder, rel):
    """Names, kinds, sizes, dates and link targets of a folder tree, sidecar
    contents by hash; byte-wise order, independent of the host's listing."""
    try:
        with os.scandir(folder) as it:
            entries = sorted(it, key=lambda e: raw_bytes(e.name))
    except OSError:
        return
    for e in entries:
        path = rel + "/" + e.name if rel else e.name
        if e.name == TRASH_FOLDER:
            continue
        if e.is_symlink():
            out.append("L %s %s" % (path, os.readlink(e.path)))
        elif e.is_dir():
            out.append("D " + path + (_stat(e.path, False) or ""))
            _scan_folder(out, e.path, path)
        elif (e.name in ("_UAEFSDB.___", ".amimeta.json", WHITEOUT_FILE)
              or (len(e.name) > 5 and e.name.endswith(".uaem"))):
            with open(e.path, "rb") as fh:
                out.append("M %s %s" % (path, hashlib.md5(fh.read()).hexdigest()))
        else:
            out.append("F " + path + (_stat(e.path) or ""))


def content_key(spec):
    """md5 of the normalised descriptor and of a scan of every input: folder
    trees by names, sizes, dates and sidecar contents; images, archives, boot
    blocks and drivers by size and date. Equal keys: equal inputs."""
    def stat_line(tag, path):
        return "%s %s%s" % (tag, path, _stat(path) or " missing")

    def text(amiga):                    # Amiga bytes among UTF-8 text
        return amiga.decode("utf-8", "surrogateescape")

    out = [FORMAT, "disk %d %d %d %d %d %s" % (
        KINDS[spec.kind], spec.size, spec.adf_hd, spec.heads, spec.sectors,
        "-" if spec.fixed_time is None else spec.fixed_time)]
    for p in spec.partitions:
        out.append("part %s|%s|%d|%d|%d|%d|%d|%d" % (
            p.name, text(p.label), p.dos_type, p.block_size, p.bootable, p.boot_pri, p.size, p.utc))
        if p.bootblock:
            out.append("boot " + p.bootblock if p.bootblock in ("1x", "2x3x")
                       else stat_line("boot", p.bootblock))
        if p.fs_driver:
            out.append(stat_line("driver", p.fs_driver.path))
            out.append("driver-type %d %s" % (
                p.fs_driver.dos_type, "%d.%d" % p.fs_driver.version if p.fs_driver.version else "-"))
        for layer in p.layers:
            lists = (layer.include, layer.exclude, [text(x) for x in layer.whiteout],
                     [text(x) for x in layer.opaque])
            out.append("layer %s|%s|%s|%d|%s%s" % (
                layer.name, text(layer.mount), layer.source_path, layer.conflict_error,
                layer.partition, "".join("|[%s]" % "".join(x + "," for x in v) for v in lists)))
            if layer.image:
                out.append(stat_line("image", layer.image))
            if layer.archive:
                out.append(stat_line("archive", layer.archive))
            if layer.folder:
                out.append("folder " + layer.host_folder())
                _scan_folder(out, layer.host_folder(), "")
    data = raw_bytes("\n".join(out) + "\n")
    dump = os.environ.get("AMICOMPOSE_KEY_DUMP")    # what the key is made of
    if dump:
        with open(dump, "wb") as fh:
            fh.write(data)
    return hashlib.md5(data).hexdigest()


def cache_folder(spec, cache_dir=""):
    return cache_dir or os.path.join(spec.base_dir, CACHE_FOLDER)


def build_cached(spec, cache_dir="", check=True, log=None):
    """(path of the base image, whether it was built now). The image is taken
    from the cache folder when one with the inputs' content key is there."""
    folder = cache_folder(spec, cache_dir)
    os.makedirs(folder, exist_ok=True)
    key = content_key(spec)
    image = os.path.join(folder, key + ".hdf")
    if os.path.isfile(image) and os.path.getsize(image) == spec.size:
        return image, False
    # beside it, then renamed: a crash never leaves a half image under the key
    tmp = os.path.join(folder, "%s.tmp-%d.hdf" % (key, os.getpid()))
    try:
        build_image(spec, tmp, force=True, check=check, log=log)
        os.replace(tmp, image)
    except BaseException:
        if os.path.exists(tmp):
            os.remove(tmp)
        raise
    return image, True


def open_composed(spec, cache_dir=""):
    """The composed disk as a block device: the base image is never written,
    writes stay in the overlay."""
    return OverlayBlockDevice(ImageFileBlkDev(build_cached(spec, cache_dir)[0]))
