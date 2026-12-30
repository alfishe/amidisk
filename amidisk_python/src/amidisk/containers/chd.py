"""CHD version 5 (MAME) hard disk images, read-only.

A CHD is a list of hunks with a map. The map of a compressed image is itself
Huffman coded. Hunks use zlib, LZMA, FLAC, Huffman or zstd.
"""

import array
import lzma
import struct
import sys
import zlib

from . import zstd
from .base import BlockMappedBlkDev, Cache, HostFile

T_NONE, T_SELF, T_PARENT, T_RLE_SMALL, T_RLE_LARGE = 4, 5, 6, 7, 8
T_SELF_0, T_SELF_1 = 9, 10

MAX_UNITS = 1 << 28


class CHDError(ValueError):
    pass


def crc16_ccitt(data):
    crc = 0xFFFF
    for byte in data:
        crc = (crc << 8 & 0xFFFF) ^ _CRC[crc >> 8 ^ byte]
    return crc


def _crc_table():
    table = []
    for i in range(256):
        crc = i << 8
        for _ in range(8):
            crc = (crc << 1 ^ (0x1021 if crc & 0x8000 else 0)) & 0xFFFF
        table.append(crc)
    return table


_CRC = _crc_table()


class _Bits:
    """Bits from the most significant one on."""

    def __init__(self, data):
        self.data = bytes(data) + bytes(16)
        self.size = len(data) * 8
        self.pos = 0

    def peek(self, n):
        at = self.pos >> 3
        return (int.from_bytes(self.data[at : at + 8], "big")
                >> (64 - n - (self.pos & 7))) & ((1 << n) - 1)

    def get(self, n):
        value = self.peek(n)
        self.pos += n
        if self.pos > self.size:
            raise CHDError("data too short")
        return value


class _Huffman:
    """Canonical code in which the longest codes have the smallest values."""

    def __init__(self, lengths, max_bits):
        self.max_bits = max_bits
        table = self.table = [None] * (1 << max_bits)
        at = 0
        for n in range(max_bits, 0, -1):
            for symbol, length in enumerate(lengths):
                if length == n:
                    span = 1 << (max_bits - n)
                    if at % span or at + span > len(table):
                        raise CHDError("bad code table")
                    table[at : at + span] = [(symbol, n)] * span
                    at += span

    def decode(self, bits):
        hit = bits.peek(self.max_bits)
        hit = self.table[hit]
        if hit is None:
            raise CHDError("bad code")
        bits.pos += hit[1]
        if bits.pos > bits.size:
            raise CHDError("data too short")
        return hit[0]


def _map_code(bits):
    """Code lengths of the 16 map symbols, run-length coded."""
    lengths = []
    while len(lengths) < 16:
        n = bits.get(4)
        if n != 1:
            lengths.append(n)
            continue
        n = bits.get(4)
        lengths += [1] if n == 1 else [n] * (bits.get(4) + 3)
    if len(lengths) != 16 or max(lengths) > 8:
        raise CHDError("bad code table")
    return _Huffman(lengths, 8)


def _unpack_huffman(data, size):
    bits = _Bits(data)
    small = [bits.get(3)]
    start = bits.get(3) + 1
    count = 0
    for i in range(1, 24):
        if i < start or count == 7:
            small.append(0)
        else:
            count = bits.get(3)
            small.append(0 if count == 7 else count)
    small = _Huffman(small, 7)
    lengths = []
    last = 0
    while len(lengths) < 256:
        value = small.decode(bits)
        if value:
            last = value - 1
            lengths.append(last)
        else:
            run = bits.get(3) + 2
            if run == 9:
                run += bits.get(8)
            lengths += [last] * run
    lengths = lengths[:256]
    if max(lengths) > 16:
        raise CHDError("bad code table")
    decode = _Huffman(lengths, 16).decode
    return bytes(decode(bits) for _ in range(size))


# ------------------------------------------------------------- FLAC

def _signed(bits, n):
    value = bits.get(n) if n else 0
    return value - (1 << n) if n and value >> (n - 1) else value


def _unary(bits):
    n = 0
    while True:
        word = bits.peek(32)
        if word:
            zeros = 32 - word.bit_length()
            bits.pos += zeros + 1
            if bits.pos > bits.size:
                raise CHDError("data too short")
            return n + zeros
        n += 32
        bits.pos += 32
        if bits.pos > bits.size:
            raise CHDError("data too short")


_FIXED = ((), (1,), (2, -1), (3, -3, 1), (4, -6, 4, -1))


