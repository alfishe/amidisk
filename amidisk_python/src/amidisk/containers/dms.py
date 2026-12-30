"""DMS (Disk Masher System) floppy archives: decoder for all its packing
modes. Every track carries a CRC of the packed and a checksum of the unpacked
data; both are verified."""

import struct


TRACKS = 80         # cylinders of a floppy disk; both sides are one DMS track


class DMSError(ValueError):
    pass


def _crc_table():
    table = []
    for i in range(256):
        for _ in range(8):
            i = i >> 1 ^ (0xA001 if i & 1 else 0)
        table.append(i)
    return table


_CRC = _crc_table()

# upper six bits of a match position: code and length by the next byte
_D_CODE = bytes(
    [0] * 32 + [1] * 16 + [2] * 16 + [3] * 16
    + [v for v in range(4, 12) for _ in range(8)]
    + [v for v in range(12, 24) for _ in range(4)]
    + [v for v in range(24, 48) for _ in range(2)]
    + list(range(48, 64)))
_D_LEN = bytes([3] * 32 + [4] * 48 + [5] * 64 + [6] * 48 + [7] * 48 + [8] * 16)


def crc16(data):
    crc = 0
    for byte in data:
        crc = crc >> 8 ^ _CRC[(crc ^ byte) & 255]
    return crc


class _Bits:
    """Bits from the most significant one on; zeros follow the end."""

    def __init__(self, data):
        self.data = data + bytes(8)
        self.end = len(self.data) * 8 - 32
        self.pos = 0

    def peek(self, n):
        pos = self.pos
        if pos > self.end:
            raise DMSError("damaged DMS image: packed data too short")
        at = pos >> 3
        return int.from_bytes(self.data[at : at + 4], "big") >> (32 - n - (pos & 7)) & (1 << n) - 1

    def get(self, n):
        value = self.peek(n)
        self.pos += n
        return value


def _unpack_rle(data, size):
    out = bytearray()
    pos = 0
    while len(out) < size:
        byte = data[pos]
        pos += 1
        if byte != 0x90:
            out.append(byte)
            continue
        count = data[pos]
        pos += 1
        if count == 0:
            out.append(byte)
            continue
        byte = data[pos]
        pos += 1
        if count == 0xFF:
            count = data[pos] << 8 | data[pos + 1]
            pos += 2
        out += bytes([byte]) * count
    return out[:size] if len(out) == size else _too_long()


def _too_long():
    raise DMSError("damaged DMS image: a run leaves the track")


class _Window:
    """The history that matches refer to; it lives on from track to track."""

    def __init__(self, size, start):
        self.text = bytearray(size)
        self.mask = size - 1
        self.loc = start

    def put(self, byte, out):
        self.text[self.loc & self.mask] = byte
        self.loc += 1
        out.append(byte)

    def copy(self, distance, count, out):
        text, mask, loc = self.text, self.mask, self.loc
        src = loc - distance - 1
        for i in range(count):
            byte = text[src + i & mask]
            text[loc + i & mask] = byte
            out.append(byte)
        self.loc = loc + count


