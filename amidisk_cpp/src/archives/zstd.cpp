// Written from RFC 8878; the counterpart of containers/zstd.py.
#include "zstd.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string>

namespace amidisk {
namespace {

constexpr size_t kMaxBlock = 128u << 10;

[[noreturn]] void bad(const char* what) {
    throw std::runtime_error(std::string("damaged zstd data: ") + what);
}

uint64_t load_le(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

uint64_t load64(const uint8_t* p) {
    if constexpr (std::endian::native == std::endian::little) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    } else {
        return load_le(p, 8);
    }
}

int bit_length(uint64_t v) { return 64 - std::countl_zero(v); }

struct Reader {
    std::span<const uint8_t> in;
    size_t pos = 0;

    size_t left() const { return in.size() - pos; }
    uint64_t le(size_t n) {
        const auto part = take(n);
        return load_le(part.data(), n);
    }
    std::span<const uint8_t> take(size_t n) {
        if (n > left()) bad("truncated");
        pos += n;
        return in.subspan(pos - n, n);
    }
};

// Bit stream that is read from its end. Zero bits lie before its start.
class Reverse {
public:
    explicit Reverse(std::span<const uint8_t> in) {
        if (in.empty() || in.back() == 0) bad("no end mark in a bit stream");
        buf_.resize(kPad + in.size() + 8);
        std::memcpy(buf_.data() + kPad, in.data(), in.size());
        pos_ = int64_t(kPad + in.size() - 1) * 8 + bit_length(in.back()) - 1;
    }
    // Bits left; negative after reading zeros before the start.
    int64_t left() const { return pos_ - int64_t(kPad) * 8; }
    uint32_t peek(int n) const {     // n <= 32
        const int64_t at = pos_ - n;
        if (at < 0) bad("bit stream too short");
        return uint32_t(load64(buf_.data() + (at >> 3)) >> (at & 7) & ((uint64_t(1) << n) - 1));
    }
    void skip(int n) { pos_ -= n; }
    uint32_t bits(int n) {
        const uint32_t v = peek(n);
        pos_ -= n;
        return v;
    }

private:
    static constexpr size_t kPad = 8;
    std::vector<uint8_t> buf_;
    int64_t pos_;
};

// ------------------------------------------------------------- FSE

struct FseTable {
    struct State {
        uint8_t symbol = 0, bits = 0;
        uint16_t base = 0;
    };
    int log = -1;       // -1: not set
    std::array<State, 512> states{};

    void build(int accuracy, std::span<const int16_t> counts) {
        log = accuracy;
        const uint32_t size = 1u << log;
        std::array<uint16_t, 256> next{};
        uint32_t high = size;
        for (size_t s = 0; s < counts.size(); ++s) {
            if (counts[s] == -1) {
                if (high == 0) bad("symbol spread");
                states[--high].symbol = uint8_t(s);
                next[s] = 1;
            } else {
                next[s] = uint16_t(counts[s]);
            }
        }
        const uint32_t step = (size >> 1) + (size >> 3) + 3;
        uint32_t pos = 0;
        for (size_t s = 0; s < counts.size(); ++s)
            for (int i = 0; i < counts[s]; ++i) {
                states[pos].symbol = uint8_t(s);
                do pos = (pos + step) & (size - 1);
                while (pos >= high && high != 0);
            }
        if (pos != 0) bad("symbol spread");
        for (uint32_t i = 0; i < size; ++i) {
            const uint32_t n = next[states[i].symbol]++;
            states[i].bits = uint8_t(log + 1 - bit_length(n));
            states[i].base = uint16_t((n << states[i].bits) - size);
        }
    }

