// Written from Igor Pavlov's public domain LZMA specification.
#include "lzma.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace amidisk {
namespace {

using Prob = uint16_t;
constexpr Prob kHalf = 1024;

[[noreturn]] void bad() { throw std::runtime_error("damaged LZMA data"); }

class RangeDecoder {
public:
    explicit RangeDecoder(std::span<const uint8_t> in) : in_(in) {
        if (next() != 0) bad();
        for (int i = 0; i < 4; ++i) code_ = code_ << 8 | next();
    }
    uint32_t bit(Prob& p) {
        const uint32_t bound = (range_ >> 11) * p;
        uint32_t result;
        if (code_ < bound) {
            range_ = bound;
            p = Prob(p + ((2048 - p) >> 5));
            result = 0;
        } else {
            range_ -= bound;
            code_ -= bound;
            p = Prob(p - (p >> 5));
            result = 1;
        }
        normalize();
        return result;
    }
    uint32_t direct(int n) {
        uint32_t v = 0;
        while (n--) {
            range_ >>= 1;
            const uint32_t b = code_ >= range_;
            if (b) code_ -= range_;
            v = v << 1 | b;
            normalize();
        }
        return v;
    }
    template <size_t N>
    uint32_t tree(std::array<Prob, N>& probs, int bits) {
        uint32_t m = 1;
        for (int i = 0; i < bits; ++i) m = m << 1 | bit(probs[m]);
        return m - (1u << bits);
    }
    uint32_t reverse(Prob* probs, int bits) {
        uint32_t m = 1, v = 0;
        for (int i = 0; i < bits; ++i) {
            const uint32_t b = bit(probs[m]);
            m = m << 1 | b;
            v |= b << i;
        }
        return v;
    }

private:
    void normalize() {
        if (range_ < 1u << 24) {
            range_ <<= 8;
            code_ = code_ << 8 | next();
        }
    }
    uint32_t next() {
        if (pos_ < in_.size()) return in_[pos_++];
        // the last symbols can be decoded with bytes that were never stored
        if (++over_ > 8) bad();
        return 0;
    }
    std::span<const uint8_t> in_;
    size_t pos_ = 0;
    int over_ = 0;
    uint32_t range_ = 0xFFFFFFFF, code_ = 0;
};

template <class A>
void reset(A& probs) {
    probs.fill(kHalf);
}

struct LengthDecoder {
    std::array<Prob, 2> choice;
    std::array<std::array<Prob, 8>, 4> low, mid;
    std::array<Prob, 256> high;

    LengthDecoder() {
        reset(choice);
        for (auto& t : low) reset(t);
        for (auto& t : mid) reset(t);
        reset(high);
    }
    uint32_t decode(RangeDecoder& rc, uint32_t pos_state) {
        if (!rc.bit(choice[0])) return rc.tree(low[pos_state], 3);
        if (!rc.bit(choice[1])) return 8 + rc.tree(mid[pos_state], 3);
        return 16 + rc.tree(high, 8);
    }
};

}  // namespace

std::vector<uint8_t> unlzma_raw(std::span<const uint8_t> in, size_t size) {
    RangeDecoder rc(in);
    std::vector<Prob> literal(0x300 << 3, kHalf);
    std::array<Prob, 12 * 4> is_match, is_rep0_long;
    std::array<Prob, 12> is_rep, is_rep0, is_rep1, is_rep2;
    std::array<std::array<Prob, 64>, 4> slots;
    std::array<Prob, 16> align;
    std::array<Prob, 128> special;
    for (auto* a : {&is_match, &is_rep0_long}) reset(*a);
    for (auto* a : {&is_rep, &is_rep0, &is_rep1, &is_rep2}) reset(*a);
    for (auto& t : slots) reset(t);
    reset(align);
    reset(special);
    LengthDecoder match_length, rep_length;

    std::vector<uint8_t> out;
    out.reserve(size);
    uint32_t rep[4] = {};
    uint32_t state = 0;
    while (out.size() < size) {
        const uint32_t pos_state = out.size() & 3;
        if (!rc.bit(is_match[state * 4 + pos_state])) {
            const uint32_t before = out.empty() ? 0 : out.back();
            Prob* probs = &literal[0x300 * (before >> 5)];
            uint32_t symbol = 1;
            if (state >= 7) {
                if (rep[0] >= out.size()) bad();
                uint32_t match = out[out.size() - rep[0] - 1];
                while (symbol < 0x100) {
                    const uint32_t match_bit = match >> 7 & 1;
                    match <<= 1;
                    const uint32_t b = rc.bit(probs[((1 + match_bit) << 8) + symbol]);
                    symbol = symbol << 1 | b;
                    if (match_bit != b) break;
                }
            }
            while (symbol < 0x100) symbol = symbol << 1 | rc.bit(probs[symbol]);
            out.push_back(uint8_t(symbol));
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        uint32_t length;
        if (rc.bit(is_rep[state])) {
            if (out.empty()) bad();
            if (!rc.bit(is_rep0[state])) {
                if (!rc.bit(is_rep0_long[state * 4 + pos_state])) {
                    if (rep[0] >= out.size()) bad();
                    out.push_back(out[out.size() - rep[0] - 1]);
                    state = state < 7 ? 9 : 11;
                    continue;
                }
            } else {
                uint32_t distance;
                if (!rc.bit(is_rep1[state])) {
                    distance = rep[1];
                } else {
                    if (!rc.bit(is_rep2[state])) {
                        distance = rep[2];
                    } else {
                        distance = rep[3];
                        rep[3] = rep[2];
                    }
                    rep[2] = rep[1];
                }
                rep[1] = rep[0];
                rep[0] = distance;
            }
            length = rep_length.decode(rc, pos_state);
            state = state < 7 ? 8 : 11;
        } else {
            rep[3] = rep[2];
            rep[2] = rep[1];
            rep[1] = rep[0];
            length = match_length.decode(rc, pos_state);
            state = state < 7 ? 7 : 10;
            const uint32_t slot = rc.tree(slots[std::min(length, 3u)], 6);
            uint32_t distance = slot;
            if (slot >= 4) {
                const int bits = int(slot >> 1) - 1;
                distance = (2 | (slot & 1)) << bits;
                if (slot < 14) {
                    distance += rc.reverse(&special[distance - slot], bits);
                } else {
                    distance += rc.direct(bits - 4) << 4;
                    distance += rc.reverse(align.data(), 4);
                }
            }
            rep[0] = distance;
            if (distance == 0xFFFFFFFF) bad();      // end mark: too early
        }
        length += 2;
        if (rep[0] >= out.size()) bad();
        for (; length && out.size() < size; --length) out.push_back(out[out.size() - rep[0] - 1]);
    }
    return out;
}

}  // namespace amidisk
