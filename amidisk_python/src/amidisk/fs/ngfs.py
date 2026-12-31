"""Native NGFS engine (NGFileSystem, 'NGF\\0'): read/write/format/check.

On-disk layout and update rules follow doc/ngfs-format.md, derived from the
NGFileSystem 54.34 handler of AmigaOS 4.

Writes go through a metadata cache: an operation changes blocks in memory and
commits them at its end, so a failed operation (disk full, bad input stream)
leaves the volume as it was. Blocks released by an operation return to the
bitmap only when it succeeds. A transaction left in the handler's journal is
applied in memory for reading and written back before the first change.
"""

import re
import struct
import sys
from array import array
from contextlib import contextmanager

from .ffs import FSError
from ..blkdev import fill_parallel, alloc_read_buffer
from .util import amiga_to_datetime, datetime_to_amiga, protect_to_str
from .util import now as clock

DOSTYPE_NGF0 = 0x4E474600
MAGIC = b"NGF\x00"

T_JOURNAL = 0x0000
T_FILE = 0x0001
T_DIR = 0x0002
T_ROOT = 0x000B
T_BITMAP = 0x000C
T_DIREXT = 0x000D
T_FILEEXT = 0x000E
T_COMMENT = 0x000F
T_SOFTLINK = 0x0100
T_LINKFILE = 0x0101
T_LINKDIR = 0x0102

FILE_TYPES = (T_FILE, T_SOFTLINK, T_LINKFILE)
DIR_TYPES = (T_DIR, T_LINKDIR)
OBJECT_TYPES = FILE_TYPES + DIR_TYPES

# type -> (magic offset, magic)
MAGICS = {
    T_JOURNAL: (0x30, 0x4072B926),
    T_FILE: (0x180, 0x4729C275),
    T_SOFTLINK: (0x180, 0x4729C275),
    T_LINKFILE: (0x180, 0x4729C275),
    T_DIR: (0x170, 0x83B56271),
    T_LINKDIR: (0x170, 0x83B56271),
    T_ROOT: (0x1D0, 0x58204F52),
    T_BITMAP: (0x34, 0x7036E259),
    T_DIREXT: (0x34, 0x50672A44),
    T_FILEEXT: (0x2C, 0x370C2195),
    T_COMMENT: (0x20, 0x1075F243),
}

NAME_MAX = 254
VOLNAME_MAX = 255
JOURNAL_BLOCKS = 33
CLUSTER = 32
DIR_SLOTS, DIREXT_SLOTS = 0x178, 0x38
FILE_EXTENTS, FILEEXT_EXTENTS = 0x188, 0x30
MAX_CHAIN = 1_000_000
CACHE_LIMIT = 20000
MONTHS = "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec".split()

# partition size limit -> block size (handler table)
BLOCK_SIZES = [(1 << 20, 512), (10 << 20, 512), (100 << 20, 1024),
               (1 << 30, 1024), (10 << 30, 2048), (100 << 30, 2048),
               (1 << 40, 4096), (10 << 40, 4096), (100 << 40, 8192),
               (1 << 50, 8192), (10 << 50, 16384), (100 << 50, 16384)]


def _u16(b, o):
    return struct.unpack_from(">H", b, o)[0]


def _u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from(">Q", b, o)[0]


def _p16(b, o, v):
    struct.pack_into(">H", b, o, v)


def _p32(b, o, v):
    struct.pack_into(">I", b, o, v & 0xFFFFFFFF)


def _p64(b, o, v):
    struct.pack_into(">Q", b, o, v)


def _sum(raw):
    a = array("I", bytes(raw))
    if sys.byteorder == "little":
        a.byteswap()
    return sum(a) & 0xFFFFFFFF


def _stamp(dt):
    days, mins, ticks = datetime_to_amiga(dt)
    return struct.pack(">3H", min(days, 0xFFFF), mins, ticks)


def _when(raw, off):
    return amiga_to_datetime(*struct.unpack_from(">3H", raw, off))


def _upper(code):
    if 0x61 <= code <= 0x7A or (0xE0 <= code <= 0xFE and code != 0xF7):
        return code - 32
    if code == 0xB5:
        return 0x39C
    if code == 0xFF:
        return 0x178
    return code


def name_key(name):
    """Case folding of the handler: Unicode upper case for valid UTF-8
    (known up to U+00FF), otherwise only a-z, so high Latin-1 letters of a
    non-UTF-8 name are not folded."""
    name = bytes(name)
    try:
        text = name.decode("utf-8")
    except UnicodeDecodeError:
        return name.upper()
    return "".join(chr(_upper(ord(c))) for c in text).encode("utf-8")


def block_size_for(size_bytes, sector=512):
    if size_bytes < (1 << 20):
        raise FSError("NGFS needs a partition of at least 1 MB")
    for limit, bs in BLOCK_SIZES:
        if size_bytes <= limit:
            return max(sector, bs)
    raise FSError("partition too large for NGFS")