    // Reads a table description from the front of `in`; returns its length.
    size_t read(std::span<const uint8_t> in, int max_log, size_t max_symbols) {
        std::array<uint8_t, 520> buf{};
        const size_t have = std::min<size_t>(in.size(), 512);
        if (have == 0) bad("table description");
        std::memcpy(buf.data(), in.data(), have);
        auto peek = [&](size_t at, int n) {
            return at / 8 >= 512 ? 0u
                                 : uint32_t(load64(buf.data() + at / 8) >> (at % 8) & ((1u << n) - 1));
        };
        const int accuracy = int(peek(0, 4)) + 5;
        if (accuracy > max_log) bad("accuracy log");
        size_t at = 4;
        int remaining = 1 << accuracy;
        std::array<int16_t, 256> counts{};
        size_t n = 0;
        while (remaining > 0) {
            if (n >= max_symbols) bad("too many symbols");
            const int width = bit_length(uint64_t(remaining) + 1);
            int raw = int(peek(at, width));
            const int low = (1 << (width - 1)) - 1;
            const int threshold = (1 << width) - 1 - (remaining + 1);
            if ((raw & low) < threshold) {
                raw &= low;
                at += size_t(width) - 1;
            } else {
                at += size_t(width);
                if (raw > low) raw -= threshold;
            }
            const int count = raw - 1;
            remaining -= count < 0 ? -count : count;
            counts[n++] = int16_t(count);
            if (count == 0) {
                for (uint32_t repeat = 3; repeat == 3;) {
                    repeat = peek(at, 2);
                    at += 2;
                    if (n + repeat > max_symbols) bad("too many symbols");
                    n += repeat;    // the counts are zero already
                }
            }
        }
        const size_t used = (at + 7) / 8;
        if (remaining != 0 || used > have) bad("table description");
        build(accuracy, std::span<const int16_t>(counts.data(), n));
        return used;
    }

    void single(uint8_t symbol) {
        log = 0;
        states[0] = {symbol, 0, 0};
    }
};

// ------------------------------------------------------------- Huffman

struct HuffmanTable {
    struct Entry {
        uint8_t symbol, bits;
    };
    int max_bits = 0;       // 0: not set
    std::array<Entry, 2048> entries{};

    void build(std::array<uint8_t, 256>& weights, size_t n) {
        uint32_t total = 0;
        for (size_t i = 0; i < n; ++i) total += (1u << weights[i]) >> 1;
        if (total == 0) bad("Huffman weights");
        const int bits = bit_length(total);
        const uint32_t left = (1u << bits) - total;
        if ((left & (left - 1)) || bits > 11 || n > 255) bad("Huffman weights");
        weights[n++] = uint8_t(bit_length(left));
        uint32_t at = 0;
        for (int w = 1; w <= bits; ++w)
            for (size_t s = 0; s < n; ++s)
                if (weights[s] == w)
                    for (uint32_t i = 0; i < 1u << (w - 1); ++i) {
                        if (at >= 1u << bits) bad("Huffman weights");
                        entries[at++] = {uint8_t(s), uint8_t(bits + 1 - w)};
                    }
        if (at != 1u << bits) bad("Huffman weights");
        max_bits = bits;
    }

    // Reads a table description from the front of `in`; returns its length.
    size_t read(std::span<const uint8_t> in) {
        if (in.empty()) bad("Huffman table");
        std::array<uint8_t, 256> weights{};
        const size_t head = in[0];
        max_bits = 0;
        if (head >= 128) {
            const size_t n = head - 127;
            if (1 + (n + 1) / 2 > in.size()) bad("Huffman table");
            for (size_t i = 0; i < n; ++i)
                weights[i] = uint8_t(in[1 + i / 2] >> (i & 1 ? 0 : 4) & 15);
            build(weights, n);
            return 1 + (n + 1) / 2;
        }
        if (1 + head > in.size()) bad("Huffman table");
        const auto part = in.subspan(1, head);
        FseTable table;
        const size_t used = table.read(part, 6, 256);
        Reverse bits(part.subspan(used));
        uint32_t a = bits.bits(table.log), b = bits.bits(table.log);
        size_t n = 0;
        for (;;) {      // two interleaved states until the stream runs dry
            const auto& state = table.states[a];
            if (n >= 254) bad("Huffman weights");
            weights[n++] = state.symbol;
            if (bits.left() < state.bits) {
                weights[n++] = table.states[b].symbol;
                break;
            }
            a = state.base + bits.bits(state.bits);
            std::swap(a, b);
        }
        for (size_t i = 0; i < n; ++i)
            if (weights[i] > 11) bad("Huffman weights");
        build(weights, n);
        return 1 + head;
    }

