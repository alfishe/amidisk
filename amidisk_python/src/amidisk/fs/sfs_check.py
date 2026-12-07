"""SFS consistency check (invariants of doc/sfs2-format.md section 16)."""

import struct

from .ffs import FSError
from .sfs import (
    ADMC_ID, ADMIN_AREA, BNDC_ID, BTMP_ID, HTAB_ID, NODC_ID, OBJC_FIRST,
    OBJC_ID, RECYCLEDNODE, RESERVED_NODE, ROOTNODE, SLNK_ID, TROK_ID,
    _sfs_hash, _u32,
)

MAX_ERRORS = 200


class _Check:
    def __init__(self, vol):
        self.v = vol
        self.errors = []
        self.warnings = []
        self.meta = {}          # admin-space block -> owner
        self.data = []          # (start, end, owner) of file extents
        self.entries = {}       # node -> (entry, parent_node, path)
        self.files = self.dirs = 0

    def error(self, msg):
        if len(self.errors) < MAX_ERRORS:
            self.errors.append(msg)

    def claim(self, blk, what):
        if blk in self.meta:
            self.error("block %d used by both %s and %s" % (blk, self.meta[blk], what))
        self.meta[blk] = what

    # -- root blocks ---------------------------------------------------------
    def roots(self):
        v = self.v
        for blk in (0, v.totalblocks - 1):
            try:
                raw = v._read_raw(blk)
                v._valid(raw, blk, v.v.root_id)
            except FSError as ex:
                self.error("root block %d: %s" % (blk, ex))
                continue
            if raw[12:116] != v._read_raw(0)[12:116]:
                self.error("the two root blocks differ")
        if v.dos_type and (v.dos_type >> 8) == 0x534653 and v.dos_type != v.v.root_id:
            self.error("partition dostype 0x%08x does not match the root block 0x%08x"
                       % (v.dos_type, v.v.root_id))
        start = getattr(v.dev, "start", 0) * v.dev.block_bytes
        end = start + v.dev.num_blocks * v.dev.block_bytes
        if (v.firstbyte, v.lastbyte) != (start, end):
            self.error("root block says the partition spans bytes %d-%d, it is "
                       "%d-%d: the handler will not mount this volume"
                       % (v.firstbyte, v.lastbyte, start, end))
        marker = v.rootobjectcontainer + 2
        if v.pending_transaction:
            self.warnings.append("unfinished transaction (replayed before the next write)")
        else:
            try:
                v._valid(v._read_raw(marker), marker, TROK_ID)
                self.claim(marker, "TROK")
            except FSError as ex:
                self.error("transaction marker: %s" % ex)

    # -- directory tree ------------------------------------------------------
    def tree(self):
        v = self.v
        self.claim(v.rootobjectcontainer, "root container")
        root = v.root_obj
        if root.objectnode != ROOTNODE:
            self.error("root object has node %d" % root.objectnode)
        self.entries[ROOTNODE] = (root, 0, "")
        stack = [("", root)]
        while stack:
            path, d = stack.pop()
            if d.hashtable:
                self.claim(d.hashtable, "%s/ hash table" % path)
            names = set()
            children = []
            blk, prev, seen = d.firstdirblock, 0, set()
            try:
                while blk:
                    if blk in seen:
                        raise FSError("container chain loops")
                    seen.add(blk)
                    self.claim(blk, "%s/ container" % path)
                    raw = v._get(blk, OBJC_ID)
                    parent, nxt, back = struct.unpack_from(">III", raw, 12)
                    if parent != d.objectnode:
                        self.error("%s/: container %d has parent %d" % (path, blk, parent))
                    if back != prev:
                        self.error("%s/: container %d previous is %d, expected %d"
                                   % (path, blk, back, prev))
                    end = OBJC_FIRST
                    for e, length in v._records(blk):
                        children.append(e)
                        end = e.objc_offset + length
                    if end == OBJC_FIRST:
                        self.error("%s/: container %d is empty" % (path, blk))
                    if any(raw[end:]):
                        self.error("%s/: container %d has data after the last record"
                                   % (path, blk))
                    prev, blk = blk, nxt
            except FSError as ex:
                self.error("%s/: %s" % (path, ex))
            for e in children:
                p = (path + "/" if path else "") + e.name_str()
                key = v._key(e.name)
                if key in names:
                    self.error("%s: duplicate name" % p)
                names.add(key)
                if e.objectnode in self.entries:
                    self.error("%s: objectnode %d reused" % (p, e.objectnode))
                    continue
                self.entries[e.objectnode] = (e, d.objectnode, p)
                if e.is_link():
                    if e.data and e.type_str() == "softlink":
                        self.claim(e.data, "%s soft link" % p)
                        try:
                            if _u32(v._get(e.data, SLNK_ID), 12) != e.objectnode:
                                self.error("%s: soft link block belongs to another object" % p)
                        except FSError as ex:
                            self.error("%s: %s" % (p, ex))
                elif e.is_dir():
                    self.dirs += 1
                    stack.append((p, e))
                else:
                    self.files += 1
        for d, _, path in list(self.entries.values()):
            if d.is_dir() and not d.is_link() and d.hashtable:
                self.hashes(d, path)

    def hashes(self, d, path):
        v = self.v
        children = {n for n, (_, p, _) in self.entries.items() if p == d.objectnode}
        chained = set()
        try:
            raw = v._get(d.hashtable, HTAB_ID)
            if _u32(raw, 12) != d.objectnode:
                self.error("%s/: hash table belongs to node %d" % (path, _u32(raw, 12)))
            for slot in range((v.bs - 16) // 4):
                node = _u32(raw, 16 + 4 * slot)
                while node:
                    if node in chained:
                        self.error("%s/: hash chain loops at node %d" % (path, node))
                        break
                    chained.add(node)
                    if node not in children:
                        self.error("%s/: hash chain holds foreign node %d" % (path, node))
                        break
                    _, nxt, h16 = v._getnode(node)
                    if h16 % ((v.bs - 16) // 4) != slot:
                        self.error("%s/: node %d in the wrong hash slot" % (path, node))
                    node = nxt
        except FSError as ex:
            self.error("%s/: %s" % (path, ex))
        for node in children - chained:
            self.error("%s: not reachable via the directory hashtable"
                       % self.entries[node][2])

    # -- object node tree ----------------------------------------------------
    def nodes(self):
        v = self.v
        shift = v.v.node_shift(v.bs)
        leafcap, idxcap = (v.bs - 20) // 10, (v.bs - 20) // 4
        found = {}

        def visit(blk, first, nodes, depth):
            self.claim(blk, "node container")
            raw = v._get(blk, NODC_ID)
            have_first, have_nodes = struct.unpack_from(">II", raw, 12)
            if (first is not None and have_first != first) or \
                    (nodes is not None and have_nodes != nodes):
                self.error("node container %d covers %d/%d, expected %s/%s"
                           % (blk, have_first, have_nodes, first, nodes))
            if have_nodes == 1:
                full = True
                for i in range(leafcap):
                    data, _, h16 = struct.unpack_from(">IIH", raw, 20 + 10 * i)
                    if data:
                        found[have_first + i] = (data, h16)
                    else:
                        full = False
                return full
            full = True
            child_nodes = 1 if have_nodes == leafcap else have_nodes // idxcap
            for slot in range(idxcap):
                ptr = _u32(raw, 20 + 4 * slot)
                if not ptr:
                    full = False
                    continue
                if depth > 8:
                    raise FSError("node tree too deep")
                child_full = visit(ptr >> shift, have_first + slot * have_nodes,
                                   child_nodes, depth + 1)
                if bool(ptr & 1) != child_full:
                    self.error("node container %d slot %d: 'full' bit is wrong" % (blk, slot))
                full = full and child_full
            return full

        try:
            visit(v.objectnoderoot, 1, None, 0)
        except FSError as ex:
            self.error("node tree: %s" % ex)
            return
        for node, (e, parent, path) in self.entries.items():
            if node not in found:
                self.error("%s: objectnode %d unresolvable" % (path, node))
                continue
            data, h16 = found[node]
            if data != e.objc_block:
                self.error("%s: node %d points to block %d, object lives in %d"
                           % (path, node, data, e.objc_block))
            if node != ROOTNODE and parent != RECYCLEDNODE \
                    and h16 != _sfs_hash(e.name, v.case_sensitive):
                self.error("%s: node hash16 %d is wrong" % (path, h16))
        for node, (data, _) in found.items():
            if node not in self.entries and data != RESERVED_NODE:
                self.error("object node %d is allocated but has no object" % node)

    # -- extent tree and file chains -----------------------------------------
    def extents(self):
        v = self.v
        leaves = {}

        def visit(blk, low, high, depth):
            self.claim(blk, "extent tree")
            raw, count, leaf, size = v._bhead(blk)
            if size != (v.v.leaf_size if leaf else 8):
                self.error("extent node %d has node size %d" % (blk, size))
                return
            maximum = (v.bs - 16) // size
            if depth and not maximum // 2 <= count <= maximum:
                self.error("extent node %d holds %d of %d entries" % (blk, count, maximum))
            keys = [_u32(raw, 16 + i * size) for i in range(count)]
            if keys != sorted(set(keys)):
                self.error("extent node %d is not sorted" % blk)
            for i, key in enumerate(keys):
                if (i and key < low) or (high is not None and key >= high):
                    self.error("extent node %d: key %d outside its separators" % (blk, key))
                off = 16 + i * size
                if leaf:
                    nxt, prev = struct.unpack_from(">II", raw, off + 4)
                    blocks = (_u32(raw, off + 12) if v.v.v2
                              else struct.unpack_from(">H", raw, off + 12)[0])
                    leaves[key] = (nxt, prev, blocks)
                else:
                    if depth > 16:
                        raise FSError("extent tree too deep")
                    visit(_u32(raw, off + 4), key if i else low,
                          keys[i + 1] if i + 1 < count else high, depth + 1)

        try:
            visit(v.extentbnoderoot, 0, None, 0)
        except FSError as ex:
            self.error("extent tree: %s" % ex)
        used = set()
        for node, (e, _, path) in self.entries.items():
            if not e.is_file():
                continue
            key, prev, total = e.data, 0x80000000 | node, 0
            while key:
                if key not in leaves or key in used:
                    self.error("%s: extent %d %s" % (
                        path, key, "shared" if key in used else "not found"))
                    break
                used.add(key)
                nxt, back, blocks = leaves[key]
                if back != prev:
                    self.error("%s: extent %d previous is 0x%x, expected 0x%x"
                               % (path, key, back, prev))
                if not blocks or key + blocks > v.totalblocks:
                    self.error("%s: extent out of volume" % path)
                    break
                self.data.append((key, key + blocks, path))
                total += blocks
                prev, key = key, nxt
            if total != (e.size + v.bs - 1) // v.bs:
                self.error("%s: extents hold %d blocks, size %d needs %d"
                           % (path, total, e.size, (e.size + v.bs - 1) // v.bs))
        for key in sorted(set(leaves) - used):
            self.error("extent %d belongs to no file" % key)

    # -- space ---------------------------------------------------------------
    def space(self):
        v = self.v
        total = v.totalblocks
        areas = []
        admin_used = set()
        try:
            prev = 0
            for cblk in v._admin_containers():
                raw = v._get(cblk, ADMC_ID)
                self.claim(cblk, "admin container")
                if _u32(raw, 16) != prev:
                    self.error("admin container %d: previous link is wrong" % cblk)
                prev = cblk
                for i in range((v.bs - 24) // 8):
                    space, bits = struct.unpack_from(">II", raw, 24 + 8 * i)
                    if space:
                        areas.append(space)
                        admin_used.update(space + b for b in range(ADMIN_AREA)
                                          if bits & (0x80000000 >> b))
        except FSError as ex:
            self.error("admin space: %s" % ex)
            return
        for blk, what in self.meta.items():
            if blk not in admin_used:
                self.error("block %d (%s) is not marked in admin space" % (blk, what))
        for blk in sorted(admin_used - set(self.meta))[:20]:
            self.error("admin block %d is marked used but has no owner" % blk)

        want = bytearray(b"1" * total)          # '1' = free
        nb = v._bitmap_count()

        def use(a, b, what):
            if a < 0 or b > total or want[a:b].count(b"1") != b - a:
                self.error("blocks %d-%d (%s) are used twice or out of range" % (a, b - 1, what))
            want[max(a, 0):max(0, min(b, total))] = b"0" * max(0, min(b, total) - max(a, 0))

        use(0, v.adminspacecontainer, "reserved start")
        use(v.bitmapbase, v.bitmapbase + nb, "bitmap")
        for space in areas:
            use(space, space + ADMIN_AREA, "admin area")
        for a, b, what in self.data:
            use(a, b, what)
        reserved_end = max(1, v.reserved_end)
        use(total - reserved_end, total, "reserved end")
        have = []
        try:
            for i in range(nb):
                raw = v._get(v.bitmapbase + i, BTMP_ID)
                value = int.from_bytes(raw[12:], "big")
                have.append(format(value, "0%db" % ((v.bs - 12) * 8)))
        except FSError as ex:
            self.error("bitmap: %s" % ex)
            return
        have = "".join(have).encode()
        if "1" in have[total:].decode():
            self.error("bitmap marks blocks beyond the volume as free")
        if have[:total] != bytes(want):
            leaked = sum(1 for h, w in zip(have, want) if h == 48 and w == 49)
            lost = sum(1 for h, w in zip(have, want) if h == 49 and w == 48)
            if lost:
                self.error("%d blocks in use are marked free in the bitmap" % lost)
            if leaked:
                self.warnings.append("%d blocks are marked used but belong to nothing" % leaked)
        if v.freeblocks != have.count(b"1"):
            self.error("free block count is %d, the bitmap has %d free"
                       % (v.freeblocks, have.count(b"1")))
        recycled = [e for e, p, _ in self.entries.values() if p == RECYCLEDNODE]
        blocks = sum((e.size + v.bs - 1) // v.bs for e in recycled)
        if (v.deletedfiles, v.deletedblocks) != (len(recycled), blocks):
            self.error(".recycled counters are %d files/%d blocks, content is %d/%d"
                       % (v.deletedfiles, v.deletedblocks, len(recycled), blocks))


def check_volume(vol, deep=False):
    c = _Check(vol)
    try:
        c.roots()
        c.tree()
        c.nodes()
        c.extents()
        c.space()
        if deep:
            for e, _, path in c.entries.values():
                if e.is_file():
                    try:
                        for _ in vol._read_data(e):
                            pass
                    except FSError as ex:
                        c.error("%s: %s" % (path, ex))
    except (FSError, struct.error, ValueError, IndexError) as ex:
        c.error("check aborted: %s" % ex)
    return {
        "files": c.files,
        "dirs": c.dirs,
        "used_blocks": vol.totalblocks - vol.freeblocks,
        "errors": c.errors,
        "warnings": c.warnings,
        "ok": not c.errors,
    }
