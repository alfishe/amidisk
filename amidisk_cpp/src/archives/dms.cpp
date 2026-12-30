// The counterpart of containers/dms.py.
#include "dms.h"

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace amidisk {
namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint32_t kTracks = 80;    // cylinders; both sides are one DMS track

[[noreturn]] void bad(const std::string& what) {
    throw std::runtime_error("damaged DMS image: " + what);
}

// upper six bits of a match position: code and length by the next byte
struct PositionCode {
    uint8_t code[256], length[256];
    constexpr PositionCode() : code(), length() {
        int at = 0, value = 0;
        constexpr int kGroups[6][3] = {{1, 32, 3}, {3, 16, 4}, {8, 8, 5},
                                       {12, 4, 6}, {24, 2, 7}, {16, 1, 8}};
        for (const auto& [values, span, bits] : kGroups)
            for (int v = 0; v < values; ++v, ++value)
                for (int i = 0; i < span; ++i, ++at) {
                    code[at] = uint8_t(value);
                    length[at] = uint8_t(bits);
                }
    }
};
constexpr PositionCode kPosition;

// Bits from the most significant one on; zeros follow the end.
class Bits {
public:
    explicit Bits(std::span<const uint8_t> in) : in_(in) {}
    uint32_t peek(uint32_t n) const {   // n <= 24
        if (pos_ > in_.size() * 8 + 32) bad("packed data too short");
        const size_t at = pos_ >> 3;
        uint32_t v = 0;
        for (size_t i = 0; i < 4; ++i) v = v << 8 | (at + i < in_.size() ? in_[at + i] : 0);
        return n ? v << (pos_ & 7) >> (32 - n) : 0;
    }
    void skip(uint32_t n) { pos_ += n; }
    uint32_t get(uint32_t n) {
        const uint32_t v = peek(n);
        pos_ += n;
        return v;
    }

private:
    std::span<const uint8_t> in_;
    size_t pos_ = 0;
};

Bytes unpack_rle(std::span<const uint8_t> in, size_t size) {
    Bytes out;
    out.reserve(size);
    size_t pos = 0;
    auto next = [&]() -> uint8_t {
        if (pos >= in.size()) bad("packed data too short");
        return in[pos++];
    };
    while (out.size() < size) {
        uint8_t byte = next();
        size_t count = 1;
        if (byte == 0x90) {
            count = next();
            if (count == 0) {
                count = 1;
            } else {
                byte = next();
                if (count == 0xFF) {
                    count = size_t(next()) << 8;
                    count |= next();
                }
            }
        }
        if (count > size - out.size()) bad("a run leaves the track");
        out.insert(out.end(), count, byte);
    }
    return out;
}

// The history that matches refer to; it lives on from track to track.
struct Window {
    Bytes text;
    uint32_t mask, loc;
    Window(uint32_t size, uint32_t start) : text(size), mask(size - 1), loc(start) {}

    void put(uint8_t byte, Bytes& out) {
        text[loc++ & mask] = byte;
        out.push_back(byte);
    }
    void copy(uint32_t distance, uint32_t count, Bytes& out) {
        for (uint32_t src = loc - distance - 1; count; --count) put(text[src++ & mask], out);
    }
};

// Adaptive Huffman coding (LZHUF) with a 16 KB window.
class Deep {
public:
    Deep() {
        for (int i = 0; i < N; ++i) {
            freq_[i] = 1;
            son_[i] = i + T;
            parent_[i + T] = i;
        }
        for (int i = 0, j = N; j <= Root; i += 2, ++j) {
            freq_[j] = freq_[i] + freq_[i + 1];
            son_[j] = i;
            parent_[i] = parent_[i + 1] = j;
        }
        freq_[T] = 0xFFFF;
        parent_[Root] = 0;
    }
    Bytes unpack(std::span<const uint8_t> in, size_t size) {
        Bits bits(in);
        Bytes out;
        while (out.size() < size) {
            int c = son_[Root];
            while (c < T) c = son_[c + int(bits.get(1))];
            c -= T;
            update(c);
            if (c < 256) {
                window_.put(uint8_t(c), out);
            } else {
                const uint32_t i = bits.get(8);
                const uint32_t n = kPosition.length[i];
                const uint32_t low = (i << n | bits.get(n)) & 0xFF;
                window_.copy(uint32_t(kPosition.code[i]) << 8 | low, uint32_t(c - 253), out);
            }
        }
        window_.loc += 60;
        return out;
    }

private:
    static constexpr int N = 256 - 2 + 60, T = N * 2 - 1, Root = T - 1;
    std::array<uint32_t, T + 1> freq_{};
    std::array<int, T> son_{};
    std::array<int, T + N> parent_{};
    Window window_{0x4000, 0x3FC4};

    void rebuild() {
        for (int i = 0, j = 0; i < T; ++i)
            if (son_[i] >= T) {
                freq_[j] = (freq_[i] + 1) / 2;
                son_[j++] = son_[i];
            }
        for (int i = 0, j = N; j < T; i += 2, ++j) {
            const uint32_t f = freq_[i] + freq_[i + 1];
            int k = j;
            while (f < freq_[k - 1]) --k;
            for (int m = j; m > k; --m) {
                freq_[m] = freq_[m - 1];
                son_[m] = son_[m - 1];
            }
            freq_[k] = f;
            son_[k] = i;
        }
        for (int i = 0; i < T; ++i) {
            parent_[son_[i]] = i;
            if (son_[i] < T) parent_[son_[i] + 1] = i;
        }
    }
    void update(int symbol) {
        if (freq_[Root] == 0x8000) rebuild();
        int c = parent_[symbol + T];
        do {
            const uint32_t k = ++freq_[c];
            int other = c + 1;
            if (k > freq_[other]) {
                while (k > freq_[other + 1]) ++other;
                freq_[c] = freq_[other];
                freq_[other] = k;
                const int i = son_[c], j = son_[other];
                parent_[i] = other;
                if (i < T) parent_[i + 1] = other;
                son_[other] = i;
                parent_[j] = c;
                if (j < T) parent_[j + 1] = c;
                son_[c] = j;
                c = other;
            }
            c = parent_[c];
        } while (c != 0);
    }
};

// Complete canonical prefix code, or a single symbol that takes no bits.
class Codes {
public:
    Codes(Bits& bits, uint32_t count_bits, uint32_t length_bits, uint32_t max_bits)
        : max_bits_(max_bits) {
        const uint32_t n = bits.get(count_bits);
        if (n == 0) {
            single_ = int(bits.get(count_bits));
            return;
        }
        Bytes lengths(n);
        for (auto& len : lengths) len = uint8_t(bits.get(length_bits));
        uint64_t code = 0;
        for (uint32_t len = 1; len <= max_bits; ++len) {
            first_[len] = uint32_t(symbols_.size());
            for (uint32_t s = 0; s < n; ++s)
                if (lengths[s] == len) symbols_.push_back(uint16_t(s));
            count_[len] = uint32_t(symbols_.size()) - first_[len];
            start_[len] = code;
            code = (code + count_[len]) << 1;
        }
        if (code != uint64_t(2) << max_bits) bad("bad code table");
    }
    uint32_t decode(Bits& bits) const {
        if (single_ >= 0) return uint32_t(single_);
        uint64_t code = 0;
        for (uint32_t len = 1; len <= max_bits_; ++len) {
            code = code << 1 | bits.get(1);
            if (code - start_[len] < count_[len]) return symbols_[first_[len] + size_t(code - start_[len])];
        }
        bad("bad code");
    }

private:
    uint32_t max_bits_;
    int single_ = -1;
    std::array<uint32_t, 32> first_{}, count_{};
    std::array<uint64_t, 32> start_{};
    std::vector<uint16_t> symbols_;
};

// LZ77 with static Huffman codes, 4 or 8 KB window.
class Heavy {
public:
    Bytes unpack(std::span<const uint8_t> in, size_t size, uint32_t flags, bool big) {
        Bits bits(in);
        window_.mask = big ? 0x1FFF : 0x0FFF;
        const uint32_t same = big ? 14 : 13;    // "the same distance as before"
        if (flags & 2) {
            chars_.emplace(bits, 9, 5, 31);
            places_.emplace(bits, 5, 4, 15);
        }
        if (!chars_) bad("no code table");
        Bytes out;
        while (out.size() < size) {
            const uint32_t c = chars_->decode(bits);
            if (c < 256) {
                window_.put(uint8_t(c), out);
                continue;
            }
            const uint32_t place = places_->decode(bits);
            if (place > 24) bad("bad distance");
            if (place != same) last_ = place ? bits.get(place - 1) | 1u << (place - 1) : 0;
            window_.copy(last_, c - 253, out);
        }
        return out;
    }

private:
    Window window_{0x2000, 0};
    uint32_t last_ = 0;
    std::optional<Codes> chars_, places_;
};

struct Decoders {
    Window quick{0x100, 251};
    Window medium{0x4000, 0x3FBE};
    std::unique_ptr<Deep> deep;     // costly to set up: made on demand
    Heavy heavy;

    Bytes unpack_quick(std::span<const uint8_t> in, size_t size) {
        Bits bits(in);
        Bytes out;
        while (out.size() < size) {
            if (bits.get(1)) {
                quick.put(uint8_t(bits.get(8)), out);
            } else {
                const uint32_t count = bits.get(2) + 2;
                quick.copy(bits.get(8), count, out);
            }
        }
        quick.loc += 5;
        return out;
    }
    Bytes unpack_medium(std::span<const uint8_t> in, size_t size) {
        Bits bits(in);
        Bytes out;
        while (out.size() < size) {
            if (bits.get(1)) {
                medium.put(uint8_t(bits.get(8)), out);
                continue;
            }
            uint32_t c = bits.get(8);
            const uint32_t count = kPosition.code[c] + 3u;
            uint32_t n = kPosition.length[c];
            c = (c << n | bits.get(n)) & 0xFF;
            n = kPosition.length[c];
            const uint32_t low = (c << n | bits.get(n)) & 0xFF;
            medium.copy(uint32_t(kPosition.code[c]) << 8 | low, count, out);
        }
        medium.loc += 66;
        return out;
    }
    // `middle` is the size between the two packing steps.
    Bytes unpack(uint32_t mode, uint32_t flags, std::span<const uint8_t> in, size_t middle,
                 size_t size) {
        Bytes out;
        switch (mode) {
            case 0: return {in.begin(), in.begin() + std::ptrdiff_t(std::min(size, in.size()))};
            case 1: return unpack_rle(in, size);
            case 2: out = unpack_quick(in, middle); break;
            case 3: out = unpack_medium(in, middle); break;
            case 4:
                if (!deep) deep = std::make_unique<Deep>();
                out = deep->unpack(in, middle);
                break;
            case 5:
            case 6:
                out = heavy.unpack(in, middle, flags, mode == 6);
                if (!(flags & 4)) return out;
                break;
            default:
                throw std::runtime_error("unknown DMS packing mode " + std::to_string(mode));
        }
        out.resize(middle);
        return unpack_rle(out, size);
    }
};

}  // namespace

