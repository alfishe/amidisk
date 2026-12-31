"""Native SFS engine: SFS\\0 and AmigaOS 4 SFS\\2 (read/write/format/check).

On-disk layout and update rules follow doc/sfs2-format.md, which was derived
from the SmartFilesystem 1.293 handler (it implements both variants).

Writes go through a small metadata cache: an operation changes blocks in
memory and commits them at its end, so a failed operation (disk full, bad
input stream) leaves the volume as it was. Blocks released by an operation
are returned to the bitmap only when it succeeds, so its own data never
overwrites what it is about to delete. Inside bulk() commits are batched.
"""

import re
import struct
import sys
from array import array
from contextlib import contextmanager
from datetime import timedelta

from .ffs import FSError
from ..blkdev import fill_parallel, alloc_read_buffer
from .util import EPOCH, UPPER_TABLE_INTL, now, protect_to_str

DOSTYPE_SFS0 = 0x53465300
DOSTYPE_SFS2 = 0x53465302

OBJC_ID = 0x4F424A43         # 'OBJC'
BNDC_ID = 0x424E4443         # 'BNDC'
HTAB_ID = 0x48544142         # 'HTAB'
SLNK_ID = 0x534C4E4B         # 'SLNK'
ADMC_ID = 0x41444D43         # 'ADMC'
NODC_ID = 0x4E444320         # 'NDC '
BTMP_ID = 0x42544D50         # 'BTMP'
TROK_ID = 0x54524F4B         # 'TROK'
TRFA_ID = 0x54524641         # 'TRFA'
TRST_ID = 0x54525354         # 'TRST'

OTYPE_HIDDEN = 0x01
OTYPE_UNDELETABLE = 0x02
OTYPE_QUICKDIR = 0x04
OTYPE_HARDLINK = 0x20
OTYPE_LINK = 0x40
OTYPE_DIR = 0x80

ROOTBITS_CASESENSITIVE = 0x80
ROOTBITS_RECYCLED = 0x40

ROOTNODE = 1
RECYCLEDNODE = 2
RESERVED_NODE = 0xFFFFFFFF

ROOTINFO_SIZE = 36
OBJC_FIRST = 24
ADMIN_AREA = 32
DATA_RESERVE = 8             # free blocks the handler never hands out to files

MAX_NAME = 107
MAX_COMMENT = 79
MAX_CHAIN = 1_000_000
CACHE_LIMIT = 20000


def _words(raw):
    a = array("I", bytes(raw))
    if sys.byteorder == "little":
        a.byteswap()
    return a


def _u32(raw, off):
    return struct.unpack_from(">I", raw, off)[0]


def _p32(raw, off, value):
    struct.pack_into(">I", raw, off, value & 0xFFFFFFFF)


def _sfs_hash(name, casesensitive=False):
    """Directory hash: seeded with the length, stops at '/'."""
    name = bytes(name).split(b"/")[0]
    if not casesensitive:
        name = name.translate(UPPER_TABLE_INTL)
    h = len(name)
    for c in name:
        h = (h * 13 + c) & 0xFFFF
    return h


def _sfs_time(secs):
    try:
        return EPOCH + timedelta(seconds=secs)
    except OverflowError:
        return EPOCH


def _secs(dt):
    return min(0xFFFFFFFF, max(0, int((dt - EPOCH).total_seconds())))


class Variant:
    def __init__(self, dos_type):
        self.v2 = dos_type == DOSTYPE_SFS2
        self.root_id = DOSTYPE_SFS2 if self.v2 else DOSTYPE_SFS0
        self.version = 4 if self.v2 else 3
        self.k = 2 if self.v2 else 1          # checksum: (K + sum) == 0
        self.hdr = 27 if self.v2 else 25      # object record before the name
        self.date_off = 22 if self.v2 else 20
        self.bits_off = 26 if self.v2 else 24
        self.leaf_size = 16 if self.v2 else 14
        self.max_extent = 0x7FFFFFFF if self.v2 else 0xFFFF
        self.max_file = (1 << 48) - 1 if self.v2 else 0xFFFFFFFD

    def node_shift(self, bs):
        return 1 if self.v2 else bs.bit_length() - 1 - 5


class SFSEntry:
    """One object. `protect` is the AmigaDOS value (the disk stores the
    low four bits inverted)."""

    __slots__ = (
        "name", "bits", "objectnode", "size", "protect", "comment",
        "secs", "data", "hashtable", "firstdirblock", "uid", "gid",
        "objc_block", "objc_offset",
    )

    def is_dir(self):
        return bool(self.bits & OTYPE_DIR)

    def is_file(self):
        return not (self.bits & (OTYPE_DIR | OTYPE_LINK))

    def is_link(self):
        return bool(self.bits & OTYPE_LINK)

    def type_str(self):
        if self.bits & OTYPE_LINK:
            return "hardlink" if self.bits & OTYPE_HARDLINK else "softlink"
        if self.bits & OTYPE_DIR:
            return "dir"
        return "file"

    def name_str(self):
        return self.name.decode("latin-1")

    def mtime(self):
        return _sfs_time(self.secs)

    def protect_str(self):
        return protect_to_str(self.protect)

    def get_info(self):
        return {
            "name": self.name_str(),
            "type": self.type_str(),
            "size": self.size if self.is_file() else None,
            "protect": self.protect_str(),
            "comment": self.comment.decode("latin-1"),
            "mtime": self.mtime().isoformat(sep=" ", timespec="seconds"),
            "block": self.objectnode,
            "objc_block": self.objc_block,
            "objc_offset": self.objc_offset,
        }


