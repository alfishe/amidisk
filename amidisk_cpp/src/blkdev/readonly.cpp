// Containers that are only read: qcow (version 1), VHDX and compressed floppy
// and hard disk files (.adz, .hdz, .dms). The counterpart of
// containers/readonly.py.
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>

#include "archives/dms.h"
#include "archives/inflate.h"
#include "container.h"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace amidisk {
namespace {

// ------------------------------------------------------------- qcow1

class QcowBlkDev : public BlockMappedBlkDev {
public:
    QcowBlkDev(const std::string& path, bool read_only, const BackingOpener& opener)
        : BlockMappedBlkDev(path, read_only) {
        no_writing("qcow version 1 images");
        file_ = std::make_unique<HostFile>(path);
        const Bytes head = file().read_padded(0, uint64_t(48));
        if (read_be32(head, 4) != 1 || file().size() < 48) throw bad("no header");
        if (read_be32(head, 36)) throw refuse("encrypted qcow images are not supported");
        size_ = be64(head, 24);
        bits_ = head[32];
        const uint32_t l2_bits = head[33];
        if (bits_ < 9 || bits_ > 16 || l2_bits < 6 || l2_bits > 13 || size_ >> 62) throw bad("header");
        unit_ = uint64_t(1) << bits_;
        per_table_ = uint64_t(1) << l2_bits;
        const uint64_t tables = div_up(size_, unit_ * per_table_), l1 = be64(head, 40);
        if (l1 > file().size() || tables > (file().size() - l1) / 8) throw bad("L1 table");
        l1_ = words(l1, tables);
        if (const uint64_t back = be64(head, 8)) {
            const uint32_t length = read_be32(head, 16);
            if (length > 1023) throw bad("name of the backing file");
            const Bytes name = file().read(back, uint64_t(length));
            backing_name_.assign(name.begin(), name.end());
            backing_ = opener(backing_name_, "");
        }
    }
    std::string container() const override { return "qcow"; }
    std::string describe() const override {
        return "qcow v1, " + std::to_string(unit_) + " byte clusters" +
               (backing_ ? ", backing file " + backing_name_ : "");
    }

protected:
    Place map(uint64_t index) const override {
        const uint64_t e = entry(index);
        if (!e) return {Place::InBacking};
        if (e >> 63) return {Place::Packed};
        return {Place::Data, e};
    }
    std::shared_ptr<const Bytes> load(uint64_t index) const override {
        const uint64_t e = entry(index);
        if (auto data = unpacked_.get(e)) return data;
        const uint64_t size = e >> (63 - bits_) & (unit_ - 1);
        const Bytes packed = file().read(e & ((uint64_t(1) << (63 - bits_)) - 1), size);
        auto data = std::make_shared<Bytes>();
        try {
            inflate_raw(packed, [&](std::span<const uint8_t> part) {
                data->insert(data->end(), part.begin(), part.end());
            }, unit_);
        } catch (const std::exception& ex) {
            throw bad(std::string("compressed cluster: ") + ex.what());
        }
        if (data->size() != unit_) throw bad("compressed cluster is too short");
        return unpacked_.put(e, data, unit_);
    }

private:
    std::vector<uint64_t> words(uint64_t at, uint64_t count) const {
        const Bytes raw = file().read(at, count * 8);
        std::vector<uint64_t> out(count);
        for (size_t i = 0; i < count; ++i) out[i] = be64(raw, i * 8);
        return out;
    }
    uint64_t entry(uint64_t index) const {
        const uint64_t off = l1_.at(index / per_table_);
        if (!off) return 0;
        auto table = tables_.get(off);
        if (!table)
            table = tables_.put(off, std::make_shared<std::vector<uint64_t>>(words(off, per_table_)),
                                per_table_ * 8);
        return (*table)[index % per_table_];
    }

