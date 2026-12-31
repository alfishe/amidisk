#include "zip.h"
#include "cli_util.h"
#include "inflate.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace amidisk {
namespace {

std::filesystem::path utf8_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

[[noreturn]] void bad_zip() { throw std::runtime_error("damaged zip archive"); }

uint64_t le(const std::vector<uint8_t>& d, uint64_t off, int bytes) {
    if (off > d.size() || d.size() - off < static_cast<uint64_t>(bytes)) bad_zip();
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; --i) v = (v << 8) | d[off + i];
    return v;
}

// Names without the UTF-8 flag are code page 437; returns them as UTF-8.
std::string from_cp437(const std::string& raw) {
    static constexpr uint16_t kHigh[128] = {
        0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8,
        0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2,
        0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1,
        0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD,
        0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562,
        0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534,
        0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560,
        0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
        0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF, 0x0393,
        0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6,
        0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0,
        0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};
    std::string out;
    for (const unsigned char c : raw) {
        const uint32_t u = c < 0x80 ? c : kHigh[c - 0x80];
        if (u < 0x80) {
            out += static_cast<char>(u);
        } else if (u < 0x800) {
            out += static_cast<char>(0xC0 | (u >> 6));
            out += static_cast<char>(0x80 | (u & 0x3F));
        } else {
            out += static_cast<char>(0xE0 | (u >> 12));
            out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (u & 0x3F));
        }
    }
    return out;
}

}  // namespace

ZipHandler::ZipHandler(const std::string& path) : ArchiveHandler(path) {}

bool ZipHandler::can_handle(const std::string& path) {
    std::ifstream f(utf8_path(path), std::ios::binary);
    char buf[4];
    if (!f.read(buf, 4)) return false;
    const std::string sig(buf, 4);
    return sig == "PK\x03\x04" || sig == "PK\x05\x06";
}

void ZipHandler::load() {
    if (!data_.empty()) return;
    std::ifstream f(utf8_path(path_), std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path_);
    data_.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    if (data_.size() < 22) bad_zip();

    // end of central directory: at the end, before a comment of up to 64K
    const uint64_t lowest = data_.size() > 22 + 0xFFFF ? data_.size() - 22 - 0xFFFF : 0;
    uint64_t end = data_.size() - 22;
    while (le(data_, end, 4) != 0x06054B50) {
        if (end == lowest) bad_zip();
        --end;
    }
    uint64_t count = le(data_, end + 10, 2);
    uint64_t dir_size = le(data_, end + 12, 4);
    uint64_t dir_off = le(data_, end + 16, 4);
    uint64_t dir_end = end;
    if (end >= 20 && le(data_, end - 20, 4) == 0x07064B50) {  // zip64
        const uint64_t rec = le(data_, end - 12, 8);
        if (le(data_, rec, 4) != 0x06064B50) bad_zip();
        count = le(data_, rec + 32, 8);
        dir_size = le(data_, rec + 40, 8);
        dir_off = le(data_, rec + 48, 8);
        dir_end = rec;
    }
    if (dir_size > dir_end || dir_off > dir_end - dir_size) bad_zip();
    base_ = dir_end - dir_size - dir_off;

    uint64_t pos = base_ + dir_off;
    for (uint64_t i = 0; i < count; ++i) {
        if (le(data_, pos, 4) != 0x02014B50) bad_zip();
        Member m;
        m.flags = static_cast<uint16_t>(le(data_, pos + 8, 2));
        m.method = static_cast<uint16_t>(le(data_, pos + 10, 2));
        const uint64_t time = le(data_, pos + 12, 2);
        const uint64_t date = le(data_, pos + 14, 2);
        m.crc = static_cast<uint32_t>(le(data_, pos + 16, 4));
        m.packed = le(data_, pos + 20, 4);
        m.size = le(data_, pos + 24, 4);
        const uint64_t name_len = le(data_, pos + 28, 2);
        const uint64_t extra_len = le(data_, pos + 30, 2);
        const uint64_t comment_len = le(data_, pos + 32, 2);
        m.offset = le(data_, pos + 42, 4);
        if (pos + 46 + name_len + extra_len > data_.size()) bad_zip();
        std::string name(data_.begin() + static_cast<std::ptrdiff_t>(pos + 46),
                         data_.begin() + static_cast<std::ptrdiff_t>(pos + 46 + name_len));

        uint64_t x = pos + 46 + name_len;
        const uint64_t x_end = x + extra_len;
        while (x + 4 <= x_end) {
            const uint64_t id = le(data_, x, 2), len = le(data_, x + 2, 2);
            if (id == 1) {  // zip64 sizes, only for the saturated fields
                uint64_t at = x + 4;
                for (uint64_t* field : {&m.size, &m.packed, &m.offset}) {
                    if (*field != 0xFFFFFFFF) continue;
                    *field = le(data_, at, 8);
                    at += 8;
                }
            }
            x += 4 + len;
        }

        ArchiveEntry e;
        e.name = (m.flags & 0x800) ? name : from_cp437(name);
        e.isdir = !e.name.empty() && e.name.back() == '/';
        e.size = m.size;
        e.mtime = wall_clock(static_cast<int>(1980 + (date >> 9)), (date >> 5) & 15, date & 31,
                             static_cast<int>(time >> 11), (time >> 5) & 63, (time & 31) * 2);
        e.index = members_.size();
        entries_.push_back(std::move(e));
        members_.push_back(m);
        pos += 46 + name_len + extra_len + comment_len;
    }
}

std::vector<ArchiveEntry> ZipHandler::list() {
    load();
    return entries_;
}

std::vector<uint8_t> ZipHandler::extract(const ArchiveEntry& entry) {
    load();
    const Member& m = members_.at(entry.index);
    if (m.flags & 1) throw std::runtime_error("encrypted zip member: " + entry.name);
    if (m.size > 0xFFFFFFFFull) throw std::runtime_error("file too large: " + entry.name);
    const uint64_t local = base_ + m.offset;
    if (le(data_, local, 4) != 0x04034B50) bad_zip();
    const uint64_t start = local + 30 + le(data_, local + 26, 2) + le(data_, local + 28, 2);
    if (start > data_.size() || m.packed > data_.size() - start) bad_zip();
    const std::span<const uint8_t> packed(data_.data() + start, m.packed);

    std::vector<uint8_t> out;
    if (m.method == 0) {
        out.assign(packed.begin(), packed.end());
    } else if (m.method == 8) {
        inflate_raw(
            packed,
            [&](std::span<const uint8_t> part) { out.insert(out.end(), part.begin(), part.end()); },
            m.size);
    } else {
        throw std::runtime_error("unsupported zip compression method " + std::to_string(m.method));
    }
    if (out.size() != m.size || crc32(out) != m.crc)
        throw std::runtime_error("checksum mismatch: " + entry.name);
    return out;
}

bool ZipHandler::test_archive() {
    progress_stream() << "verifying archive integrity: " << path_ << "... " << std::flush;
    try {
        for (const auto& e : list())
            if (!e.isdir) extract(e);
    } catch (const std::exception& ex) {
        progress_stream() << "ERROR: " << ex.what() << std::endl;
        return false;
    }
    progress_stream() << "OK" << std::endl;
    return true;
}

} // namespace amidisk
