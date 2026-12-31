#pragma once

// Support code shared by the SFS and NGFS engines: bounds-checked big-endian
// access, a metadata block cache with per-operation undo, and Amiga time.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "../blkdev/blkdev.h"

namespace amidisk::meta {

using Buf = std::vector<uint8_t>;
using Block = std::shared_ptr<Buf>;

inline void need(size_t size, size_t off, size_t len) {
    if (off > size || len > size - off)
        throw std::runtime_error("access outside a filesystem block");
}
inline uint16_t be16(const Buf& b, size_t o) {
    need(b.size(), o, 2);
    return static_cast<uint16_t>((b[o] << 8) | b[o + 1]);
}
inline uint32_t be32(const Buf& b, size_t o) {
    need(b.size(), o, 4);
    return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) |
           (uint32_t(b[o + 2]) << 8) | uint32_t(b[o + 3]);
}
inline uint64_t be64(const Buf& b, size_t o) {
    return (uint64_t(be32(b, o)) << 32) | be32(b, o + 4);
}
inline void put16(Buf& b, size_t o, uint16_t v) {
    need(b.size(), o, 2);
    b[o] = uint8_t(v >> 8);
    b[o + 1] = uint8_t(v);
}
inline void put32(Buf& b, size_t o, uint32_t v) {
    need(b.size(), o, 4);
    for (int i = 0; i < 4; ++i) b[o + i] = uint8_t(v >> (24 - 8 * i));
}
inline void put64(Buf& b, size_t o, uint64_t v) {
    put32(b, o, uint32_t(v >> 32));
    put32(b, o + 4, uint32_t(v));
}
inline void put_bytes(Buf& b, size_t o, const void* src, size_t len) {
    need(b.size(), o, len);
    if (len) std::memcpy(b.data() + o, src, len);
}
inline void clear_range(Buf& b, size_t o, size_t len) {
    need(b.size(), o, len);
    if (len) std::memset(b.data() + o, 0, len);
}
inline uint32_t long_sum(const uint8_t* p, size_t len) {
    uint32_t s = 0;
    for (size_t o = 0; o + 4 <= len; o += 4)
        s += (uint32_t(p[o]) << 24) | (uint32_t(p[o + 1]) << 16) |
             (uint32_t(p[o + 2]) << 8) | uint32_t(p[o + 3]);
    return s;
}

// Cache of metadata blocks. Changes stay in memory until the owner writes the
// dirty set; begin()/rollback() undo everything changed in between.
class Cache {
public:
    static constexpr size_t kLimit = 20000;

    Block find(uint64_t blk) const {
        auto it = blocks_.find(blk);
        return it == blocks_.end() ? nullptr : it->second;
    }
    void insert(uint64_t blk, Block b) {
        if (blocks_.size() > kLimit) evict();
        blocks_[blk] = std::move(b);
    }
    void remember(uint64_t blk) {
        if (!active_ || undo_.count(blk)) return;
        Block old = find(blk);
        undo_.emplace(blk, Saved{old ? std::make_shared<Buf>(*old) : nullptr,
                                 dirty_.count(blk) != 0});
    }
    void mark_dirty(uint64_t blk) { dirty_.insert(blk); }
    Block fresh(uint64_t blk, size_t size) {
        remember(blk);
        Block b = std::make_shared<Buf>(size, 0);
        insert(blk, b);
        dirty_.insert(blk);
        return b;
    }
    bool active() const { return active_; }
    void begin() { active_ = true; undo_.clear(); }
    void end() { active_ = false; undo_.clear(); }
    void rollback() {
        for (auto& [blk, saved] : undo_) {
            if (saved.content) blocks_[blk] = saved.content;
            else blocks_.erase(blk);
            if (saved.dirty) dirty_.insert(blk);
            else dirty_.erase(blk);
        }
        end();
    }
    const std::set<uint64_t>& dirty() const { return dirty_; }
    void clean() { dirty_.clear(); }
    void clear() { blocks_.clear(); dirty_.clear(); end(); }

private:
    struct Saved { Block content; bool dirty; };
    std::unordered_map<uint64_t, Block> blocks_;
    std::set<uint64_t> dirty_;
    std::map<uint64_t, Saved> undo_;
    bool active_ = false;

    void evict() {
        for (auto it = blocks_.begin(); it != blocks_.end();) {
            if (dirty_.count(it->first) || undo_.count(it->first)) ++it;
            else it = blocks_.erase(it);
        }
    }
};

// ---------------------------------------------------------------- Amiga time
// Seconds between 1970-01-01 and 1978-01-01.
inline constexpr int64_t kAmigaEpoch = 2922LL * 86400LL;

inline int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// A fixed "now" for every engine (Amiga seconds since 1978; < 0 = the clock),
// so that composed images built from the same inputs are byte-identical.
inline std::atomic<int64_t>& fixed_amiga_now() {
    static std::atomic<int64_t> t{-1};
    return t;
}

// The Amiga clock runs on local time.
inline int64_t amiga_now() {
    if (const int64_t f = fixed_amiga_now().load(); f >= 0) return f;
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    int64_t secs = days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) * 86400 +
                   tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
    return secs > kAmigaEpoch ? secs - kAmigaEpoch : 0;
}

// "Unix" timestamps in the Volume interface carry Amiga wall-clock time as UTC.
inline int64_t from_unix(int64_t t) { return t > kAmigaEpoch ? t - kAmigaEpoch : 0; }
inline int64_t to_unix(int64_t amiga) { return amiga + kAmigaEpoch; }

// Only '/' separates: a backslash is an ordinary character of an Amiga name.
inline std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> out;
    std::string part;
    for (char c : path) {
        if (c == '/') {
            if (!part.empty()) out.push_back(part);
            part.clear();
        } else {
            part += c;
        }
    }
    if (!part.empty()) out.push_back(part);
    return out;
}

inline std::string join_path(const std::vector<std::string>& parts, size_t count) {
    std::string out;
    for (size_t i = 0; i < count && i < parts.size(); ++i) {
        if (i) out += '/';
        out += parts[i];
    }
    return out;
}

inline std::string ascii_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return s;
}

}  // namespace amidisk::meta