def _subframe(bits, block, depth):
    if bits.get(1):
        raise CHDError("FLAC subframe")
    kind = bits.get(6)
    wasted = _unary(bits) + 1 if bits.get(1) else 0
    depth -= wasted
    if depth < 1:
        raise CHDError("FLAC subframe")
    if kind == 0:
        out = [_signed(bits, depth)] * block
    elif kind == 1:
        out = [_signed(bits, depth) for _ in range(block)]
    elif 8 <= kind <= 12 or kind >= 32:
        order = kind - 8 if kind < 32 else kind - 31
        if order > block:
            raise CHDError("FLAC order")
        out = [_signed(bits, depth) for _ in range(order)]
        if kind < 32:
            coefficients, shift = _FIXED[order], 0
        else:
            precision = bits.get(4) + 1
            shift = _signed(bits, 5)
            if precision == 16 or shift < 0:
                raise CHDError("FLAC predictor")
            coefficients = [_signed(bits, precision) for _ in range(order)]
        for residual in _residual(bits, block, order):
            total = 0
            at = len(out)
            for c in coefficients:
                at -= 1
                total += c * out[at]
            out.append(residual + (total >> shift))
    else:
        raise CHDError("FLAC subframe type")
    return [v << wasted for v in out] if wasted else out


def _residual(bits, block, order):
    method = bits.get(2)
    if method > 1:
        raise CHDError("FLAC residual")
    width = 4 + method
    partitions = bits.get(4)
    each = block >> partitions
    if each << partitions != block or each < order:
        raise CHDError("FLAC partitions")
    for p in range(1 << partitions):
        rice = bits.get(width)
        count = each - (order if p == 0 else 0)
        if rice == (1 << width) - 1:
            n = bits.get(5)
            for _ in range(count):
                yield _signed(bits, n)
            continue
        for _ in range(count):
            value = _unary(bits) << rice
            if rice:
                value |= bits.get(rice)
            yield value >> 1 ^ -(value & 1)


def _flac_frame(bits):
    """One frame of 16-bit stereo: two lists of samples."""
    if bits.get(15) != 0x7FFC:
        raise CHDError("no FLAC frame")
    bits.get(1)
    size_code, rate_code = bits.get(4), bits.get(4)
    channels, depth_code = bits.get(4), bits.get(3)
    bits.get(1)
    first = bits.get(8)             # frame number, coded like UTF-8
    while first & 0x40 and first & 0x80:
        bits.get(8)
        first = first << 1 & 0xFF
    if size_code == 1:
        block = 192
    elif 2 <= size_code <= 5:
        block = 576 << (size_code - 2)
    elif size_code == 6:
        block = bits.get(8) + 1
    elif size_code == 7:
        block = bits.get(16) + 1
    elif size_code >= 8:
        block = 256 << (size_code - 8)
    else:
        raise CHDError("FLAC block size")
    if rate_code in (12, 13, 14):
        bits.get(8 if rate_code == 12 else 16)
    if depth_code not in (0, 4) or channels != 1 and not 8 <= channels <= 10:
        raise CHDError("FLAC format")
    bits.get(8)                     # header CRC
    a = _subframe(bits, block, 16 + (channels == 9))
    b = _subframe(bits, block, 16 + (channels in (8, 10)))
    bits.pos = (bits.pos + 7) & ~7
    bits.get(16)                    # frame CRC; the hunk has its own
    if channels == 8:               # left, side
        b = [x - y for x, y in zip(a, b)]
    elif channels == 9:             # side, right
        a = [x + y for x, y in zip(a, b)]
    elif channels == 10:            # middle, side
        mids = [m << 1 | s & 1 for m, s in zip(a, b)]
        a, b = ([m + s >> 1 for m, s in zip(mids, b)], [m - s >> 1 for m, s in zip(mids, b)])
    return a, b


def _unpack_flac(data, size):
    if data[:1] not in (b"L", b"B"):
        raise CHDError("FLAC byte order")
    bits = _Bits(data[1:])
    samples = array.array("H")
    while len(samples) * 2 < size:
        a, b = _flac_frame(bits)
        for x, y in zip(a, b):
            samples.append(x & 0xFFFF)
            samples.append(y & 0xFFFF)
    if (data[:1] == b"L") != (sys.byteorder == "little"):
        samples.byteswap()
    return samples.tobytes()[:size]


# ------------------------------------------------------------- codecs

def _unpack_zlib(data, size):
    return zlib.decompressobj(-15).decompress(data, size)


def _unpack_lzma(data, size):
    filters = [{"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2,
                "dict_size": max(size, 4096)}]
    return lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=filters).decompress(data, size)


_CODECS = {b"zlib": _unpack_zlib, b"lzma": _unpack_lzma, b"huff": _unpack_huffman,
           b"flac": _unpack_flac, b"zstd": zstd.decompress}


