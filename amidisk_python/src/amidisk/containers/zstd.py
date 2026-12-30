"""Zstandard decoder (RFC 8878).

Python 3.14 has one in its standard library, which is used when present;
older versions get the decoder below. It is slow (about 1 MB/s) but complete
apart from dictionaries. Written from the RFC.
"""

import struct

MAGIC = 0xFD2FB528
MAX_BLOCK = 128 << 10
MAX_WINDOW = 1 << 31


class ZstdError(ValueError):
    pass


def _bad(what="corrupt data"):
    return ZstdError("damaged zstd data: %s" % what)


# ------------------------------------------------------------- bit streams

class _Reverse:
    """Bit stream that is read from its end. Zero bits lie before its start."""

    PAD = 8

    def __init__(self, data):
        if not data or not data[-1]:
            raise _bad("no end mark in a bit stream")
        self.buf = bytes(self.PAD) + bytes(data) + bytes(8)
        self.start = self.PAD * 8
        self.pos = self.start + (len(data) - 1) * 8 + data[-1].bit_length() - 1

    def bits(self, n):
        self.pos = pos = self.pos - n
        if pos < 0:
            raise _bad("bit stream too short")
        at = pos >> 3
        return (int.from_bytes(self.buf[at : at + 8], "little") >> (pos & 7)) & ((1 << n) - 1)


# ------------------------------------------------------------- FSE

def _read_counts(data, pos, max_log, max_symbols):
    """Table description -> (accuracy log, counts, next position)."""
    chunk = bytes(data[pos : pos + 512])
    if not chunk:
        raise _bad("table description")
    value = int.from_bytes(chunk, "little")
    log = (value & 15) + 5
    if log > max_log:
        raise _bad("accuracy log")
    at = 4
    remaining = 1 << log
    counts = []
    while remaining > 0:
        if len(counts) >= max_symbols:
            raise _bad("too many symbols")
        width = (remaining + 1).bit_length()
        raw = (value >> at) & ((1 << width) - 1)
        low = (1 << (width - 1)) - 1
        threshold = (1 << width) - 1 - (remaining + 1)
        if (raw & low) < threshold:
            raw &= low
            at += width - 1
        else:
            at += width
            if raw > low:
                raw -= threshold
        count = raw - 1
        remaining -= abs(count)
        counts.append(count)
        if count == 0:
            while True:
                repeat = (value >> at) & 3
                at += 2
                counts += [0] * repeat
                if repeat != 3:
                    break
    used = (at + 7) // 8
    if remaining or len(counts) > max_symbols or used > len(chunk):
        raise _bad("table description")
    return log, counts, pos + used


def _fse_table(log, counts):
    """List of (symbol, bits, base) for every state."""
    size = 1 << log
    symbols = [0] * size
    nxt = list(counts)
    high = size
    for s, c in enumerate(counts):
        if c == -1:
            high -= 1
            symbols[high] = s
            nxt[s] = 1
    step = (size >> 1) + (size >> 3) + 3
    pos = 0
    for s, c in enumerate(counts):
        for _ in range(c):
            symbols[pos] = s
            pos = (pos + step) & (size - 1)
            while pos >= high:
                pos = (pos + step) & (size - 1)
    if pos:
        raise _bad("symbol spread")
    table = []
    for s in symbols:
        n = nxt[s]
        nxt[s] += 1
        bits = log + 1 - n.bit_length()
        table.append((s, bits, (n << bits) - size))
    return table


# ------------------------------------------------------------- Huffman

def _huffman_table(weights):
    """(table of (symbol, bits), max bits) from the explicit weights."""
    total = sum((1 << w) >> 1 for w in weights)
    if not total:
        raise _bad("Huffman weights")
    max_bits = total.bit_length()
    left = (1 << max_bits) - total
    if left & (left - 1) or max_bits > 11:
        raise _bad("Huffman weights")
    weights = weights + [left.bit_length()]
    table = []
    for w in range(1, max_bits + 1):
        for s, weight in enumerate(weights):
            if weight == w:
                table += [(s, max_bits + 1 - w)] * (1 << (w - 1))
    if len(table) != 1 << max_bits:
        raise _bad("Huffman weights")
    return table, max_bits