    uint32_t bits_ = 0;
    uint64_t per_table_ = 0;
    std::vector<uint64_t> l1_;
    mutable LruCache<std::vector<uint64_t>> tables_;
    mutable LruCache<Bytes> unpacked_;
};

// ------------------------------------------------------------- VHDX

using Guid = std::array<uint8_t, 16>;   // as stored

constexpr Guid kRegionBat = {0x66, 0x77, 0xC2, 0x2D, 0x23, 0xF6, 0x00, 0x42,
                             0x9D, 0x64, 0x11, 0x5E, 0x9B, 0xFD, 0x4A, 0x08};
constexpr Guid kRegionMetadata = {0x06, 0xA2, 0x7C, 0x8B, 0x90, 0x47, 0x9A, 0x4B,
                                  0xB8, 0xFE, 0x57, 0x5F, 0x05, 0x0F, 0x88, 0x6E};
constexpr Guid kItemFile = {0x37, 0x67, 0xA1, 0xCA, 0x36, 0xFA, 0x43, 0x4D,
                            0xB3, 0xB6, 0x33, 0xF0, 0xAA, 0x44, 0xE7, 0x6B};
constexpr Guid kItemSize = {0x24, 0x42, 0xA5, 0x2F, 0x1B, 0xCD, 0x76, 0x48,
                            0xB2, 0x11, 0x5D, 0xBE, 0xD8, 0x3B, 0xF4, 0xB8};
constexpr Guid kItemSector = {0x1D, 0xBF, 0x41, 0x81, 0x6F, 0xA9, 0x09, 0x47,
                              0xBA, 0x47, 0xF2, 0x33, 0xA8, 0xFA, 0xAB, 0x5F};
constexpr Guid kItemPhysical = {0xC7, 0x48, 0xA3, 0xCD, 0x5D, 0x44, 0x71, 0x44,
                                0x9C, 0xC9, 0xE9, 0x88, 0x52, 0x51, 0xC5, 0x56};
constexpr Guid kItemPage83 = {0xAB, 0x12, 0xCA, 0xBE, 0xE6, 0xB2, 0x23, 0x45,
                              0x93, 0xEF, 0xC3, 0x09, 0xE0, 0x00, 0xC7, 0x46};
constexpr Guid kItemParent = {0x2D, 0x5F, 0xD3, 0xA8, 0x0B, 0xB3, 0x4D, 0x45,
                              0xAB, 0xF7, 0xD3, 0xD8, 0x48, 0x34, 0xAB, 0x0C};

// CRC-32C of a structure whose own field (bytes 4..7) counts as zero.
bool checksum_ok(std::span<const uint8_t> raw) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c >> 1 ^ (c & 1 ? 0x82F63B78u : 0);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < raw.size(); ++i)
        crc = crc >> 8 ^ table[(crc ^ (i >= 4 && i < 8 ? 0 : raw[i])) & 255];
    return ~crc == le32(raw, 4);
}

class VHDXBlkDev : public BlockMappedBlkDev {
public:
    VHDXBlkDev(const std::string& path, bool read_only) : BlockMappedBlkDev(path, read_only) {
        no_writing("VHDX images");
        file_ = std::make_unique<HostFile>(path);
        Bytes best;
        for (const uint64_t at : {64u << 10, 128u << 10}) {
            Bytes raw = file().read_padded(at, uint64_t(4096));
            if (std::memcmp(raw.data(), "head", 4) == 0 && checksum_ok(raw) &&
                (best.empty() || le64(raw, 8) > le64(best, 8)))
                best = std::move(raw);
        }
        if (best.empty()) throw bad("no valid header");
        if (le16(best, 66) != 1) throw refuse("this VHDX version is not supported");
        if (!is_zero(std::span<const uint8_t>(best).subspan(48, 16)))
            throw refuse("the VHDX image was not closed properly and has a log to replay "
                         "('qemu-img check -r all' does that)");
        const auto regions = read_regions();
        const auto bat = regions.find(kRegionBat), metadata = regions.find(kRegionMetadata);
        if (bat == regions.end() || metadata == regions.end()) throw bad("region table");
        read_metadata(metadata->second.first, metadata->second.second);
        chunk_ = (uint64_t(sector_) << 23) / unit_;
        const uint64_t blocks = div_up(size_, unit_);
        const uint64_t entries = blocks ? blocks + (blocks - 1) / chunk_ : 0;
        if (entries * 8 > bat->second.second || bat->second.first > file().size() ||
            entries * 8 > file().size() - bat->second.first)
            throw bad("block table");
        const Bytes raw = file().read(bat->second.first, entries * 8);
        bat_.resize(entries);
        for (size_t i = 0; i < entries; ++i) bat_[i] = le64(raw, i * 8);
    }
    std::string container() const override { return "vhdx"; }
    std::string describe() const override {
        return std::string("vhdx, ") + (fixed_ ? "fixed" : "dynamic") + ", " +
               std::to_string(unit_ >> 20) + " MB blocks";
    }

protected:
    Place map(uint64_t index) const override {
        const uint64_t entry = bat_.at(index + index / chunk_), state = entry & 7;
        if (state <= 3) return {Place::InBacking};
        if (state != 6) throw bad("block state " + std::to_string(state));
        return {Place::Data, entry >> 20 << 20};
    }

private:
    static Guid guid_at(std::span<const uint8_t> raw, size_t at) {
        Guid g;
        std::copy_n(raw.begin() + std::ptrdiff_t(at), 16, g.begin());
        return g;
    }