class SFSVolume:
    max_name_len = MAX_NAME
    wants_dos_env = True

    def __init__(self, blkdev, sec_per_blk=1, reserved=2, dos_type=None,
                 dos_env=None):
        self.dev = blkdev
        self.dos_type = dos_type
        self.dos_env = dos_env
        self.format_spb = max(1, sec_per_blk)
        self.reserved_start = max(1, reserved)
        self.reserved_end = max(1, getattr(dos_env, "pre_alloc", 0) or 0)
        self.read_only = True
        self.label = None
        self.spb = 1
        self.bs = blkdev.block_bytes
        self._reset_state()

    def _reset_state(self):
        self._cache = {}
        self._dirty = set()
        self._undo = None
        self._names = {}
        self._frees = []
        self._replay = {}
        self._bulk_depth = 0
        self._bulk_every = 1
        self._bulk_ops = 0
        self._rover = 0
        self.pending_transaction = False

    # ================================================================ blocks
    def _read_raw(self, blk, count=1):
        if blk < 0 or blk + count > self.totalblocks:
            raise FSError("SFS block %d out of volume" % blk)
        return self.dev.read(blk * self.spb, count * self.spb)

    def _checksum_ok(self, raw):
        return (sum(_words(raw)) + self.v.k) & 0xFFFFFFFF == 0

    def _seal(self, raw):
        _p32(raw, 4, 0)
        _p32(raw, 4, -(self.v.k + sum(_words(raw))))

    def _valid(self, raw, blk, want_id):
        if _u32(raw, 0) != want_id:
            raise FSError("SFS block %d has id 0x%08x, expected 0x%08x"
                          % (blk, _u32(raw, 0), want_id))
        if not self._checksum_ok(raw):
            raise FSError("SFS block %d checksum invalid" % blk)
        if _u32(raw, 8) != blk:
            raise FSError("SFS block %d ownblock mismatch (%d)"
                          % (blk, _u32(raw, 8)))

    def _get(self, blk, want_id):
        """Verified metadata block (shared buffer: do not modify)."""
        raw = self._cache.get(blk)
        if raw is None:
            raw = self._replay.get(blk)
            if raw is None:
                raw = bytearray(self._read_raw(blk))
                self._valid(raw, blk, want_id)
            else:
                raw = bytearray(raw)
            if len(self._cache) > CACHE_LIMIT:
                self._cache = {b: r for b, r in self._cache.items()
                               if b in self._dirty
                               or (self._undo and b in self._undo)}
            self._cache[blk] = raw
        if _u32(raw, 0) != want_id:
            raise FSError("SFS block %d has id 0x%08x, expected 0x%08x"
                          % (blk, _u32(raw, 0), want_id))
        return raw

    def _remember(self, blk):
        if self._undo is not None and blk not in self._undo:
            old = self._cache.get(blk)
            self._undo[blk] = (None if old is None else bytes(old),
                               blk in self._dirty)

    def _mod(self, blk, want_id):
        raw = self._get(blk, want_id)
        self._remember(blk)
        self._dirty.add(blk)
        return raw

    def _new(self, blk, ident):
        self._remember(blk)
        raw = bytearray(self.bs)
        _p32(raw, 0, ident)
        _p32(raw, 8, blk)
        self._cache[blk] = raw
        self._dirty.add(blk)
        return raw

    def _commit(self):
        for blk in sorted(self._dirty):
            raw = self._cache[blk]
            self._seal(raw)
            self.dev.write(blk * self.spb, bytes(raw))
        self._dirty.clear()
        self.dev.flush()

    # ========================================================== transactions
    def _require_writable(self):
        if self.dev.read_only:
            raise FSError("SFS volume is read-only")

    @contextmanager
    def _operation(self):
        """One atomic change. Nested uses join the outer one."""
        self._require_writable()
        if self._undo is not None:
            yield
            return
        if self._replay:
            self._apply_replay()
        self._undo = {}
        self._frees = []
        saved = (self.freeblocks, self.deletedblocks, self.deletedfiles)
        try:
            yield
            for start, count in self._frees:
                self._mark(start, count, free=True)
            self._write_rootinfo()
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
            self.freeblocks, self.deletedblocks, self.deletedfiles = saved
            self._names.clear()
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
        """Batch metadata writes for mass imports (commit every
        `flush_every` operations and at exit)."""
        self._require_writable()
        self._bulk_depth += 1
        self._bulk_every = max(1, flush_every)
        try:
            yield self
        finally:
            self._bulk_depth -= 1
            if not self._bulk_depth:
                self._commit()

    def _write_rootinfo(self):
        raw = self._get(self.rootobjectcontainer, OBJC_ID)
        want = struct.pack(">3I", self.deletedblocks, self.deletedfiles,
                           self.freeblocks)
        off = self.bs - ROOTINFO_SIZE
        if raw[off:off + 12] != want:
            self._mod(self.rootobjectcontainer, OBJC_ID)[off:off + 12] = want

    # -- unfinished handler transaction -----------------------------------
    def _load_transaction(self):
        marker = self.rootobjectcontainer + 2
        raw = self._read_raw(marker)
        ident = _u32(raw, 0)
        if ident not in (TRFA_ID, TRST_ID):
            return
        self._valid(raw, marker, ident)
        self.pending_transaction = True
        blk = _u32(raw, 12) if ident == TRFA_ID else marker
        stream = bytearray()
        seen = set()
        while blk:
            if blk in seen:
                raise FSError("cyclic SFS transaction chain")
            seen.add(blk)
            raw = self._read_raw(blk)
            self._valid(raw, blk, TRST_ID)
            stream += raw[16:]
            blk = _u32(raw, 12)
        pos = 0
        while pos + 7 <= len(stream):
            length, target, flags = struct.unpack_from(">HIB", stream, pos)
            if not length:
                if flags == 2 and target:        # freed block: skip
                    pos += 8
                    continue
                break
            diff = stream[pos + 7:pos + 7 + length]
            if flags & 1:
                buf = bytearray(self.bs)
            else:
                buf = bytearray(self._replay.get(target)
                                or self._read_raw(target))
            self._apply_diff(buf, diff)
            self._replay[target] = bytes(buf)
            pos += (length | 1) + 7

    def _apply_diff(self, buf, diff):
        i = off = 0
        while i < len(diff) and off < self.bs:
            op, n = diff[i] >> 6, (diff[i] & 0x3F) + 1
            i += 1
            size = min(4 * n, self.bs - off)
            if op == 0:
                buf[off:off + size] = bytes(size)
            elif op == 2:
                buf[off:off + size] = b"\xff" * size
            elif op == 3:
                buf[off:off + size] = diff[i:i + size]
                i += size
            off += size

    def _apply_replay(self):
        for blk, data in sorted(self._replay.items()):
            self.dev.write(blk * self.spb, data)
        self.dev.flush()
        marker = self.rootobjectcontainer + 2
        raw = bytearray(self.bs)
        _p32(raw, 0, TROK_ID)
        _p32(raw, 8, marker)
        self._seal(raw)
        self.dev.write(marker * self.spb, bytes(raw))
        self.dev.flush()
        self._replay = {}
        self._cache = {}
        self.pending_transaction = False

    # ================================================================= mount
    def open(self):
        self._reset_state()
        head = self.dev.read(0)
        ident = _u32(head, 0)
        if ident not in (DOSTYPE_SFS0, DOSTYPE_SFS2):
            raise FSError("no SFS root block (id 0x%08x)" % ident)
        self.v = Variant(ident)
        version = struct.unpack_from(">H", head, 12)[0]
        if version != self.v.version:
            raise FSError("unsupported SFS structure version %d" % version)
        total, bs = struct.unpack_from(">2I", head, 48)
        if bs < 512 or bs > 65536 or bs & (bs - 1) or bs % self.dev.block_bytes:
            raise FSError("invalid SFS block size %d" % bs)
        self.bs = bs
        self.spb = bs // self.dev.block_bytes
        if total < 40 or total * self.spb > self.dev.num_blocks:
            raise FSError("SFS volume of %d blocks does not fit the device" % total)
        self.totalblocks = total
        root = self._read_raw(0)
        self._valid(root, 0, ident)
        self.datecreated = _u32(root, 16)
        self.rootbits = root[20]
        self.case_sensitive = bool(self.rootbits & ROOTBITS_CASESENSITIVE)
        self.firstbyte, self.lastbyte = struct.unpack_from(">2Q", root, 32)
        (self.bitmapbase, self.adminspacecontainer, self.rootobjectcontainer,
         self.extentbnoderoot, self.objectnoderoot) = struct.unpack_from(">5I", root, 96)
        self._load_transaction()
        cont = self._get(self.rootobjectcontainer, OBJC_ID)
        (self.deletedblocks, self.deletedfiles, self.freeblocks) = \
            struct.unpack_from(">3I", cont, self.bs - ROOTINFO_SIZE)
        self.label = self.root_obj.name_str()
        self.read_only = self.dev.read_only
        return self

    @property
    def root_obj(self):
        for e, _ in self._records(self.rootobjectcontainer):
            return e
        raise FSError("SFS root object is missing")

    def root_entry(self):
        return self.root_obj

    def dos_type_str(self):
        from ..rdb.blocks import dos_type_to_str

        return dos_type_to_str(self.dos_type or self.v.root_id)

    def get_info(self):
        return {
            "label": self.label,
            "filesystem": "SFS",
            "dos_type": self.dos_type_str(),
            "variant": "SFS\\2" if self.v.v2 else "SFS\\0",
            "block_size": self.bs,
            "total_blocks": self.totalblocks,
            "free_blocks": self.freeblocks,
            "free_bytes": self.freeblocks * self.bs,
            "used_blocks": self.totalblocks - self.freeblocks,
            "root_block": 0,
            "created": _sfs_time(self.datecreated).isoformat(sep=" ", timespec="seconds"),
            "modified": self.root_obj.mtime().isoformat(sep=" ", timespec="seconds"),
            "read_only": self.read_only,
        }

    # ================================================================ format
    def format(self, label, dos_type=None, case_sensitive=False, recycled=True):
        self._require_writable()
        if not isinstance(label, bytes):
            label = label.encode("latin-1")
        label = label[:MAX_NAME]
        if not label or any(c in b":/" for c in label) or any(
                c < 32 or 0x7F <= c <= 0x9F for c in label):
            raise FSError("invalid volume name")
        dos_type = dos_type or self.dos_type or DOSTYPE_SFS0
        self._reset_state()
        self.v = Variant(dos_type)
        self.dos_type = dos_type
        self.spb = self.format_spb
        self.bs = self.dev.block_bytes * self.spb
        bs = self.bs
        total = self.dev.num_blocks // self.spb
        R, P = self.reserved_start, self.reserved_end
        bits_per = (bs - 12) * 8
        nb = (total + bits_per - 1) // bits_per
        if total < R + ADMIN_AREA + nb + P + DATA_RESERVE:
            raise FSError("partition too small for SFS")
        if total > (1 << (32 - self.v.node_shift(bs))):
            raise FSError("partition too large for SFS")
        self.totalblocks = total
        self.case_sensitive = case_sensitive
        created = _secs(now())
        start = getattr(self.dev, "start", 0) * self.dev.block_bytes
        end = start + self.dev.num_blocks * self.dev.block_bytes
        rec_hash = _sfs_hash(b".recycled", case_sensitive)

        def block(blk, ident, own=None):
            raw = bytearray(bs)
            _p32(raw, 0, ident)
            _p32(raw, 8, blk if own is None else own)
            return raw

        def put(blk, raw):
            self._seal(raw)
            self.dev.write(blk * self.spb, bytes(raw))

        admc = block(R, ADMC_ID)
        admc[20] = ADMIN_AREA
        struct.pack_into(">2I", admc, 24, R, 0xFE000000 if recycled else 0xFC000000)
        put(R, admc)

        objc = block(R + 1, OBJC_ID)
        rec = self._build_record(label, ROOTNODE, 0x0F, R + 2,
                                 R + 6 if recycled else 0, created, OTYPE_DIR, b"")
        objc[OBJC_FIRST:OBJC_FIRST + len(rec)] = rec
        free = total - ADMIN_AREA - R - P - nb
        struct.pack_into(">9I", objc, bs - ROOTINFO_SIZE,
                         0, 0, free, created, 0, 0, 0, 0, 0)
        put(R + 1, objc)

        htab = block(R + 2, HTAB_ID)
        _p32(htab, 12, ROOTNODE)
        if recycled:
            _p32(htab, 16 + 4 * (rec_hash % ((bs - 16) // 4)), RECYCLEDNODE)
        put(R + 2, htab)

        put(R + 3, block(R + 3, TROK_ID))

        bndc = block(R + 4, BNDC_ID)
        struct.pack_into(">HBB", bndc, 12, 0, 1, self.v.leaf_size)
        put(R + 4, bndc)

        ndc = block(R + 5, NODC_ID)
        struct.pack_into(">2I", ndc, 12, 1, 1)
        struct.pack_into(">IIH", ndc, 20, R + 1, 0, 0)
        if recycled:
            struct.pack_into(">IIH", ndc, 30, R + 6, 0, rec_hash)
        else:
            struct.pack_into(">IIH", ndc, 30, RESERVED_NODE, 0, 0)
        for node in range(3, 7):
            struct.pack_into(">IIH", ndc, 20 + (node - 1) * 10, RESERVED_NODE, 0, 0)
        put(R + 5, ndc)

        if recycled:
            recy = block(R + 6, OBJC_ID)
            _p32(recy, 12, ROOTNODE)
            rec = self._build_record(
                b".recycled", RECYCLEDNODE, 0x0C, 0, 0, created,
                OTYPE_DIR | OTYPE_QUICKDIR | OTYPE_UNDELETABLE | OTYPE_HIDDEN, b"")
            recy[OBJC_FIRST:OBJC_FIRST + len(rec)] = rec
            put(R + 6, recy)

        first_free, end_free = R + ADMIN_AREA + nb, total - P
        for i in range(nb):
            lo = i * bits_per
            a = max(first_free - lo, 0)
            b = min(end_free - lo, bits_per)
            value = ((1 << (b - a)) - 1) << (bits_per - b) if b > a else 0
            bm = block(R + ADMIN_AREA + i, BTMP_ID)
            bm[12:] = value.to_bytes(bits_per // 8, "big")
            put(R + ADMIN_AREA + i, bm)

        for blk in (0, total - 1):
            root = block(0, self.v.root_id, own=blk)
            struct.pack_into(">H", root, 12, self.v.version)
            _p32(root, 16, created)
            root[20] = ((ROOTBITS_RECYCLED if recycled else 0)
                        | (ROOTBITS_CASESENSITIVE if case_sensitive else 0))
            struct.pack_into(">2Q", root, 32, start, end)
            struct.pack_into(">2I", root, 48, total, bs)
            struct.pack_into(">5I", root, 96, R + ADMIN_AREA, R, R + 1, R + 4, R + 5)
            put(blk, root)
        self.dev.flush()
        return self.open()

    # =============================================================== records
    def _build_record(self, name, node, protect_disk, data, size_or_dirblock,
                      secs, bits, comment, uid=0, gid=0):
        v = self.v
        raw = bytearray(v.hdr)
        struct.pack_into(">HHIII", raw, 0, uid, gid, node, protect_disk, data)
        if bits & OTYPE_DIR:
            _p32(raw, 16, size_or_dirblock)
        elif v.v2:
            struct.pack_into(">HI", raw, 16, size_or_dirblock >> 32,
                             size_or_dirblock & 0xFFFFFFFF)
        else:
            _p32(raw, 16, size_or_dirblock)
        _p32(raw, v.date_off, secs)
        raw[v.bits_off] = bits
        raw += name + b"\x00" + comment + b"\x00"
        if len(raw) & 1:
            raw += b"\x00"
        return bytes(raw)

    def _records(self, blk):
        """Yield (SFSEntry, record_length) for each record of a container."""
        raw = self._get(blk, OBJC_ID)
        v = self.v
        off = OBJC_FIRST
        limit = self.bs - (v.hdr + 1) - 2
        while off < limit and raw[off + v.hdr]:
            e = SFSEntry()
            e.objc_block, e.objc_offset = blk, off
            e.uid, e.gid, e.objectnode, prot, a = struct.unpack_from(">HHIII", raw, off)
            e.protect = prot ^ 0x0F
            e.bits = raw[off + v.bits_off]
            e.secs = _u32(raw, off + v.date_off)
            e.data = e.size = e.hashtable = e.firstdirblock = 0
            if e.bits & OTYPE_DIR and not e.bits & OTYPE_LINK:
                e.hashtable = a
                e.firstdirblock = _u32(raw, off + 16)
            else:
                e.data = a
                if v.v2:
                    hi, lo = struct.unpack_from(">HI", raw, off + 16)
                    e.size = (hi << 32) | lo
                else:
                    e.size = _u32(raw, off + 16)
            p = off + v.hdr
            end = raw.find(b"\x00", p)
            end2 = raw.find(b"\x00", end + 1) if end >= 0 else -1
            if end2 < 0:
                raise FSError("unterminated object record in block %d" % blk)
            e.name = bytes(raw[p:end])
            e.comment = bytes(raw[end + 1:end2])
            length = end2 + 1 - off
            length += length & 1
            yield e, length
            off += length

    def _containers(self, first):
        blk, seen = first, set()
        while blk:
            if blk in seen:
                raise FSError("cyclic SFS object container chain at %d" % blk)
            seen.add(blk)
            yield blk
            blk = _u32(self._get(blk, OBJC_ID), 16)

    def _dir_entries(self, d):
        out = []
        for blk in self._containers(d.firstdirblock):
            out.extend(e for e, _ in self._records(blk))
        return out

    def _entry(self, node):
        """The current record of an object node."""
        blk = self._getnode(node)[0]
        for e, _ in self._records(blk):
            if e.objectnode == node:
                return e
        raise FSError("object %d is not in its container %d" % (node, blk))

    # ================================================================= paths
    @staticmethod
    def _split(path):
        if isinstance(path, str):
            path = path.encode("latin-1", errors="replace")
        return [p for p in path.split(b"/") if p]

    def _key(self, name):
        return bytes(name) if self.case_sensitive else bytes(name).translate(UPPER_TABLE_INTL)

    def _dir_names(self, d):
        names = self._names.get(d.objectnode)
        if names is None:
            names = {self._key(e.name): e.objectnode for e in self._dir_entries(d)}
            self._names[d.objectnode] = names
        return names

    def _lookup(self, d, name):
        node = self._dir_names(d).get(self._key(name))
        return None if node is None else self._entry(node)

    def resolve(self, path):
        cur = self.root_obj
        for seg in self._split(path):
            if not cur.is_dir() or cur.is_link():
                raise FSError("'%s' is not a directory" % cur.name_str())
            cur = self._lookup(cur, seg)
            if cur is None:
                raise FSError("path not found: %s" % (
                    path.decode("latin-1") if isinstance(path, bytes) else path))
        return cur

    def list_dir(self, path=""):
        e = path if isinstance(path, SFSEntry) else self.resolve(path)
        if not e.is_dir():
            raise FSError("not a directory")
        entries = self._dir_entries(e)
        entries.sort(key=lambda x: x.name.lower())
        return entries

    def walk(self, path=""):
        start = self.resolve(path)
        if not start.is_dir():
            raise FSError("not a directory")
        base = "/".join(p.decode("latin-1") for p in self._split(path))
        stack, seen = [(base, start)], set()
        while stack:
            prefix, d = stack.pop()
            if d.objectnode in seen:
                raise FSError("directory loop at object %d" % d.objectnode)
            seen.add(d.objectnode)
            for e in self._dir_entries(d):
                yield prefix, e
                if e.is_dir() and not e.is_link():
                    stack.append(((prefix + "/" if prefix else "") + e.name_str(), e))

    # ========================================================== object nodes
    def _node_descend(self, node):
        """-> (path [(index_block, slot)], leaf_block, entry_offset)."""
        shift = self.v.node_shift(self.bs)
        blk, path = self.objectnoderoot, []
        leafcap, idxcap = (self.bs - 20) // 10, (self.bs - 20) // 4
        for _ in range(32):
            raw = self._get(blk, NODC_ID)
            first, nodes = struct.unpack_from(">II", raw, 12)
            if node < first:
                break
            if nodes == 1:
                if node - first >= leafcap:
                    break
                return path, blk, 20 + (node - first) * 10
            slot = (node - first) // nodes
            if slot >= idxcap:
                break
            ptr = _u32(raw, 20 + slot * 4)
            if not ptr:
                break
            path.append((blk, slot))
            blk = ptr >> shift
        raise FSError("object node %d not present in the node tree" % node)

    def _getnode(self, node):
        """-> (container_block, next_in_hash_chain, hash16)."""
        _, blk, off = self._node_descend(node)
        return struct.unpack_from(">IIH", self._get(blk, NODC_ID), off)

    def _setnode(self, node, data=None, nxt=None, h16=None):
        _, blk, off = self._node_descend(node)
        raw = self._mod(blk, NODC_ID)
        old = struct.unpack_from(">IIH", raw, off)
        struct.pack_into(">IIH", raw, off,
                         old[0] if data is None else data,
                         old[1] if nxt is None else nxt,
                         old[2] if h16 is None else h16)

    def _alloc_node(self, data):
        """Claim a free object node, setting its container to `data`."""
        shift = self.v.node_shift(self.bs)
        leafcap, idxcap = (self.bs - 20) // 10, (self.bs - 20) // 4
        for _ in range(8):
            blk, path = self.objectnoderoot, []
            while True:
                raw = self._get(blk, NODC_ID)
                first, nodes = struct.unpack_from(">II", raw, 12)
                if nodes == 1:
                    break
                ptrs = struct.unpack_from(">%dI" % idxcap, raw, 20)
                slot = next((i for i, p in enumerate(ptrs) if p and not p & 1), None)
                if slot is None:
                    slot = next((i for i, p in enumerate(ptrs) if not p), None)
                    if slot is None:
                        blk = None
                        break
                    child = self._alloc_admin()
                    c = self._new(child, NODC_ID)
                    struct.pack_into(">II", c, 12, first + slot * nodes,
                                     1 if nodes == leafcap else nodes // idxcap)
                    _p32(self._mod(blk, NODC_ID), 20 + slot * 4, child << shift)
                    ptr = child << shift
                else:
                    ptr = ptrs[slot]
                path.append((blk, slot))
                blk = ptr >> shift
            if blk is not None:
                free = [i for i in range(leafcap) if not _u32(raw, 20 + i * 10)]
                if free:
                    struct.pack_into(">IIH", self._mod(blk, NODC_ID),
                                     20 + free[0] * 10, data, 0, 0)
                    if len(free) == 1:
                        self._mark_node_full(path)
                    return first + free[0]
                self._mark_node_full(path)
                if path:
                    continue
            self._add_node_level()
        raise FSError("object node tree is full")

    def _mark_node_full(self, path):
        idxcap = (self.bs - 20) // 4
        for blk, slot in reversed(path):
            raw = self._mod(blk, NODC_ID)
            _p32(raw, 20 + slot * 4, _u32(raw, 20 + slot * 4) | 1)
            if not all(p & 1 for p in struct.unpack_from(">%dI" % idxcap, raw, 20)):
                return

    def _add_node_level(self):
        leafcap, idxcap = (self.bs - 20) // 10, (self.bs - 20) // 4
        root = self.objectnoderoot
        old = bytes(self._get(root, NODC_ID))
        copy = self._alloc_admin()
        raw = self._new(copy, NODC_ID)
        raw[12:] = old[12:]
        first, nodes = struct.unpack_from(">II", old, 12)
        raw = self._mod(root, NODC_ID)
        raw[12:] = bytes(self.bs - 12)
        struct.pack_into(">III", raw, 12, first,
                         leafcap if nodes == 1 else nodes * idxcap,
                         (copy << self.v.node_shift(self.bs)) | 1)

    def _free_node(self, node):
        path, blk, off = self._node_descend(node)
        raw = self._mod(blk, NODC_ID)
        _p32(raw, off, 0)
        leafcap = (self.bs - 20) // 10
        free = sum(1 for i in range(leafcap) if not _u32(raw, 20 + i * 10))
        if free == 1:
            for iblk, slot in reversed(path):
                iraw = self._mod(iblk, NODC_ID)
                ptr = _u32(iraw, 20 + slot * 4)
                if not ptr & 1:
                    break
                _p32(iraw, 20 + slot * 4, ptr & ~1)
        if free == leafcap:
            child = blk
            for iblk, slot in reversed(path):
                self._free_admin(child)
                iraw = self._mod(iblk, NODC_ID)
                _p32(iraw, 20 + slot * 4, 0)
                if any(iraw[20:]):
                    break
                child = iblk
                if iblk == self.objectnoderoot:
                    break

    # =========================================================== bitmap/admin
    def _bitmap_count(self):
        bits_per = (self.bs - 12) * 8
        return (self.totalblocks + bits_per - 1) // bits_per

    def _free_runs(self, start=0):
        """Yield maximal runs (block, count) of free blocks from `start` on,
        wrapping around once."""
        bits_per = (self.bs - 12) * 8
        nb = self._bitmap_count()
        first = min(start // bits_per, nb - 1)
        order = list(range(first, nb)) + list(range(first))
        run_start = run_len = 0
        for i in order:
            raw = self._get(self.bitmapbase + i, BTMP_ID)
            value = int.from_bytes(raw[12:], "big")
            base = i * bits_per
            if run_len and run_start + run_len != base:
                yield run_start, run_len
                run_len = 0
            if not value:
                if run_len:
                    yield run_start, run_len
                    run_len = 0
                continue
            for m in re.finditer("1+", format(value, "0%db" % bits_per)):
                a, b = base + m.start(), base + m.end()
                if run_len and run_start + run_len == a:
                    run_len += b - a
                else:
                    if run_len:
                        yield run_start, run_len
                    run_start, run_len = a, b - a
        if run_len:
            yield run_start, run_len

    def _mark(self, start, count, free):
        bits_per = (self.bs - 12) * 8
        if start < 0 or start + count > self.totalblocks:
            raise FSError("block range %d+%d outside the volume" % (start, count))
        pos, left = start, count
        while left:
            i, off = divmod(pos, bits_per)
            n = min(left, bits_per - off)
            raw = self._mod(self.bitmapbase + i, BTMP_ID)
            value = int.from_bytes(raw[12:], "big")
            mask = ((1 << n) - 1) << (bits_per - off - n)
            if free:
                if value & mask:
                    raise FSError("block %d+%d freed twice" % (pos, n))
                value |= mask
            else:
                if value & mask != mask:
                    raise FSError("block %d+%d allocated twice" % (pos, n))
                value &= ~mask
            raw[12:] = value.to_bytes(bits_per // 8, "big")
            pos += n
            left -= n
        self.freeblocks += count if free else -count

    def _alloc_data(self, count):
        """Allocate `count` data blocks -> [(start, length), ...]."""
        if count + DATA_RESERVE > self.freeblocks:
            raise FSError("disk full: need %d blocks, %d free"
                          % (count, self.freeblocks))
        runs, need = [], count
        for start, length in self._free_runs(self._rover):
            n = min(length, need)
            runs.append((start, n))
            need -= n
            if not need:
                break
        if need:
            raise FSError("disk full: bitmap holds fewer free blocks than counted")
        for start, n in runs:
            self._mark(start, n, free=False)
        self._rover = runs[-1][0] + runs[-1][1]
        return runs

    def _admin_containers(self):
        blk, seen = self.adminspacecontainer, set()
        while blk:
            if blk in seen:
                raise FSError("cyclic admin space chain")
            seen.add(blk)
            yield blk
            blk = _u32(self._get(blk, ADMC_ID), 12)

    def _alloc_admin(self):
        """One zeroed metadata block from an admin area."""
        entries = (self.bs - 24) // 8
        last, empty = None, None
        for cblk in self._admin_containers():
            raw = self._get(cblk, ADMC_ID)
            for i in range(entries):
                space, bits = struct.unpack_from(">II", raw, 24 + i * 8)
                if not space:
                    if empty is None:
                        empty = (cblk, i)
                elif bits != 0xFFFFFFFF:
                    bit = 32 - (~bits & 0xFFFFFFFF).bit_length()
                    _p32(self._mod(cblk, ADMC_ID), 28 + i * 8,
                         bits | (0x80000000 >> bit))
                    return space + bit
            last = cblk
        area = None
        for start, length in self._free_runs(0):
            if length >= ADMIN_AREA:
                area = start
                break
        if area is None or self.freeblocks < ADMIN_AREA:
            raise FSError("disk full: no room for a new admin area")
        self._mark(area, ADMIN_AREA, free=False)
        if empty is not None:
            cblk, i = empty
            struct.pack_into(">II", self._mod(cblk, ADMC_ID), 24 + i * 8, area, 0)
        else:
            _p32(self._mod(last, ADMC_ID), 12, area)
            raw = self._new(area, ADMC_ID)
            _p32(raw, 16, last)
            raw[20] = ADMIN_AREA
            struct.pack_into(">II", raw, 24, area, 0x80000000)
        return self._alloc_admin()

    def _free_admin(self, blk):
        entries = (self.bs - 24) // 8
        for cblk in self._admin_containers():
            raw = self._get(cblk, ADMC_ID)
            for i in range(entries):
                space, bits = struct.unpack_from(">II", raw, 24 + i * 8)
                if space and space <= blk < space + ADMIN_AREA:
                    _p32(self._mod(cblk, ADMC_ID), 28 + i * 8,
                         bits & ~(0x80000000 >> (blk - space)))
                    return
        raise FSError("block %d is not in any admin area" % blk)

    # =========================================================== extent tree
    def _bhead(self, blk):
        raw = self._get(blk, BNDC_ID)
        count, leaf, size = struct.unpack_from(">HBB", raw, 12)
        if size < 8 or 16 + count * size > self.bs:
            raise FSError("bad extent tree node %d" % blk)
        return raw, count, leaf, size

    @staticmethod
    def _bpick(raw, count, size, key):
        """Index of the last node with node.key <= key, else 0."""
        lo, hi = 0, count
        while lo < hi:
            mid = (lo + hi) // 2
            if _u32(raw, 16 + mid * size) <= key:
                lo = mid + 1
            else:
                hi = mid
        return max(0, lo - 1)

    def _bdescend(self, key):
        """-> (path [(block, index)], leaf_block, index_or_None)."""
        blk, path = self.extentbnoderoot, []
        for _ in range(32):
            raw, count, leaf, size = self._bhead(blk)
            if leaf:
                idx = None
                if count:
                    i = self._bpick(raw, count, size, key)
                    if _u32(raw, 16 + i * size) == key:
                        idx = i
                return path, blk, idx
            if not count:
                raise FSError("empty extent index node %d" % blk)
            i = self._bpick(raw, count, size, key)
            path.append((blk, i))
            blk = _u32(raw, 16 + i * size + 4)
        raise FSError("extent tree too deep")

    def _extent(self, key):
        """-> (next_key, previous, blocks)."""
        _, blk, idx = self._bdescend(key)
        if idx is None:
            raise FSError("SFS extent for block %d not found" % key)
        raw, _, _, size = self._bhead(blk)
        off = 16 + idx * size
        nxt, prev = struct.unpack_from(">II", raw, off + 4)
        blocks = (_u32(raw, off + 12) if self.v.v2
                  else struct.unpack_from(">H", raw, off + 12)[0])
        return nxt, prev, blocks

    def _extent_set(self, key, nxt=None, prev=None, blocks=None):
        _, blk, idx = self._bdescend(key)
        if idx is None:
            raise FSError("SFS extent for block %d not found" % key)
        raw = self._mod(blk, BNDC_ID)
        off = 16 + idx * raw[15]
        if nxt is not None:
            _p32(raw, off + 4, nxt)
        if prev is not None:
            _p32(raw, off + 8, prev)
        if blocks is not None:
            struct.pack_into(">I" if self.v.v2 else ">H", raw, off + 12, blocks)

    def _extent_insert(self, key, nxt, prev, blocks):
        entry = struct.pack(">III", key, nxt, prev)
        entry += struct.pack(">I" if self.v.v2 else ">H", blocks)
        for _ in range(64):
            path, blk, idx = self._bdescend(key)
            if idx is not None:
                raise FSError("extent %d already exists" % key)
            raw, count, _, size = self._bhead(blk)
            if count < (self.bs - 16) // size:
                self._bput(blk, key, entry)
                return
            self._bsplit(path, blk)
        raise FSError("extent tree split failed")

    def _bput(self, blk, key, entry):
        raw = self._mod(blk, BNDC_ID)
        count, _, size = struct.unpack_from(">HBB", raw, 12)
        pos = 0
        while pos < count and _u32(raw, 16 + pos * size) < key:
            pos += 1
        a, end = 16 + pos * size, 16 + count * size
        raw[a + size:end + size] = raw[a:end]
        raw[a:a + size] = entry
        struct.pack_into(">H", raw, 12, count + 1)

    def _bsplit(self, path, blk):
        """Split one full node; the caller retries its insert."""
        raw, count, leaf, size = self._bhead(blk)
        if not path:                               # the root keeps its block
            child = self._alloc_admin()
            c = self._new(child, BNDC_ID)
            c[12:] = self._get(blk, BNDC_ID)[12:]
            r = self._mod(blk, BNDC_ID)
            r[12:] = bytes(self.bs - 12)
            struct.pack_into(">HBB", r, 12, 1, 0, 8)
            struct.pack_into(">II", r, 16, 0, child)
            path, blk = [(blk, 0)], child
        parent = path[-1][0]
        _, pcount, _, psize = self._bhead(parent)
        if pcount >= (self.bs - 16) // psize:
            self._bsplit(path[:-1], parent)
            return
        maximum = (self.bs - 16) // size
        keep = maximum // 2
        new = self._alloc_admin()
        n = self._new(new, BNDC_ID)
        raw = self._mod(blk, BNDC_ID)
        moved = bytes(raw[16 + keep * size:16 + count * size])
        struct.pack_into(">HBB", n, 12, count - keep, leaf, size)
        n[16:16 + len(moved)] = moved
        raw[16 + keep * size:16 + count * size] = bytes(len(moved))
        struct.pack_into(">H", raw, 12, keep)
        key = _u32(moved, 0)
        self._bput(parent, key, struct.pack(">II", key, new))

    def _bremove(self, blk, idx):
        raw = self._mod(blk, BNDC_ID)
        count, _, size = struct.unpack_from(">HBB", raw, 12)
        a, end = 16 + idx * size, 16 + count * size
        raw[a:end - size] = raw[a + size:end]
        raw[end - size:end] = bytes(size)
        struct.pack_into(">H", raw, 12, count - 1)

    def _extent_delete(self, key):
        path, blk, idx = self._bdescend(key)
        if idx is None:
            raise FSError("SFS extent for block %d not found" % key)
        self._bremove(blk, idx)
        self._brebalance(path, blk)

    def _brebalance(self, path, blk):
        raw, count, leaf, size = self._bhead(blk)
        maximum = (self.bs - 16) // size
        if not path:
            while not leaf and count == 1:         # shrink the tree
                child = _u32(raw, 20)
                content = bytes(self._get(child, BNDC_ID)[12:])
                raw = self._mod(blk, BNDC_ID)
                raw[12:] = content
                self._free_admin(child)
                _, count, leaf, size = self._bhead(blk)
            return
        if count >= (maximum + 1) // 2:
            return
        parent, i = path[-1]
        praw, pcount, _, _ = self._bhead(parent)
        if pcount < 2:
            return
        j = i + 1 if i + 1 < pcount else i - 1
        li, ri = min(i, j), max(i, j)
        left, right = _u32(praw, 20 + li * 8), _u32(praw, 20 + ri * 8)
        lraw, lcount, _, _ = self._bhead(left)
        rraw, rcount, _, _ = self._bhead(right)
        items = bytes(lraw[16:16 + lcount * size]) + bytes(rraw[16:16 + rcount * size])
        total = lcount + rcount
        lraw = self._mod(left, BNDC_ID)
        lraw[16:] = bytes(self.bs - 16)
        if total > maximum:
            mine = total // 2
            nleft = mine if blk == left else total - mine
            lraw[16:16 + nleft * size] = items[:nleft * size]
            struct.pack_into(">H", lraw, 12, nleft)
            rraw = self._mod(right, BNDC_ID)
            rraw[16:] = bytes(self.bs - 16)
            rraw[16:16 + len(items) - nleft * size] = items[nleft * size:]
            struct.pack_into(">H", rraw, 12, total - nleft)
            _p32(self._mod(parent, BNDC_ID), 16 + ri * 8, _u32(items, nleft * size))
        else:
            lraw[16:16 + len(items)] = items
            struct.pack_into(">H", lraw, 12, total)
            self._free_admin(right)
            self._bremove(parent, ri)
            self._brebalance(path[:-1], parent)

    # ============================================================ file data
    def _chain(self, entry):
        """[(start_block, blocks)] of a file, validated."""
        out, key, seen = [], entry.data, set()
        while key:
            if key in seen or len(out) >= MAX_CHAIN:
                raise FSError("cyclic SFS extent chain")
            seen.add(key)
            nxt, _, blocks = self._extent(key)
            if not blocks or key + blocks > self.totalblocks:
                raise FSError("%s: extent %d+%d out of range"
                              % (entry.name_str(), key, blocks))
            out.append((key, blocks))
            key = nxt
        return out

    def _file_entry(self, path):
        e = path if isinstance(path, SFSEntry) else self.resolve(path)
        if e.is_link():
            raise FSError("link: open the link target instead")
        if not e.is_file():
            raise FSError("not a file: %s" % e.name_str())
        return e

    def read_file(self, path):
        e = self._file_entry(path)
        return self._read_data(e)

    def _read_data(self, entry):
        remaining = entry.size
        step = max(1, (16 << 20) // self.bs)
        for start, blocks in self._chain(entry):
            done = 0
            while done < blocks and remaining > 0:
                n = min(blocks - done, step, -(-remaining // self.bs))
                data = self._read_raw(start + done, n)
                if len(data) > remaining:
                    data = data[:remaining]
                yield data
                remaining -= len(data)
                done += n
            if not remaining:
                break
        if remaining:
            raise FSError("truncated SFS file %s (%d bytes missing)"
                          % (entry.name_str(), remaining))

    def read_file_bytes(self, path):
        e = self._file_entry(path)
        if not e.size or not hasattr(self.dev, "read_into"):
            return b"".join(self._read_data(e))
        segs, pos = [], 0
        for start, blocks in self._chain(e):
            want = min(blocks * self.bs, e.size - pos)
            if not want:
                break
            lba = start * self.spb
            if segs and segs[-1][0] + segs[-1][2] // self.dev.block_bytes == lba \
                    and not segs[-1][2] % self.dev.block_bytes:
                segs[-1] = (segs[-1][0], segs[-1][1], segs[-1][2] + want)
            else:
                segs.append((lba, pos, want))
            pos += want
        if pos < e.size:
            raise FSError("truncated SFS file %s (%d bytes missing)"
                          % (e.name_str(), e.size - pos))
        out = alloc_read_buffer(e.size)
        fill_parallel(self.dev, memoryview(out), segs)
        return out

    def read_softlink(self, entry):
        raw = self._get(entry.data, SLNK_ID)
        return bytes(raw[24:raw.index(b"\x00", 24)]).decode("latin-1")

    def _stream_into(self, data, size, runs):
        """Write exactly `size` bytes from bytes / file-like / iterator."""
        if isinstance(data, (bytes, bytearray, memoryview)):
            view = memoryview(data)
            if len(view) < size:
                raise FSError("stream ended %d bytes early" % (size - len(view)))
            pieces = iter([view[:size]])
        elif hasattr(data, "read"):
            pieces = iter(lambda: data.read(1 << 20), b"")
        else:
            pieces = iter(data)
        buf = b""
        written = 0
        for start, blocks in runs:
            want = min(blocks * self.bs, size - written)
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
                if not done % self.bs and full:
                    self.dev.write((start + done // self.bs) * self.spb, buf[:full])
                    buf = buf[full:]
                    done += full
                    continue
                # assemble one block across chunk boundaries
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

    # ====================================================== directory updates
    def _hash_slot(self, h16):
        return 16 + 4 * (h16 % ((self.bs - 16) // 4))

    def _hash_insert(self, directory, node, name):
        h16 = _sfs_hash(name, self.case_sensitive)
        if not directory.hashtable:
            self._setnode(node, h16=h16)
            return
        off = self._hash_slot(h16)
        head = _u32(self._get(directory.hashtable, HTAB_ID), off)
        self._setnode(node, nxt=head, h16=h16)
        _p32(self._mod(directory.hashtable, HTAB_ID), off, node)

    def _hash_remove(self, directory, entry):
        if not directory.hashtable:
            return
        off = self._hash_slot(_sfs_hash(entry.name, self.case_sensitive))
        node = _u32(self._get(directory.hashtable, HTAB_ID), off)
        prev, seen = 0, set()
        while node and node != entry.objectnode:
            if node in seen:
                raise FSError("cyclic hash chain")
            seen.add(node)
            prev, node = node, self._getnode(node)[1]
        if not node:
            return
        nxt = self._getnode(node)[1]
        if prev:
            self._setnode(prev, nxt=nxt)
        else:
            _p32(self._mod(directory.hashtable, HTAB_ID), off, nxt)

    def _set_firstdirblock(self, node, value):
        e = self._entry(node)
        _p32(self._mod(e.objc_block, OBJC_ID), e.objc_offset + 16, value)

    def _touch(self, node):
        """Date of a changed directory/file; clears its 'archived' bit."""
        e = self._entry(node)
        raw = self._mod(e.objc_block, OBJC_ID)
        _p32(raw, e.objc_offset + self.v.date_off, _secs(now()))
        if node != ROOTNODE:
            _p32(raw, e.objc_offset + 8, _u32(raw, e.objc_offset + 8) & ~0x10)

    def _container_end(self, blk):
        end = OBJC_FIRST
        for e, length in self._records(blk):
            end = e.objc_offset + length
        return end

    def _add_record(self, dirnode, name, comment, record):
        """Append a record to a directory; returns the container block."""
        d = self._entry(dirnode)
        need = len(name) + len(comment) + self.v.hdr + 1 + 2
        limit = self.bs
        quick = d.bits & OTYPE_QUICKDIR
        blk = None
        for cblk in self._containers(d.firstdirblock):
            if need <= limit - self._container_end(cblk):
                blk = cblk
                break
            if quick:
                break
        if blk is None:
            blk = self._alloc_admin()
            raw = self._new(blk, OBJC_ID)
            _p32(raw, 12, dirnode)
            _p32(raw, 16, d.firstdirblock)
            if d.firstdirblock:
                _p32(self._mod(d.firstdirblock, OBJC_ID), 20, blk)
            self._set_firstdirblock(dirnode, blk)
            if need > limit - OBJC_FIRST:
                raise FSError("name and comment do not fit a %d byte block" % self.bs)
        end = self._container_end(blk)
        self._mod(blk, OBJC_ID)[end:end + len(record)] = record
        return blk

    def _remove_record(self, dirnode, entry):
        if dirnode == RECYCLEDNODE:
            self.deletedfiles = max(0, self.deletedfiles - 1)
            self.deletedblocks = max(
                0, self.deletedblocks - (entry.size + self.bs - 1) // self.bs)
        e = self._entry(entry.objectnode)
        blk, off = e.objc_block, e.objc_offset
        records = list(self._records(blk))
        if len(records) == 1:                      # drop the empty container
            raw = self._get(blk, OBJC_ID)
            nxt, prev = struct.unpack_from(">II", raw, 16)
            if nxt:
                _p32(self._mod(nxt, OBJC_ID), 20, prev)
            if prev:
                _p32(self._mod(prev, OBJC_ID), 16, nxt)
            else:
                self._set_firstdirblock(dirnode, nxt)
            self._free_admin(blk)
        else:
            length = next(n for r, n in records if r.objc_offset == off)
            end = records[-1][0].objc_offset + records[-1][1]
            raw = self._mod(blk, OBJC_ID)
            raw[off:end - length] = raw[off + length:end]
            raw[end - length:end] = bytes(length)

    def _check_name(self, name):
        if not 1 <= len(name) <= MAX_NAME:
            raise FSError("invalid SFS name length (1..%d)" % MAX_NAME)
        if any(c in b"/:" or c < 32 for c in name):
            raise FSError("invalid characters in name")

    def _split_parent(self, path):
        parts = self._split(path)
        if not parts:
            raise FSError("empty path")
        parent = self.resolve(b"/".join(parts[:-1]))
        if not parent.is_dir() or parent.is_link():
            raise FSError("parent is not a directory")
        return parent, parts[-1]

    def _create(self, parent, name, bits, protect, comment, secs, data=0, size=0):
        """Create a directory entry; returns its object node."""
        if parent.objectnode == RECYCLEDNODE:
            raise FSError("cannot create objects inside .recycled")
        self._check_name(name)
        comment = bytes(comment)[:MAX_COMMENT]
        names = self._dir_names(parent)
        self._touch(parent.objectnode)
        node = self._alloc_node(RESERVED_NODE)
        self._names.pop(node, None)
        hashtable = 0
        if bits & OTYPE_DIR:
            hashtable = self._alloc_admin()
            _p32(self._new(hashtable, HTAB_ID), 12, node)
            data = hashtable
        record = self._build_record(name, node, (protect ^ 0x0F) & 0xFFFFFFFF,
                                    data, 0 if bits & OTYPE_DIR else size,
                                    secs, bits, comment)
        blk = self._add_record(parent.objectnode, name, comment, record)
        self._setnode(node, data=blk)
        self._hash_insert(parent, node, name)
        names[self._key(name)] = node
        return node

    # ============================================================ public API
    def write_file(self, path, data, size=None, protect=0, comment=b"",
                   mtime=None):
        self._require_writable()
        if size is None:
            if not hasattr(data, "__len__"):
                raise FSError("size= is required for streaming sources")
            size = len(data)
        if size > self.v.max_file:
            raise FSError("file of %d bytes is too large for %s"
                          % (size, "SFS\\2" if self.v.v2 else "SFS\\0"))
        with self._operation():
            parent, name = self._split_parent(path)
            old = self._lookup(parent, name)
            if old is not None:
                if not old.is_file():
                    raise FSError("exists and is not a file: %s" % path)
                self._delete(parent, old, False)
                parent = self._entry(parent.objectnode)
            runs = []
            blocks = (size + self.bs - 1) // self.bs
            if blocks:
                for start, n in self._alloc_data(blocks):
                    while n:
                        part = min(n, self.v.max_extent)
                        runs.append((start, part))
                        start += part
                        n -= part
            node = self._create(parent, name, 0, protect, comment,
                                _secs(mtime or now()),
                                runs[0][0] if runs else 0, size)
            for i, (start, n) in enumerate(runs):
                nxt = runs[i + 1][0] if i + 1 < len(runs) else 0
                prev = runs[i - 1][0] if i else 0x80000000 | node
                self._extent_insert(start, nxt, prev, n)
            self._stream_into(data, size, runs)
        return node

    def set_date(self, path, mtime):
        """Date of an existing object; nothing else changes."""
        with self._operation():
            e = self.resolve(path)
            _p32(self._mod(e.objc_block, OBJC_ID), e.objc_offset + self.v.date_off,
                 _secs(mtime))

    def mkdir(self, path, protect=0, comment=b"", mtime=None):
        with self._operation():
            parent, name = self._split_parent(path)
            if self._lookup(parent, name) is not None:
                raise FSError("already exists: %s" % path)
            return self._create(parent, name, OTYPE_DIR, protect, comment,
                                _secs(mtime or now()))

    def makedirs(self, path):
        cur = []
        for seg in self._split(path):
            cur.append(seg)
            parent = self.resolve(b"/".join(cur[:-1]))
            e = self._lookup(parent, seg)
            if e is None:
                self.mkdir(b"/".join(cur))
            elif not e.is_dir():
                raise FSError("'%s' exists and is not a directory"
                              % b"/".join(cur).decode("latin-1"))

    def make_softlink(self, path, target):
        if not isinstance(target, bytes):
            target = target.encode("latin-1", errors="replace")
        if not target or len(target) > self.bs - 25 or b"\x00" in target:
            raise FSError("invalid link target")
        with self._operation():
            parent, name = self._split_parent(path)
            if self._lookup(parent, name) is not None:
                raise FSError("already exists: %s" % path)
            blk = self._alloc_admin()
            node = self._create(parent, name, OTYPE_LINK, 0, b"",
                                _secs(now()), data=blk)
            raw = self._new(blk, SLNK_ID)
            _p32(raw, 12, node)
            raw[24:24 + len(target)] = target
        return node

    def _parent_of(self, entry):
        e = self._entry(entry.objectnode)
        pnode = _u32(self._get(e.objc_block, OBJC_ID), 12)
        return self._entry(pnode or ROOTNODE)

    def delete(self, path, recursive=False):
        with self._operation():
            if isinstance(path, SFSEntry):
                if path.objectnode == ROOTNODE:
                    raise FSError("cannot delete the root directory")
                entry = self._entry(path.objectnode)
                parent = self._parent_of(entry)
            else:
                parent, name = self._split_parent(path)
                entry = self._lookup(parent, name)
                if entry is None:
                    raise FSError("path not found: %s" % path)
            self._delete(parent, entry, recursive)

    def _delete(self, parent, entry, recursive):
        if entry.bits & OTYPE_UNDELETABLE or entry.objectnode == RECYCLEDNODE:
            raise FSError("'%s' cannot be deleted" % entry.name_str())
        if entry.is_dir() and not entry.is_link():
            kids = self._dir_entries(entry)
            if kids and not recursive:
                raise FSError("directory not empty: %s" % entry.name_str())
            for kid in kids:
                self._delete(self._entry(entry.objectnode),
                             self._entry(kid.objectnode), True)
            entry = self._entry(entry.objectnode)
        names = self._dir_names(parent)
        self._hash_remove(parent, entry)
        self._remove_record(parent.objectnode, entry)
        self._touch(parent.objectnode)
        names.pop(self._key(entry.name), None)
        self._free_node(entry.objectnode)
        self._names.pop(entry.objectnode, None)
        if entry.is_link():
            if entry.data and not entry.bits & OTYPE_HARDLINK:
                self._free_admin(entry.data)
        elif entry.is_dir():
            if entry.hashtable:
                self._free_admin(entry.hashtable)
        else:
            for start, blocks in self._chain(entry):
                self._extent_delete(start)
                self._frees.append((start, blocks))

    def rename(self, src, dst):
        with self._operation():
            entry = self.resolve(src)
            if entry.objectnode in (ROOTNODE, RECYCLEDNODE):
                raise FSError("this directory cannot be renamed")
            new_parent, new_name = self._split_parent(dst)
            self._check_name(new_name)
            if new_parent.objectnode == RECYCLEDNODE:
                raise FSError("cannot move objects into .recycled")
            clash = self._lookup(new_parent, new_name)
            if clash is not None and clash.objectnode != entry.objectnode:
                raise FSError("destination exists: %s" % dst)
            p, seen = new_parent, set()
            while p.objectnode != ROOTNODE and p.objectnode not in seen:
                if p.objectnode == entry.objectnode:
                    raise FSError("cannot move a directory into itself")
                seen.add(p.objectnode)
                p = self._parent_of(p)
            old_parent = self._parent_of(entry)
            node = entry.objectnode
            self._dir_names(old_parent).pop(self._key(entry.name), None)
            self._hash_remove(old_parent, entry)
            self._remove_record(old_parent.objectnode, entry)
            self._touch(old_parent.objectnode)
            new_parent = self._entry(new_parent.objectnode)
            names = self._dir_names(new_parent)
            is_dir = entry.is_dir() and not entry.is_link()
            record = self._build_record(
                new_name, node, (entry.protect ^ 0x0F) & 0xFFFFFFFF,
                entry.hashtable if is_dir else entry.data,
                entry.firstdirblock if is_dir else entry.size,
                entry.secs, entry.bits, entry.comment, entry.uid, entry.gid)
            blk = self._add_record(new_parent.objectnode, new_name,
                                   entry.comment, record)
            self._setnode(node, data=blk)
            self._hash_insert(new_parent, node, new_name)
            names[self._key(new_name)] = node
            self._touch(new_parent.objectnode)

    # ================================================================= check
    def check(self, deep=False):
        from .sfs_check import check_volume

        return check_volume(self, deep)