def _read_huffman(data, pos):
    if pos >= len(data):
        raise _bad("Huffman table")
    head = data[pos]
    pos += 1
    if head >= 128:
        n = head - 127
        raw = data[pos : pos + (n + 1) // 2]
        if len(raw) != (n + 1) // 2:
            raise _bad("Huffman table")
        weights = [(raw[i >> 1] >> (0 if i & 1 else 4)) & 15 for i in range(n)]
        return _huffman_table(weights) + (pos + len(raw),)
    part = data[pos : pos + head]
    if len(part) != head:
        raise _bad("Huffman table")
    log, counts, at = _read_counts(part, 0, 6, 256)
    table = _fse_table(log, counts)
    bits = _Reverse(part[at:])
    a = bits.bits(log)
    b = bits.bits(log)
    weights = []
    while True:  # two interleaved states until the stream runs dry
        s, n, base = table[a]
        weights.append(s)
        if bits.pos - n < bits.start:
            weights.append(table[b][0])
            break
        a = base + bits.bits(n)
        a, b = b, a
        if len(weights) > 254:
            raise _bad("Huffman weights")
    if len(weights) > 255 or max(weights) > 11:
        raise _bad("Huffman weights")
    return _huffman_table(weights) + (pos + head,)


def _huffman_stream(data, count, table, max_bits, out):
    stream = _Reverse(data)
    buf = stream.buf
    pos = stream.pos
    mask = (1 << max_bits) - 1
    per_load = 56 // max_bits
    append = out.append
    from_bytes = int.from_bytes
    while count:
        # 56 valid bits below `pos`; the padding supplies zeros at the start
        at = (pos - 56) >> 3
        if at < 0:
            raise _bad("Huffman stream too short")
        word = from_bytes(buf[at : at + 8], "little")
        have = pos - (at << 3)
        n = per_load if per_load < count else count
        count -= n
        for _ in range(n):
            s, used = table[(word >> (have - max_bits)) & mask]
            append(s)
            have -= used
        pos = (at << 3) + have
    if pos != stream.start:
        raise _bad("Huffman stream length")


# ------------------------------------------------------------- sequences

_LL_BASE = list(range(16)) + [16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024,
                              2048, 4096, 8192, 16384, 32768, 65536]
_LL_BITS = [0] * 16 + [1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
_ML_BASE = list(range(3, 35)) + [35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515,
                                 1027, 2051, 4099, 8195, 16387, 32771, 65539]
_ML_BITS = [0] * 32 + [1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
_LL_DEFAULT = (6, [4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3,
                   2, 1, 1, 1, 1, 1, -1, -1, -1, -1])
_OF_DEFAULT = (5, [1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                   -1, -1, -1, -1, -1])
_ML_DEFAULT = (6, [1, 4, 3, 2, 2, 2, 2, 2, 2] + [1] * 37 + [-1] * 7)

# (default, largest accuracy log, number of codes)
_KINDS = ((_LL_DEFAULT, 9, 36), (_OF_DEFAULT, 8, 32), (_ML_DEFAULT, 9, 53))


class _Frame:
    """Tables that later blocks of a frame may reuse."""

    def __init__(self):
        self.huffman = None
        self.tables = [None, None, None]    # (log, table) for LL, OF, ML
        self.reps = [1, 4, 8]

    def literals(self, data):
        if not data:
            raise _bad("empty block")
        kind = data[0] & 3
        form = (data[0] >> 2) & 3
        if kind < 2:                        # raw, RLE
            head = (1, 2, 1, 3)[form]
            size = int.from_bytes(data[:head], "little") >> (3 if form in (0, 2) else 4)
            if size > MAX_BLOCK:
                raise _bad("literals size")
            if kind == 0:
                raw = data[head : head + size]
                used = head + size
            else:
                raw = data[head : head + 1] * size
                used = head + 1
            if len(raw) != size or used > len(data):
                raise _bad("literals")
            return raw, used
        head, width = ((3, 10), (3, 10), (4, 14), (5, 18))[form]
        value = int.from_bytes(data[:head], "little") >> 4
        size = value & ((1 << width) - 1)
        packed = value >> width
        end = head + packed
        if end > len(data) or size > MAX_BLOCK:
            raise _bad("literals")
        pos = head
        if kind == 2:
            table, max_bits, pos = _read_huffman(data[:end], pos)
            self.huffman = (table, max_bits)
        elif self.huffman is None:
            raise _bad("no Huffman table to repeat")
        table, max_bits = self.huffman
        out = bytearray()
        if form == 0:
            _huffman_stream(data[pos:end], size, table, max_bits, out)
            return out, end
        if end - pos < 6:
            raise _bad("literals")
        sizes = struct.unpack_from("<3H", data, pos)
        pos += 6
        each = (size + 3) // 4
        if 3 * each > size:
            raise _bad("literals size")
        for n in sizes:
            if pos + n > end:
                raise _bad("literals")
            _huffman_stream(data[pos : pos + n], each, table, max_bits, out)
            pos += n
        _huffman_stream(data[pos:end], size - 3 * each, table, max_bits, out)
        return out, end

    def block(self, data, out, frame_start, limit):
        literals, pos = self.literals(data)
        if pos >= len(data):
            raise _bad("sequences")
        count = data[pos]
        pos += 1
        if count >= 128:
            if count < 255:
                count = ((count - 128) << 8) + data[pos]
                pos += 1
            else:
                count = data[pos] + (data[pos + 1] << 8) + 0x7F00
                pos += 2
        if count == 0:
            if pos != len(data):
                raise _bad("sequences")
            out += literals
            return
        modes = data[pos]
        pos += 1
        if modes & 3:
            raise _bad("reserved bits")
        for i in range(3):
            mode = (modes >> (6 - 2 * i)) & 3
            default, max_log, codes = _KINDS[i]
            if mode == 0:
                self.tables[i] = (default[0], _fse_table(*default))
            elif mode == 1:
                if data[pos] >= codes:
                    raise _bad("sequence code")
                self.tables[i] = (0, [(data[pos], 0, 0)])
                pos += 1
            elif mode == 2:
                log, counts, pos = _read_counts(data, pos, max_log, codes)
                self.tables[i] = (log, _fse_table(log, counts))
            elif self.tables[i] is None:
                raise _bad("no table to repeat")
        (ll_log, ll_table), (of_log, of_table), (ml_log, ml_table) = self.tables
        stream = _Reverse(data[pos:])
        bits = stream.bits
        ll_state = bits(ll_log)
        of_state = bits(of_log)
        ml_state = bits(ml_log)
        reps = self.reps
        lit = 0
        for left in range(count - 1, -1, -1):
            ll_code, ll_n, ll_base = ll_table[ll_state]
            of_code, of_n, of_base = of_table[of_state]
            ml_code, ml_n, ml_base = ml_table[ml_state]
            offset = (1 << of_code) + bits(of_code)
            length = _ML_BASE[ml_code] + bits(_ML_BITS[ml_code])
            run = _LL_BASE[ll_code] + bits(_LL_BITS[ll_code])
            if left:
                ll_state = ll_base + bits(ll_n)
                ml_state = ml_base + bits(ml_n)
                of_state = of_base + bits(of_n)
            if stream.pos < stream.start:
                raise _bad("sequences too short")
            if offset > 3:
                offset -= 3
                reps[2] = reps[1]
                reps[1] = reps[0]
                reps[0] = offset
            else:
                which = offset - 1 + (run == 0)
                if which:
                    offset = reps[which] if which < 3 else reps[0] - 1
                    if which > 1:
                        reps[2] = reps[1]
                    reps[1] = reps[0]
                    reps[0] = offset
                else:
                    offset = reps[0]
            if lit + run > len(literals):
                raise _bad("literals used up")
            out += literals[lit : lit + run]
            lit += run
            start = len(out) - offset
            if offset < 1 or start < frame_start:
                raise _bad("offset")
            if len(out) + length > limit:
                raise _bad("block too large")
            if offset >= length:
                out += out[start : start + length]
            else:
                part = bytes(out[start:])
                out += (part * (length // offset + 1))[:length]
        if stream.pos != stream.start:
            raise _bad("sequences length")
        out += literals[lit:]


# ------------------------------------------------------------- checksum

_M = (1 << 64) - 1
_P1, _P2, _P3, _P4, _P5 = (0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9,
                           0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5)


def _rotl(x, n):
    return ((x << n) | (x >> (64 - n))) & _M


def _round(acc, lane):
    return _rotl((acc + lane * _P2) & _M, 31) * _P1 & _M


def xxh64(data):
    n = len(data)
    pos = 0
    if n >= 32:
        v = [(_P1 + _P2) & _M, _P2, 0, -_P1 & _M]
        whole = n - n % 32
        for lanes in struct.iter_unpack("<4Q", data[:whole]):
            v = [_round(v[i], lanes[i]) for i in range(4)]
        pos = whole
        h = (_rotl(v[0], 1) + _rotl(v[1], 7) + _rotl(v[2], 12) + _rotl(v[3], 18)) & _M
        for x in v:
            h = ((h ^ _round(0, x)) * _P1 + _P4) & _M
    else:
        h = _P5
    h = (h + n) & _M
    while pos + 8 <= n:
        h = (_rotl(h ^ _round(0, struct.unpack_from("<Q", data, pos)[0]), 27) * _P1 + _P4) & _M
        pos += 8
    if pos + 4 <= n:
        h = (_rotl(h ^ (struct.unpack_from("<I", data, pos)[0] * _P1 & _M), 23) * _P2 + _P3) & _M
        pos += 4
    while pos < n:
        h = _rotl(h ^ (data[pos] * _P5 & _M), 11) * _P1 & _M
        pos += 1
    h = (h ^ (h >> 33)) * _P2 & _M
    h = (h ^ (h >> 29)) * _P3 & _M
    return h ^ (h >> 32)


# ------------------------------------------------------------- frames

def _frame(data, pos, out, limit):
    """Decodes the frame at `pos` into `out`; returns the position after it."""
    desc = data[pos]
    pos += 1
    single = desc & 0x20
    if desc & 8:
        raise _bad("reserved bit")
    window = 0
    if not single:
        exponent, mantissa = data[pos] >> 3, data[pos] & 7
        pos += 1
        window = (1 << (10 + exponent)) + ((1 << (10 + exponent)) >> 3) * mantissa
        if window > MAX_WINDOW:
            raise _bad("window size")
    dict_len = (0, 1, 2, 4)[desc & 3]
    if int.from_bytes(data[pos : pos + dict_len], "little"):
        raise ZstdError("zstd data needs a dictionary")
    pos += dict_len
    size_len = (1 if single else 0, 2, 4, 8)[desc >> 6]
    declared = None
    if size_len:
        declared = int.from_bytes(data[pos : pos + size_len], "little")
        if size_len == 2:
            declared += 256
        pos += size_len
    start = len(out)
    if declared is not None and start + declared > limit:
        raise _bad("more data than expected")
    state = _Frame()
    last = False
    while not last:
        if pos + 3 > len(data):
            raise _bad("truncated")
        head = int.from_bytes(data[pos : pos + 3], "little")
        pos += 3
        last = head & 1
        kind = (head >> 1) & 3
        size = head >> 3
        if kind == 3 or size > MAX_BLOCK:
            raise _bad("block type or size")
        stop = min(limit, len(out) + MAX_BLOCK)
        if kind == 1:
            out += data[pos : pos + 1] * size
            pos += 1
        else:
            part = data[pos : pos + size]
            if len(part) != size:
                raise _bad("truncated")
            pos += size
            if kind == 0:
                out += part
            else:
                state.block(part, out, start, stop)
        if len(out) > stop:
            raise _bad("more data than expected")
    if declared is not None and len(out) - start != declared:
        raise _bad("content size")
    if desc & 4:
        if pos + 4 > len(data):
            raise _bad("truncated")
        if xxh64(bytes(out[start:])) & 0xFFFFFFFF != int.from_bytes(data[pos : pos + 4], "little"):
            raise _bad("checksum")
        pos += 4
    return pos


def decompress_own(data, size):
    """The first `size` bytes of output. What follows in `data` is ignored."""
    data = bytes(data)
    out = bytearray()
    pos = 0
    try:
        while len(out) < size:
            if pos + 5 > len(data):
                raise _bad("truncated")
            magic = int.from_bytes(data[pos : pos + 4], "little")
            pos += 4
            if magic == MAGIC:
                pos = _frame(data, pos, out, size)
            elif magic & 0xFFFFFFF0 == 0x184D2A50:      # skippable frame
                pos += 4 + int.from_bytes(data[pos : pos + 4], "little")
            else:
                raise _bad("no frame")
    except (IndexError, struct.error):
        raise _bad("truncated") from None
    return bytes(out)


def decompress_std(data, size):
    out = b""
    try:
        while len(out) < size:
            decoder = _std.ZstdDecompressor()
            part = decoder.decompress(data, max_length=size - len(out) + 1)
            data = decoder.unused_data
            if len(out) + len(part) > size:
                raise _bad("more data than expected")
            if not decoder.eof:
                raise _bad("truncated")
            out += part
    except (_std.ZstdError, EOFError) as ex:
        raise ZstdError("damaged zstd data: %s" % ex) from None
    return out


try:
    from compression import zstd as _std        # Python 3.14
    decompress = decompress_std
except ImportError:
    _std = None
    decompress = decompress_own
