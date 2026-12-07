#include "tar.h"
#include "../cli_util.h"
#include <fstream>
#include <iostream>
#include <vector>
#include <cstring>
#include <unordered_set>

namespace amidisk {

struct TarHeader {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
};

static uint64_t parse_octal(const char* str, size_t max_len) {
    uint64_t val = 0;
    for (size_t i = 0; i < max_len && str[i]; ++i) {
        if (str[i] >= '0' && str[i] <= '7') {
            val = (val << 3) | (str[i] - '0');
        } else if (str[i] == ' ' || str[i] == '\0') {
            continue;
        } else {
            break;
        }
    }
    return val;
}

TarExtractor::TarExtractor(const std::string& tar_path) : tar_path_(tar_path) {}

TarExtractor::~TarExtractor() {}

bool TarExtractor::is_tar(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    unsigned char hdr[512];
    if (!file.read(reinterpret_cast<char*>(hdr), 512) || hdr[0] == 0) return false;
    // header checksum: byte sum with the checksum field read as spaces
    uint64_t sum = 0;
    for (size_t i = 0; i < 512; ++i) sum += (i >= 148 && i < 156) ? ' ' : hdr[i];
    return sum == parse_octal(reinterpret_cast<const char*>(hdr) + 148, 8);
}

// "<len> key=value\n" records of a pax extended header
static void parse_pax(const std::string& data, std::string& path, int64_t& mtime) {
    size_t pos = 0;
    while (pos < data.size()) {
        const size_t space = data.find(' ', pos);
        if (space == std::string::npos) return;
        size_t len = 0;
        for (size_t i = pos; i < space; ++i) {
            if (data[i] < '0' || data[i] > '9' || len > data.size()) return;
            len = len * 10 + (data[i] - '0');
        }
        if (len > data.size() - pos || pos + len <= space + 1) return;
        const std::string record = data.substr(space + 1, pos + len - space - 2);
        pos += len;
        const size_t eq = record.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = record.substr(0, eq), value = record.substr(eq + 1);
        if (key == "path") path = value;
        if (key == "mtime") {
            int64_t t = 0;
            for (char c : value) {
                if (c < '0' || c > '9' || t > (int64_t{1} << 55)) break;
                t = t * 10 + (c - '0');
            }
            mtime = t;
        }
    }
}

static std::string fit_names(const std::string& path, uint32_t max_len) {
    std::string out, part;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/') {
            part += path[i];
            continue;
        }
        if (!part.empty() && part != ".") {
            if (!out.empty()) out += '/';
            out += max_len ? truncate_name(part, max_len) : part;
        }
        part.clear();
    }
    return out;
}

TarStats TarExtractor::extract_to(Volume* vol, const std::string& dest_path, const TarOptions& options) {
    TarStats stats;
    std::string long_name;  // from a pax or GNU header, for the next entry
    int64_t long_mtime = -1;
    std::ifstream file(tar_path_, std::ios::binary);
    if (!file.is_open()) throw std::runtime_error("Cannot open TAR file: " + tar_path_);

    file.seekg(0, std::ios::end);
    const uint64_t archive_size = static_cast<uint64_t>(file.tellg());
    file.seekg(0, std::ios::beg);

    std::string base_dest = dest_path;
    if (!base_dest.empty() && base_dest.back() != '/') {
        base_dest += '/';
    }

    // Cache of directories already created to avoid repeated makedirs calls
    std::unordered_set<std::string> made_dirs;
    auto ensure_dir = [&](const std::string& path) {
        if (!vol || path.empty() || made_dirs.count(path)) return;
        vol->makedirs(path);
        // Cache all parent paths too
        std::string p = path;
        while (!p.empty()) {
            made_dirs.insert(p);
            auto pos = p.rfind('/');
            if (pos == std::string::npos || pos == 0) break;
            p = p.substr(0, pos);
        }
    };

    while (true) {
        TarHeader hdr;
        if (!file.read(reinterpret_cast<char*>(&hdr), 512)) break;
        
        if (hdr.name[0] == '\0') break; // End of archive
        
        std::string name(hdr.name, strnlen(hdr.name, 100));
        // the prefix field exists in POSIX headers only (GNU keeps times there)
        if (hdr.prefix[0] != '\0' && std::memcmp(hdr.magic, "ustar\0", 6) == 0) {
            std::string prefix(hdr.prefix, strnlen(hdr.prefix, 155));
            name = prefix + "/" + name;
        }

        uint64_t size = parse_octal(hdr.size, 12);
        const char typeflag = hdr.typeflag;
        const uint64_t padding = (512 - (size % 512)) % 512;

        if (size > archive_size) {  // the header lies: do not allocate it
            throw std::runtime_error("Unexpected end of TAR file reading " + name);
        }
        auto read_data = [&] {
            std::string data(size, '\0');
            if (size > 0) {
                file.read(data.data(), size);
                if (static_cast<uint64_t>(file.gcount()) != size) {
                    throw std::runtime_error("Unexpected end of TAR file reading " + name);
                }
                file.seekg(padding, std::ios::cur);
            }
            return data;
        };

        if (typeflag == 'x') {
            parse_pax(read_data(), long_name, long_mtime);
            continue;
        }
        if (typeflag == 'L') {
            long_name = read_data();
            long_name.resize(strnlen(long_name.c_str(), long_name.size()));
            continue;
        }

        int64_t mtime = static_cast<int64_t>(parse_octal(hdr.mtime, 12));
        if (!long_name.empty()) name = std::move(long_name);
        if (long_mtime >= 0) mtime = long_mtime;
        long_name.clear();
        long_mtime = -1;

        const bool is_dir = typeflag == '5' || (!name.empty() && name.back() == '/');
        const std::string rel = fit_names(utf8_to_amiga(name), options.max_name_len);
        const std::string full_path = base_dest + rel;

        // Skip macOS AppleDouble files (._prefix) and PaxHeader entries
        const bool skip_entry = rel.empty() || name.find("/._") != std::string::npos ||
                                name.rfind("._", 0) == 0 || typeflag == 'g' ||
                                name.find("PaxHeader") != std::string::npos;

        if (!skip_entry && is_dir) {
            try {
                ensure_dir(full_path);
                ++stats.dirs;
            } catch (const std::runtime_error& e) {
                if (std::string(e.what()).find("already exists") == std::string::npos) {
                    throw;
                }
            }
            file.seekg(size + padding, std::ios::cur);
        } else if (!skip_entry && (typeflag == '0' || typeflag == '\0')) {
            // File - ensure parent directory exists using cache
            auto last_slash = full_path.rfind('/');
            if (last_slash != std::string::npos && last_slash > 0) {
                std::string parent = full_path.substr(0, last_slash);
                try {
                    ensure_dir(parent);
                } catch (...) {}
            }

            const std::string data = read_data();
            WriteParams params;
            params.protect = options.protect;
            params.comment = options.comment;
            params.mtime = options.mtime ? options.mtime(mtime) : mtime;
            if (vol) vol->write_file(full_path, {reinterpret_cast<const uint8_t*>(data.data()), data.size()}, params);
            ++stats.files;
            stats.bytes += data.size();
            if (options.progress) options.progress(stats.bytes, rel);
        } else {
            // Unsupported type, skip data
            uint64_t skip = size + ((512 - (size % 512)) % 512);
            if (skip > 0) file.seekg(skip, std::ios::cur);
        }
    }
    return stats;
}

} // namespace amidisk