class CHDBlkDev(BlockMappedBlkDev):
    container = "chd"

    def __init__(self, path, read_only=True):
        super().__init__(path, read_only)
        if not read_only:
            raise self._refuse("CHD images can only be read")
        self.file = HostFile(path)
        try:
            self._open()
        except CHDError as ex:
            self.close()
            raise self._bad(str(ex)) from None
        except BaseException:
            self.close()
            raise

    def _open(self):
        if self.file.size < 16:
            raise self._bad("no header")
        length, version = struct.unpack(">II", self.file.read(8, 8))
        if version != 5:
            raise self._refuse("CHD version %d is not supported (convert it with chdman copy)"
                               % version)
        head = self.file.read(0, 124)
        size, map_at, meta_at, self.unit, unit_bytes = struct.unpack_from(">QQQII", head, 32)
        self.codecs = [head[i : i + 4] for i in range(16, 32, 4)]
        if (length != 124 or not 512 <= self.unit <= 16 << 20 or self.unit % 512
                or not unit_bytes or self.unit % unit_bytes or size >= 1 << 50):
            raise self._bad("header")
        if any(head[104:124]):
            raise self._refuse("CHD images with a parent are not supported")
        self._check_hard_disk(meta_at)
        used = [c for c in self.codecs if c != bytes(4)]
        for c in used:
            if c not in _CODECS:
                raise self._refuse("CHD codec %s is not supported" % c.decode("latin-1"))
        self._set_size(size)
        self.hunks = -(-size // self.unit)
        self._unpacked = Cache()
        self.packed = bool(used)
        if used:
            self._read_map(map_at)
        else:
            if map_at + self.hunks * 4 > self.file.size:
                raise self._bad("map behind the end of the file")
            self.offsets = array.array("I", self.file.read(map_at, self.hunks * 4))
            if sys.byteorder == "little":
                self.offsets.byteswap()

    def _check_hard_disk(self, at):
        for _ in range(64):
            if not at:
                break
            tag, word, at = struct.unpack(">4sIQ", self.file.read(at, 16))
            if tag == b"GDDD":
                return
        raise self._refuse("the CHD image is not a hard disk")

    def _read_map(self, at):
        length, first, crc = struct.unpack(">I6sH", self.file.read(at, 12))
        length_bits, self_bits, parent_bits, _ = self.file.read(at + 12, 4)
        if max(length_bits, self_bits, parent_bits) > 48:
            raise self._bad("map")
        # a run covers at most 273 hunks with three codes
        if self.hunks > max(length, 1) * 8 * 273:
            raise self._bad("map too short")
        bits = _Bits(self.file.read(at + 16, length))
        code = _map_code(bits)
        types = bytearray()
        last = 0
        while len(types) < self.hunks:
            kind = code.decode(bits)
            if kind == T_RLE_SMALL:
                run = 3 + code.decode(bits)
            elif kind == T_RLE_LARGE:
                run = 19 + (code.decode(bits) << 4)
                run += code.decode(bits)
            else:
                last = kind
                run = 1
            types += bytes([last]) * run
        del types[self.hunks :]
        offset = int.from_bytes(first, "big")
        offsets = array.array("Q")
        lengths = array.array("I")
        crcs = array.array("H")
        raw = bytearray()
        last_self = 0
        for hunk in range(self.hunks):
            kind = types[hunk]
            where, size, check = offset, 0, 0
            if kind <= T_NONE:
                size = bits.get(length_bits) if kind < T_NONE else self.unit
                check = bits.get(16)
                offset += size
            elif kind in (T_SELF, T_SELF_0, T_SELF_1):
                if kind == T_SELF:
                    last_self = bits.get(self_bits)
                elif kind == T_SELF_1:
                    last_self += 1
                kind, where = T_SELF, last_self
                if where >= hunk:
                    raise CHDError("hunk refers to a later one")
            else:
                raise CHDError("hunk type %d" % kind)
            types[hunk] = kind
            offsets.append(where)
            lengths.append(size)
            crcs.append(check)
            raw += struct.pack(">BBHHIH", kind, size >> 16 & 0xFF, size & 0xFFFF,
                               where >> 32 & 0xFFFF, where & 0xFFFFFFFF, check)
        if crc16_ccitt(raw) != crc:
            raise CHDError("map checksum")
        self.types, self.offsets, self.lengths, self.crcs = types, offsets, lengths, crcs

    def describe(self):
        names = [c.decode("latin-1") for c in self.codecs if c != bytes(4)]
        return "chd v5, %d byte hunks, %s" % (self.unit, "+".join(names) or "not compressed")

    def _map(self, index):
        if self.packed:
            return self.PACKED
        offset = self.offsets[index] * self.unit
        return offset if offset else None

    def _load(self, index):
        for _ in range(self.hunks):
            if self.types[index] != T_SELF:
                break
            index = self.offsets[index]     # always an earlier hunk
        data = self._unpacked.get(index)
        if data is not None:
            return data
        kind = self.types[index]
        data = self.file.read(self.offsets[index], self.lengths[index])
        if kind != T_NONE:
            codec = _CODECS.get(self.codecs[kind])
            if codec is None:
                raise self._bad("hunk %d has no codec" % index)
            try:
                data = codec(data, self.unit)
            except (CHDError, zstd.ZstdError, zlib.error, lzma.LZMAError, EOFError) as ex:
                raise self._bad("hunk %d: %s" % (index, ex)) from None
        if len(data) != self.unit or crc16_ccitt(data) != self.crcs[index]:
            raise self._bad("hunk %d: wrong checksum" % index)
        self._unpacked.put(index, data, self.unit)
        return data
