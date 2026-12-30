"""qcow2 (versions 2 and 3): read and write.

Written from QEMU's format description, docs/interop/qcow2.

Order of writes: refcounts of new clusters, their data, the L2 entry that
makes them visible, and only then the release of what they replace. A
process that is killed while it writes can leave unused clusters behind
(`qemu-img check -r leaks` reclaims them), never a reference to a free cluster.
"""

import array
import struct
import sys
import zlib

from ..blkdev import BlockDeviceError
from . import zstd
from .base import Cache, ContainerBlkDev, HostFile, is_zero

MAGIC = b"QFI\xfb"
OFFSET_MASK = 0x00FFFFFFFFFFFE00
COPIED = 1 << 63
COMPRESSED = 1 << 62
ZERO = 1

DIRTY, CORRUPT, DATA_FILE, COMPRESSION, EXTENDED_L2 = 1, 2, 4, 8, 16
KNOWN_INCOMPATIBLE = DIRTY | CORRUPT | DATA_FILE | COMPRESSION | EXTENDED_L2
ALL_SUBCLUSTERS = 0xFFFFFFFF

MAX_L1_BYTES = 32 << 20
MAX_REFTABLE_BYTES = 8 << 20


def _table(raw):
    """Big-endian 64-bit words as an array."""
    out = array.array("Q")
    out.frombytes(bytes(raw))
    if sys.byteorder == "little":
        out.byteswap()
    return out


def _table_bytes(table):
    if sys.byteorder == "little":
        table = array.array("Q", table)
        table.byteswap()
    return table.tobytes()


