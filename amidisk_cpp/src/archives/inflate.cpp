#include "inflate.h"

#include <array>
#include <stdexcept>
#include <vector>

namespace amidisk {
namespace {

[[noreturn]] void corrupt() { throw std::runtime_error("damaged compressed data"); }

constexpr int kMaxBits = 15;
constexpr size_t kWindow = 32768;
constexpr size_t kFlushAt = 4 * kWindow;

struct Bits {
    std::span<const uint8_t> in;
    size_t pos = 0;
    uint32_t hold = 0;
    int count = 0;

    uint32_t take(int n) {
        while (count < n) {
            if (pos >= in.size()) corrupt();
            hold |= static_cast<uint32_t>(in[pos++]) << count;
            count += 8;
        }
        const uint32_t value = hold & ((1u << n) - 1);
        hold >>= n;
        count -= n;
        return value;
    }
    void align() { hold = 0; count = 0; }
};

// Canonical Huffman code: number of codes per length, symbols in code order.
struct Huffman {
    std::array<uint16_t, kMaxBits + 1> count{};
    std::array<uint16_t, 288> symbol{};

    void build(const uint8_t* lengths, int n) {
        count.fill(0);
        for (int i = 0; i < n; ++i) ++count[lengths[i]];
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left = left * 2 - count[len];
            if (left < 0) corrupt();  // over-subscribed
        }
        std::array<uint16_t, kMaxBits + 1> offset{};
        for (int len = 1; len < kMaxBits; ++len) offset[len + 1] = offset[len] + count[len];
        for (int i = 0; i < n; ++i)
            if (lengths[i]) symbol[offset[lengths[i]]++] = static_cast<uint16_t>(i);
    }

    int decode(Bits& bits) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= static_cast<int>(bits.take(1));
            const int n = count[len];
            if (code - first < n) return symbol[index + code - first];
            index += n;
            first = (first + n) * 2;
            code <<= 1;
        }
        corrupt();
    }
};

class Output {
public:
    Output(const ByteSink& sink, uint64_t limit) : sink_(sink), limit_(limit) {}

    void put(uint8_t byte) {
        if (total_ >= limit_) throw std::runtime_error("compressed data larger than declared");
        ++total_;
        buf_.push_back(byte);
        if (buf_.size() >= kFlushAt) flush(kWindow);
    }
    void copy(size_t distance, size_t length) {
        if (distance > buf_.size()) corrupt();
        while (length--) put(buf_[buf_.size() - distance]);
    }
    // Hands over everything but the last `keep` bytes.
    void flush(size_t keep = 0) {
        if (buf_.size() <= keep) return;
        const size_t n = buf_.size() - keep;
        sink_(std::span<const uint8_t>(buf_.data(), n));
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(n));
    }

private:
    const ByteSink& sink_;
    uint64_t limit_;
    uint64_t total_ = 0;
    std::vector<uint8_t> buf_;
};

void decode_block(Bits& bits, Output& out, const Huffman& literals, const Huffman& distances) {
    static constexpr uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10,  11,  13,
                                              15, 17, 19, 23, 27, 31, 35, 43,  51,  59,
                                              67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                              2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kDistBase[30] = {
        1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
        33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                               6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int symbol = literals.decode(bits);
        if (symbol == 256) return;
        if (symbol < 256) {
            out.put(static_cast<uint8_t>(symbol));
            continue;
        }
        symbol -= 257;
        if (symbol >= 29) corrupt();
        const size_t length = kLenBase[symbol] + bits.take(kLenExtra[symbol]);
        const int d = distances.decode(bits);
        if (d >= 30) corrupt();
        out.copy(kDistBase[d] + bits.take(kDistExtra[d]), length);
    }
}