class _Deep:
    """Adaptive Huffman coding (LZHUF) with a 16 KB window."""

    N_CHAR = 256 - 2 + 60
    T = N_CHAR * 2 - 1
    ROOT = T - 1
    MAX_FREQ = 0x8000

    def __init__(self):
        n, t = self.N_CHAR, self.T
        self.window = _Window(0x4000, 0x3FC4)
        self.freq = [1] * n + [0] * (t - n) + [0xFFFF]
        self.son = [i + t for i in range(n)] + [0] * (t - n)
        self.parent = [0] * (t + n)
        for i in range(n):
            self.parent[i + t] = i
        i, j = 0, n
        while j <= self.ROOT:
            self.freq[j] = self.freq[i] + self.freq[i + 1]
            self.son[j] = i
            self.parent[i] = self.parent[i + 1] = j
            i += 2
            j += 1
        self.parent[self.ROOT] = 0

    def _rebuild(self):
        n, t, freq, son = self.N_CHAR, self.T, self.freq, self.son
        j = 0
        for i in range(t):
            if son[i] >= t:
                freq[j] = (freq[i] + 1) // 2
                son[j] = son[i]
                j += 1
        i, j = 0, n
        while j < t:
            f = freq[j] = freq[i] + freq[i + 1]
            k = j - 1
            while f < freq[k]:
                k -= 1
            k += 1
            freq[k + 1 : j + 1] = freq[k:j]
            freq[k] = f
            son[k + 1 : j + 1] = son[k:j]
            son[k] = i
            i += 2
            j += 1
        for i in range(t):
            k = son[i]
            self.parent[k] = i
            if k < t:
                self.parent[k + 1] = i

    def _update(self, c):
        freq, son, parent = self.freq, self.son, self.parent
        if freq[self.ROOT] == self.MAX_FREQ:
            self._rebuild()
        c = parent[c + self.T]
        while True:
            freq[c] += 1
            k = freq[c]
            other = c + 1
            if k > freq[other]:
                while k > freq[other + 1]:
                    other += 1
                freq[c] = freq[other]
                freq[other] = k
                i, j = son[c], son[other]
                parent[i] = other
                if i < self.T:
                    parent[i + 1] = other
                son[other] = i
                parent[j] = c
                if j < self.T:
                    parent[j + 1] = c
                son[c] = j
                c = other
            c = parent[c]
            if c == 0:
                return

    def unpack(self, data, size):
        bits = _Bits(data)
        out = bytearray()
        window = self.window
        while len(out) < size:
            c = self.son[self.ROOT]
            while c < self.T:
                c = self.son[c + bits.get(1)]
            c -= self.T
            self._update(c)
            if c < 256:
                window.put(c, out)
            else:
                i = bits.get(8)
                high = _D_CODE[i] << 8
                n = _D_LEN[i]
                window.copy(high | (i << n | bits.get(n)) & 0xFF, c - 253, out)
        window.loc += 60
        return out


class _Codes:
    """Decoder of a complete canonical prefix code: a table for the first
    FAST bits, a dictionary for longer codes."""

    FAST = 10

    def __init__(self, lengths, max_bits):
        fast = self.fast = [None] * (1 << self.FAST)
        long = self.long = {}
        code = 0
        for n in range(1, max_bits + 1):
            for symbol, length in enumerate(lengths):
                if length != n:
                    continue
                if n <= self.FAST:
                    shift = self.FAST - n
                    if code + 1 << shift > len(fast):
                        raise DMSError("damaged DMS image: bad code table")
                    fast[code << shift : code + 1 << shift] = [(symbol, n)] * (1 << shift)
                else:
                    long[n, code] = symbol
                code += 1
            code <<= 1
        if code != 2 << max_bits:
            raise DMSError("damaged DMS image: bad code table")
        self.max_bits = max_bits

    def decode(self, bits):
        hit = self.fast[bits.peek(self.FAST)]
        if hit:
            bits.pos += hit[1]
            return hit[0]
        code = bits.get(self.FAST)
        for n in range(self.FAST + 1, self.max_bits + 1):
            code = code << 1 | bits.get(1)
            symbol = self.long.get((n, code))
            if symbol is not None:
                return symbol
        raise DMSError("damaged DMS image: bad code")


class _OneCode:
    """A code with a single symbol takes no bits."""

    def __init__(self, symbol):
        self.symbol = symbol

    def decode(self, bits):
        return self.symbol


class _Heavy:
    """LZ77 with static Huffman codes, 4 or 8 KB window."""

    def __init__(self):
        self.window = _Window(0x2000, 0)
        self.last = 0
        self.chars = self.places = None

    @staticmethod
    def _read_codes(bits, count_bits, length_bits, max_bits):
        n = bits.get(count_bits)
        if n == 0:
            return _OneCode(bits.get(count_bits))
        return _Codes([bits.get(length_bits) for _ in range(n)], max_bits)

    def unpack(self, data, size, flags, big):
        bits = _Bits(data)
        self.window.mask = 0x1FFF if big else 0x0FFF
        no_offset = 14 if big else 13       # "the same distance as before"
        if flags & 2:
            self.chars = self._read_codes(bits, 9, 5, 31)
            self.places = self._read_codes(bits, 5, 4, 15)
        if self.chars is None:
            raise DMSError("damaged DMS image: no code table")
        out = bytearray()
        next_char, next_place = self.chars.decode, self.places.decode
        while len(out) < size:
            c = next_char(bits)
            if c < 256:
                self.window.put(c, out)
                continue
            place = next_place(bits)
            if place != no_offset:
                self.last = (bits.get(place - 1) | 1 << (place - 1)) if place else 0
            self.window.copy(self.last, c - 253, out)
        return out