uint16_t dms_crc16(std::span<const uint8_t> data) {
    uint32_t crc = 0;
    for (const uint8_t byte : data) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) crc = crc >> 1 ^ (crc & 1 ? 0xA001 : 0);
    }
    return uint16_t(crc);
}

std::vector<uint8_t> undms(std::span<const uint8_t> data) {
    auto be16 = [&](size_t at) { return uint32_t(data[at] << 8 | data[at + 1]); };
    if (data.size() < 56 || std::memcmp(data.data(), "DMS!", 4) != 0) bad("no header");
    if (dms_crc16(data.subspan(4, 50)) != be16(54)) bad("header checksum");
    if (data[11] & 2) throw std::runtime_error("encrypted DMS images are not supported");
    if (be16(50) == 7) throw std::runtime_error("the DMS file holds FMS files, not a disk");
    if (be16(16) != 0)
        throw std::runtime_error("the DMS image does not start with the first track of the disk");
    auto decoders = std::make_unique<Decoders>();
    Bytes disk;
    size_t pos = 56;
    uint32_t expected = 0;
    while (expected < kTracks && pos + 20 <= data.size() && data[pos] == 'T' && data[pos + 1] == 'R') {
        const auto head = data.subspan(pos, 20);
        const uint32_t number = be16(pos + 2), packed = be16(pos + 6), middle = be16(pos + 8),
                       size = be16(pos + 10), flags = data[pos + 12], mode = data[pos + 13],
                       checksum = be16(pos + 14), data_crc = be16(pos + 16);
        if (dms_crc16(head.first(18)) != be16(pos + 18)) bad("track header checksum");
        pos += 20;
        if (packed > data.size() - pos || dms_crc16(data.subspan(pos, packed)) != data_crc)
            bad("checksum of track " + std::to_string(number));
        const auto body = data.subspan(pos, packed);
        pos += packed;
        if (number >= kTracks) continue;    // banner and FILE_ID.DIZ, not part of the disk
        if (number != expected) {
            if (number == 0 && size <= 2048) continue;
            throw std::runtime_error("the DMS image lacks track " + std::to_string(expected));
        }
        const Bytes out = decoders->unpack(mode, flags, body, middle, size);
        uint32_t sum = 0;
        for (const uint8_t byte : out) sum += byte;
        if (out.size() != size || (sum & 0xFFFF) != checksum)
            bad("content of track " + std::to_string(number));
        if (!(flags & 1)) decoders = std::make_unique<Decoders>();
        ++expected;
        disk.insert(disk.end(), out.begin(), out.end());
    }
    if (expected < kTracks)
        throw std::runtime_error("the DMS image holds only " + std::to_string(expected) + " of " +
                                 std::to_string(kTracks) + " tracks");
    return disk;
}

}  // namespace amidisk
