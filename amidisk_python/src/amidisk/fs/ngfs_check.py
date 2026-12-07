"""NGFS consistency check (section 8 of doc/ngfs-format.md)."""

import struct

from .ffs import FSError
from .ngfs import (
    DIR_SLOTS, FILE_EXTENTS, T_BITMAP, T_COMMENT, T_DIR, T_FILE, T_LINKDIR,
    T_LINKFILE, T_ROOT, T_SOFTLINK, _sum, _u16, _u32, _u64, layout, map_first,
    name_key,
)

MAX_ERRORS = 200


def _merge(intervals):
    """Sorted, merged intervals and the overlapping parts."""
    out, overlaps = [], []
    for a, b, what in sorted(intervals):
        if out and a < out[-1][1]:
            overlaps.append((a, min(b, out[-1][1]), what))
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out, overlaps


class _Check:
    def __init__(self, vol):
        self.v = vol
        self.errors, self.warnings = [], []
        self.used = []                  # (start, end, owner)
        self.files = self.dirs = 0
        self.objects = {}               # block -> (path, type)

    def error(self, msg):
        if len(self.errors) < MAX_ERRORS:
            self.errors.append(msg)

    def claim(self, blk, count, what):
        self.used.append((blk, blk + count, what))

    def roots(self):
        v = self.v
        copies = []
        for blk in (v.root_no, v.total - 1):
            raw = bytes(v._read_raw(blk))
            if _u64(raw, 0) != blk or _u16(raw, 0x10) != T_ROOT or _sum(raw):
                self.error("root block %d is damaged" % blk)
            else:
                copies.append(raw[0x20:])
        if len(copies) == 2 and copies[0] != copies[1]:
            self.error("the two root blocks differ")
        try:
            want = layout(v.total, v.bs, v.root_no)
            have = v.lay
            if any(want[k] != have[k] for k in ("n", "r", "bitmap", "rootdir", "journal")):
                self.warnings.append("bitmap/journal placement differs from a "
                                     "handler format of this size")
        except FSError:
            pass
        e = v.dos_env
        if e is not None:
            for key, value in (("LowCyl", e.low_cyl), ("HighCyl", e.high_cyl),
                               ("Reserved", e.reserved), ("PreAlloc", e.pre_alloc)):
                if int(v.params.get(key, -1)) != value:
                    self.error("block 0 says %s = %s, the partition has %d: the "
                               "handler will not mount this volume"
                               % (key, v.params.get(key), value))
        if v.pending_transaction:
            self.warnings.append("pending journal transaction (applied before "
                                 "the next write)")

    def tree(self):
        v = self.v
        stack = [("", v.rootdir, 0)]
        self.claim(v.rootdir, 1, "/")
        self.objects[v.rootdir] = ("", T_DIR)
        while stack:
            path, dirblk, _ = stack.pop()
            names = set()
            children = []
            try:
                prev = None
                parent = _u64(v._get(dirblk, (T_DIR,)), 8)
                for blk, base, raw in v._dir_chain(dirblk):
                    slots_off = 0x15C if base == DIR_SLOTS else 0x30
                    slots = (v.bs - base) // 8
                    here = [_u64(raw, o) for o in range(base, v.bs - 7, 8)]
                    free = here.count(0)
                    if (_u16(raw, slots_off), _u16(raw, slots_off + 2)) != (slots, free):
                        self.error("%s/: block %d slot counters %d/%d, really %d/%d" % (
                            path, blk, _u16(raw, slots_off), _u16(raw, slots_off + 2),
                            slots, free))
                    if base != DIR_SLOTS:
                        self.claim(blk, 1, "%s/ extension" % path)
                        if _u64(raw, 0x20) != prev:
                            self.error("%s/: extension %d previous link is wrong" % (path, blk))
                    prev = blk
                    children += [c for c in here if c]
            except FSError as ex:
                self.error("%s/: %s" % (path, ex))
            for blk in children:
                try:
                    raw = v._obj(blk)
                    name = v._name_of(raw)
                    p = (path + "/" if path else "") + name.decode("latin-1")
                    if blk in self.objects:
                        self.error("%s: header %d is listed twice" % (p, blk))
                        continue
                    btype = _u16(raw, 0x10)
                    self.objects[blk] = (p, btype)
                    self.claim(blk, 1, p)
                    if name_key(name) in names:
                        self.error("%s: duplicate name" % p)
                    names.add(name_key(name))
                    if _u64(raw, 8) != dirblk:
                        self.error("%s: parent %d, listed in %d" % (p, _u64(raw, 8), dirblk))
                    comment = _u64(raw, 0x20)
                    if comment:
                        self.claim(comment, 1, p + " comment")
                        if _u64(v._get(comment, (T_COMMENT,)), 8) != blk:
                            self.error("%s: comment block belongs to another object" % p)
                    if btype == T_DIR:
                        self.dirs += 1
                        stack.append((p, blk, dirblk))
                    elif btype in (T_FILE, T_SOFTLINK):
                        if btype == T_FILE:
                            self.files += 1
                        self.file(blk, raw, p)
                except FSError as ex:
                    self.error("%s/: entry %d: %s" % (path, blk, ex))
        self.links()

    def file(self, blk, raw, path):
        v = self.v
        size = _u64(raw, 0x160)
        for eblk, eraw, base, maximum, used in v._extent_blocks(blk):
            if maximum != (v.bs - base) // 12 or used > maximum:
                self.error("%s: extent table of block %d is %d/%d" % (path, eblk, used, maximum))
            if base != FILE_EXTENTS:
                self.claim(eblk, 1, path + " extents")
                if not used:
                    self.error("%s: empty extent extension %d" % (path, eblk))
        extents = v._extents(blk)
        total = 0
        for start, length in extents:
            self.claim(start, length, path)
            total += length
        if total * v.bs < size:
            self.error("short file: %s: size %d, extents end %d bytes short"
                       % (path, size, size - total * v.bs))
        if not extents:
            self.warnings.append("%s: no extent at all (the handler cannot write "
                                 "to such a file)" % path)

    def links(self):
        v = self.v
        for blk, (path, btype) in self.objects.items():
            raw = v._obj(blk)
            older, back = _u64(raw, 0x148), _u64(raw, 0x150)
            if btype in (T_LINKFILE, T_LINKDIR):
                try:
                    target, t = v._target(blk)
                except FSError as ex:
                    self.error("%s: %s" % (path, ex))
                    continue
                want = T_FILE if btype == T_LINKFILE else T_DIR
                if target not in self.objects or _u16(t, 0x10) != want:
                    self.error("%s: hard link does not lead to a listed %s"
                               % (path, "file" if want == T_FILE else "directory"))
                if _u64(v._obj(back), 0x148) != blk:
                    self.error("%s: hard link chain is not mutual" % path)
            elif back:
                self.error("%s: has a link back pointer but is not a link" % path)
            if older:
                if older not in self.objects or _u64(v._obj(older), 0x150) != blk:
                    self.error("%s: hard link chain pointer %d is broken" % (path, older))

    def space(self):
        v = self.v
        maps = []
        for i in range(v.nmaps):
            raw, first, nbits, longs = v._map(i)
            want_bits = v.last_bits if i == v.nmaps - 1 else v.bpm
            if first != map_first(i, v.lay) or nbits != want_bits \
                    or longs != (want_bits + 31) // 32:
                self.error("bitmap %d covers %d+%d, expected %d+%d"
                           % (i, first, nbits, map_first(i, v.lay), want_bits))
            value = int.from_bytes(raw[0x38:0x38 + 4 * v.longs], "big")
            tail = 32 * v.longs - nbits
            if value & ((1 << tail) - 1) != (1 << tail) - 1:
                self.error("bitmap %d: bits beyond its range are not set" % i)
            maps.append((first, v._map_bits(i)[1]))
        live, overlaps = _merge(self.used)
        for a, b, what in overlaps[:20]:
            self.error("blocks %d-%d used twice (%s)" % (a, b - 1, what))
        used = bytearray(b"0" * v.total)
        for a, b in live:
            used[a:b] = b"1" * (b - a)
        orphans = lost = 0
        for first, bits in maps:
            have = bits.encode()
            want = bytes(used[first:first + len(have)])
            if have != want:
                lost += sum(1 for h, w in zip(have, want) if h == 48 and w == 49)
                orphans += sum(1 for h, w in zip(have, want) if h == 49 and w == 48)
        if lost:
            self.error("%d blocks in use are free in the bitmap" % lost)
        if orphans:
            self.warnings.append("%d blocks are allocated in the bitmap but "
                                 "unreachable" % orphans)


def check_volume(vol, deep=False):
    c = _Check(vol)
    try:
        c.roots()
        c.tree()
        c.space()
        if deep:
            for blk, (path, btype) in c.objects.items():
                if btype == T_FILE:
                    try:
                        for _ in vol._read_data(blk, _u64(vol._obj(blk), 0x160), path):
                            pass
                    except FSError as ex:
                        c.error("%s: %s" % (path, ex))
    except (FSError, struct.error, ValueError, IndexError) as ex:
        c.error("check aborted: %s" % ex)
    return {
        "files": c.files,
        "dirs": c.dirs,
        "used_blocks": vol.total - vol.free_blocks(),
        "errors": c.errors,
        "warnings": c.warnings,
        "ok": not c.errors,
    }
