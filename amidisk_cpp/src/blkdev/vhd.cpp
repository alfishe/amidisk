#include "vhd.h"

#include <cstring>
#include <filesystem>

namespace amidisk {

namespace {
constexpr uint32_t VHD_TYPE_FIXED = 2;
constexpr uint32_t VHD_TYPE_DYNAMIC = 3;
constexpr uint32_t VHD_TYPE_DIFF = 4;
constexpr uint32_t UNUSED = 0xFFFFFFFF;

// UTF-16 to UTF-8 up to the first NUL, backslashes to slashes.
std::string path_from_utf16(std::span<const uint8_t> raw, bool big_endian) {
    std::string out;
    auto unit = [&](size_t i) {
        return uint32_t(big_endian ? raw[i] << 8 | raw[i + 1] : raw[i + 1] << 8 | raw[i]);
    };
    for (size_t i = 0; i + 1 < raw.size(); i += 2) {
        uint32_t c = unit(i);
        if (c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < raw.size() && (unit(i + 2) & 0xFC00) == 0xDC00) {
            c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
            i += 2;
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;
        }
        if (c == '\\') c = '/';
        if (c < 0x80) out += char(c);
        else if (c < 0x800) (out += char(0xC0 | c >> 6)) += char(0x80 | (c & 63));
        else {
            if (c < 0x10000) out += char(0xE0 | c >> 12);
            else (out += char(0xF0 | c >> 18)) += char(0x80 | (c >> 12 & 63));
            (out += char(0x80 | (c >> 6 & 63))) += char(0x80 | (c & 63));
        }
    }
    return out;
}
}  // namespace

VHDBlkDev::VHDBlkDev(const std::string& path, bool read_only, const BackingOpener& opener)
    : BlockMappedBlkDev(path, read_only) {
    file_ = std::make_unique<HostFile>(path, !read_only);
    const uint64_t file_size = file().size();
    if (file_size < 512) throw BlockDeviceError("file too small for VHD");
    footer_at_ = file_size - 512;
    footer_ = file().read(footer_at_, uint64_t(512));
    if (std::memcmp(footer_.data(), "conectix", 8) != 0)
        throw BlockDeviceError("no VHD footer cookie");

    disk_type_ = read_be32(footer_, 0x3C);
    size_ = be64(footer_, 0x30);
    if (disk_type_ == VHD_TYPE_FIXED) {
        // sanity: data region must fit before the footer
        if (size_ / 512 * 512 > file_size - 512) size_ = file_size - 512;
    } else if (disk_type_ == VHD_TYPE_DYNAMIC || disk_type_ == VHD_TYPE_DIFF) {
        if (disk_type_ == VHD_TYPE_DIFF && !read_only)
            throw BlockDeviceError("differencing VHD images can only be read");
        parse_dynamic(opener);
    } else {
        throw BlockDeviceError("unsupported VHD type " + std::to_string(disk_type_));
    }
}

void VHDBlkDev::parse_dynamic(const BackingOpener& opener) {
    const uint64_t data_offset = be64(footer_, 0x10);
    const uint64_t file_size = file().size();
    if (file_size < 1024 || data_offset > file_size - 1024) throw bad("no dynamic header");
    const Bytes dyn = file().read(data_offset, uint64_t(1024));
    if (std::memcmp(dyn.data(), "cxsparse", 8) != 0)
        throw BlockDeviceError("no VHD dynamic header");

    table_offset_ = be64(dyn, 16);
    const uint32_t max_entries = read_be32(dyn, 28);
    const uint32_t unit = read_be32(dyn, 32);
    // the values come from the file: bound them before they size anything
    if (unit < 512 || unit > 1u << 28 || (unit & (unit - 1))) throw bad("block size");
    if (table_offset_ > file_size || max_entries > (file_size - table_offset_) / 4)
        throw bad("block table larger than the file");
    if (uint64_t(max_entries) * unit < size_) throw bad("block table too small");
    unit_ = unit;
    const Bytes raw = file().read(table_offset_, uint64_t(max_entries) * 4);
    bat_.resize(max_entries);
    for (uint32_t i = 0; i < max_entries; ++i) bat_[i] = read_be32(raw, size_t(i) * 4);
    // sector bitmap preceding each data block, padded to sectors
    bitmap_secs_ = (unit / 512 + 4095) / 4096;
    if (disk_type_ == VHD_TYPE_DIFF) open_parent(dyn, opener);
}

void VHDBlkDev::open_parent(std::span<const uint8_t> dyn, const BackingOpener& opener) {
    std::vector<std::string> relative, absolute;
    for (size_t i = 0; i < 8; ++i) {
        const auto entry = dyn.subspan(576 + i * 24, 24);
        const uint32_t length = read_be32(entry, 8);
        if (length > 4096) continue;
        const bool rel = std::memcmp(entry.data(), "W2ru", 4) == 0;
        if (!rel && std::memcmp(entry.data(), "W2ku", 4) != 0) continue;
        const Bytes raw = file().read(be64(entry, 16), uint64_t(length));
        (rel ? relative : absolute).push_back(path_from_utf16(raw, false));
    }
    std::sort(relative.begin(), relative.end());
    std::sort(absolute.begin(), absolute.end());
    std::vector<std::string> candidates = relative;
    candidates.insert(candidates.end(), absolute.begin(), absolute.end());
    for (auto& name : candidates)
        if (name.starts_with("./")) name = name.substr(2);
    const std::string plain = path_from_utf16(dyn.subspan(64, 512), true);
    candidates.push_back(plain.substr(plain.rfind('/') + 1));

    const size_t cut = path_.rfind('/');
    const std::string folder = cut == std::string::npos ? "" : path_.substr(0, cut + 1);
    for (const auto& name : candidates) {
        std::error_code ec;
        const std::string full =
            std::filesystem::path(name).is_absolute() ? name : folder + name;
        if (name.empty() || !std::filesystem::is_regular_file(full, ec)) continue;
        backing_name_ = name;
        break;
    }
    if (backing_name_.empty() || !opener)
        throw refuse("the parent of this differencing VHD was not found (" +
                     (plain.empty() ? "no name" : plain) + ")");
    backing_ = opener(backing_name_, "vpc");
    const auto* parent = dynamic_cast<const VHDBlkDev*>(backing_.get());
    if (!parent || std::memcmp(parent->footer_.data() + 0x44, dyn.data() + 40, 16) != 0)
        throw refuse(backing_name_ + " is not the parent of this differencing VHD");
}

std::string VHDBlkDev::describe() const {
    if (disk_type_ == VHD_TYPE_FIXED) return "vhd, fixed";
    std::string text = std::string("vhd, ") +
                       (disk_type_ == VHD_TYPE_DYNAMIC ? "dynamic" : "differencing") + ", " +
                       std::to_string(unit_ / 1024) + " KB blocks";
    return backing_ ? text + ", backing file " + backing_name_ : text;
}

BlockMappedBlkDev::Place VHDBlkDev::map(uint64_t index) const {
    const uint32_t entry = bat_.at(index);
    if (entry == UNUSED) return {Place::InBacking};
    return {Place::Data, (uint64_t(entry) + bitmap_secs_) * 512};
}

void VHDBlkDev::pread(uint64_t off, std::span<uint8_t> out) const {
    if (disk_type_ == VHD_TYPE_FIXED) file().read(off, out);
    else if (disk_type_ == VHD_TYPE_DIFF) pread_diff(off, out);
    else BlockMappedBlkDev::pread(off, out);
}

// The bitmap of a block tells which sectors are here and which in the parent.
void VHDBlkDev::pread_diff(uint64_t off, std::span<uint8_t> out) const {
    for (size_t pos = 0; pos < out.size();) {
        const uint64_t index = (off + pos) / unit_;
        uint64_t inner = (off + pos) % unit_;
        const uint64_t stop = inner + std::min<uint64_t>(out.size() - pos, unit_ - inner);
        const uint32_t entry = bat_.at(index);
        if (entry == UNUSED) {
            read_backing(off + pos, out.subspan(pos, stop - inner));
            pos += stop - inner;
            continue;
        }
        const Bytes bitmap = file().read(uint64_t(entry) * 512, uint64_t(bitmap_secs_) * 512);
        const uint64_t data = (uint64_t(entry) + bitmap_secs_) * 512;
        auto here = [&](uint64_t at) { return bitmap[at / 4096] >> (7 - at / 512 % 8) & 1; };
        while (inner < stop) {
            uint64_t end = std::min(stop, (inner / 512 + 1) * 512);
            while (end < stop && here(end) == here(inner)) end = std::min(stop, end + 512);
            const auto part = out.subspan(pos, end - inner);
            if (here(inner)) file().read(data + inner, part);
            else read_backing(off + pos, part);
            pos += part.size();
            inner = end;
        }
    }
}

void VHDBlkDev::pwrite(uint64_t off, std::span<const uint8_t> data) {
    if (disk_type_ == VHD_TYPE_FIXED) {
        file().write(off, data);
        return;
    }
    BlockMappedBlkDev::pwrite(off, data);
    for (uint64_t index = off / unit_; index <= (off + data.size() - 1) / unit_; ++index)
        mark_written(index, off, off + data.size());
}

// Sets the bits of the written sectors where they are clear.
void VHDBlkDev::mark_written(uint64_t index, uint64_t start, uint64_t end) {
    const uint32_t entry = bat_.at(index);
    if (entry == UNUSED) return;
    const uint64_t base = index * unit_;
    const uint64_t first = (start > base ? start - base : 0) / 512;
    const uint64_t last = (std::min(end - base, unit_) - 1) / 512;
    const uint64_t at = uint64_t(entry) * 512 + first / 8;
    const Bytes old = file().read(at, last / 8 - first / 8 + 1);
    Bytes now = old;
    for (uint64_t s = first; s <= last; ++s) now[s / 8 - first / 8] |= uint8_t(0x80 >> (s % 8));
    if (now != old) file().write(at, now);
}

// A new block takes the place of the footer, which moves to the new end first;
// the table entry is written last.
void VHDBlkDev::allocate(uint64_t index, std::span<const uint8_t> block) {
    const uint64_t at = footer_at_;
    if (at % 512) throw bad("the footer is not at a sector boundary");
    const uint64_t bitmap = uint64_t(bitmap_secs_) * 512;
    if ((at + bitmap + unit_) / 512 >= UNUSED)
        throw refuse("the VHD image cannot grow any further");
    file().write(at + bitmap + unit_, footer_);
    footer_at_ = at + bitmap + unit_;
    Bytes out(bitmap, 0xFF);
    out.insert(out.end(), block.begin(), block.end());
    file().write(at, out);
    bat_.at(index) = uint32_t(at / 512);
    Bytes entry(4);
    write_be32(entry, 0, uint32_t(at / 512));
    file().write(table_offset_ + index * 4, entry);
}

} // namespace amidisk