    void decode(std::span<const uint8_t> in, std::span<uint8_t> out) const {
        Reverse bits(in);
        for (uint8_t& byte : out) {
            const Entry e = entries[bits.peek(max_bits)];
            byte = e.symbol;
            bits.skip(e.bits);
        }
        if (bits.left() != 0) bad("Huffman stream length");
    }
};

// ------------------------------------------------------------- sequences

constexpr uint32_t kLLBase[36] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,   10,  11,
                                  12, 13, 14, 15, 16, 18, 20, 22, 24, 28,  32,  40,
                                  48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
constexpr uint8_t kLLBits[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  1,  1,
                                 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr uint32_t kMLBase[53] = {3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13,  14,  15,  16,
                                  17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27,  28,  29,  30,
                                  31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51,  59,  67,  83,
                                  99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
constexpr uint8_t kMLBits[53] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,
                                 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  1,  1,  1,  1,
                                 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr int16_t kLLDefault[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1,  1,  2,  2,
                                    2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
constexpr int16_t kOFDefault[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1,  1,  1,  1,  1, 1,
                                    1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
constexpr int16_t kMLDefault[53] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1,  1,  1,  1,  1,
                                    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,
                                    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};

struct Kind {
    std::span<const int16_t> counts;
    int log;            // of the default table
    int max_log;
    size_t codes;
};
constexpr Kind kKinds[3] = {{kLLDefault, 6, 9, 36}, {kOFDefault, 5, 8, 32}, {kMLDefault, 6, 9, 53}};

// State that later blocks of a frame may reuse.
struct Frame {
    HuffmanTable huffman;
    FseTable tables[3];         // literal lengths, offsets, match lengths
    uint64_t reps[3] = {1, 4, 8};
    std::vector<uint8_t> literals;

    // Decodes the literals section into `literals`; returns its length.
    size_t read_literals(std::span<const uint8_t> in) {
        if (in.empty()) bad("empty block");
        const int kind = in[0] & 3, form = in[0] >> 2 & 3;
        Reader r{in};
        if (kind < 2) {         // raw, RLE
            static constexpr size_t kHead[4] = {1, 2, 1, 3};
            const size_t size = size_t(r.le(kHead[form]) >> (form == 0 || form == 2 ? 3 : 4));
            if (size > kMaxBlock) bad("literals size");
            if (kind == 0) {
                const auto raw = r.take(size);
                literals.assign(raw.begin(), raw.end());
            } else {
                literals.assign(size, r.take(1)[0]);
            }
            return r.pos;
        }
        static constexpr size_t kHead[4] = {3, 3, 4, 5};
        static constexpr int kWidth[4] = {10, 10, 14, 18};
        const uint64_t value = r.le(kHead[form]) >> 4;
        const size_t size = size_t(value & ((1u << kWidth[form]) - 1));
        const size_t packed = size_t(value >> kWidth[form]);
        if (packed > r.left() || size > kMaxBlock) bad("literals");
        Reader body{r.take(packed)};
        if (kind == 2) body.take(huffman.read(body.in));
        else if (huffman.max_bits == 0) bad("no Huffman table to repeat");
        literals.resize(size);
        const std::span<uint8_t> out(literals);
        if (form == 0) {
            huffman.decode(body.take(body.left()), out);
            return r.pos;
        }
        size_t sizes[3];
        for (size_t& n : sizes) n = size_t(body.le(2));
        const size_t each = (size + 3) / 4;
        if (3 * each > size) bad("literals size");
        for (size_t i = 0; i < 3; ++i) huffman.decode(body.take(sizes[i]), out.subspan(i * each, each));
        huffman.decode(body.take(body.left()), out.subspan(3 * each));
        return r.pos;
    }

    void block(std::span<const uint8_t> in, std::vector<uint8_t>& out, size_t frame_start,
               size_t limit) {
        Reader r{in};
        r.take(read_literals(in));
        uint32_t count = uint32_t(r.le(1));
        if (count == 255) count = uint32_t(r.le(2)) + 0x7F00;
        else if (count >= 128) count = ((count - 128) << 8) + uint32_t(r.le(1));
        if (count == 0) {
            if (r.left()) bad("sequences");
            out.insert(out.end(), literals.begin(), literals.end());
            return;
        }
        const uint32_t modes = uint32_t(r.le(1));
        if (modes & 3) bad("reserved bits");
        for (int i = 0; i < 3; ++i) {
            const Kind& kind = kKinds[i];
            switch (modes >> (6 - 2 * i) & 3) {
                case 0: tables[i].build(kind.log, kind.counts); break;
                case 1: {
                    const uint8_t code = uint8_t(r.le(1));
                    if (code >= kind.codes) bad("sequence code");
                    tables[i].single(code);
                    break;
                }
                case 2: r.take(tables[i].read(r.in.subspan(r.pos), kind.max_log, kind.codes)); break;
                default:
                    if (tables[i].log < 0) bad("no table to repeat");
            }
        }
        Reverse bits(r.take(r.left()));
        uint32_t ll = bits.bits(tables[0].log);
        uint32_t of = bits.bits(tables[1].log);
        uint32_t ml = bits.bits(tables[2].log);
        size_t lit = 0;
        while (count--) {
            const auto l = tables[0].states[ll], o = tables[1].states[of], m = tables[2].states[ml];
            uint64_t offset = (uint64_t(1) << o.symbol) + bits.bits(o.symbol);
            const size_t length = kMLBase[m.symbol] + bits.bits(kMLBits[m.symbol]);
            const size_t run = kLLBase[l.symbol] + bits.bits(kLLBits[l.symbol]);
            if (count) {
                ll = l.base + bits.bits(l.bits);
                ml = m.base + bits.bits(m.bits);
                of = o.base + bits.bits(o.bits);
            }
            if (bits.left() < 0) bad("sequences too short");
            if (offset > 3) {
                offset -= 3;
                reps[2] = reps[1];
                reps[1] = reps[0];
                reps[0] = offset;
            } else {
                const uint64_t which = offset - 1 + (run == 0);
                offset = which < 3 ? reps[which] : reps[0] - 1;
                if (which) {
                    if (which > 1) reps[2] = reps[1];
                    reps[1] = reps[0];
                    reps[0] = offset;
                }
            }
            if (run > literals.size() - lit) bad("literals used up");
            const auto from = literals.begin() + std::ptrdiff_t(lit);
            out.insert(out.end(), from, from + std::ptrdiff_t(run));
            lit += run;
            if (offset < 1 || offset > out.size() - frame_start) bad("offset");
            if (out.size() + length > limit) bad("block too large");
            const size_t end = out.size();
            out.resize(end + length);
            uint8_t* dst = out.data() + end;
            const uint8_t* src = dst - offset;
            if (offset >= length) std::memcpy(dst, src, length);
            else for (size_t i = 0; i < length; ++i) dst[i] = src[i];
        }
        if (bits.left() != 0) bad("sequences length");
        out.insert(out.end(), literals.begin() + std::ptrdiff_t(lit), literals.end());
    }
};

// ------------------------------------------------------------- frames

void read_frame(Reader& r, std::vector<uint8_t>& out, size_t limit) {
    const uint32_t desc = uint32_t(r.le(1));
    const bool single = desc & 0x20;
    if (desc & 8) bad("reserved bit");
    if (!single) {
        const uint32_t w = uint32_t(r.le(1));
        const uint64_t base = uint64_t(1) << (10 + (w >> 3));
        if (base + (base >> 3) * (w & 7) > uint64_t(1) << 31) bad("window size");
    }
    static constexpr size_t kDict[4] = {0, 1, 2, 4};
    if (r.le(kDict[desc & 3])) throw std::runtime_error("zstd data needs a dictionary");
    static constexpr size_t kSize[4] = {0, 2, 4, 8};
    const size_t size_len = desc >> 6 ? kSize[desc >> 6] : single;
    const size_t start = out.size();
    uint64_t declared = 0;
    if (size_len) {
        declared = r.le(size_len) + (size_len == 2 ? 256 : 0);
        if (declared > limit - start) bad("more data than expected");
    }
    Frame frame;
    for (bool last = false; !last;) {
        const uint32_t head = uint32_t(r.le(3));
        last = head & 1;
        const uint32_t kind = head >> 1 & 3;
        const size_t size = head >> 3;
        if (kind == 3 || size > kMaxBlock) bad("block type or size");
        const size_t stop = std::min(limit, out.size() + kMaxBlock);
        if (kind == 1) {
            if (size > stop - out.size()) bad("more data than expected");
            out.resize(out.size() + size, r.take(1)[0]);
        } else {
            const auto part = r.take(size);
            if (kind == 0) {
                if (size > stop - out.size()) bad("more data than expected");
                out.insert(out.end(), part.begin(), part.end());
            } else {
                frame.block(part, out, start, stop);
            }
        }
        if (out.size() > stop) bad("more data than expected");
    }
    if (size_len && out.size() - start != declared) bad("content size");
    if (desc & 4) {
        const uint32_t want = uint32_t(r.le(4));
        if (uint32_t(xxh64(std::span<const uint8_t>(out).subspan(start))) != want) bad("checksum");
    }
}

}  // namespace

std::vector<uint8_t> unzstd(std::span<const uint8_t> in, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size);
    Reader r{in};
    while (out.size() < size) {
        const uint32_t magic = uint32_t(r.le(4));
        if (magic == 0xFD2FB528u) read_frame(r, out, size);
        else if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) r.take(size_t(r.le(4)));  // skippable
        else bad("no frame");
    }
    return out;
}

uint64_t xxh64(std::span<const uint8_t> data) {
    constexpr uint64_t P1 = 0x9E3779B185EBCA87u, P2 = 0xC2B2AE3D27D4EB4Fu, P3 = 0x165667B19E3779F9u,
                       P4 = 0x85EBCA77C2B2AE63u, P5 = 0x27D4EB2F165667C5u;
    auto round = [&](uint64_t acc, uint64_t lane) { return std::rotl(acc + lane * P2, 31) * P1; };
    const uint8_t* p = data.data();
    size_t n = data.size();
    uint64_t h;
    if (n >= 32) {
        uint64_t v[4] = {P1 + P2, P2, 0, 0 - P1};
        for (; n >= 32; n -= 32, p += 32)
            for (int i = 0; i < 4; ++i) v[i] = round(v[i], load64(p + 8 * i));
        h = std::rotl(v[0], 1) + std::rotl(v[1], 7) + std::rotl(v[2], 12) + std::rotl(v[3], 18);
        for (uint64_t x : v) h = (h ^ round(0, x)) * P1 + P4;
    } else {
        h = P5;
    }
    h += data.size();
    for (; n >= 8; n -= 8, p += 8) h = std::rotl(h ^ round(0, load64(p)), 27) * P1 + P4;
    if (n >= 4) {
        h = std::rotl(h ^ load_le(p, 4) * P1, 23) * P2 + P3;
        n -= 4;
        p += 4;
    }
    for (; n; --n, ++p) h = std::rotl(h ^ *p * P5, 11) * P1;
    h = (h ^ h >> 33) * P2;
    h = (h ^ h >> 29) * P3;
    return h ^ h >> 32;
}

}  // namespace amidisk