    std::map<Guid, std::pair<uint64_t, uint64_t>> read_regions() const {
        for (const uint64_t at : {192u << 10, 256u << 10}) {
            const Bytes raw = file().read_padded(at, uint64_t(64) << 10);
            const uint32_t count = le32(raw, 8);
            if (std::memcmp(raw.data(), "regi", 4) != 0 || count > 2047 || !checksum_ok(raw)) continue;
            std::map<Guid, std::pair<uint64_t, uint64_t>> out;
            for (size_t i = 0; i < count; ++i) {
                const size_t e = 16 + i * 32;
                const Guid guid = guid_at(raw, e);
                if (guid == kRegionBat || guid == kRegionMetadata)
                    out[guid] = {le64(raw, e + 16), le32(raw, e + 24)};
                else if (le32(raw, e + 28) & 1)
                    throw refuse("the VHDX image uses an unknown required region");
            }
            return out;
        }
        throw bad("no valid region table");
    }

    void read_metadata(uint64_t at, uint64_t length) {
        const Bytes raw = file().read(at, uint64_t(64) << 10);
        const uint32_t count = le16(raw, 10);
        if (std::memcmp(raw.data(), "metadata", 8) != 0 || count > 2047) throw bad("metadata table");
        std::map<Guid, Bytes> items;
        for (size_t i = 0; i < count; ++i) {
            const size_t e = 32 + i * 32;
            const Guid guid = guid_at(raw, e);
            const uint64_t off = le32(raw, e + 16), size = le32(raw, e + 20);
            const uint32_t flags = le32(raw, e + 24);
            if (guid == kItemFile || guid == kItemSize || guid == kItemSector ||
                guid == kItemPhysical || guid == kItemPage83) {
                if (size < 4 || size > 64 || off + size > length) throw bad("metadata item");
                items[guid] = file().read(at + off, size);
            } else if (flags & 4 && !(flags & 1) && guid != kItemParent) {
                throw refuse("the VHDX image uses an unknown required metadata item");
            }
        }
        if (items[kItemFile].size() != 8 || items[kItemSize].size() != 8 ||
            items[kItemSector].size() != 4)
            throw bad("metadata");
        unit_ = le32(items[kItemFile], 0);
        const uint32_t flags = le32(items[kItemFile], 4);
        size_ = le64(items[kItemSize], 0);
        sector_ = le32(items[kItemSector], 0);
        if (flags & 2) throw refuse("differencing VHDX images are not supported");
        if (unit_ < 1u << 20 || unit_ > 256u << 20 || (unit_ & (unit_ - 1)) ||
            (sector_ != 512 && sector_ != 4096) || size_ > uint64_t(64) << 40)
            throw bad("metadata");
        fixed_ = flags & 1;
    }