void dynamic_codes(Bits& bits, Huffman& literals, Huffman& distances) {
    static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                           11, 4,  12, 3, 13, 2, 14, 1, 15};
    const int nlit = static_cast<int>(bits.take(5)) + 257;
    const int ndist = static_cast<int>(bits.take(5)) + 1;
    const int ncode = static_cast<int>(bits.take(4)) + 4;
    if (nlit > 286 || ndist > 30) corrupt();

    uint8_t lengths[286 + 30] = {};
    uint8_t code_lengths[19] = {};
    for (int i = 0; i < ncode; ++i) code_lengths[kOrder[i]] = static_cast<uint8_t>(bits.take(3));
    Huffman codes;
    codes.build(code_lengths, 19);

    for (int i = 0; i < nlit + ndist;) {
        const int symbol = codes.decode(bits);
        if (symbol < 16) {
            lengths[i++] = static_cast<uint8_t>(symbol);
            continue;
        }
        uint8_t value = 0;
        int repeat = 0;
        if (symbol == 16) {
            if (i == 0) corrupt();
            value = lengths[i - 1];
            repeat = 3 + static_cast<int>(bits.take(2));
        } else if (symbol == 17) {
            repeat = 3 + static_cast<int>(bits.take(3));
        } else {
            repeat = 11 + static_cast<int>(bits.take(7));
        }
        if (i + repeat > nlit + ndist) corrupt();
        while (repeat--) lengths[i++] = value;
    }
    literals.build(lengths, nlit);
    distances.build(lengths + nlit, ndist);
}

}  // namespace

size_t inflate_raw(std::span<const uint8_t> in, const ByteSink& sink, uint64_t limit) {
    Bits bits{in};
    Output out(sink, limit);
    for (bool last = false; !last;) {
        last = bits.take(1) != 0;
        const uint32_t type = bits.take(2);
        if (type == 0) {  // stored
            bits.align();
            const uint32_t length = bits.take(16);
            if ((bits.take(16) ^ 0xFFFF) != length) corrupt();
            for (uint32_t i = 0; i < length; ++i) out.put(static_cast<uint8_t>(bits.take(8)));
        } else if (type == 1) {  // fixed codes
            uint8_t lengths[288];
            for (int i = 0; i < 288; ++i)
                lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            Huffman literals, distances;
            literals.build(lengths, 288);
            for (int i = 0; i < 30; ++i) lengths[i] = 5;
            distances.build(lengths, 30);
            decode_block(bits, out, literals, distances);
        } else if (type == 2) {
            Huffman literals, distances;
            dynamic_codes(bits, literals, distances);
            decode_block(bits, out, literals, distances);
        } else {
            corrupt();
        }
    }
    out.flush();
    return bits.pos;
}

uint32_t crc32(std::span<const uint8_t> data, uint32_t crc) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (const uint8_t byte : data) crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

void gunzip(std::span<const uint8_t> in, const ByteSink& sink, uint64_t limit) {
    size_t pos = 0;
    uint64_t total = 0;
    auto byte = [&]() -> uint8_t {
        if (pos >= in.size()) corrupt();
        return in[pos++];
    };
    auto word = [&]() -> uint32_t {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(byte()) << (8 * i);
        return v;
    };
    do {
        if (byte() != 0x1F || byte() != 0x8B || byte() != 8) throw std::runtime_error("not a gzip file");
        const uint8_t flags = byte();
        for (int i = 0; i < 6; ++i) byte();  // mtime, extra flags, OS
        if (flags & 0x04) {
            size_t n = byte();
            n |= static_cast<size_t>(byte()) << 8;
            while (n--) byte();
        }
        if (flags & 0x08) while (byte()) {}  // file name
        if (flags & 0x10) while (byte()) {}  // comment
        if (flags & 0x02) { byte(); byte(); }

        uint32_t crc = 0, size = 0;
        pos += inflate_raw(
            in.subspan(pos),
            [&](std::span<const uint8_t> part) {
                crc = crc32(part, crc);
                size += static_cast<uint32_t>(part.size());
                total += part.size();
                sink(part);
            },
            limit - total);
        if (word() != crc || word() != size) throw std::runtime_error("gzip checksum mismatch");
        // zero padding after the last member is allowed
        while (pos < in.size() && in[pos] == 0) ++pos;
    } while (pos < in.size());
}

}  // namespace amidisk
