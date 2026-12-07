#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "blkdev/blkdev.h"

namespace fuzz {

// Memory disk that can be rolled back to its snapshot after each input.
class Disk : public amidisk::BlockDevice {
public:
    std::vector<uint8_t> data;

    explicit Disk(size_t bytes) : data(bytes, 0) {}
    amidisk::Geometry geometry() const override { return {uint32_t(data.size() / 512 / 32), 1, 32}; }
    uint32_t sector_size() const override { return 512; }
    uint64_t size_bytes() const override { return data.size(); }
    void read(uint64_t off, std::span<uint8_t> buf) const override {
        if (off > data.size() || buf.size() > data.size() - off)
            throw amidisk::BlockDeviceError("read out of range");
        if (!buf.empty()) std::memcpy(buf.data(), data.data() + off, buf.size());
    }
    void write(uint64_t off, std::span<const uint8_t> buf) override {
        if (off > data.size() || buf.size() > data.size() - off)
            throw amidisk::BlockDeviceError("write out of range");
        if (buf.empty()) return;
        for (uint64_t s = off / 512; s <= (off + buf.size() - 1) / 512; ++s) dirty_.insert(s);
        std::memcpy(data.data() + off, buf.data(), buf.size());
    }
    void flush() override {}
    void close() override {}
    amidisk::DeviceKind kind() const override { return amidisk::DeviceKind::Image; }
    bool is_read_only() const override { return false; }

    void snapshot() {
        base_ = data;
        dirty_.clear();
    }
    void restore() {
        for (uint64_t s : dirty_) std::memcpy(data.data() + s * 512, base_.data() + s * 512, 512);
        dirty_.clear();
    }

private:
    std::vector<uint8_t> base_;
    std::set<uint64_t> dirty_;
};

// Reads the fuzzer input; returns zeros once it is exhausted.
struct Input {
    const uint8_t* p;
    size_t n;
    uint8_t u8() {
        if (!n) return 0;
        --n;
        return *p++;
    }
    uint16_t u16() {
        const uint16_t hi = u8();
        return uint16_t(hi << 8 | u8());
    }
    uint32_t u32() {
        const uint32_t hi = u16();
        return hi << 16 | u16();
    }
};

inline std::string temp_file(const char* tag) {
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = getpid();
#endif
    return (std::filesystem::temp_directory_path() / ("amidisk_fuzz_" + std::string(tag) + std::to_string(pid)))
        .string();
}

inline void put_file(const std::string& path, const uint8_t* data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data), std::streamsize(size));
}

}  // namespace fuzz