    uint64_t chunk_ = 0;
    uint32_t sector_ = 512;
    bool fixed_ = false;
    std::vector<uint64_t> bat_;
};

// ------------------------------------------------------------- compressed files

// An unnamed temporary file in the directory that TMPDIR gives (std::tmpfile
// does not follow it).
std::FILE* temporary_file() {
#ifdef _WIN32
    return std::tmpfile();
#else
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec);
    std::string name = ((ec ? "." : dir) / "amidisk-unpacked-XXXXXX").string();
    const int fd = ::mkstemp(name.data());
    if (fd < 0) return nullptr;
    ::unlink(name.c_str());
    return ::fdopen(fd, "w+b");
#endif
}

// A compressed image, unpacked when it is opened: up to kRam bytes in memory, a
// larger one in a temporary file that vanishes on close.
class UnpackedBlkDev : public ContainerBlkDev {
public:
    static constexpr uint64_t kRam = 64u << 20;

    UnpackedBlkDev(const std::string& path, bool read_only, std::string name)
        : ContainerBlkDev(path, read_only), name_(std::move(name)) {
        no_writing("compressed images");
        const HostFile in(path);
        const Bytes data = in.read(0, in.size());
        try {
            if (name_ == "gzip") {
                gunzip(data, [&](std::span<const uint8_t> part) { append(part); });
            } else {
                append(undms(data));
            }
        } catch (const BlockDeviceError&) {
            throw;
        } catch (const std::exception& ex) {
            if (name_ == "gzip") throw bad(ex.what());
            throw refuse(ex.what());
        }
    }
    ~UnpackedBlkDev() override { UnpackedBlkDev::close(); }

    std::string container() const override { return name_; }
    void close() override {
        if (spill_) std::fclose(spill_);
        spill_ = nullptr;
        ContainerBlkDev::close();
    }

protected:
    void pread(uint64_t off, std::span<uint8_t> out) const override {
        const size_t have = off < ram_.size() ? std::min<size_t>(out.size(), ram_.size() - off) : 0;
        if (have) std::memcpy(out.data(), ram_.data() + off, have);
        if (have == out.size()) return;
        if (!spill_ || !seek(off + have - ram_.size()) ||
            std::fread(out.data() + have, 1, out.size() - have, spill_) != out.size() - have)
            throw BlockDeviceError(path_ + ": short read");
    }

private:
    bool seek(uint64_t at) const {
#ifdef _WIN32
        return _fseeki64(spill_, int64_t(at), SEEK_SET) == 0;
#else
        return ::fseeko(spill_, off_t(at), SEEK_SET) == 0;
#endif
    }
    void append(std::span<const uint8_t> part) {
        const size_t room = size_t(std::min<uint64_t>(part.size(), kRam - ram_.size()));
        ram_.insert(ram_.end(), part.begin(), part.begin() + std::ptrdiff_t(room));
        size_ += part.size();
        part = part.subspan(room);
        if (part.empty()) return;
        if (!spill_) spill_ = temporary_file();
        if (!spill_ || std::fwrite(part.data(), 1, part.size(), spill_) != part.size())
            throw BlockDeviceError(path_ + ": cannot write the temporary file for the unpacked image");
    }

    std::string name_;
    Bytes ram_;
    std::FILE* spill_ = nullptr;
};

}  // namespace

std::shared_ptr<ContainerBlkDev> open_qcow(const std::string& path, bool read_only,
                                           const BackingOpener& opener) {
    return std::make_shared<QcowBlkDev>(path, read_only, opener);
}
std::shared_ptr<ContainerBlkDev> open_vhdx(const std::string& path, bool read_only) {
    return std::make_shared<VHDXBlkDev>(path, read_only);
}
std::shared_ptr<ContainerBlkDev> open_gzip(const std::string& path, bool read_only) {
    return std::make_shared<UnpackedBlkDev>(path, read_only, "gzip");
}
std::shared_ptr<ContainerBlkDev> open_dms(const std::string& path, bool read_only) {
    return std::make_shared<UnpackedBlkDev>(path, read_only, "dms");
}

}  // namespace amidisk