class Qcow2BlkDev(ContainerBlkDev):
    container = "qcow2"

    def __init__(self, path, read_only=True, opener=None):
        super().__init__(path, read_only)
        self.file = HostFile(path, writable=not read_only)
        try:
            self._parse_header()
            self._read_l1()
            self._tables = Cache()
            self._unpacked = Cache()
            if self.backing_name is not None:
                self.backing = opener(self.backing_name, self.backing_format)
            if not read_only:
                self._prepare_writing()
        except BaseException:
            self.close()
            raise

    # ------------------------------------------------------------- header
    def _parse_header(self):
        head = self.file.read_padded(0, 112)
        (magic, version, back_off, back_len, bits, size, crypt, l1_size, l1_off, rt_off,
         rt_clusters, snapshots, _snap_off) = struct.unpack_from(">4sIQIIQIIQQIIQ", head, 0)
        if magic != MAGIC or self.file.size < 72:
            raise self._bad("no header")
        if version not in (2, 3):
            raise self._refuse("qcow2 version %d is not supported" % version)
        self.version = version
        incompatible = self.autoclear = 0
        order, header_len, compression = 4, 72, 0
        if version == 3:
            incompatible, _compatible, self.autoclear, order, header_len = \
                struct.unpack_from(">QQQII", head, 72)
            if header_len < 104 or header_len % 8:
                raise self._bad("header length %d" % header_len)
            if header_len > 104:
                compression = head[104]
        unknown = incompatible & ~KNOWN_INCOMPATIBLE
        if unknown:
            raise self._refuse(
                "the qcow2 image uses unknown features (incompatible bits %s)"
                % ", ".join(str(i) for i in range(64) if unknown >> i & 1))
        if crypt:
            raise self._refuse("encrypted qcow2 images are not supported")
        if incompatible & DATA_FILE:
            raise self._refuse("qcow2 images with an external data file are not supported")
        if bool(incompatible & COMPRESSION) != bool(compression):
            raise self._bad("compression type")
        if compression > 1:
            raise self._refuse("qcow2 compression type %d is not supported" % compression)
        self.compression = ("zlib", "zstd")[compression]
        if not self.read_only and incompatible & (DIRTY | CORRUPT):
            raise self._refuse(
                "the qcow2 image is marked %s, it can only be read "
                "(repair it with 'qemu-img check -r all')"
                % ("corrupt" if incompatible & CORRUPT else "dirty"))
        if not 9 <= bits <= 21:
            raise self._bad("cluster size 2^%d" % bits)
        if order > 6:
            raise self._bad("refcount width")
        self.cluster_bits = bits
        self.cluster = 1 << bits
        self.extended = bool(incompatible & EXTENDED_L2)
        if self.extended and bits < 14:
            raise self._bad("cluster size for extended L2 entries")
        self.entry_words = 2 if self.extended else 1
        self.l2_entries = self.cluster // (8 * self.entry_words)
        self.sub = self.cluster // 32
        self.refcount_bits = 1 << order
        if size >= 1 << 63:
            raise self._bad("virtual size")
        self._set_size(size)
        span = self.cluster * self.l2_entries
        self.l1_needed = -(-size // span)
        if l1_size < self.l1_needed or l1_size * 8 > MAX_L1_BYTES or l1_off % self.cluster:
            raise self._bad("L1 table")
        if rt_off % self.cluster or not 0 < rt_clusters << bits <= MAX_REFTABLE_BYTES:
            raise self._bad("refcount table")
        self.l1_size, self.l1_offset = l1_size, l1_off
        self.rt_offset, self.rt_clusters = rt_off, rt_clusters
        self.nb_snapshots = snapshots
        self._parse_backing(back_off, back_len, header_len)

    def _parse_backing(self, offset, length, header_len):
        self.backing_name = self.backing_format = None
        if not offset:
            return
        if length > 1023 or offset + length > self.cluster:
            raise self._bad("name of the backing file")
        self.backing_name = self.file.read(offset, length).decode("utf-8", "surrogateescape")
        pos = header_len
        while pos + 8 <= offset:
            kind, size = struct.unpack(">II", self.file.read(pos, 8))
            pos += 8
            if kind == 0:
                break
            if size > offset - pos:
                raise self._bad("header extension")
            if kind == 0xE2792ACA:
                self.backing_format = self.file.read(pos, size).decode("latin-1")
            pos += (size + 7) & ~7

    def describe(self):
        text = "qcow2 v%d, %d KB clusters, %s" % (
            self.version, self.cluster // 1024, self.compression)
        if self.cluster < 1024:
            text = "qcow2 v%d, %d byte clusters, %s" % (
                self.version, self.cluster, self.compression)
        if self.extended:
            text += ", extended L2"
        if self.nb_snapshots:
            text += ", %d snapshot%s" % (self.nb_snapshots, "s"[: self.nb_snapshots > 1])
        if self.backing_name is not None:
            text += ", backing file %s" % self.backing_name
        return text

    # ------------------------------------------------------------- mapping
    def _read_l1(self):
        self.l1 = _table(self.file.read(self.l1_offset, self.l1_size * 8)) \
            if self.l1_size else array.array("Q")

    def _cluster_offset(self, entry, what):
        off = entry & OFFSET_MASK
        if off % self.cluster:
            raise self._bad("%s is not aligned" % what)
        return off

    def _load_table(self, off):
        table = self._tables.get(off)
        if table is None:
            table = _table(self.file.read(off, self.cluster))
            self._tables.put(off, table, self.cluster)
        return table

    def _l2(self, l1_index):
        """L2 table or None."""
        off = self._cluster_offset(self.l1[l1_index], "an L2 table")
        return self._load_table(off) if off else None

    def _packed_place(self, entry):
        shift = 62 - (self.cluster_bits - 8)
        off = entry & ((1 << shift) - 1)
        sectors = ((entry >> shift) & ((1 << (self.cluster_bits - 8)) - 1)) + 1
        return off, sectors * 512 - (off & 511)

    def _unpack(self, entry):
        data = self._unpacked.get(entry)
        if data is not None:
            return data
        off, length = self._packed_place(entry)
        if off >= self.file.size:
            raise self._bad("compressed cluster behind the end of the file")
        packed = self.file.read_padded(off, length)
        if self.compression == "zlib":
            try:
                data = zlib.decompressobj(-15).decompress(packed, self.cluster)
            except zlib.error as ex:
                raise self._bad("compressed cluster: %s" % ex) from None
        else:
            try:
                data = zstd.decompress(packed, self.cluster)
            except zstd.ZstdError as ex:
                raise self._bad("compressed cluster: %s" % ex) from None
        if len(data) != self.cluster:
            raise self._bad("compressed cluster is too short")
        self._unpacked.put(entry, data, self.cluster)
        return data

    def _pieces(self, table, index, inner, run):
        """Yields (length, host offset | None = backing | 0 = zeros) for the
        part [inner, inner + run) of a cluster that is not compressed."""
        entry = table[index * self.entry_words]
        host = self._cluster_offset(entry, "a data cluster")
        if not self.extended:
            if entry & ZERO and self.version >= 3:
                yield run, 0
            elif host:
                yield run, host + inner
            else:
                yield run, None
            return
        bitmap = table[index * 2 + 1]
        pos, end = inner, inner + run
        while pos < end:
            sub = pos // self.sub
            n = min(end, (sub + 1) * self.sub) - pos
            allocated = bitmap >> sub & 1
            zero = bitmap >> (32 + sub) & 1
            if allocated and (zero or not host):
                raise self._bad("subcluster bitmap")
            yield n, host + pos if allocated else 0 if zero else None
            pos += n

    def _pread(self, off, n):
        out = bytearray(n)
        pos = 0
        run_pos = run_len = run_host = 0        # pending neighbours in the file

        def finish():
            if run_len:
                out[run_pos : run_pos + run_len] = self.file.read(run_host, run_len)

        while pos < n:
            cluster, inner = divmod(off + pos, self.cluster)
            run = min(n - pos, self.cluster - inner)
            l1_index, index = divmod(cluster, self.l2_entries)
            table = self._l2(l1_index)
            if table is None:
                run = min(n - pos, (self.l2_entries - index) * self.cluster - inner)
                pieces = ((run, None),)
            elif table[index * self.entry_words] & COMPRESSED:
                data = self._unpack(table[index * self.entry_words])
                out[pos : pos + run] = data[inner : inner + run]
                pos += run
                continue
            else:
                pieces = self._pieces(table, index, inner, run)
            for length, host in pieces:
                if host is None:
                    if self.backing:
                        out[pos : pos + length] = self.backing.read_bytes(off + pos, length)
                elif host:
                    if run_len and run_host + run_len == host and run_pos + run_len == pos:
                        run_len += length
                    else:
                        finish()
                        run_pos, run_len, run_host = pos, length, host
                pos += length
        finish()
        return out

    # ------------------------------------------------------------- refcounts
    def _prepare_writing(self):
        if self.rt_offset < self.cluster:
            raise self._bad("refcount table")
        self.reftable = _table(self.file.read(self.rt_offset, self.rt_clusters * self.cluster))
        self.per_block = self.cluster * 8 // self.refcount_bits
        self._blocks = Cache()
        self._free_hint = 0
        self._autoclear_done = not self.autoclear
        # places that no data cluster may claim: a damaged image must not
        # lead to overwritten metadata
        used = {0}
        for start, size in ((self.l1_offset, self.l1_size * 8),
                            (self.rt_offset, self.rt_clusters * self.cluster)):
            used.update(range(start >> self.cluster_bits,
                              -(-(start + size) >> self.cluster_bits)))
        for table, what in ((self.l1, "an L2 table"), (self.reftable, "a refcount block")):
            for entry in table:
                if entry & OFFSET_MASK:
                    used.add(self._cluster_offset(entry, what) >> self.cluster_bits)
        self._metadata = used
        if self._refcount(0) == 0:
            raise self._refuse("wrong refcounts, the image can only be read "
                               "(repair it with 'qemu-img check -r all')")

    def _refblock(self, index):
        """Content of a refcount block, or None."""
        off = self._cluster_offset(self.reftable[index], "a refcount block") \
            if index < len(self.reftable) else 0
        if not off:
            return None, 0
        block = self._blocks.get(off)
        if block is None:
            block = bytearray(self.file.read(off, self.cluster))
            self._blocks.put(off, block, self.cluster)
        return block, off

    def _get_count(self, block, i):
        bits = self.refcount_bits
        if bits < 8:
            return block[i * bits >> 3] >> (i * bits & 7) & ((1 << bits) - 1)
        n = bits >> 3
        return int.from_bytes(block[i * n : i * n + n], "big")

    def _set_count(self, block, i, value):
        """Changes the block; returns the changed byte range."""
        bits = self.refcount_bits
        if bits < 8:
            at, shift = i * bits >> 3, i * bits & 7
            mask = ((1 << bits) - 1) << shift
            block[at] = block[at] & ~mask | value << shift
            return at, at + 1
        n = bits >> 3
        block[i * n : i * n + n] = value.to_bytes(n, "big")
        return i * n, i * n + n

    def _refcount(self, cluster):
        block, _ = self._refblock(cluster // self.per_block)
        return self._get_count(block, cluster % self.per_block) if block is not None else 0

    def _set_refcounts(self, first, count, value):
        """Sets neighbours in one refcount block."""
        block, off = self._refblock(first // self.per_block)
        i = first % self.per_block
        lo = hi = None
        for k in range(i, i + count):
            a, b = self._set_count(block, k, value)
            lo = a if lo is None else lo
            hi = b
        self.file.write(off + lo, block[lo:hi])

    def _new_refblock(self, index):
        """A block for a range without one: nothing there is in use yet, so
        the block takes the first cluster of its own range."""
        if index >= len(self.reftable):
            self._grow_reftable(index)
        if self.reftable[index] & OFFSET_MASK:
            return
        cluster = index * self.per_block
        self._check_unused(cluster, 1)
        block = bytearray(self.cluster)
        self._set_count(block, 0, 1)
        self.file.write(cluster << self.cluster_bits, block)
        self._link_refblock(index, cluster, block)
        self.file.write(self.rt_offset + index * 8, struct.pack(">Q", self.reftable[index]))

    def _check_unused(self, first, count):
        """Clusters without a refcount block count as free. If they hold data,
        the refcounts are wrong."""
        if not is_zero(self.file.read_padded(first << self.cluster_bits,
                                             count << self.cluster_bits)):
            raise self._refuse("wrong refcounts, nothing was written "
                               "(repair the image with 'qemu-img check -r all')")

    def _link_refblock(self, index, cluster, block):
        off = cluster << self.cluster_bits
        self.reftable[index] = off
        self._blocks.put(off, block, self.cluster)
        self._metadata.add(cluster)

    def _grow_reftable(self, index):
        """Moves the table to the first clusters that the old one cannot
        describe, together with the blocks that describe this place."""
        old_offset, old_clusters = self.rt_offset, self.rt_clusters
        first_block = len(self.reftable)
        start = first_block * self.per_block
        per_cluster = self.cluster // 8
        blocks = 1
        while True:
            entries = max(index + 1, first_block + blocks) * 3 // 2
            clusters = -(-entries // per_cluster)
            need = -(-(blocks + clusters) // self.per_block)
            if need <= blocks:
                break
            blocks = need
        if clusters * self.cluster > MAX_REFTABLE_BYTES:
            raise self._refuse("the refcount table cannot grow any further")
        self._check_unused(start, blocks + clusters)
        table = array.array("Q", self.reftable)
        table.extend([0] * (clusters * per_cluster - len(table)))
        self.reftable = table
        for b in range(blocks):
            block = bytearray(self.cluster)
            for i in range(min(self.per_block, blocks + clusters - b * self.per_block)):
                self._set_count(block, i, 1)
            self.file.write((start + b) << self.cluster_bits, block)
            self._link_refblock(first_block + b, start + b, block)
        self.rt_offset = (start + blocks) << self.cluster_bits
        self.rt_clusters = clusters
        self.file.write(self.rt_offset, _table_bytes(table))
        self._metadata.update(range(start + blocks, start + blocks + clusters))
        self.file.flush()
        self.file.write(48, struct.pack(">QI", self.rt_offset, clusters))
        for c in range(old_offset >> self.cluster_bits,
                       (old_offset >> self.cluster_bits) + old_clusters):
            self._metadata.discard(c)
            self._release(c)

    def _find_free(self, wanted):
        """(first, count): up to `wanted` free neighbours in one refcount
        block, reserved."""
        cluster = self._free_hint
        while True:
            index, i = divmod(cluster, self.per_block)
            block, _ = self._refblock(index)
            if block is None:
                self._new_refblock(index)
                continue
            count = self._get_count
            if self.refcount_bits == 16:        # the usual width: search fast
                i = self._next_free16(block, i)
            else:
                while i < self.per_block and count(block, i):
                    i += 1
            if i >= self.per_block:
                cluster = (index + 1) * self.per_block
                continue
            n = 1
            while n < wanted and i + n < self.per_block and not count(block, i + n):
                n += 1
            first = index * self.per_block + i
            if any(c in self._metadata for c in range(first, first + n)):
                raise self._refuse("wrong refcounts, nothing was written "
                                   "(repair the image with 'qemu-img check -r all')")
            self._set_refcounts(first, n, 1)
            self._free_hint = first + n
            return first, n

    def _next_free16(self, block, i):
        pos = i * 2
        while True:
            pos = block.find(b"\0\0", pos)
            if pos < 0:
                return self.per_block
            if pos % 2 == 0:
                return pos // 2
            pos += 1

    def _release(self, cluster):
        """One reference less."""
        n = self._refcount(cluster)
        if n == 0:
            raise self._bad("cluster %d is in use but has no refcount" % cluster)
        self._set_refcounts(cluster, 1, n - 1)
        if n == 1:
            self._free_hint = min(self._free_hint, cluster)
            self._tables.pop(cluster << self.cluster_bits)

    # ------------------------------------------------------------- writing
    def _new_table(self, l1_index, content, old):
        first, _ = self._find_free(1)
        off = first << self.cluster_bits
        self._metadata.add(first)
        self.file.write(off, _table_bytes(content))
        self._tables.put(off, content, self.cluster)
        self.l1[l1_index] = off | COPIED
        self.file.write(self.l1_offset + l1_index * 8, struct.pack(">Q", off | COPIED))
        if old:
            self._release(old >> self.cluster_bits)
        return content, off

    def _l2_for_writing(self, l1_index):
        old = self._cluster_offset(self.l1[l1_index], "an L2 table")
        if not old:
            return self._new_table(
                l1_index, array.array("Q", bytes(self.cluster)), 0)
        table = self._load_table(old)
        count = self._refcount(old >> self.cluster_bits)
        if count == 0:
            raise self._bad("an L2 table has no refcount")
        if count > 1:       # shared with a snapshot
            return self._new_table(l1_index, array.array("Q", table), old)
        return table, old

    def _check_data_cluster(self, host):
        cluster = host >> self.cluster_bits
        if cluster in self._metadata or host >= self.file.size:
            raise self._bad("a data cluster lies in the metadata or behind the end of the file")
        return cluster

    def _in_place(self, table, index, inner, run):
        """Host offset if this part can be overwritten where it is."""
        entry = table[index * self.entry_words]
        host = entry & OFFSET_MASK
        if entry & COMPRESSED or not host or (entry & ZERO and not self.extended):
            return None
        host = self._cluster_offset(entry, "a data cluster")
        if self.extended:
            first, last = inner // self.sub, (inner + run - 1) // self.sub
            mask = ((1 << (last - first + 1)) - 1) << first
            if table[index * 2 + 1] & mask != mask:
                return None
        count = self._refcount(self._check_data_cluster(host))
        if count == 0:
            raise self._bad("a data cluster has no refcount")
        return host + inner if count == 1 else None

    def _reads_zero(self, table, index):
        """True if the whole cluster is known to read as zeros."""
        entry = table[index * self.entry_words]
        if entry & COMPRESSED:
            return False
        if self.extended:
            bitmap = table[index * 2 + 1]
            return not bitmap & ALL_SUBCLUSTERS and (
                not self.backing or bitmap >> 32 == ALL_SUBCLUSTERS)
        if entry & ZERO and self.version >= 3:
            return True
        return not entry & OFFSET_MASK and not self.backing

    def _begin_change(self):
        if not self._autoclear_done:
            # we do not maintain what these bits vouch for (dirty bitmaps)
            self.file.write(88, bytes(8))
            self.autoclear = 0
            self._autoclear_done = True

    def _pwrite(self, off, data):
        self._begin_change()
        pos, n = 0, len(data)
        span = self.l2_entries * self.cluster
        while pos < n:
            l1_index, start = divmod(off + pos, span)
            run = min(n - pos, span - start)
            self._write_span(l1_index, start, data[pos : pos + run])
            pos += run

    def _write_span(self, l1_index, start, data):
        """A write below one L2 table; `start` is relative to its range."""
        n = len(data)
        if not self.backing and not self.l1[l1_index] & OFFSET_MASK and is_zero(data):
            return      # reads as zeros already
        table, table_off = self._l2_for_writing(l1_index)
        fresh = []              # (index, inner, position, length)
        pos = 0
        run_pos = run_len = run_host = 0
        while pos < n:
            index, inner = divmod(start + pos, self.cluster)
            length = min(n - pos, self.cluster - inner)
            host = self._in_place(table, index, inner, length)
            if host is None:
                part = data[pos : pos + length]
                if not (self._reads_zero(table, index) and is_zero(part)):
                    fresh.append((index, inner, pos, length))
            elif run_len and run_host + run_len == host and run_pos + run_len == pos:
                run_len += length
            else:
                if run_len:
                    self.file.write(run_host, data[run_pos : run_pos + run_len])
                run_pos, run_len, run_host = pos, length, host
            pos += length
        if run_len:
            self.file.write(run_host, data[run_pos : run_pos + run_len])
        at = 0
        while at < len(fresh):
            first, count = self._find_free(len(fresh) - at)
            self._write_new(l1_index, table, table_off, data, fresh[at : at + count], first)
            at += count

    def _write_new(self, l1_index, table, table_off, data, items, first):
        """Gives the clusters in `items` new places from `first` on."""
        words = self.entry_words
        buf = bytearray(len(items) * self.cluster)
        base = l1_index * self.l2_entries
        for k, (index, inner, pos, length) in enumerate(items):
            at = k * self.cluster
            if length < self.cluster:
                buf[at : at + self.cluster] = self._pread_cluster(base + index)
            buf[at + inner : at + inner + length] = data[pos : pos + length]
        self.file.write(first << self.cluster_bits, buf)
        old = []
        for k, (index, _, _, _) in enumerate(items):
            old.append(table[index * words])
            table[index * words] = (first + k) << self.cluster_bits | COPIED
            if self.extended:
                table[index * 2 + 1] = ALL_SUBCLUSTERS
        lo, hi = items[0][0] * words, (items[-1][0] + 1) * words
        self.file.write(table_off + lo * 8, _table_bytes(table[lo:hi]))
        for entry in old:
            self._release_entry(entry)

    def _pread_cluster(self, cluster):
        off = cluster << self.cluster_bits
        n = min(self.cluster, self.size - off)      # the last one can be partial
        return bytes(self._pread(off, n)) + bytes(self.cluster - n)

    def _release_entry(self, entry):
        if entry & COMPRESSED:
            off, length = self._packed_place(entry)
            self._unpacked.pop(entry)
            for c in range(off >> self.cluster_bits,
                           ((off + length - 1) >> self.cluster_bits) + 1):
                self._release(c)
        elif entry & OFFSET_MASK:
            self._release(self._check_data_cluster(entry & OFFSET_MASK))
