// Disk image containers of emulators and virtual machines: qcow2, VHD, VDI,
// VMDK (read and write), qcow, VHDX, CHD, gzip and DMS (read). The same code
// structure as amidisk_python/src/amidisk/containers.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "blkdev.h"

namespace amidisk {

using Bytes = std::vector<uint8_t>;

constexpr uint64_t kContainerCacheBytes = 32u << 20;  // bound of every table and cluster cache

inline uint64_t be64(std::span<const uint8_t> d, size_t at) {
    return uint64_t(read_be32(d, at)) << 32 | read_be32(d, at + 4);
}
inline void put_be64(std::span<uint8_t> d, size_t at, uint64_t v) {
    write_be32(d, at, uint32_t(v >> 32));
    write_be32(d, at + 4, uint32_t(v));
}
inline uint16_t le16(std::span<const uint8_t> d, size_t at) {
    if (at + 2 > d.size()) throw std::out_of_range("le16");
    return uint16_t(d[at] | d[at + 1] << 8);
}
inline uint32_t le32(std::span<const uint8_t> d, size_t at) {
    if (at + 4 > d.size()) throw std::out_of_range("le32");
    return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 |
           uint32_t(d[at + 3]) << 24;
}
inline uint64_t le64(std::span<const uint8_t> d, size_t at) {
    return uint64_t(le32(d, at + 4)) << 32 | le32(d, at);
}
inline Bytes le32_bytes(uint32_t v) {
    return {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
}
inline Bytes be64_bytes(uint64_t v) {
    Bytes out(8);
    put_be64(out, 0, v);
    return out;
}
inline uint64_t div_up(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

bool is_zero(std::span<const uint8_t> data);
std::string text_of(std::span<const uint8_t> data);     // up to the first NUL

// Positional access to a host file.
class HostFile {
public:
    HostFile(const std::string& path, bool writable = false);
    ~HostFile();

    uint64_t size() const;
    bool writable() const { return writable_; }
    // Exactly these bytes, or an error.
    void read(uint64_t off, std::span<uint8_t> out) const;
    Bytes read(uint64_t off, uint64_t n) const;
    // What lies behind the end of the file reads as zeros.
    void read_padded(uint64_t off, std::span<uint8_t> out) const;
    Bytes read_padded(uint64_t off, uint64_t n) const;
    void write(uint64_t off, std::span<const uint8_t> data);
    void flush();
    void close();

private:
    void check(uint64_t off, uint64_t n) const;
    std::string path_;
    bool writable_;
    std::shared_ptr<BlockDevice> dev_;
};

// Least recently used entries up to a number of bytes.
template <class V>
class LruCache {
public:
    explicit LruCache(uint64_t max_bytes = kContainerCacheBytes) : max_(max_bytes) {}

    std::shared_ptr<V> get(uint64_t key) {
        const auto it = index_.find(key);
        if (it == index_.end()) return nullptr;
        items_.splice(items_.begin(), items_, it->second);
        return it->second->value;
    }
    std::shared_ptr<V> put(uint64_t key, std::shared_ptr<V> value, uint64_t bytes) {
        pop(key);
        items_.push_front({key, bytes, value});
        index_[key] = items_.begin();
        used_ += bytes;
        while (used_ > max_ && items_.size() > 1) pop(items_.back().key);
        return value;
    }
    void pop(uint64_t key) {
        const auto it = index_.find(key);
        if (it == index_.end()) return;
        used_ -= it->second->bytes;
        items_.erase(it->second);
        index_.erase(it);
    }

private:
    struct Item {
        uint64_t key;
        uint64_t bytes;
        std::shared_ptr<V> value;
    };
    uint64_t max_, used_ = 0;
    std::list<Item> items_;
    std::unordered_map<uint64_t, typename std::list<Item>::iterator> index_;
};

// The image below an overlay: always read-only.
class Backing {
public:
    virtual ~Backing() = default;
    // Any byte range; zeros behind the end.
    virtual void read_bytes(uint64_t off, std::span<uint8_t> out) const = 0;
};

class RawBacking : public Backing {
public:
    explicit RawBacking(const std::string& path) : file_(path) {}
    void read_bytes(uint64_t off, std::span<uint8_t> out) const override {
        file_.read_padded(off, out);
    }

private:
    HostFile file_;
};

// Opens a backing file by the name and the format that an image header gives.
using BackingOpener =
    std::function<std::shared_ptr<Backing>(const std::string& name, const std::string& format)>;

// Base of the containers. A subclass sets the size and provides pread and, if
// it can write, pwrite.
class ContainerBlkDev : public BlockDevice, public Backing {
public:
    ContainerBlkDev(std::string path, bool read_only)
        : path_(std::move(path)), read_only_(read_only) {}

    Geometry geometry() const override;
    uint32_t sector_size() const override { return 512; }
    uint64_t size_bytes() const override { return size_ / 512 * 512; }
    void read(uint64_t offset, std::span<uint8_t> buffer) const override;
    void write(uint64_t offset, std::span<const uint8_t> buffer) override;
    void flush() override;
    void close() override;
    DeviceKind kind() const override { return DeviceKind::Image; }
    bool is_read_only() const override { return read_only_; }
    std::string describe() const override { return container(); }

    void read_bytes(uint64_t off, std::span<uint8_t> out) const override;

protected:
    BlockDeviceError bad(const std::string& text) const;
    BlockDeviceError refuse(const std::string& text) const;
    void no_writing(const std::string& what) const;
    void read_backing(uint64_t off, std::span<uint8_t> out) const;
    HostFile& file() const { return *file_; }

    virtual void pread(uint64_t off, std::span<uint8_t> out) const = 0;
    virtual void pwrite(uint64_t off, std::span<const uint8_t> data);

    std::string path_;
    bool read_only_;
    uint64_t size_ = 0;
    std::unique_ptr<HostFile> file_;
    std::shared_ptr<Backing> backing_;
    std::string backing_name_;
};

// A container that maps blocks of a fixed size to places in a file.
class BlockMappedBlkDev : public ContainerBlkDev {
public:
    using ContainerBlkDev::ContainerBlkDev;

protected:
    struct Place {
        enum Kind { InBacking, Zero, Packed, Data } kind;
        uint64_t offset = 0;
    };
    virtual Place map(uint64_t index) const = 0;
    virtual std::shared_ptr<const Bytes> load(uint64_t index) const;    // a packed block
    virtual void allocate(uint64_t index, std::span<const uint8_t> block);

    void pread(uint64_t off, std::span<uint8_t> out) const override;
    void pwrite(uint64_t off, std::span<const uint8_t> data) override;

    uint64_t unit_ = 0;
};

// Constructors of the formats that have no header of their own.
std::shared_ptr<ContainerBlkDev> open_qcow2(const std::string&, bool read_only, const BackingOpener&);
std::shared_ptr<ContainerBlkDev> open_vdi(const std::string&, bool read_only);
std::shared_ptr<ContainerBlkDev> open_vmdk(const std::string&, bool read_only, const BackingOpener&);
std::shared_ptr<ContainerBlkDev> open_qcow(const std::string&, bool read_only, const BackingOpener&);
std::shared_ptr<ContainerBlkDev> open_vhdx(const std::string&, bool read_only);
std::shared_ptr<ContainerBlkDev> open_chd(const std::string&, bool read_only);
std::shared_ptr<ContainerBlkDev> open_gzip(const std::string&, bool read_only);
std::shared_ptr<ContainerBlkDev> open_dms(const std::string&, bool read_only);

// One hunk of a CHD image by the tag of its codec ("huff", "flac", ...).
Bytes chd_decode(uint32_t tag, std::span<const uint8_t> in, size_t size);

// Recognizes a container by its signature. Returns null for anything else,
// which is then a raw image. A known container that cannot be opened is an
// error: it must never be taken for a raw disk.
std::shared_ptr<ContainerBlkDev> open_container(const std::string& path, bool read_only = true);

}  // namespace amidisk