def layout(total, bs, root_no):
    """Placement of bitmap, journal and root directory (handler algorithm)."""
    first_alloc = root_no + 1
    longs = (bs - 0x40) // 4
    bpm = 32 * longs
    base = first_alloc + 1 + JOURNAL_BLOCKS
    x, seen = base, set()
    while True:
        n = (total - x + bpm - 1) // bpm
        r = (total - x) % bpm
        if base + n == x:
            break
        if x in seen:
            raise FSError("NGFS cannot lay out this partition size; "
                          "make it a few blocks smaller")
        seen.add(x)
        x = base + n
    if r == 0:
        raise FSError("NGFS cannot lay out this partition size; "
                      "make it a few blocks smaller")
    bitmap = first_alloc + (n // 2) * bpm - ((bpm - r) if n % 2 == 0 else 0)
    journal = bitmap + n
    rootdir = journal + JOURNAL_BLOCKS
    if bitmap < first_alloc or rootdir >= total - 1:
        raise FSError("partition too small for NGFS")
    return {"first_alloc": first_alloc, "longs": longs, "bpm": bpm, "n": n,
            "r": r, "bitmap": bitmap, "journal": journal, "rootdir": rootdir}


def map_first(i, lay):
    """First block covered by bitmap block `i`."""
    if i % 2 == 0:
        return lay["rootdir"] + (i // 2) * lay["bpm"]
    if i != lay["n"] - 1:
        return lay["bitmap"] - ((i + 1) // 2) * lay["bpm"]
    return lay["bitmap"] - (i // 2) * lay["bpm"] - lay["r"]


class NGFSEntry:
    """A directory entry. `blk` is the listed object; for hard links
    `target` is the object that holds the content."""

    __slots__ = ("name", "blk", "type", "target", "target_type", "size",
                 "protect", "date", "comment", "parent", "uid", "gid")

    def is_dir(self):
        return self.target_type == T_DIR

    def is_file(self):
        return self.target_type == T_FILE

    def is_link(self):
        """Soft links only: hard links behave like their target."""
        return self.type == T_SOFTLINK

    def is_hardlink(self):
        return self.type in (T_LINKFILE, T_LINKDIR)

    def type_str(self):
        if self.type == T_SOFTLINK:
            return "softlink"
        if self.is_hardlink():
            return "hardlink"
        return "dir" if self.type == T_DIR else "file"

    def name_str(self):
        return self.name.decode("latin-1")

    def mtime(self):
        return self.date

    def protect_str(self):
        return protect_to_str(self.protect)

    def get_info(self):
        return {
            "name": self.name_str(),
            "type": self.type_str(),
            "size": self.size if self.is_file() else None,
            "protect": self.protect_str(),
            "comment": self.comment.decode("latin-1"),
            "mtime": self.date.isoformat(sep=" ", timespec="seconds"),
            "block": self.blk,
        }


class NGFSVolume:
    max_name_len = NAME_MAX
    wants_dos_env = True

    def __init__(self, blkdev, sec_per_blk=1, reserved=2, dos_type=None,
                 dos_env=None):
        self.dev = blkdev
        self.dos_type = dos_type
        self.dos_env = dos_env
        self.reserved = reserved if dos_env is None else dos_env.reserved
        self.read_only = True
        self.label = None
        self.bs = blkdev.block_bytes
        self.spb = 1
        self._reset_state()

    def _reset_state(self):
        self._cache = {}
        self._dirty = set()
        self._undo = None
        self._names = {}
        self._frees = []
        self._replay = {}
        self._heads = []
        self._mapfree = {}
        self._bulk_depth = 0
        self._bulk_every = 1
        self._bulk_ops = 0
        self.pending_transaction = False

    # ================================================================ blocks
    def _read_raw(self, blk, count=1):
        if blk < 0 or blk + count > self.total:
            raise FSError("NGFS block %d out of volume" % blk)
        if self._replay and count == 1 and blk in self._replay:
            return self._replay[blk]
        return self.dev.read(blk * self.spb, count * self.spb)

    def _load(self, blk):
        raw = self._cache.get(blk)
        if raw is None:
            raw = bytearray(self._read_raw(blk))
            if _u64(raw, 0) != blk:
                raise FSError("NGFS block %d: own address says %d" % (blk, _u64(raw, 0)))
            if _sum(raw) != _u16(raw, 0x12):
                raise FSError("NGFS block %d: bad checksum" % blk)
            if len(self._cache) > CACHE_LIMIT:
                self._cache = {b: r for b, r in self._cache.items()
                               if b in self._dirty
                               or (self._undo and b in self._undo)}
            self._cache[blk] = raw
        return raw

    def _get(self, blk, types):
        """Verified metadata block of one of `types` (do not modify)."""
        raw = self._load(blk)
        btype = _u16(raw, 0x10)
        if btype not in types:
            raise FSError("NGFS block %d: unexpected type 0x%x" % (blk, btype))
        off, magic = MAGICS[btype]
        if _u32(raw, off) != magic:
            raise FSError("NGFS block %d: bad magic" % blk)
        return raw

    def _remember(self, blk):
        if self._undo is not None and blk not in self._undo:
            old = self._cache.get(blk)
            self._undo[blk] = (None if old is None else bytes(old),
                               blk in self._dirty)

    def _mod(self, blk, types):
        raw = self._get(blk, types)
        self._remember(blk)
        self._dirty.add(blk)
        return raw

    def _blank(self, blk, parent, btype):
        raw = bytearray(self.bs)
        struct.pack_into(">QQH", raw, 0, blk, parent, btype)
        off, magic = MAGICS[btype]
        _p32(raw, off, magic)
        return raw

    def _new(self, blk, parent, btype):
        self._remember(blk)
        raw = self._blank(blk, parent, btype)
        self._cache[blk] = raw
        self._dirty.add(blk)
        return raw

    def _seal(self, raw):
        _p32(raw, 0x14, 0)
        _p32(raw, 0x14, _u16(raw, 0x12) - _sum(raw))

    def _write_sealed(self, blk, raw):
        self._seal(raw)
        self.dev.write(blk * self.spb, bytes(raw))

    def _commit(self):
        for blk in sorted(self._dirty):
            self._write_sealed(blk, self._cache[blk])
        self._dirty.clear()
        self.dev.flush()

    # ========================================================== transactions
    def _require_writable(self):
        if self.dev.read_only:
            raise FSError("NGFS volume is read-only")

    @contextmanager
    def _operation(self):
        self._require_writable()
        if self._undo is not None:
            yield
            return
        if self.pending_transaction:
            self._apply_journal()
        self._undo = {}
        self._frees = []
        try:
            yield
            for start, count in self._frees:
                self._mark(start, count, used=False)
        except BaseException:
            for blk, (old, dirty) in self._undo.items():
                if old is None:
                    self._cache.pop(blk, None)
                else:
                    self._cache[blk] = bytearray(old)
                if dirty:
                    self._dirty.add(blk)
                else:
                    self._dirty.discard(blk)
            self._names.clear()
            self._mapfree.clear()
            self._undo = None
            raise
        self._undo = None
        if self._bulk_depth:
            self._bulk_ops += 1
            if self._bulk_ops % self._bulk_every == 0:
                self._commit()
        else:
            self._commit()

    @contextmanager
    def bulk(self, flush_every=1024):
        self._require_writable()
        self._bulk_depth += 1
        self._bulk_every = max(1, flush_every)
        try:
            yield self
        finally:
            self._bulk_depth -= 1
            if not self._bulk_depth:
                self._commit()

    # -- journal -------------------------------------------------------------
    def _load_journal(self):
        if not self.journal_blocks:
            return
        for cluster in (16, 32, 64):
            if self.journal_blocks < cluster + 1:
                continue
            blk = self.journal + cluster
            if blk >= self.total:
                continue
            raw = self._read_raw(blk)
            if (_u64(raw, 0) != blk or _u32(raw, 0x30) != MAGICS[T_JOURNAL][1]
                    or _sum(raw) != _u16(raw, 0x12)):
                continue
            count, home = _u32(raw, 0x34), _u64(raw, 0x28)
            if not count:
                continue
            if count > cluster or home + count > self.total:
                raise FSError("NGFS journal holds an invalid transaction")
            data = self.dev.read((self.journal) * self.spb, count * self.spb)
            for i in range(count):
                self._replay[home + i] = bytes(data[i * self.bs:(i + 1) * self.bs])
            self._heads.append((blk, bytes(raw)))
            self.pending_transaction = True

    def _apply_journal(self):
        for blk, data in sorted(self._replay.items()):
            self.dev.write(blk * self.spb, data)
        self.dev.flush()
        for blk, head in self._heads:
            raw = bytearray(head)
            _p32(raw, 0x34, 0)
            self._write_sealed(blk, raw)
        self.dev.flush()
        self._replay, self._heads = {}, []
        self._cache = {}
        self._mapfree = {}
        self.pending_transaction = False

    # ================================================================= mount
    def open(self):
        self._reset_state()
        head = bytes(self.dev.read(0))
        if head[:4] != MAGIC:
            raise FSError("no NGF\\0 header")
        if _sum(head) != 0:
            raise FSError("NGFS block 0 checksum invalid")
        text = head[8:].split(b"\x00", 1)[0].decode("latin-1")
        if not text.startswith("Amiga Partition:"):
            raise FSError("unknown NGFS block 0 text")
        self.params = dict(
            (k.strip(), v.strip()) for k, v in
            (line.split("=", 1) for line in text.splitlines() if "=" in line))
        try:
            sector = int(self.params["SectorSize"])
            spb = int(self.params["SectorsPerBlock"])
            variant = int(self.params["Variant"])
            reserved = int(self.params.get("Reserved", 2))
        except (KeyError, ValueError):
            raise FSError("NGFS block 0 parameters are incomplete")
        if variant != 4:
            raise FSError("unsupported NGFS variant %d" % variant)
        bs = sector * spb
        if bs < 512 or bs > 32768 or bs & (bs - 1) or bs % self.dev.block_bytes:
            raise FSError("invalid NGFS block size %d" % bs)
        self.bs, self.spb = bs, bs // self.dev.block_bytes
        self.root_no = reserved or 2
        self.total = self.dev.num_blocks // self.spb
        root, self.root_error = None, None
        for blk in (self.root_no, None):
            at = blk if blk is not None else self.total - 1
            try:
                raw = bytes(self._read_raw(at))
                if (_u64(raw, 0) != at or _u16(raw, 0x10) != T_ROOT
                        or _u32(raw, 0x1D0) != MAGICS[T_ROOT][1] or _sum(raw)
                        or _u32(raw, 0x1C8) != bs):
                    raise FSError("block %d is not a valid root block" % at)
                root = raw
                break
            except FSError as ex:
                self.root_error = str(ex)
        if root is None:
            raise FSError("no valid NGFS root block: %s" % self.root_error)
        total = _u64(root, 0x168)
        if not 8 <= total <= self.total:
            raise FSError("NGFS volume of %d blocks does not fit the device" % total)
        self.total = total
        n = _u16(root, 0x40)
        self.label = root[0x42:0x42 + n].decode("latin-1")
        self.created, self.modified = _when(root, 0x34), _when(root, 0x3A)
        self.first_alloc, self.last_alloc = _u64(root, 0x180), _u64(root, 0x188)
        self.rootdir, self.bitmap = _u64(root, 0x190), _u64(root, 0x198)
        self.nmaps, self.bpm, self.last_bits = struct.unpack_from(">III", root, 0x1A0)
        self.longs = _u16(root, 0x1AC)
        self.journal, self.journal_blocks = _u64(root, 0x1B0), _u32(root, 0x1B8)
        self.lay = {"first_alloc": self.first_alloc, "longs": self.longs,
                    "bpm": self.bpm, "n": self.nmaps, "r": self.last_bits,
                    "bitmap": self.bitmap, "journal": self.journal,
                    "rootdir": self.rootdir}
        if not (self.nmaps and self.bpm and self.longs * 32 == self.bpm
                and 0x38 + 4 * self.longs <= bs
                and self.bitmap + self.nmaps <= self.total
                and self.first_alloc < self.total):
            raise FSError("NGFS root block has an impossible layout")
        self._load_journal()
        self._get(self.rootdir, (T_DIR,))
        self.read_only = self.dev.read_only
        return self

    def dos_type_str(self):
        from ..rdb.blocks import dos_type_to_str

        return dos_type_to_str(self.dos_type or DOSTYPE_NGF0)

    def free_blocks(self):
        return sum(self._map_free(i) for i in range(self.nmaps))

    def get_info(self):
        free = self.free_blocks()
        return {
            "label": self.label,
            "filesystem": "NGFS",
            "dos_type": self.dos_type_str(),
            "block_size": self.bs,
            "total_blocks": self.total,
            "free_blocks": free,
            "free_bytes": free * self.bs,
            "used_blocks": self.total - free,
            "root_block": self.root_no,
            "created": self.created.isoformat(sep=" ", timespec="seconds"),
            "modified": _when(self._get(self.rootdir, (T_DIR,)), 0x3A)
            .isoformat(sep=" ", timespec="seconds"),
            "read_only": self.read_only,
        }

    # ================================================================ format
    def _geometry(self):
        """(sector size, surfaces, sectors/track, low cyl, high cyl,
        reserved, prealloc) as the handler sees the partition."""
        sector = self.dev.block_bytes
        e = self.dos_env
        if e is not None:
            return (sector, e.surfaces, e.blk_per_trk, e.low_cyl, e.high_cyl,
                    e.reserved, e.pre_alloc)
        # bare hardfile: the usual emulator geometry of 1 x 32 sectors
        return (sector, 1, 32, 0, self.dev.num_blocks // 32 - 1,
                self.reserved, 0)

    def format(self, label, dos_type=None):
        self._require_writable()
        if not isinstance(label, bytes):
            label = label.encode("latin-1")
        if not 1 <= len(label) <= VOLNAME_MAX or any(c in b":/" or c < 32 for c in label):
            raise FSError("invalid volume name")
        sector, surfaces, spt, low, high, reserved, prealloc = self._geometry()
        sectors = (high - low + 1) * surfaces * spt
        if sectors <= 0 or sectors > self.dev.num_blocks:
            raise FSError("partition geometry does not fit the device")
        bs = block_size_for(sectors * sector, sector)
        self._reset_state()
        self.dos_type = dos_type or DOSTYPE_NGF0
        self.bs, self.spb = bs, bs // sector
        self.root_no = reserved or 2
        total = self.total = sectors // self.spb
        lay = layout(total, bs, self.root_no)
        now = clock()
        stamp = _stamp(now)

        text = "Amiga Partition:\n" + "".join("%s = %d\n" % kv for kv in (
            ("SectorSize", sector), ("Surfaces", surfaces),
            ("SectorsPerBlock", self.spb), ("SectorsPerTrack", spt),
            ("JournalBlocks", JOURNAL_BLOCKS), ("Reserved", reserved),
            ("PreAlloc", prealloc), ("LowCyl", low), ("HighCyl", high),
            ("Variant", 4)))
        text += "Format date = %d-%s-%d %d:%d:%d\n" % (
            now.day, MONTHS[now.month - 1], now.year, now.hour, now.minute, now.second)
        head = bytearray(bs)
        head[:4] = MAGIC
        head[8:8 + len(text)] = text.encode()
        _p32(head, 4, -_sum(head[:sector]))
        self.dev.write(0, bytes(head))

        for blk in (total - 1, self.root_no):
            raw = self._blank(blk, 0, T_ROOT)
            raw[0x34:0x40] = stamp + stamp
            _p16(raw, 0x40, len(label))
            raw[0x42:0x42 + len(label)] = label
            first = low * surfaces * spt
            struct.pack_into(
                ">10Q", raw, 0x158, sectors * sector, sectors, total, first,
                first + sectors - 1, lay["first_alloc"], total - 2,
                lay["rootdir"], lay["bitmap"], 0)
            struct.pack_into(">IIIHHQI", raw, 0x1A0, lay["n"], lay["bpm"], lay["r"],
                             lay["longs"], (lay["r"] + 31) // 32, lay["journal"],
                             JOURNAL_BLOCKS)
            struct.pack_into(">6HI", raw, 0x1BC, 0, self.spb, sector, 1,
                             sector.bit_length() - 1, bs.bit_length() - 1, bs)
            _p32(raw, 0x1CC, 0)
            _p32(raw, 0x14, -_sum(raw))
            self.dev.write(blk * self.spb, bytes(raw))

        longs = lay["longs"]
        for i in range(lay["n"]):
            nbits = lay["r"] if i == lay["n"] - 1 else lay["bpm"]
            used_longs = (nbits + 31) // 32
            bits = bytearray(4 * longs)
            if i == lay["n"] - 1:
                rest = nbits % 32
                _p32(bits, 4 * (used_longs - 1), 0xFFFFFFFF >> rest if rest else 0)
                bits[4 * used_longs:] = b"\xff" * (4 * (longs - used_longs))
            if i == 0:
                bits[0] |= 0x80                       # the root directory
            raw = self._blank(lay["bitmap"] + i, 0, T_BITMAP)
            struct.pack_into(">IIQI", raw, 0x20, used_longs, 0, map_first(i, lay), nbits)
            raw[0x38:0x38 + 4 * longs] = bits
            self._write_sealed(lay["bitmap"] + i, raw)

        zero = bytes(bs)
        for cluster in (16, 32):
            blk = lay["journal"] + cluster
            if cluster != CLUSTER:
                self.dev.write(blk * self.spb, zero)
        jhead = self._blank(lay["journal"] + CLUSTER, 0, T_JOURNAL)
        self._write_sealed(lay["journal"] + CLUSTER, jhead)

        rootdir = self._blank(lay["rootdir"], 0, T_DIR)
        rootdir[0x34:0x40] = stamp + stamp
        _p32(rootdir, 0x144, 1)
        slots = (bs - DIR_SLOTS) // 8
        struct.pack_into(">HH", rootdir, 0x15C, slots, slots)
        self._write_sealed(lay["rootdir"], rootdir)
        self.dev.flush()
        self.open()
        self.mkdir(".restored")
        return self

    # ================================================================ bitmap
    def _map_index(self, blk):
        if self.first_alloc <= blk < self.bitmap:
            return 2 * ((self.bitmap - blk - 1) // self.bpm) + 1
        if self.rootdir <= blk < self.total - 1:
            return 2 * ((blk - self.rootdir) // self.bpm)
        raise FSError("block %d is not covered by the bitmap" % blk)

    def _map(self, i):
        """-> (raw, first_block, nbits, longs_in_use)."""
        if not 0 <= i < self.nmaps:
            raise FSError("no bitmap block %d" % i)
        raw = self._get(self.bitmap + i, (T_BITMAP,))
        longs, first, nbits = _u32(raw, 0x20), _u64(raw, 0x28), _u32(raw, 0x30)
        if longs > self.longs or nbits > 32 * longs:
            raise FSError("bitmap block %d is inconsistent" % (self.bitmap + i))
        return raw, first, nbits, longs

    def _map_bits(self, i):
        """-> (first_block, '0'/'1' string of nbits; '1' = used)."""
        raw, first, nbits, longs = self._map(i)
        if not nbits:
            return first, ""
        value = int.from_bytes(raw[0x38:0x38 + 4 * longs], "big")
        return first, format(value, "0%db" % (32 * longs))[:nbits]

    def _map_free(self, i):
        n = self._mapfree.get(i)
        if n is None:
            n = self._mapfree[i] = self._map_bits(i)[1].count("0")
        return n

    def _mark(self, start, count, used):
        while count:
            i = self._map_index(start)
            _, first, nbits, longs = self._map(i)
            off = start - first
            n = min(count, nbits - off)
            if off < 0 or n <= 0:
                raise FSError("block %d does not match bitmap block %d" % (start, i))
            raw = self._mod(self.bitmap + i, (T_BITMAP,))
            width = 32 * longs
            value = int.from_bytes(raw[0x38:0x38 + 4 * longs], "big")
            mask = ((1 << n) - 1) << (width - off - n)
            if used:
                if value & mask:
                    raise FSError("block %d+%d allocated twice" % (start, n))
                value |= mask
            else:
                if value & mask != mask:
                    raise FSError("block %d+%d freed twice" % (start, n))
                value &= ~mask
            raw[0x38:0x38 + 4 * longs] = value.to_bytes(4 * longs, "big")
            _p16(raw, 0x12, 2)
            self._mapfree.pop(i, None)
            start += n
            count -= n

    def _alloc(self, count, hint=None):
        """Allocate `count` blocks -> [(start, length), ...], contiguous
        when possible, starting from the bitmap of `hint`."""
        try:
            h = self._map_index(hint) if hint is not None and hint != self.rootdir else 0
        except FSError:
            h = 0
        order = [h] + [i for i in range(self.nmaps) if i != h]
        if count > 1:
            need = "0" * count if count <= self.bpm else None
            if need:
                for i in order:
                    if self._map_free(i) >= count:
                        first, bits = self._map_bits(i)
                        pos = bits.find(need)
                        if pos >= 0:
                            self._mark(first + pos, count, used=True)
                            return [(first + pos, count)]
        runs, left = [], count
        for i in order:
            if not self._map_free(i):
                continue
            first, bits = self._map_bits(i)
            for m in re.finditer("0+", bits):
                n = min(left, m.end() - m.start())
                runs.append((first + m.start(), n))
                left -= n
                if not left:
                    break
            if not left:
                break
        if left:
            raise FSError("disk full: need %d blocks, %d free"
                          % (count, count - left))
        for start, n in runs:
            self._mark(start, n, used=True)
        return runs

    def _alloc_one(self, hint):
        return self._alloc(1, hint)[0][0]

    def _free_later(self, start, count=1):
        self._frees.append((start, count))

    # =============================================================== objects
    def _obj(self, blk):
        return self._get(blk, OBJECT_TYPES)

    @staticmethod
    def _name_of(raw):
        n = _u16(raw, 0x40)
        if n > VOLNAME_MAX:
            raise FSError("name length %d" % n)
        return bytes(raw[0x42:0x42 + n])

    def _comment_of(self, raw):
        blk = _u64(raw, 0x20)
        if not blk:
            return b""
        c = self._get(blk, (T_COMMENT,))
        return bytes(c[0x26:0x26 + _u16(c, 0x24)])

    def _target(self, blk):
        """Follow a hard link to the object that holds the content."""
        seen = set()
        while True:
            raw = self._obj(blk)
            if _u16(raw, 0x10) not in (T_LINKFILE, T_LINKDIR):
                return blk, raw
            nxt = _u64(raw, 0x150)
            if not nxt or blk in seen:
                raise FSError("broken hard link chain at block %d" % blk)
            seen.add(blk)
            blk = nxt

    def _entry(self, blk, parent=None):
        raw = self._obj(blk)
        e = NGFSEntry()
        e.blk = blk
        e.type = _u16(raw, 0x10)
        e.name = self._name_of(raw)
        e.parent = _u64(raw, 8) if parent is None else parent
        e.target, t = (self._target(blk) if e.type in (T_LINKFILE, T_LINKDIR)
                       else (blk, raw))
        e.target_type = _u16(t, 0x10)
        e.size = _u64(t, 0x160) if e.target_type in FILE_TYPES else 0
        e.protect = _u32(t, 0x28)
        e.uid, e.gid = _u32(t, 0x2C), _u32(t, 0x30)
        e.date = _when(t, 0x3A)
        e.comment = self._comment_of(t)
        return e

    def root_entry(self):
        e = self._entry(self.rootdir)
        e.name = self.label.encode("latin-1")
        return e

    # =========================================================== directories
    def _dir_chain(self, dirblk):
        """Yield (block, slot_base, raw) of a directory and its extensions."""
        raw = self._get(dirblk, (T_DIR,))
        yield dirblk, DIR_SLOTS, raw
        blk, seen = _u64(raw, 0x18), set()
        while blk:
            if blk in seen:
                raise FSError("directory extension chain loops at %d" % blk)
            seen.add(blk)
            raw = self._get(blk, (T_DIREXT,))
            if _u64(raw, 0x28) != dirblk:
                raise FSError("directory extension %d belongs to another directory" % blk)
            yield blk, DIREXT_SLOTS, raw
            blk = _u64(raw, 0x18)

    def _children(self, dirblk):
        for _, base, raw in self._dir_chain(dirblk):
            for off in range(base, self.bs - 7, 8):
                child = _u64(raw, off)
                if child:
                    yield child

    def _dir_names(self, dirblk):
        names = self._names.get(dirblk)
        if names is None:
            names = {name_key(self._name_of(self._obj(c))): c
                     for c in self._children(dirblk)}
            self._names[dirblk] = names
        return names

    # ================================================================= paths
    @staticmethod
    def _split(path):
        if isinstance(path, str):
            path = path.encode("latin-1", errors="replace")
        return [p for p in path.split(b"/") if p]

    def resolve(self, path):
        cur = self.root_entry()
        for seg in self._split(path):
            if not cur.is_dir():
                raise FSError("'%s' is not a directory" % cur.name_str())
            blk = self._dir_names(cur.target).get(name_key(seg))
            if blk is None:
                raise FSError("path not found: %s" % (
                    path.decode("latin-1") if isinstance(path, bytes) else path))
            cur = self._entry(blk, cur.target)
        return cur

    def _list(self, entry):
        return [self._entry(c, entry.target) for c in self._children(entry.target)]

    def list_dir(self, path=""):
        e = path if isinstance(path, NGFSEntry) else self.resolve(path)
        if not e.is_dir():
            raise FSError("not a directory")
        entries = self._list(e)
        entries.sort(key=lambda x: x.name.lower())
        return entries

    def walk(self, path=""):
        """Depth-first (prefix, entry); directory hard links are listed but
        not entered."""
        start = self.resolve(path)
        if not start.is_dir():
            raise FSError("not a directory")
        base = "/".join(p.decode("latin-1") for p in self._split(path))
        stack, seen = [(base, start)], set()
        while stack:
            prefix, d = stack.pop()
            if d.target in seen:
                raise FSError("directory loop at block %d" % d.target)
            seen.add(d.target)
            for e in self._list(d):
                yield prefix, e
                if e.type == T_DIR:
                    stack.append(((prefix + "/" if prefix else "") + e.name_str(), e))

    # ============================================================ file data
    def _extent_blocks(self, blk):
        """Yield (block, raw, table_offset, max, used) of a file header and
        its extent extensions."""
        raw = self._get(blk, FILE_TYPES)
        yield blk, raw, FILE_EXTENTS, _u16(raw, 0x158), _u16(raw, 0x15A)
        nxt, seen = _u64(raw, 0x18), set()
        while nxt:
            if nxt in seen:
                raise FSError("extent extension chain loops at %d" % nxt)
            seen.add(nxt)
            raw = self._get(nxt, (T_FILEEXT,))
            if _u64(raw, 0x20) != blk:
                raise FSError("extent extension %d belongs to another file" % nxt)
            yield nxt, raw, FILEEXT_EXTENTS, _u16(raw, 0x28), _u16(raw, 0x2A)
            nxt = _u64(raw, 0x18)

    def _extents(self, blk):
        out = []
        for eblk, raw, base, maximum, used in self._extent_blocks(blk):
            if base + 12 * maximum > self.bs:
                raise FSError("block %d: %d extent slots do not fit" % (eblk, maximum))
            for k in range(min(used, maximum)):
                start = _u64(raw, base + 8 * k)
                length = _u32(raw, base + 8 * maximum + 4 * k)
                if not length:
                    break
                if start < self.first_alloc or start + length > self.total - 1:
                    raise FSError("block %d: extent %d+%d out of range" % (eblk, start, length))
                out.append((start, length))
        return out

    def _file_entry(self, path):
        e = path if isinstance(path, NGFSEntry) else self.resolve(path)
        if e.is_link():
            raise FSError("link: open the link target instead")
        if not e.is_file():
            raise FSError("not a file: %s" % e.name_str())
        return e

    def read_file(self, path):
        e = self._file_entry(path)
        return self._read_data(e.target, e.size, e.name_str())

    def _read_data(self, blk, size, name):
        remaining = size
        step = max(1, (16 << 20) // self.bs)
        for start, length in self._extents(blk):
            done = 0
            while done < length and remaining:
                n = min(length - done, step, -(-remaining // self.bs))
                data = self.dev.read((start + done) * self.spb, n * self.spb) \
                    if not self._replay else \
                    b"".join(self._read_raw(start + done + i) for i in range(n))
                if len(data) > remaining:
                    data = data[:remaining]
                yield data
                remaining -= len(data)
                done += n
            if not remaining:
                break
        if remaining:
            raise FSError("truncated NGFS file %s (%d bytes missing)" % (name, remaining))

    def read_file_bytes(self, path):
        e = self._file_entry(path)
        if not e.size or self._replay or not hasattr(self.dev, "read_into"):
            return b"".join(self._read_data(e.target, e.size, e.name_str()))
        segs, pos = [], 0
        for start, length in self._extents(e.target):
            want = min(length * self.bs, e.size - pos)
            if not want:
                break
            segs.append((start * self.spb, pos, want))
            pos += want
        if pos < e.size:
            raise FSError("truncated NGFS file %s (%d bytes missing)"
                          % (e.name_str(), e.size - pos))
        out = alloc_read_buffer(e.size)
        fill_parallel(self.dev, memoryview(out), segs)
        return out

    def read_softlink(self, entry):
        data = b"".join(self._read_data(entry.blk, entry.size, entry.name_str()))
        return data.split(b"\x00", 1)[0].decode("latin-1")

    def _stream_into(self, data, size, runs):
        if isinstance(data, (bytes, bytearray, memoryview)):
            view = memoryview(data)
            if len(view) < size:
                raise FSError("stream ended %d bytes early" % (size - len(view)))
            pieces = iter([view[:size]])
        elif hasattr(data, "read"):
            pieces = iter(lambda: data.read(1 << 20), b"")
        else:
            pieces = iter(data)
        buf = memoryview(b"")
        written = 0
        for start, length in runs:
            want = min(length * self.bs, size - written)
            done = 0
            while done < want:
                if not len(buf):
                    try:
                        buf = memoryview(next(pieces))
                    except StopIteration:
                        raise FSError("stream ended %d bytes early"
                                      % (size - written - done))
                    continue
                n = min(len(buf), want - done)
                full = n - n % self.bs
                if full:
                    self.dev.write((start + done // self.bs) * self.spb, buf[:full])
                    buf = buf[full:]
                    done += full
                    continue
                block = bytearray()
                need = min(self.bs, want - done)
                while len(block) < need:
                    if not len(buf):
                        try:
                            buf = memoryview(next(pieces))
                        except StopIteration:
                            raise FSError("stream ended %d bytes early"
                                          % (size - written - done - len(block)))
                        continue
                    take = min(len(buf), need - len(block))
                    block += buf[:take]
                    buf = buf[take:]
                block += bytes(self.bs - len(block))
                self.dev.write((start + done // self.bs) * self.spb, bytes(block))
                done += need
            written += want

    def _release_extents(self, blk):
        """Free the data and extension blocks of a file header."""
        for start, length in self._extents(blk):
            self._free_later(start, length)
        for eblk, _, base, _, _ in self._extent_blocks(blk):
            if base == FILEEXT_EXTENTS:
                self._free_later(eblk)

    def _store_extents(self, blk, runs):
        """Write the extent list into the header at `blk`, adding extension
        blocks as needed."""
        raw = self._mod(blk, FILE_TYPES)
        parent = _u64(raw, 8)
        maximum = (self.bs - FILE_EXTENTS) // 12
        raw[FILE_EXTENTS:] = bytes(self.bs - FILE_EXTENTS)
        _p16(raw, 0x158, maximum)
        _p64(raw, 0x18, 0)
        base, count_off, last = FILE_EXTENTS, 0x15A, blk
        pos = 0
        while True:
            part = runs[pos:pos + maximum]
            _p16(raw, count_off, len(part))
            for k, (start, length) in enumerate(part):
                _p64(raw, base + 8 * k, start)
                _p32(raw, base + 8 * maximum + 4 * k, length)
            pos += len(part)
            if pos >= len(runs):
                return
            new = self._alloc_one(last)
            _p64(raw, 0x18, new)
            raw = self._new(new, parent, T_FILEEXT)
            _p64(raw, 0x20, blk)
            maximum = (self.bs - FILEEXT_EXTENTS) // 12
            _p16(raw, 0x28, maximum)
            base, count_off, last = FILEEXT_EXTENTS, 0x2A, new

    def _write_data(self, blk, data, size):
        """Allocate, fill and record the data of the file header `blk`."""
        count = max(1, (size + self.bs - 1) // self.bs)   # never zero extents
        runs = []
        for start, length in self._alloc(count, blk):
            if runs and runs[-1][0] + runs[-1][1] == start:
                runs[-1] = (runs[-1][0], runs[-1][1] + length)
            else:
                runs.append((start, length))
        self._store_extents(blk, runs)
        _p64(self._mod(blk, FILE_TYPES), 0x160, size)
        self._stream_into(data, size, runs)

    # ====================================================== directory updates
    def _touch(self, blk, now=None, parents=True):
        """Handler's 'update with date': date, clear the archive bit; the
        parent too, and raise the date of older ancestors."""
        now = now or clock()
        stamp = _stamp(now)
        level, seen = 0, set()
        while blk and blk not in seen:
            seen.add(blk)
            raw = self._mod(blk, OBJECT_TYPES)
            raw[0x3A:0x40] = stamp
            if level < 2:
                _p32(raw, 0x28, _u32(raw, 0x28) & ~0x10)
            if not parents:
                return
            blk = _u64(raw, 8)
            level += 1

    def _insert(self, dirblk, child):
        """Link `child` into a directory (and set its parent field)."""
        last = None
        for blk, base, raw in list(self._dir_chain(dirblk)):
            free_off = 0x15E if base == DIR_SLOTS else 0x32
            if _u16(raw, free_off):
                for off in range(base, self.bs - 7, 8):
                    if not _u64(raw, off):
                        raw = self._mod(blk, (T_DIR, T_DIREXT))
                        _p64(raw, off, child)
                        _p16(raw, free_off, _u16(raw, free_off) - 1)
                        _p64(self._mod(child, OBJECT_TYPES), 8, dirblk)
                        if base == DIR_SLOTS:
                            self._touch(dirblk)
                        return
            last = blk, raw
        prev, praw = last
        new = self._alloc_one(prev)
        parent = _u64(praw, 8)
        _p64(self._mod(prev, (T_DIR, T_DIREXT)), 0x18, new)
        raw = self._new(new, parent, T_DIREXT)
        slots = (self.bs - DIREXT_SLOTS) // 8
        struct.pack_into(">QQHH", raw, 0x20, prev, dirblk, slots, slots - 1)
        _p64(raw, DIREXT_SLOTS, child)
        _p64(self._mod(child, OBJECT_TYPES), 8, dirblk)

    def _remove(self, dirblk, child):
        for blk, base, raw in list(self._dir_chain(dirblk)):
            for off in range(base, self.bs - 7, 8):
                if _u64(raw, off) != child:
                    continue
                raw = self._mod(blk, (T_DIR, T_DIREXT))
                _p64(raw, off, 0)
                free_off = 0x15E if base == DIR_SLOTS else 0x32
                free = _u16(raw, free_off) + 1
                _p16(raw, free_off, free)
                if base == DIR_SLOTS:
                    self._touch(dirblk)
                elif free == _u16(raw, 0x30):
                    prev, nxt = _u64(raw, 0x20), _u64(raw, 0x18)
                    _p64(self._mod(prev, (T_DIR, T_DIREXT)), 0x18, nxt)
                    if nxt:
                        _p64(self._mod(nxt, (T_DIREXT,)), 0x20, prev)
                    self._free_later(blk)
                    if prev == dirblk:
                        self._touch(dirblk)
                return
        raise FSError("object %d is not in directory %d" % (child, dirblk))

    def _set_name(self, blk, name):
        raw = self._mod(blk, OBJECT_TYPES)
        _p16(raw, 0x40, len(name))
        raw[0x42:0x42 + len(name) + 1] = name + b"\x00"

    def _set_comment(self, blk, comment):
        raw = self._obj(blk)
        old = _u64(raw, 0x20)
        comment = bytes(comment)[:self.bs - 0x27]
        if not comment:
            if old:
                _p64(self._mod(blk, OBJECT_TYPES), 0x20, 0)
                self._free_later(old)
            return
        if old:
            c = self._mod(old, (T_COMMENT,))
        else:
            old = self._alloc_one(blk)
            c = self._new(old, blk, T_COMMENT)
            _p64(self._mod(blk, OBJECT_TYPES), 0x20, old)
        c[0x24:] = bytes(self.bs - 0x24)
        _p16(c, 0x24, len(comment))
        c[0x26:0x26 + len(comment)] = comment

    def _check_name(self, name):
        if not 1 <= len(name) <= NAME_MAX:
            raise FSError("invalid NGFS name length (1..%d)" % NAME_MAX)
        if any(c in b"/:" or c < 32 for c in name):
            raise FSError("invalid characters in name")

    def _split_parent(self, path):
        parts = self._split(path)
        if not parts:
            raise FSError("empty path")
        parent = self.resolve(b"/".join(parts[:-1]))
        if not parent.is_dir():
            raise FSError("parent is not a directory")
        return parent.target, parts[-1]

    def _create(self, dirblk, name, btype, protect=0, now=None):
        """New object header, linked into `dirblk`."""
        self._check_name(name)
        now = now or clock()
        names = self._dir_names(dirblk)
        blk = self._alloc_one(dirblk)
        raw = self._new(blk, dirblk, btype)
        stamp = _stamp(now)
        raw[0x34:0x40] = stamp + stamp
        _p32(raw, 0x28, protect)
        _p32(raw, 0x144, 1)
        if btype in DIR_TYPES:
            slots = (self.bs - DIR_SLOTS) // 8
            struct.pack_into(">HH", raw, 0x15C, slots, slots)
        else:
            _p16(raw, 0x158, (self.bs - FILE_EXTENTS) // 12)
        self._set_name(blk, name)
        self._insert(dirblk, blk)
        names[name_key(name)] = blk
        return blk

    def _exists(self, dirblk, name):
        return self._dir_names(dirblk).get(name_key(name))

    # ============================================================ public API
    def write_file(self, path, data, size=None, protect=0, comment=b"",
                   mtime=None):
        self._require_writable()
        if size is None:
            if not hasattr(data, "__len__"):
                raise FSError("size= is required for streaming sources")
            size = len(data)
        with self._operation():
            dirblk, name = self._split_parent(path)
            old = self._exists(dirblk, name)
            if old is not None:
                e = self._entry(old, dirblk)
                if not e.is_file():
                    raise FSError("exists and is not a file: %s" % path)
                blk = e.target               # keep the header (and its links)
                self._release_extents(blk)
                _p32(self._mod(blk, FILE_TYPES), 0x28, protect)
            else:
                blk = self._create(dirblk, name, T_FILE, protect, mtime)
            self._set_comment(blk, comment)
            self._write_data(blk, data, size)
            self._touch(blk, parents=False)
            self._mod(blk, FILE_TYPES)[0x3A:0x40] = _stamp(mtime or clock())
        return blk

    def set_date(self, path, mtime):
        """Date of an existing object; nothing else changes."""
        with self._operation():
            e = self.resolve(path)
            self._mod(e.target, OBJECT_TYPES)[0x3A:0x40] = _stamp(mtime)

    def mkdir(self, path, protect=0, comment=b"", mtime=None):
        with self._operation():
            dirblk, name = self._split_parent(path)
            if self._exists(dirblk, name) is not None:
                raise FSError("already exists: %s" % path)
            blk = self._create(dirblk, name, T_DIR, protect, mtime)
            if comment:
                self._set_comment(blk, comment)
            return blk

    def makedirs(self, path):
        cur = []
        for seg in self._split(path):
            cur.append(seg)
            parent = self.resolve(b"/".join(cur[:-1]))
            blk = self._exists(parent.target, seg)
            if blk is None:
                self.mkdir(b"/".join(cur))
            elif not self._entry(blk).is_dir():
                raise FSError("'%s' exists and is not a directory"
                              % b"/".join(cur).decode("latin-1"))

    def set_comment(self, path, comment):
        if isinstance(comment, str):
            comment = comment.encode("latin-1", errors="replace")
        with self._operation():
            e = self.resolve(path)
            if e.target == self.rootdir:
                raise FSError("the root directory has no comment")
            self._set_comment(e.target, comment)

    def make_softlink(self, path, target):
        if not isinstance(target, bytes):
            target = target.encode("latin-1", errors="replace")
        if not target or len(target) >= self.bs or b"\x00" in target:
            raise FSError("invalid link target")
        with self._operation():
            dirblk, name = self._split_parent(path)
            if self._exists(dirblk, name) is not None:
                raise FSError("already exists: %s" % path)
            blk = self._create(dirblk, name, T_SOFTLINK)
            self._write_data(blk, target, len(target))
        return blk

    def _is_inside(self, dirblk, ancestor):
        seen = set()
        while dirblk and dirblk not in seen:
            if dirblk == ancestor:
                return True
            seen.add(dirblk)
            dirblk = _u64(self._get(dirblk, (T_DIR,)), 8)
        return False

    def make_hardlink(self, path, target):
        with self._operation():
            t = self.resolve(target)
            if t.is_link():
                raise FSError("cannot hard link a soft link")
            if t.target == self.rootdir:
                raise FSError("cannot hard link the root directory")
            dirblk, name = self._split_parent(path)
            if self._exists(dirblk, name) is not None:
                raise FSError("already exists: %s" % path)
            if t.is_dir() and self._is_inside(dirblk, t.target):
                raise FSError("a directory link inside its own target")
            blk = self._create(dirblk, name, T_LINKDIR if t.is_dir() else T_LINKFILE,
                               t.protect)
            old = _u64(self._obj(t.target), 0x148)
            _p64(self._mod(blk, OBJECT_TYPES), 0x150, t.target)
            head = self._mod(t.target, OBJECT_TYPES)
            _p64(head, 0x148, blk)
            _p32(head, 0x144, _u32(head, 0x144) + 1)
            if old:
                _p64(self._mod(old, OBJECT_TYPES), 0x150, blk)
                _p64(self._mod(blk, OBJECT_TYPES), 0x148, old)
        return blk

    def delete(self, path, recursive=False):
        with self._operation():
            if isinstance(path, NGFSEntry):
                dirblk, blk = path.parent, path.blk
                if blk == self.rootdir:
                    raise FSError("cannot delete the root directory")
            else:
                dirblk, name = self._split_parent(path)
                blk = self._exists(dirblk, name)
                if blk is None:
                    raise FSError("path not found: %s" % path)
            self._delete(dirblk, blk, recursive)

    def _forget(self, dirblk, blk):
        """Unlink from a directory, keeping the cached names right."""
        names = self._dir_names(dirblk)
        key = name_key(self._name_of(self._obj(blk)))
        self._remove(dirblk, blk)
        names.pop(key, None)

    def _delete(self, dirblk, blk, recursive):
        raw = self._obj(blk)
        btype = _u16(raw, 0x10)
        newest = _u64(raw, 0x148)
        if btype in (T_LINKFILE, T_LINKDIR):
            prev, older = _u64(raw, 0x150), newest
            if not prev:
                raise FSError("hard link %d has no back pointer" % blk)
            target = self._target(blk)[0]
            _p64(self._mod(prev, OBJECT_TYPES), 0x148, older)
            if older:
                _p64(self._mod(older, OBJECT_TYPES), 0x150, prev)
            t = self._mod(target, OBJECT_TYPES)
            _p32(t, 0x144, max(1, _u32(t, 0x144)) - 1)
            self._forget(dirblk, blk)
            self._free_later(blk)
            return
        if btype == T_DIR:
            kids = list(self._children(blk))
            if kids and not recursive:
                raise FSError("directory not empty: %s"
                              % self._name_of(raw).decode("latin-1"))
            if not newest:
                while kids:
                    self._delete(blk, kids[0], True)
                    kids = list(self._children(blk))
        if newest:
            # the object survives under the name of its newest link
            link = self._obj(newest)
            link_dir, name = _u64(link, 8), self._name_of(link)
            older = _u64(link, 0x148)
            if older:
                _p64(self._mod(older, OBJECT_TYPES), 0x150, blk)
            _p64(self._mod(blk, OBJECT_TYPES), 0x148, older)
            self._forget(link_dir, newest)
            self._free_later(newest)
            self._forget(dirblk, blk)
            self._set_name(blk, name)
            self._insert(link_dir, blk)
            self._dir_names(link_dir)[name_key(name)] = blk
            return
        comment = _u64(self._obj(blk), 0x20)
        self._forget(dirblk, blk)
        if comment:
            self._free_later(comment)
        if btype == T_DIR:
            for eblk, base, _ in list(self._dir_chain(blk)):
                if base == DIREXT_SLOTS:
                    self._free_later(eblk)
            self._names.pop(blk, None)
        else:
            self._release_extents(blk)
        self._free_later(blk)

    def rename(self, src, dst):
        with self._operation():
            e = self.resolve(src)
            if e.blk == self.rootdir:
                raise FSError("cannot rename the root directory")
            new_dir, new_name = self._split_parent(dst)
            self._check_name(new_name)
            clash = self._exists(new_dir, new_name)
            if clash is not None and clash != e.blk:
                raise FSError("destination exists: %s" % dst)
            if e.type == T_DIR and self._is_inside(new_dir, e.blk):
                raise FSError("cannot move a directory into itself")
            self._forget(e.parent, e.blk)
            self._set_name(e.blk, new_name)
            names = self._dir_names(new_dir)
            self._insert(new_dir, e.blk)
            names[name_key(new_name)] = e.blk

    # ================================================================= check
    def check(self, deep=False):
        from .ngfs_check import check_volume

        return check_volume(self, deep)
