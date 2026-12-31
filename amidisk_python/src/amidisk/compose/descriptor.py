"""Descriptors (*.amicompose.json, *.amicompose.yaml): parsed, checked, paths
resolved against the descriptor's folder."""

import calendar
import json
import os
import re
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

from .common import CACHE_FOLDER, ComposeError, to_amiga
from .yaml import parse_yaml

ADF_DD, ADF_HD = 901120, 1802240


@dataclass
class LayerSpec:
    name: str = ""
    folder: str = ""            # host folder, or ...
    image: str = ""             # ... an image file and its partition ("" = the only one), or ...
    partition: str = ""
    archive: str = ""           # ... an archive, unpacked into a scratch volume
    stage_dir: str = ""
    mount: bytes = b""          # Amiga sub-path the layer lands in ("" = root)
    source_path: str = ""       # "from": sub-path of the source taken ("" = all)
    include: List[str] = field(default_factory=list)
    exclude: List[str] = field(default_factory=list)
    whiteout: List[bytes] = field(default_factory=list)     # removed from lower layers
    opaque: List[bytes] = field(default_factory=list)       # folders whose lower content is hidden
    conflict_error: bool = False
    writable: bool = False      # the guest's changes are written back into this folder
    on_delete: str = "whiteout"

    def host_folder(self):
        return os.path.join(self.folder, self.source_path) if self.source_path else self.folder


@dataclass
class DriverSpec:
    path: str = ""
    dos_type: int = 0           # 0 = the partition's
    version: Optional[Tuple[int, int]] = None


@dataclass
class PartitionSpec:
    name: str = "DH0"
    label: bytes = b"Empty"
    dos_type: int = 0x444F5303
    block_size: int = 512
    bootable: bool = False
    boot_pri: int = 0
    size: int = 0               # bytes; 0 = the rest of the disk
    bootblock: str = ""         # "1x", "2x3x" or a file
    fs_driver: Optional[DriverSpec] = None
    utc: bool = False           # host times taken as Amiga times
    layers: List[LayerSpec] = field(default_factory=list)


@dataclass
class DiskSpec:
    kind: str = "rdb"           # rdb, single, adf
    size: int = 0
    adf_hd: bool = False
    heads: int = 0              # 0 = the default
    sectors: int = 63
    fixed_time: Optional[int] = None    # Unix seconds; every date the build writes
    partitions: List[PartitionSpec] = field(default_factory=list)
    base_dir: str = ""
    descriptor_path: str = ""   # "" when parsed from text
    session: str = "discard"    # discard, delta, flat, writeback
    delta: str = ""             # default: <descriptor>.delta
    flat: str = ""              # default: <descriptor>.flat.hdf


class _Object:
    """A JSON object read key by key; unknown keys and wrong types are errors."""

    def __init__(self, value, allowed, where):
        if not isinstance(value, dict):
            raise ComposeError(where + ": an object is expected")
        for key in sorted(value):
            if key not in allowed.split():
                raise ComposeError("%s: unknown key '%s'" % (where, key))
        self.value, self.where = value, where

    def __contains__(self, key):
        return key in self.value

    def __getitem__(self, key):
        return self.value[key]

    def _typed(self, key, default, test, what):
        value = self.value.get(key, default)
        if key in self.value and not test(value):
            raise ComposeError("%s.%s: %s" % (self.where, key, what))
        return value

    def str(self, key, default=""):
        return self._typed(key, default, lambda v: isinstance(v, str), "a string is expected")

    def bool(self, key):
        return self._typed(key, False, lambda v: isinstance(v, bool), "true or false")

    def int(self, key, default, low, high):
        return self._typed(key, default,
                           lambda v: type(v) is int and low <= v <= high,
                           "an integer from %d to %d is expected" % (low, high))

    def strs(self, key):
        value = self.value.get(key, [])
        value = [value] if isinstance(value, str) else value
        if not isinstance(value, list) or not all(isinstance(v, str) for v in value):
            raise ComposeError("%s.%s: a list of strings is expected" % (self.where, key))
        return value

    def size(self, key):
        from ..cli import parse_size

        if type(self.value.get(key)) is int and self.value[key] >= 0:
            return self.value[key]
        text = self.str(key)
        if text in ("", "*"):
            return 0
        try:
            size = parse_size(text)
        except (ValueError, OverflowError):
            size = -1
        if not 0 <= size < 9 * 10**18:
            raise ComposeError("%s.%s: invalid size: %s" % (self.where, key, text))
        return size


def _dos_type(text, where):
    """ "DOS\\3", "SFS\\2", "NGF\\0", amidisk's names or a hex number."""
    from ..cli import _parse_dostype

    if re.fullmatch(r"[\x00-\x7f]{3}\\[0-9]", text):
        return int.from_bytes(text[:3].encode() + bytes([int(text[4])]), "big")
    try:
        value = _parse_dostype(text, default=None)
    except ValueError:
        value = None
    if not value:
        raise ComposeError("%s: unknown dostype '%s'" % (where, text))
    return value