class _Decoders:
    def __init__(self):
        self.reset()

    def reset(self):
        self.quick = _Window(0x100, 251)
        self.medium = _Window(0x4000, 0x3FBE)
        self.deep = None        # costly to set up: made on demand
        self.heavy = _Heavy()

    def _quick(self, data, size):
        bits, out, window = _Bits(data), bytearray(), self.quick
        while len(out) < size:
            if bits.get(1):
                window.put(bits.get(8), out)
            else:
                count = bits.get(2) + 2
                window.copy(bits.get(8), count, out)
        window.loc += 5
        return out

    def _medium(self, data, size):
        bits, out, window = _Bits(data), bytearray(), self.medium
        while len(out) < size:
            if bits.get(1):
                window.put(bits.get(8), out)
                continue
            c = bits.get(8)
            count = _D_CODE[c] + 3
            n = _D_LEN[c]
            c = (c << n | bits.get(n)) & 0xFF
            n = _D_LEN[c]
            window.copy(_D_CODE[c] << 8 | (c << n | bits.get(n)) & 0xFF, count, out)
        window.loc += 66
        return out

    def unpack(self, mode, flags, data, middle, size):
        """`middle` is the size between the two packing steps."""
        if mode == 0:
            return data[:size]
        if mode == 1:
            return _unpack_rle(data, size)
        if mode == 2:
            out = self._quick(data, middle)
        elif mode == 3:
            out = self._medium(data, middle)
        elif mode == 4:
            self.deep = self.deep or _Deep()
            out = self.deep.unpack(data, middle)
        elif mode in (5, 6):
            out = self.heavy.unpack(data, middle, flags, mode == 6)
            if not flags & 4:
                return out
        else:
            raise DMSError("unknown DMS packing mode %d" % mode)
        return _unpack_rle(bytes(out[:middle]), size)


def unpack(data):
    """Yields the content of the disk track by track."""
    if len(data) < 56 or data[:4] != b"DMS!":
        raise DMSError("damaged DMS image: no header")
    if crc16(data[4:54]) != struct.unpack_from(">H", data, 54)[0]:
        raise DMSError("damaged DMS image: header checksum")
    info = struct.unpack_from(">I", data, 8)[0]
    kind = struct.unpack_from(">H", data, 50)[0]
    if info & 2:
        raise DMSError("encrypted DMS images are not supported")
    if kind == 7:
        raise DMSError("the DMS file holds FMS files, not a disk")
    decoders = _Decoders()
    pos = 56
    expected = 0
    if struct.unpack_from(">H", data, 16)[0] != 0:
        raise DMSError("the DMS image does not start with the first track of the disk")
    while expected < TRACKS and pos + 20 <= len(data) and data[pos : pos + 2] == b"TR":
        head = data[pos : pos + 20]
        number, _, packed, middle, size = struct.unpack_from(">HHHHH", head, 2)
        flags, mode, checksum, data_crc, head_crc = struct.unpack_from(">BBHHH", head, 12)
        if crc16(head[:18]) != head_crc:
            raise DMSError("damaged DMS image: track header checksum")
        body = data[pos + 20 : pos + 20 + packed]
        pos += 20 + packed
        if len(body) != packed or crc16(body) != data_crc:
            raise DMSError("damaged DMS image: checksum of track %d" % number)
        if number >= TRACKS:
            continue            # banner and FILE_ID.DIZ, not part of the disk
        if number != expected:
            if number == 0 and size <= 2048:
                continue
            raise DMSError("the DMS image lacks track %d" % expected)
        try:
            out = decoders.unpack(mode, flags, body, middle, size)
        except IndexError:
            raise DMSError("damaged DMS image: track %d" % number) from None
        if len(out) != size or sum(out) & 0xFFFF != checksum:
            raise DMSError("damaged DMS image: content of track %d" % number)
        if not flags & 1:
            decoders.reset()
        expected += 1
        yield bytes(out)
    if expected < TRACKS:
        raise DMSError("the DMS image holds only %d of %d tracks" % (expected, TRACKS))
