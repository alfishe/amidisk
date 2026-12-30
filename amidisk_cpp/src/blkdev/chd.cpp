// CHD version 5 (MAME) hard disk images, read-only. The counterpart of
// containers/chd.py.
#include <array>
#include <bit>
#include <cstring>

#include "archives/inflate.h"
#include "archives/lzma.h"
#include "archives/zstd.h"
#include "container.h"

namespace amidisk {
namespace {

enum : uint8_t { T_NONE = 4, T_SELF = 5, T_RLE_SMALL = 7, T_RLE_LARGE = 8, T_SELF_0 = 9, T_SELF_1 = 10 };

[[noreturn]] void fail(const char* what) { throw std::runtime_error(what); }

uint16_t crc16_ccitt(std::span<const uint8_t> data) {
    static const std::array<uint16_t, 256> table = [] {
        std::array<uint16_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i << 8;
            for (int k = 0; k < 8; ++k) c = (c << 1 ^ (c & 0x8000 ? 0x1021 : 0)) & 0xFFFF;
            t[i] = uint16_t(c);
        }
        return t;
    }();
    uint32_t crc = 0xFFFF;
    for (const uint8_t byte : data) crc = (crc << 8 & 0xFFFF) ^ table[crc >> 8 ^ byte];
    return uint16_t(crc);
}

// Bits from the most significant one on.
class Bits {
public:
    explicit Bits(std::span<const uint8_t> in) : in_(in) {}
    uint64_t peek(uint32_t n) const {   // n <= 56
        uint64_t v = 0;
        const size_t at = pos_ >> 3;
        for (size_t i = 0; i < 8; ++i) v = v << 8 | (at + i < in_.size() ? in_[at + i] : 0);
        return n ? v << (pos_ & 7) >> (64 - n) : 0;
    }
    void skip(uint32_t n) {
        pos_ += n;
        if (pos_ > in_.size() * 8) fail("data too short");
    }
    uint64_t get(uint32_t n) {
        const uint64_t v = peek(n);
        skip(n);
        return v;
    }
    int32_t get_signed(uint32_t n) {
        const uint64_t v = get(n);
        return int32_t(n && v >> (n - 1) ? int64_t(v) - (int64_t(1) << n) : int64_t(v));
    }
    uint32_t unary() {
        for (uint32_t n = 0;; n += 32) {
            const uint32_t word = uint32_t(peek(32));
            if (word) {
                const uint32_t zeros = uint32_t(std::countl_zero(word));
                skip(zeros + 1);
                return n + zeros;
            }
            skip(32);
        }
    }
    void align() { pos_ = (pos_ + 7) & ~size_t(7); }

private:
    std::span<const uint8_t> in_;
    size_t pos_ = 0;
};

// Canonical code in which the longest codes have the smallest values.
class Huffman {
public:
    Huffman(std::span<const uint8_t> lengths, uint32_t max_bits)
        : max_bits_(max_bits), table_(size_t(1) << max_bits) {
        size_t at = 0;
        for (uint32_t n = max_bits; n > 0; --n)
            for (size_t s = 0; s < lengths.size(); ++s) {
                if (lengths[s] != n) continue;
                const size_t span = size_t(1) << (max_bits - n);
                if (at % span || at + span > table_.size()) fail("bad code table");
                for (size_t i = 0; i < span; ++i) table_[at++] = {uint8_t(s), uint8_t(n)};
            }
    }
    uint8_t decode(Bits& bits) const {
        const Entry e = table_[bits.peek(max_bits_)];
        if (!e.bits) fail("bad code");
        bits.skip(e.bits);
        return e.symbol;
    }

private:
    struct Entry {
        uint8_t symbol = 0, bits = 0;
    };
    uint32_t max_bits_;
    std::vector<Entry> table_;
};

// Code lengths of the 16 map symbols, run-length coded.
Huffman map_code(Bits& bits) {
    Bytes lengths;
    while (lengths.size() < 16) {
        uint8_t n = uint8_t(bits.get(4));
        size_t repeat = 1;
        if (n == 1) {
            n = uint8_t(bits.get(4));
            if (n != 1) repeat = bits.get(4) + 3;
        }
        lengths.insert(lengths.end(), repeat, n);
    }
    if (lengths.size() != 16 || *std::max_element(lengths.begin(), lengths.end()) > 8)
        fail("bad code table");
    return Huffman(lengths, 8);
}

Bytes unpack_huffman(std::span<const uint8_t> in, size_t size) {
    Bits bits(in);
    std::array<uint8_t, 24> small{};
    small[0] = uint8_t(bits.get(3));
    const size_t start = bits.get(3) + 1;
    uint8_t count = 0;
    for (size_t i = start; i < 24 && count != 7; ++i) {
        count = uint8_t(bits.get(3));
        small[i] = count == 7 ? 0 : count;
    }
    const Huffman tree(small, 7);
    Bytes lengths;
    uint8_t last = 0;
    while (lengths.size() < 256) {
        const uint8_t value = tree.decode(bits);
        if (value) {
            last = uint8_t(value - 1);
            lengths.push_back(last);
        } else {
            size_t run = bits.get(3) + 2;
            if (run == 9) run += bits.get(8);
            lengths.insert(lengths.end(), run, last);
        }
    }
    lengths.resize(256);
    if (*std::max_element(lengths.begin(), lengths.end()) > 16) fail("bad code table");
    const Huffman code(lengths, 16);
    Bytes out(size);
    for (uint8_t& byte : out) byte = code.decode(bits);
    return out;
}

// ------------------------------------------------------------- FLAC

using Samples = std::vector<int32_t>;

void residual(Bits& bits, Samples& out, size_t order) {
    const uint32_t method = uint32_t(bits.get(2));
    if (method > 1) fail("FLAC residual");
    const uint32_t width = 4 + method;
    const uint32_t partitions = uint32_t(bits.get(4));
    const size_t each = out.size() >> partitions;
    if (each << partitions != out.size() || each < order) fail("FLAC partitions");
    size_t at = order;
    for (size_t p = 0; p < size_t(1) << partitions; ++p) {
        const uint32_t rice = uint32_t(bits.get(width));
        const size_t end = (p + 1) * each;
        if (rice == (1u << width) - 1) {
            const uint32_t n = uint32_t(bits.get(5));
            for (; at < end; ++at) out[at] = bits.get_signed(n);
            continue;
        }
        for (; at < end; ++at) {
            uint32_t v = bits.unary() << rice;
            v |= uint32_t(bits.get(rice));
            out[at] = int32_t(v >> 1 ^ (0u - (v & 1)));
        }
    }
}

Samples subframe(Bits& bits, size_t block, uint32_t depth) {
    if (bits.get(1)) fail("FLAC subframe");
    const uint32_t kind = uint32_t(bits.get(6));
    const uint32_t wasted = bits.get(1) ? bits.unary() + 1 : 0;
    if (wasted >= depth) fail("FLAC subframe");
    depth -= wasted;
    Samples out(block);
    if (kind == 0) {
        std::fill(out.begin(), out.end(), bits.get_signed(depth));
    } else if (kind == 1) {
        for (int32_t& v : out) v = bits.get_signed(depth);
    } else if ((kind >= 8 && kind <= 12) || kind >= 32) {
        const size_t order = kind < 32 ? kind - 8 : kind - 31;
        if (order > block) fail("FLAC order");
        for (size_t i = 0; i < order; ++i) out[i] = bits.get_signed(depth);
        static constexpr int32_t kFixed[5][4] = {{}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
        std::array<int32_t, 32> coefficients{};
        uint32_t shift = 0;
        if (kind < 32) {
            std::copy_n(kFixed[order], 4, coefficients.begin());
        } else {
            const uint32_t precision = uint32_t(bits.get(4)) + 1;
            const int32_t s = bits.get_signed(5);
            if (precision == 16 || s < 0) fail("FLAC predictor");
            shift = uint32_t(s);
            for (size_t i = 0; i < order; ++i) coefficients[i] = bits.get_signed(precision);
        }
        residual(bits, out, order);
        for (size_t i = order; i < block; ++i) {
            int64_t total = 0;
            for (size_t k = 0; k < order; ++k) total += int64_t(coefficients[k]) * out[i - 1 - k];
            out[i] = int32_t(uint32_t(out[i]) + uint32_t(total >> shift));
        }
    } else {
        fail("FLAC subframe type");
    }
    if (wasted)
        for (int32_t& v : out) v = int32_t(uint32_t(v) << wasted);
    return out;
}

// One frame of 16-bit stereo.
std::pair<Samples, Samples> flac_frame(Bits& bits) {
    if (bits.get(15) != 0x7FFC) fail("no FLAC frame");
    bits.skip(1);
    const uint32_t size_code = uint32_t(bits.get(4)), rate_code = uint32_t(bits.get(4));
    const uint32_t channels = uint32_t(bits.get(4)), depth_code = uint32_t(bits.get(3));
    bits.skip(1);
    for (uint32_t first = uint32_t(bits.get(8)); (first & 0xC0) == 0xC0; first = first << 1 & 0xFF)
        bits.skip(8);           // frame number, coded like UTF-8
    size_t block = 0;
    if (size_code == 0) fail("FLAC block size");
    else if (size_code == 1) block = 192;
    else if (size_code <= 5) block = size_t(576) << (size_code - 2);
    else if (size_code == 6) block = bits.get(8) + 1;
    else if (size_code == 7) block = bits.get(16) + 1;
    else block = size_t(256) << (size_code - 8);
    if (rate_code >= 12 && rate_code <= 14) bits.skip(rate_code == 12 ? 8 : 16);
    if ((depth_code != 0 && depth_code != 4) || (channels != 1 && (channels < 8 || channels > 10)))
        fail("FLAC format");
    bits.skip(8);               // header CRC
    Samples a = subframe(bits, block, 16 + (channels == 9));
    Samples b = subframe(bits, block, 16 + (channels == 8 || channels == 10));
    bits.align();
    bits.skip(16);              // frame CRC; the hunk has its own
    for (size_t i = 0; channels != 1 && i < block; ++i) {
        const int64_t x = a[i], y = b[i];
        if (channels == 8) {            // left, side
            b[i] = int32_t(x - y);
        } else if (channels == 9) {     // side, right
            a[i] = int32_t(x + y);
        } else {                        // middle, side
            const int64_t mid = x * 2 | (y & 1);
            a[i] = int32_t((mid + y) >> 1);
            b[i] = int32_t((mid - y) >> 1);
        }
    }
    return {std::move(a), std::move(b)};
}

Bytes unpack_flac(std::span<const uint8_t> in, size_t size) {
    if (in.empty() || (in[0] != 'L' && in[0] != 'B')) fail("FLAC byte order");
    const bool little = in[0] == 'L';
    Bits bits(in.subspan(1));
    Bytes out;
    while (out.size() < size) {
        const auto [a, b] = flac_frame(bits);
        for (size_t i = 0; i < a.size(); ++i)
            for (const int32_t v : {a[i], b[i]}) {
                out.push_back(uint8_t(little ? v : v >> 8));
                out.push_back(uint8_t(little ? v >> 8 : v));
            }
    }
    out.resize(size);
    return out;
}

Bytes unpack_zlib(std::span<const uint8_t> in, size_t size) {
    Bytes out;
    inflate_raw(in, [&](std::span<const uint8_t> part) {
        out.insert(out.end(), part.begin(), part.end());
    }, size);
    return out;
}

using Codec = Bytes (*)(std::span<const uint8_t>, size_t);

Codec find_codec(uint32_t tag) {
    switch (tag) {
        case 0x7A6C6962: return unpack_zlib;        // zlib
        case 0x6C7A6D61: return unlzma_raw;         // lzma
        case 0x68756666: return unpack_huffman;     // huff
        case 0x666C6163: return unpack_flac;        // flac
        case 0x7A737464: return unzstd;             // zstd
        default: return nullptr;
    }
}

std::string tag_text(uint32_t tag) {
    return {char(tag >> 24), char(tag >> 16), char(tag >> 8), char(tag)};
}

class CHDBlkDev : public BlockMappedBlkDev {
public:
    CHDBlkDev(const std::string& path, bool read_only) : BlockMappedBlkDev(path, read_only) {
        no_writing("CHD images");
        file_ = std::make_unique<HostFile>(path);
        if (file().size() < 16) throw bad("no header");
        const Bytes begin = file().read(8, uint64_t(8));
        const uint32_t length = read_be32(begin, 0), version = read_be32(begin, 4);
        if (version != 5)
            throw refuse("CHD version " + std::to_string(version) +
                         " is not supported (convert it with chdman copy)");
        const Bytes head = file().read(0, uint64_t(124));
        for (size_t i = 0; i < 4; ++i) tags_[i] = read_be32(head, 16 + i * 4);
        size_ = be64(head, 32);
        const uint64_t map_at = be64(head, 40), meta_at = be64(head, 48);
        unit_ = read_be32(head, 56);
        const uint32_t unit_bytes = read_be32(head, 60);
        if (length != 124 || unit_ < 512 || unit_ > 16u << 20 || unit_ % 512 || !unit_bytes ||
            unit_ % unit_bytes || size_ >> 50)
            throw bad("header");
        if (!is_zero(std::span<const uint8_t>(head).subspan(104, 20)))
            throw refuse("CHD images with a parent are not supported");
        check_hard_disk(meta_at);
        for (size_t i = 0; i < 4; ++i) {
            codecs_[i] = find_codec(tags_[i]);
            if (tags_[i] && !codecs_[i])
                throw refuse("CHD codec " + tag_text(tags_[i]) + " is not supported");
            packed_ |= tags_[i] != 0;
        }
        const uint64_t count = div_up(size_, unit_);
        if (packed_) {
            try {
                read_map(map_at, count);
            } catch (const BlockDeviceError&) {
                throw;
            } catch (const std::exception& ex) {
                throw bad(ex.what());
            }
        } else {
            if (map_at > file().size() || count > (file().size() - map_at) / 4)
                throw bad("map behind the end of the file");
            const Bytes raw = file().read(map_at, count * 4);
            hunks_.resize(count);
            for (size_t i = 0; i < count; ++i) hunks_[i].offset = read_be32(raw, i * 4) * unit_;
        }
    }

    std::string container() const override { return "chd"; }
    std::string describe() const override {
        std::string names;
        for (const uint32_t tag : tags_)
            if (tag) names += (names.empty() ? "" : "+") + tag_text(tag);
        return "chd v5, " + std::to_string(unit_) + " byte hunks, " +
               (names.empty() ? "not compressed" : names);
    }

protected:
    Place map(uint64_t index) const override {
        if (packed_) return {Place::Packed};
        const uint64_t offset = hunks_.at(index).offset;
        if (!offset) return {Place::InBacking};
        return {Place::Data, offset};
    }

    std::shared_ptr<const Bytes> load(uint64_t index) const override {
        while (hunks_.at(index).type == T_SELF) index = hunks_[index].offset;    // always an earlier one
        if (auto data = unpacked_.get(index)) return data;
        const Hunk& h = hunks_[index];
        const std::string name = "hunk " + std::to_string(index);
        auto data = std::make_shared<Bytes>(file().read(h.offset, uint64_t(h.length)));
        if (h.type != T_NONE) {
            if (!codecs_[h.type]) throw bad(name + " has no codec");
            try {
                *data = codecs_[h.type](*data, unit_);
            } catch (const std::exception& ex) {
                throw bad(name + ": " + ex.what());
            }
        }
        if (data->size() != unit_ || crc16_ccitt(*data) != h.crc) throw bad(name + ": wrong checksum");
        return unpacked_.put(index, data, unit_);
    }

private:
    struct Hunk {
        uint64_t offset = 0;
        uint32_t length = 0;
        uint16_t crc = 0;
        uint8_t type = 0;
    };

    void check_hard_disk(uint64_t at) const {
        for (int i = 0; i < 64 && at; ++i) {
            const Bytes entry = file().read(at, uint64_t(16));
            if (std::memcmp(entry.data(), "GDDD", 4) == 0) return;
            at = be64(entry, 8);
        }
        throw refuse("the CHD image is not a hard disk");
    }

    void read_map(uint64_t at, uint64_t count) {
        const Bytes head = file().read(at, uint64_t(16));
        const uint64_t length = read_be32(head, 0);
        uint64_t offset = uint64_t(read_be16(head, 4)) << 32 | read_be32(head, 6);
        const uint16_t crc = read_be16(head, 10);
        const uint32_t length_bits = head[12], self_bits = head[13];
        if (std::max({head[12], head[13], head[14]}) > 48) throw bad("map");
        // a run covers at most 273 hunks with three codes
        if (count > std::max<uint64_t>(length, 1) * 8 * 273) throw bad("map too short");
        const Bytes data = file().read(at + 16, length);
        Bits bits(data);
        const Huffman code = map_code(bits);
        hunks_.resize(count);
        uint8_t last = 0;
        for (uint64_t i = 0; i < count;) {
            const uint8_t kind = code.decode(bits);
            uint64_t run = 1;
            if (kind == T_RLE_SMALL) {
                run = 3u + code.decode(bits);
            } else if (kind == T_RLE_LARGE) {
                run = 19u + (code.decode(bits) << 4);
                run += code.decode(bits);
            } else {
                last = kind;
            }
            for (; run && i < count; --run) hunks_[i++].type = last;
        }
        Bytes raw(count * 12);
        uint64_t last_self = 0;
        for (uint64_t i = 0; i < count; ++i) {
            Hunk& h = hunks_[i];
            h.offset = offset;
            if (h.type <= T_NONE) {
                h.length = uint32_t(h.type < T_NONE ? bits.get(length_bits) : unit_);
                h.crc = uint16_t(bits.get(16));
                offset += h.length;
            } else if (h.type == T_SELF || h.type == T_SELF_0 || h.type == T_SELF_1) {
                if (h.type == T_SELF) last_self = bits.get(self_bits);
                else if (h.type == T_SELF_1) ++last_self;
                h.type = T_SELF;
                h.offset = last_self;
                if (last_self >= i) fail("hunk refers to a later one");
            } else {
                throw bad("hunk type " + std::to_string(h.type));
            }
            const auto entry = std::span<uint8_t>(raw).subspan(i * 12, 12);
            entry[0] = h.type;
            entry[1] = uint8_t(h.length >> 16);
            write_be16(entry, 2, uint16_t(h.length));
            write_be16(entry, 4, uint16_t(h.offset >> 32));
            write_be32(entry, 6, uint32_t(h.offset));
            write_be16(entry, 10, h.crc);
        }
        if (crc16_ccitt(raw) != crc) fail("map checksum");
    }

    std::array<uint32_t, 4> tags_{};
    std::array<Codec, 4> codecs_{};
    bool packed_ = false;
    std::vector<Hunk> hunks_;
    mutable LruCache<Bytes> unpacked_;
};

}  // namespace

Bytes chd_decode(uint32_t tag, std::span<const uint8_t> in, size_t size) {
    const Codec codec = find_codec(tag);
    if (!codec) fail("unknown CHD codec");
    return codec(in, size);
}

std::shared_ptr<ContainerBlkDev> open_chd(const std::string& path, bool read_only) {
    return std::make_shared<CHDBlkDev>(path, read_only);
}

}  // namespace amidisk