def _time(value, where):
    """ "2026-12-11T00:00:00Z" or Unix seconds."""
    if type(value) is int:
        return value
    if not isinstance(value, str):
        raise ComposeError(where + ": a date is expected")
    m = re.match(r"\s*(\d{1,4})-(\d{1,2})-(\d{1,2})T(\d{1,2}):(\d{1,2}):(\d{1,2})", value)
    f = [int(x) for x in m.groups()] if m else [0] * 6
    if not (m and 1 <= f[1] <= 12 and 1 <= f[2] <= 31 and f[3] < 24 and f[4] < 60 and f[5] <= 60):
        raise ComposeError(where + ": expected YYYY-MM-DDTHH:MM:SSZ")
    return calendar.timegm(tuple(f))


def _resolve(path, base):
    """Absolute, normalised; a final '/' stays, as in the C++ tool (the path
    is part of the content key)."""
    if not path:
        return path
    if path[0] == "~":
        path = os.path.join(os.path.expanduser("~"), path[2:])
    elif not os.path.isabs(path):
        path = os.path.join(base, path)
    norm = os.path.normpath(path)
    if norm.startswith("//"):
        norm = norm[1:]
    if re.split(r"[/\\]" if os.name == "nt" else "/", path)[-1] in ("", ".", "..") and norm[-1] != os.sep:
        norm += os.sep
    return norm


def _amiga_path(text):
    return to_amiga(text).strip(b"/")


def _layer(value, where, base):
    o = _Object(value, "name source mount from include exclude whiteout opaque conflict "
                       "writable on_delete", where)
    layer = LayerSpec(name=o.str("name"))
    if "source" in o:
        s = _Object(o["source"], "folder image partition archive", where + ".source")
        layer.folder = _resolve(s.str("folder"), base)
        layer.image = _resolve(s.str("image"), base)
        layer.partition = s.str("partition")
        layer.archive = _resolve(s.str("archive"), base)
        layer.stage_dir = os.path.join(base, CACHE_FOLDER)
        if bool(layer.folder) + bool(layer.image) + bool(layer.archive) != 1:
            raise ComposeError(where + ".source: one of 'folder', 'image' or 'archive' is required")
        if layer.partition and not layer.image:
            raise ComposeError(where + ".source: 'partition' goes with 'image'")
    layer.mount = _amiga_path(o.str("mount"))
    layer.source_path = o.str("from")
    layer.include = o.strs("include")
    layer.exclude = o.strs("exclude")
    layer.whiteout = [_amiga_path(p) for p in o.strs("whiteout")]
    layer.opaque = [_amiga_path(p) for p in o.strs("opaque")]
    conflict = o.str("conflict", "shadow")
    if conflict not in ("shadow", "error"):
        raise ComposeError(where + ".conflict: shadow or error")
    layer.conflict_error = conflict == "error"
    layer.writable = o.bool("writable")
    layer.on_delete = o.str("on_delete", "whiteout")
    if layer.on_delete not in ("whiteout", "delete", "trash", "ignore"):
        raise ComposeError(where + ".on_delete: whiteout, delete, trash or ignore")
    if layer.writable and not layer.folder:
        raise ComposeError(where + ".writable: only a folder layer can be written back")
    if layer.writable and (layer.include or layer.exclude):
        raise ComposeError(where + ".writable: a filtered layer (include/exclude) cannot be written back")
    if not layer.name:
        source = layer.folder or layer.image or layer.archive
        layer.name = os.path.basename(source) if source else "layer"
    return layer


def _driver(value, where, base):
    if isinstance(value, str):
        driver = DriverSpec(_resolve(value, base))
    else:
        o = _Object(value, "path dostype version", where)
        driver = DriverSpec(_resolve(o.str("path"), base))
        if "dostype" in o:
            driver.dos_type = _dos_type(o.str("dostype"), where + ".dostype")
        if "version" in o:
            m = re.match(r"\s*(\d+)(?:\.(\d+))?", o.str("version"))
            if not m:
                raise ComposeError(where + ".version: M.R")
            driver.version = (int(m.group(1)) & 0xFFFF, int(m.group(2) or 0) & 0xFFFF)
    if not driver.path:
        raise ComposeError(where + ": a path is required")
    return driver


def _partition(value, n, disk, utc):
    where = "partitions[%d]" % n
    o = _Object(value, "name label dostype block_size bootable bootpri size layers bootblock "
                       "fs_driver", where)
    p = PartitionSpec(name=o.str("name", "DH%d" % n), label=to_amiga(o.str("label", "Empty")), utc=utc)
    p.dos_type = _dos_type(o.str("dostype", "DOS\\0" if disk.kind == "adf" else "DOS\\3"),
                           where + ".dostype")
    p.block_size = o.int("block_size", 512, 0, 1 << 32)
    if not 512 <= p.block_size <= 32768 or p.block_size % 512:
        raise ComposeError(where + ".block_size: 512..32768, a multiple of 512")
    p.bootable = o.bool("bootable")
    p.boot_pri = o.int("bootpri", 0, -(1 << 31), (1 << 31) - 1)
    p.size = o.size("size")
    p.bootblock = o.str("bootblock")
    if p.bootblock not in ("", "1x", "2x3x"):
        p.bootblock = _resolve(p.bootblock, disk.base_dir)
    if "fs_driver" in o:
        p.fs_driver = _driver(o["fs_driver"], where + ".fs_driver", disk.base_dir)
    if "layers" in o:
        if not isinstance(o["layers"], list):
            raise ComposeError(where + ".layers: a list is expected")
        p.layers = [_layer(v, "%s.layers[%d]" % (where, m), disk.base_dir)
                    for m, v in enumerate(o["layers"])]
    return p


def _not_json(name):
    raise ValueError("%s is not a JSON number" % name)


def parse_descriptor(text, base_dir, yaml=False):
    """JSON text, or YAML text when `yaml` (compose/yaml.py), to a DiskSpec."""
    if yaml:
        value = parse_yaml(text)
        if not isinstance(value, dict):
            raise ComposeError("descriptor: a mapping is expected at the top")
    else:
        try:
            value = json.loads(text, parse_constant=_not_json)
        except (ValueError, RecursionError) as ex:
            raise ComposeError("descriptor: %s" % ex) from None
    o = _Object(value, "version disk fixed_time timezone partitions writes", "descriptor")
    timezone = o.str("timezone", "local")
    if timezone not in ("local", "utc"):
        raise ComposeError("timezone: local or utc")
    if o.value.get("version", 1) != 1:
        raise ComposeError("descriptor: only version 1 is known")

    d = DiskSpec(base_dir=base_dir)
    if "disk" in o:
        k = _Object(o["disk"], "kind size heads sectors", "disk")
        kind = k.str("kind", "rdb")
        if kind not in ("rdb", "single", "adf", "adf-dd", "adf-hd"):
            raise ComposeError("disk.kind: rdb, single, adf, adf-hd")
        d.kind = kind[:3] if kind.startswith("adf") else kind
        d.adf_hd = kind == "adf-hd"
        d.size = k.size("size")
        d.heads = k.int("heads", 0, 0, 0xFFFFFFFF)
        d.sectors = k.int("sectors", 63, 1, 0xFFFFFFFF)
    if d.kind == "adf":
        d.size = ADF_HD if d.adf_hd else ADF_DD
    if "fixed_time" in o:
        d.fixed_time = _time(o["fixed_time"], "fixed_time")
    if "writes" in o:
        w = _Object(o["writes"], "session delta flat", "writes")
        d.session = w.str("session", "discard")
        if d.session not in ("discard", "delta", "flat", "writeback"):
            raise ComposeError("writes.session: discard, delta, flat or writeback")
        d.delta = _resolve(w.str("delta"), base_dir)
        d.flat = _resolve(w.str("flat"), base_dir)

    partitions = o.value.get("partitions")
    if not isinstance(partitions, list) or not partitions:
        raise ComposeError("descriptor: 'partitions' (a non-empty list) is required")
    names = set()
    for n, value in enumerate(partitions):
        p = _partition(value, n, d, timezone == "utc")
        if p.name.upper() in names:
            raise ComposeError("partitions[%d]: duplicate name %s" % (n, p.name))
        names.add(p.name.upper())
        d.partitions.append(p)
    if d.kind != "rdb" and len(d.partitions) != 1:
        raise ComposeError("descriptor: an %s disk holds exactly one partition"
                           % ("ADF" if d.kind == "adf" else "RDB-less"))
    if not d.size:
        raise ComposeError("disk.size is required")
    return d


def is_yaml_descriptor(path):
    return os.path.splitext(path)[1].lower() in (".yaml", ".yml")


def load_descriptor(path):
    """*.yaml and *.yml files are YAML, everything else JSON."""
    try:
        with open(path, "rb") as fh:
            text = fh.read().decode("utf-8-sig")
    except OSError:
        raise ComposeError("cannot read " + path) from None
    except UnicodeDecodeError as ex:
        raise ComposeError("descriptor: %s" % ex) from None
    full = os.path.abspath(path)
    d = parse_descriptor(text, os.path.dirname(full), is_yaml_descriptor(path))
    d.descriptor_path = full
    return d
