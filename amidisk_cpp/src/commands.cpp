// CLI commands: a port of amidisk_python/src/amidisk/cli.py (and sync.py).

#include "commands.h"

#include "archives/base.h"
#include "archives/tar.h"
#include "archives/inflate.h"
#include "blkdev/bulk_cache.h"
#include "blkdev/overlay.h"
#include "cli_util.h"
#include "fs/util.h"
#include "image.h"
#include "md5.h"
#include "rdb/rdisk.h"
#include "rdb/rescue.h"
#include "safety.h"

#include <random>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sys/stat.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/utime.h>
#else
#include <utime.h>
#endif

namespace amidisk::cli {
namespace {

namespace stdfs = std::filesystem;

// ------------------------------------------------------------- formatting

template <typename... Args>
std::string format(const char* pattern, Args... args) {
    const int n = std::snprintf(nullptr, 0, pattern, args...);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) std::snprintf(out.data(), n + 1, pattern, args...);
    return out;
}

std::string quoted(const std::string& s) { return "'" + s + "'"; }

void say(const std::string& line) { std::cout << line << "\n"; }

int fail(const std::string& message) {
    std::cerr << "error: " << message << "\n";
    return 1;
}

// ------------------------------------------------------------- host paths and times

// Command line and host names are UTF-8, volume names and paths Latin-1.
stdfs::path host_path(const std::string& utf8) {
    return stdfs::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string utf8_of(const stdfs::path& path) {
    const std::u8string s = path.u8string();
    return std::string(s.begin(), s.end());
}

bool host_exists(const std::string& path) {
    std::error_code ec;
    return stdfs::exists(host_path(path), ec);
}

bool host_is_dir(const std::string& path) {
    std::error_code ec;
    return stdfs::is_directory(host_path(path), ec);
}

bool host_is_file(const std::string& path) {
    std::error_code ec;
    return stdfs::is_regular_file(host_path(path), ec);
}

std::string host_join(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    return utf8_of(host_path(dir) / host_path(name));
}

std::vector<uint8_t> read_host_file(const std::string& path) {
    std::ifstream in(host_path(path), std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_host_file(const std::string& path, std::span<const uint8_t> data) {
    std::ofstream out(host_path(path), std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
    if (!out) throw std::runtime_error("cannot write " + path);
}

// An Amiga stamp is local wall-clock time. Entry::mtime_unix and
// WriteParams::mtime carry it as if it were UTC.
int64_t amiga_from_host_time(int64_t t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
#ifdef _WIN32
    if (localtime_s(&tm, &tt) != 0) return t;
    return _mkgmtime(&tm);
#else
    if (!localtime_r(&tt, &tm)) return t;
    return timegm(&tm);
#endif
}

int64_t host_from_amiga_time(int64_t t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &tt) != 0) return t;
#else
    if (!gmtime_r(&tt, &tm)) return t;
#endif
    tm.tm_isdst = -1;
    return std::mktime(&tm);
}

constexpr int64_t kAmigaEpochUnix = 2922LL * 86400;

int64_t stamp_or_epoch(int64_t mtime) { return mtime ? mtime : kAmigaEpochUnix; }

std::string time_str(int64_t mtime) {
    Entry e;
    e.mtime_unix = stamp_or_epoch(mtime);
    return e.mtime_str();
}

int64_t host_mtime(const std::string& path) {
#ifdef _WIN32
    struct _stat64 st;
    if (_wstat64(host_path(path).c_str(), &st) != 0) return 0;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
#endif
    return static_cast<int64_t>(st.st_mtime);
}

int64_t host_stamp(const std::string& path) { return amiga_from_host_time(host_mtime(path)); }

void set_host_mtime(const std::string& path, int64_t amiga_time) {
    const std::time_t t = static_cast<std::time_t>(host_from_amiga_time(stamp_or_epoch(amiga_time)));
#ifdef _WIN32
    struct _utimbuf ut {t, t};
    _wutime(host_path(path).c_str(), &ut);
#else
    struct utimbuf ut {t, t};
    utime(path.c_str(), &ut);
#endif
}

// Host file name for an Amiga name: UTF-8, no separators, never "." or "..".
std::string safe_name(const std::string& name) {
    std::string out;
    for (char c : name) {
#ifdef _WIN32
        const bool bad = c == '/' || c == '\0' || c == '\\' || c == ':' || c == '*' ||
                         c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
#else
        const bool bad = c == '/' || c == '\0';
#endif
        out += bad ? '_' : c;
    }
    if (out.empty() || out == "." || out == "..") out = "_" + out;
    return amiga_to_utf8(out);
}

// ------------------------------------------------------------- image arguments

struct ImageArg {
    std::string image;
    std::string vol;  // "VOL", "VOL/path" or "VOL:path", as typed
};

// 'path/to/image:Volume[/path]'; the colon of a Windows drive letter is skipped.
ImageArg parse_image_arg(const std::string& arg, const std::string& vol_arg = "") {
    const size_t idx = arg.rfind(':');
    if (idx != std::string::npos && idx > 0) {
        if (idx == 1 && std::isalpha(static_cast<unsigned char>(arg[0]))) return {arg, vol_arg};
        if (host_exists(arg.substr(0, idx))) return {arg.substr(0, idx), arg.substr(idx + 1)};
        const size_t start = arg.size() > 2 && arg[1] == ':' ? 2 : 0;
        const size_t first = arg.find(':', start);
        if (first != std::string::npos && first > start)
            return {arg.substr(0, first), arg.substr(first + 1)};
    }
    return {arg, vol_arg};
}

struct Spec {
    std::string volume;
    std::string path;  // Latin-1
};

// "VOL", "VOL/path" or "VOL:path" -> volume and path
Spec split_spec(const std::string& spec) {
    size_t cut = spec.find(':');
    if (cut == std::string::npos) cut = spec.find('/');
    if (cut == std::string::npos) return {spec, ""};
    return {spec.substr(0, cut), utf8_to_amiga(spec.substr(cut + 1))};
}

// The destination of put: the volume of `image:VOL` plus an optional path
Spec join_spec(const std::string& vol, const std::string& path) {
    if (path.empty()) return split_spec(vol);
    if (path.find(':') != std::string::npos) return split_spec(path);
    if (!vol.empty()) return {vol, utf8_to_amiga(path)};
    if (path.find('/') != std::string::npos) return split_spec(path);
    return {"", utf8_to_amiga(path)};
}

std::unique_ptr<DiskImage> open_image(const std::string& path, bool writable = false) {
    if (!host_exists(path)) throw ImageError("no such file: " + path);
    return DiskImage::open(path, !writable);
}

VolumeRef& find_volume(const DiskImage& img, const std::string& name) {
    VolumeRef* v = img.get_volume(utf8_to_amiga(name));
    if (!v) v = img.get_volume(name);
    if (!v) {
        std::string have;
        for (const auto& vol : img.volumes()) have += (have.empty() ? "" : ", ") + vol->name();
        throw ImageError("no volume " + quoted(name) + " in image (have: " + have + ")");
    }
    return *v;
}

// ------------------------------------------------------------- volume helpers

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    std::string part;
    for (char c : path + "/") {
        if (c != '/') part += c;
        else if (!part.empty()) parts.push_back(std::exchange(part, {}));
    }
    return parts;
}

std::string join_path(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (name.empty()) return dir;
    return dir + "/" + name;
}

std::string clean_path(const std::string& path) {
    std::string out;
    for (const auto& part : split_path(path)) out = join_path(out, part);
    return out;
}

bool same_name(const std::string& a, const std::string& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return upper_char(static_cast<uint8_t>(x), true) ==
                      upper_char(static_cast<uint8_t>(y), true);
           });
}

// The object at `path`; the volume root is a directory without a name.
std::optional<Entry> lookup(Volume& vol, const std::string& path) {
    const auto parts = split_path(path);
    Entry found;
    found.type = 2;
    std::string dir;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (!found.is_dir()) return std::nullopt;
        const auto entries = vol.list_dir(dir);
        const Entry* match = nullptr;
        for (const auto& e : entries) {
            if (e.name_str() == parts[i]) { match = &e; break; }
            if (!match && same_name(e.name_str(), parts[i])) match = &e;
        }
        if (!match) return std::nullopt;
        found = *match;
        dir = join_path(dir, found.name_str());
    }
    return found;
}

Entry resolve(Volume& vol, const std::string& path) {
    auto e = lookup(vol, path);
    if (!e) throw std::runtime_error("no such file or directory: " + amiga_to_utf8(path));
    return *e;
}

bool is_dir(Volume& vol, const std::string& path) {
    const auto e = lookup(vol, path);
    return e && e->is_dir();
}

std::vector<uint8_t> read_all(Volume& vol, const std::string& path) {
    std::vector<uint8_t> data;
    vol.read_file(path, [&](std::span<const uint8_t> chunk) {
        data.insert(data.end(), chunk.begin(), chunk.end());
    });
    return data;
}

// Calls fn(directory relative to `base`, entry) for everything below `base`.
void walk(Volume& vol, const std::string& base,
          const std::function<void(const std::string&, const Entry&)>& fn) {
    std::set<std::string> seen;  // a damaged volume can contain a cycle
    std::function<void(const std::string&, int)> visit = [&](const std::string& rel, int depth) {
        if (depth > 128) return;
        const std::string dir = join_path(base, rel);
        for (const auto& e : vol.list_dir(dir)) {
            fn(rel, e);
            if (e.is_dir() && seen.insert(join_path(dir, e.name_str())).second)
                visit(join_path(rel, e.name_str()), depth + 1);
        }
    };
    visit("", 0);
}

std::unique_ptr<BulkGuard> bulk_guard(Volume& vol, bool bulk) {
    return bulk ? std::make_unique<BulkGuard>(vol.blkdev_ref()) : nullptr;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// ------------------------------------------------------------- copy engines

WriteParams params_from(const CopyOptions& options) {
    WriteParams params;
    params.protect = options.protect.empty() ? 0 : str_to_protect(options.protect);
    params.comment = utf8_to_amiga(options.comment);
    return params;
}

WriteParams params_from(const Entry& e) {
    WriteParams params;
    params.protect = e.protect;
    params.comment = e.comment_str();
    params.mtime = stamp_or_epoch(e.mtime_unix);
    return params;
}

std::string fit_name(const std::string& host_name_utf8, uint32_t max_len) {
    return truncate_name(utf8_to_amiga(host_name_utf8), max_len);
}

bool starts_with_bytes(const std::string& path, std::initializer_list<uint8_t> magic) {
    std::ifstream f(host_path(path), std::ios::binary);
    for (const uint8_t byte : magic)
        if (f.get() != byte) return false;
    return true;
}

// A scratch file that disappears with the object.
struct TempFile {
    stdfs::path path;
    TempFile() {
        std::random_device random;
        path = stdfs::temp_directory_path() /
               format("amidisk-%08x%08x.tar", static_cast<unsigned>(random()),
                      static_cast<unsigned>(random()));
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    ~TempFile() {
        std::error_code ec;
        stdfs::remove(path, ec);
    }
};

int put_tar(Volume& vol, const std::string& tar_path, const std::string& shown,
            const std::string& base, const WriteParams& params) {
    TarOptions options;
    options.protect = params.protect;
    options.comment = params.comment;
    options.max_name_len = vol.name_limit();
    options.mtime = [](int64_t t) { return stamp_or_epoch(amiga_from_host_time(t)); };
    const uint64_t total = stdfs::file_size(host_path(tar_path));
    options.progress = [total](uint64_t done, const std::string& name) {
        print_progress(done, total, amiga_to_utf8(name));
    };
    progress_stream() << "verifying archive integrity: " << shown << "... " << std::flush;
    try {
        TarExtractor(tar_path).extract_to(nullptr, base);  // nothing is written yet
    } catch (const std::exception& ex) {
        progress_stream() << "ERROR: " << ex.what() << "\n";
        return 1;
    }
    progress_stream() << "OK\n";
    const auto start = std::chrono::steady_clock::now();
    const TarStats stats = TarExtractor(tar_path).extract_to(&vol, base, options);
    print_transfer_stats(stats.files, stats.dirs, stats.bytes, seconds_since(start));
    return 0;
}

// Copies a host file, directory tree or archive into the volume at `path`.
int put_into(Volume& vol, const std::string& src, std::string path, const CopyOptions& options) {
    WriteParams params = params_from(options);
    const uint32_t max_len = vol.name_limit();

    if (host_is_file(src)) {
        std::string base = path;
        while (!base.empty() && base.back() == '/') base.pop_back();

        if (TarExtractor::is_tar(src)) {
            const auto guard = bulk_guard(vol, options.bulk);
            return put_tar(vol, src, src, base, params);
        }
        if (starts_with_bytes(src, {0x1F, 0x8B})) {  // a compressed tar, or just a .gz file
            const TempFile plain;
            bool unpacked = false;
            try {
                std::ofstream out(plain.path, std::ios::binary);
                const auto packed = read_host_file(src);
                gunzip(packed, [&](std::span<const uint8_t> part) {
                    out.write(reinterpret_cast<const char*>(part.data()),
                              static_cast<std::streamsize>(part.size()));
                });
                out.close();
                if (!out) throw std::ios_base::failure("cannot write the temporary file");
                unpacked = true;
            } catch (const std::ios_base::failure&) {
                throw;
            } catch (const std::runtime_error&) {
                // damaged: stored as it is, like any other file
            }
            if (unpacked && TarExtractor::is_tar(utf8_of(plain.path))) {
                const auto guard = bulk_guard(vol, options.bulk);
                return put_tar(vol, utf8_of(plain.path), src, base, params);
            }
        } else if (starts_with_bytes(src, {'B', 'Z', 'h'}) ||
                   starts_with_bytes(src, {0xFD, '7', 'z', 'X', 'Z'})) {
            std::string low = src;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (const char* suffix : {".tar.bz2", ".tbz2", ".tar.xz", ".txz"})
                if (low.ends_with(suffix))
                    throw std::runtime_error("bzip2 and xz tar archives are not supported by this "
                                             "build; decompress " + src + " first");
        }
        if (auto handler = create_archive_handler(src)) {
            if (!handler->test_archive()) return 1;
            const auto guard = bulk_guard(vol, options.bulk);
            const auto start = std::chrono::steady_clock::now();
            const auto [files, dirs, bytes] =
                handler->stream_to_volume(&vol, base, max_len, params.protect, params.comment);
            print_transfer_stats(files, dirs, bytes, seconds_since(start));
            return 0;
        }

        const std::string name = fit_name(utf8_of(host_path(src).filename()), max_len);
        if (path.empty() || path.back() == '/') path += name;
        else if (is_dir(vol, path)) path += "/" + name;  // drop the file inside it
        const auto data = read_host_file(src);
        params.mtime = host_stamp(src);
        vol.write_file(path, data, params);
        say(format("wrote %s (%llu bytes)", amiga_to_utf8(path).c_str(),
                   static_cast<unsigned long long>(data.size())));
        return 0;
    }

    if (!host_is_dir(src)) return fail("no such file: " + src);
    if (!options.recursive) return fail(src + " is a directory (use -r)");

    while (!path.empty() && path.back() == '/') path.pop_back();
    uint64_t expected = 0;
    for (const auto& entry : stdfs::recursive_directory_iterator(host_path(src)))
        if (entry.is_regular_file()) expected += entry.file_size();

    uint32_t files = 0;
    uint64_t bytes = 0;
    {
        const auto guard = bulk_guard(vol, options.bulk);
        // same order as Python's os.walk: the files of a directory, then its subdirectories
        std::function<void(const stdfs::path&, const std::string&)> visit =
            [&](const stdfs::path& dir, const std::string& amiga_dir) {
                if (!amiga_dir.empty()) vol.makedirs(amiga_dir);
                std::vector<stdfs::directory_entry> subdirs, plain;
                for (const auto& entry : stdfs::directory_iterator(dir))
                    (entry.is_directory() ? subdirs : plain).push_back(entry);
                for (const auto& entry : plain) {
                    const std::string host = utf8_of(entry.path());
                    const std::string name = fit_name(utf8_of(entry.path().filename()), max_len);
                    const auto data = read_host_file(host);
                    params.mtime = host_stamp(host);
                    vol.write_file(join_path(amiga_dir, name), data, params);
                    ++files;
                    bytes += data.size();
                    print_progress(bytes, expected, amiga_to_utf8(name));
                }
                for (const auto& entry : subdirs) {
                    if (entry.is_symlink()) continue;
                    visit(entry.path(),
                          join_path(amiga_dir, fit_name(utf8_of(entry.path().filename()), max_len)));
                }
            };
        visit(host_path(src), path);
    }
    say("");
    say(format("wrote %u files under %s", files,
               path.empty() ? "root" : amiga_to_utf8(path).c_str()));
    return 0;
}

void extract_file(Volume& vol, const std::string& path, int64_t mtime, const std::string& dest) {
    {
        std::ofstream out(host_path(dest), std::ios::binary);
        if (!out) throw std::runtime_error("cannot create " + dest);
        vol.read_file(path, [&](std::span<const uint8_t> chunk) {
            out.write(reinterpret_cast<const char*>(chunk.data()), chunk.size());
        });
        if (!out.flush()) throw std::runtime_error("cannot write " + dest);
    }
    set_host_mtime(dest, mtime);
}

int extract_from(Volume& vol, const std::string& path, std::string dest, bool recursive) {
    const Entry entry = resolve(vol, path);
    if (dest.empty()) dest = ".";
    const auto start = std::chrono::steady_clock::now();
    if (entry.is_file()) {
        if (host_is_dir(dest)) dest = host_join(dest, safe_name(entry.name_str()));
        extract_file(vol, path, entry.mtime_unix, dest);
        print_transfer_stats(1, 0, entry.size, seconds_since(start));
        return 0;
    }
    if (!recursive)
        return fail((path.empty() ? std::string("volume root") : amiga_to_utf8(path)) +
                    " is a directory (use -r)");

    stdfs::create_directories(host_path(dest));
    uint32_t files = 0, dirs = 0;
    uint64_t bytes = 0;
    walk(vol, path, [&](const std::string& rel, const Entry& e) {
        std::string host_dir = dest;
        for (const auto& part : split_path(rel)) host_dir = host_join(host_dir, safe_name(part));
        const std::string target = host_join(host_dir, safe_name(e.name_str()));
        const std::string amiga = join_path(join_path(path, rel), e.name_str());
        if (e.is_dir()) {
            stdfs::create_directories(host_path(target));
            ++dirs;
        } else if (e.is_file()) {
            stdfs::create_directories(host_path(host_dir));
            extract_file(vol, amiga, e.mtime_unix, target);
            ++files;
            bytes += e.size;
            print_progress(bytes, bytes, amiga_to_utf8(e.name_str()));
        } else {
            std::cerr << "\nskipping link: " << amiga_to_utf8(amiga) << "\n";
        }
    });
    print_transfer_stats(files, dirs, bytes, seconds_since(start));
    return 0;
}

// ------------------------------------------------------------- reports and drivers

void print_bootblock(const nlohmann::json& p, const char* label, const char* expected_word) {
    if (!p.contains("bb_chksum_match")) return;
    const uint32_t got = p["bb_got_chksum"], expected = p["bb_expected_chksum"];
    const uint32_t id = p["bb_id"];
    const std::string id_str = id ? dos_type_to_str(id) : "Unknown";
    if (p["bb_chksum_match"].get<bool>())
        say(format("%sCustom Executable (chksum OK: 0x%08X)", label, got));
    else if (got == 0)
        say(format("%sStandard (ID: %s, no custom bootcode)", label, id_str.c_str()));
    else
        say(format("%sINVALID CHECKSUM (ID: %s, got: 0x%08X, %s: 0x%08X)", label, id_str.c_str(),
                   got, expected_word, expected));
}

std::string boot_text(const nlohmann::json& p) {
    return p["bootable"].get<bool>()
               ? format("Yes (Priority: %d)", p["boot_pri"].get<int>())
               : std::string("No");
}

std::string dump(const nlohmann::json& j) {
    // volume strings are Latin-1; make them valid UTF-8 for the JSON writer
    std::function<nlohmann::json(const nlohmann::json&)> convert = [&](const nlohmann::json& v) {
        nlohmann::json out = v;
        if (v.is_string()) out = amiga_to_utf8(v.get<std::string>());
        else if (v.is_object())
            for (auto it = v.begin(); it != v.end(); ++it) out[it.key()] = convert(it.value());
        else if (v.is_array())
            for (size_t i = 0; i < v.size(); ++i) out[i] = convert(v[i]);
        return out;
    };
    return convert(j).dump(2);
}

uint32_t dostype_or(const std::string& text, uint32_t fallback) {
    if (text.empty()) return fallback;
    const uint32_t dos_type = parse_dostype(text);
    if (!dos_type) {
        std::string names;
        for (const auto& [name, value] : dos_types()) names += (names.empty() ? "" : ", ") + name;
        throw std::runtime_error("unknown dostype " + quoted(text) + " (use: " + names + ")");
    }
    return dos_type;
}

constexpr uint32_t kFfsIntl = 0x444F5303;

struct Driver {
    std::string path;
    uint16_t version = 0, revision = 0;
    std::string name;
};

// A driver for `dos_type` from the collection (manifest.json + hunk binaries).
std::optional<Driver> collection_lookup(uint32_t dos_type) {
    std::vector<std::string> candidates;
    if (const char* env = std::getenv("AMIDISK_DRIVERS")) candidates.emplace_back(env);
    candidates.push_back("data/drivers");
    for (const auto& dir : candidates) {
        const std::string manifest = host_join(dir, "manifest.json");
        if (!host_is_file(manifest)) continue;
        const auto data = read_host_file(manifest);
        const auto doc = nlohmann::json::parse(data.begin(), data.end());
        for (const auto& d : doc.value("drivers", nlohmann::json::array())) {
            for (const auto& t : d.value("dostypes", nlohmann::json::array())) {
                if (std::stoul(t.get<std::string>(), nullptr, 0) != dos_type) continue;
                Driver found;
                found.path = host_join(dir, d.at("file").get<std::string>());
                found.name = d.value("name", d.at("file").get<std::string>());
                unsigned major = 0, minor = 0;
                std::sscanf(d.value("version", std::string("0.0")).c_str(), "%u.%u", &major, &minor);
                found.version = static_cast<uint16_t>(major);
                found.revision = static_cast<uint16_t>(minor);
                return found;
            }
        }
        break;  // the first collection found is the one in use
    }
    return std::nullopt;
}

// (version, revision) from a "$VER:" string
std::optional<std::pair<uint16_t, uint16_t>> hunk_version(const std::vector<uint8_t>& data) {
    const std::string text(data.begin(), data.end());
    const size_t at = text.find("$VER:");
    if (at == std::string::npos) return std::nullopt;
    const std::string tail = text.substr(at, 128);
    for (size_t i = 0; i < tail.size(); ++i) {
        unsigned major = 0, minor = 0;
        if (std::isdigit(static_cast<unsigned char>(tail[i])) &&
            std::sscanf(tail.c_str() + i, "%u.%u", &major, &minor) == 2)
            return std::pair<uint16_t, uint16_t>(major, minor);
    }
    return std::nullopt;
}

const FileSystem& embed_driver(RDisk& rdisk, const std::string& path, uint32_t dos_type,
                               std::optional<std::pair<uint16_t, uint16_t>> version,
                               uint32_t patch_flags) {
    const auto data = read_host_file(path);
    if (data.size() < 4 || std::memcmp(data.data(), "\x00\x00\x03\xf3", 4) != 0)
        throw std::runtime_error("not an Amiga hunk executable (missing 0x3F3 magic)");
    if (!version) version = hunk_version(data);
    const auto [major, minor] = version.value_or(std::pair<uint16_t, uint16_t>(0, 0));
    rdisk.add_filesystem(path, dos_type, major, minor, patch_flags);
    return *rdisk.filesystems().back();
}

void print_report(const std::vector<std::string>& lines) {
    for (const auto& line : lines) say(amiga_to_utf8(line));
}

std::string describe(const Candidate& c) { return amiga_to_utf8(c.describe()); }

} // namespace

// For libraries (compose): embed a file system driver (a hunk executable)
// into the RDB; version from the file's $VER when not given.
void add_fs_driver(RDisk& rdisk, const std::string& path, uint32_t dos_type,
                   std::optional<std::pair<uint16_t, uint16_t>> version) {
    embed_driver(rdisk, path, dos_type, version, 0x180);
}

// For libraries (compose): unpack an archive into `vol` at `path`; false when
// `src` is not an archive this build reads.
bool put_archive(Volume& vol, const std::string& src, const std::string& path) {
    if (!TarExtractor::is_tar(src) && !starts_with_bytes(src, {0x1F, 0x8B}) &&
        !create_archive_handler(src))
        return false;
    const ProgressToStderr quiet;   // stdout is the caller's
    CopyOptions options;
    options.bulk = true;
    if (put_into(vol, src, path, options) != 0) throw std::runtime_error("cannot unpack " + src);
    return true;
}

// ------------------------------------------------------------- info

int cmd_info(const std::string& image, const std::string& volume, bool json, bool deep) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image);

    if (!arg.vol.empty()) {
        VolumeRef& v = find_volume(*img, split_spec(arg.vol).volume);
        const Partition* part = v.partition();
        const nlohmann::json p = part ? part->get_info() : nlohmann::json::object();
        if (json) {
            say(dump(p));
            return 0;
        }
        say("\n[ RDB Partition Configuration ]");
        say("  drive:      " + v.name());
        if (part) {
            say("  dos type:   " + p["dos_type"].get<std::string>());
            say(format("  size:       %s (cylinders %u to %u)",
                       human_size(p["size_bytes"].get<uint64_t>()).c_str(),
                       p["low_cyl"].get<uint32_t>(), p["high_cyl"].get<uint32_t>()));
            say("  boot:       " + boot_text(p));
            say(format("  blksize:    %u bytes", p["block_size"].get<uint32_t>()));
            say(format("  max trans:  0x%08X", p["max_transfer"].get<uint32_t>()));
            say(format("  mask:       0x%08X", p["mask"].get<uint32_t>()));
            say(format("  buffers:    %u", p["num_buffer"].get<uint32_t>()));
        }
        say("\n[ Filesystem Statistics ]");
        try {
            Volume& vol = *v.mount();
            const VolumeInfo vi = vol.get_info();
            const uint64_t total = vi.total_blocks * vi.block_size;
            say("  label:      " + quoted(amiga_to_utf8(vi.label)));
            say("  used:       " + human_size(total > vi.free_bytes ? total - vi.free_bytes : 0));
            say("  free:       " + human_size(vi.free_bytes));
            print_bootblock(p, "  bootblock:  ", "exp");
            std::cout << "  Scanning..." << std::flush;
            const CheckReport rep = vol.check(deep);
            std::cout << "\x1b[2K\r";
            say(format("  files:      %u", rep.files));
            say(format("  dirs:       %u", rep.dirs));
            say(std::string("  state:      ") + (rep.ok ? "OK" : "ERRORS"));
        } catch (const std::exception& ex) {
            say("error: cannot mount " + v.name() + ": " + ex.what());
        }
        return 0;
    }

    const nlohmann::json info = img->get_info();
    if (json) {
        say(dump(info));
        return 0;
    }
    say("\n[ Global Image Info ]");
    say("image:  " + arg.image);
    say(format("kind:   %s  (%s)", info["kind"].get<std::string>().c_str(),
               human_size(info["size_bytes"].get<uint64_t>()).c_str()));
    if (info.contains("container")) say("format: " + info["container"].get<std::string>());
    if (info.contains("rdb")) {
        const auto& r = info["rdb"];
        say(format("disk:   %s %s %s  chs=%u/%u/%u  rdb@block %llu",
                   r["disk_vendor"].get<std::string>().c_str(),
                   r["disk_product"].get<std::string>().c_str(),
                   r["disk_revision"].get<std::string>().c_str(),
                   r["cylinders"].get<uint32_t>(), r["heads"].get<uint32_t>(),
                   r["sectors"].get<uint32_t>(),
                   static_cast<unsigned long long>(r["rdb_block"].get<uint64_t>())));
        say("\n[ RDB Partition Configuration ]");
        for (const auto& p : info["partitions"]) {
            say(format("  %-8s %-32s Size: %-10s Cyls: %u to %u",
                       (p["drv_name"].get<std::string>() + ":").c_str(),
                       p["dos_type"].get<std::string>().c_str(),
                       human_size(p["size_bytes"].get<uint64_t>()).c_str(),
                       p["low_cyl"].get<uint32_t>(), p["high_cyl"].get<uint32_t>()));
            say(format("           Bootable: %-22s BlockSize: %-5u   Buffers: %u",
                       boot_text(p).c_str(), p["block_size"].get<uint32_t>(),
                       p["num_buffer"].get<uint32_t>()));
            say(format("           MaxTransfer: 0x%08X        Mask: 0x%08X",
                       p["max_transfer"].get<uint32_t>(), p["mask"].get<uint32_t>()));
            print_bootblock(p, "           Bootblock: ", "expected");
            say("");
        }
        if (!info["filesystems"].empty()) {
            say("\n[ RDB Embedded Filesystems ]");
            for (const auto& f : info["filesystems"])
                say(format("  %u: %-7s v%-8s patch_flags=0x%x", f["num"].get<uint32_t>(),
                           f["dos_type"].get<std::string>().c_str(),
                           f["version"].get<std::string>().c_str(),
                           f["patch_flags"].get<uint32_t>()));
        }
    }
    say("\n[ Filesystem Statistics ]");
    for (const auto& entry : info["volumes"]) {
        const std::string name = entry["name"].get<std::string>() + ":";
        if (entry.contains("volume")) {
            const auto& vi = entry["volume"];
            say(format("  %-8s %-16s %-7s %10s free of %s", name.c_str(),
                       quoted(amiga_to_utf8(vi["label"].get<std::string>())).c_str(),
                       vi["dos_type"].get<std::string>().c_str(),
                       human_size(vi["free_bytes"].get<uint64_t>()).c_str(),
                       human_size(vi["total_blocks"].get<uint64_t>() *
                                  vi["block_size"].get<uint64_t>()).c_str()));
            continue;
        }
        say(format("  %-8s <unmountable: %s>", name.c_str(),
                   entry.value("error", std::string("?")).c_str()));
        if (!entry.contains("identify")) continue;
        const auto& ident = entry["identify"];
        auto text = [&](const char* key) {
            return ident.contains(key) && ident[key].is_string() ? ident[key].get<std::string>()
                                                                 : std::string();
        };
        const std::string declared = text("declared_dos_type");
        say(format("           declared type %s, %s, first block '%s'",
                   declared.empty() ? "unknown" : declared.c_str(),
                   human_size(ident["size_bytes"].get<uint64_t>()).c_str(),
                   text("boot_magic").c_str()));
        for (const auto& g : ident["guesses"]) say("           detected: " + g.get<std::string>());
    }
    return 0;
}

// ------------------------------------------------------------- ls / cat / extract

int cmd_ls(const std::string& image, const std::string& volume, const std::string& path, bool json) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image);
    Spec spec = join_spec(arg.vol, path);
    spec.path = clean_path(spec.path);
    Volume& vol = *find_volume(*img, spec.volume).mount();
    const Entry entry = resolve(vol, spec.path);
    const std::vector<Entry> entries =
        entry.is_dir() ? vol.list_dir(spec.path) : std::vector<Entry>{entry};
    if (entries.empty()) {
        say(json ? "[]" : "(empty)");
        return 0;
    }
    if (json) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& e : entries) {
            out.push_back({{"name", e.name_str()},
                           {"type", e.is_dir() ? "dir" : e.is_file() ? "file" : "link"},
                           {"size", e.is_file() ? nlohmann::json(e.size) : nlohmann::json()},
                           {"protect", protect_to_str(e.protect)},
                           {"comment", e.comment_str()},
                           {"mtime", time_str(e.mtime_unix)},
                           {"block", e.blk}});
        }
        say(dump(out));
        return 0;
    }
    for (const auto& e : entries) {
        const std::string size = e.is_dir() ? "" : std::to_string(e.size);
        const std::string name = amiga_to_utf8(e.name_str()) + (e.is_dir() ? "/" : "");
        const std::string comment =
            e.comment.empty() ? "" : "  ; " + amiga_to_utf8(e.comment_str());
        say(format("%s %10s  %s  %s%s", protect_to_str(e.protect).c_str(), size.c_str(),
                   time_str(e.mtime_unix).c_str(), name.c_str(), comment.c_str()));
    }
    return 0;
}

int cmd_cat(const std::string& image, const std::string& volume) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image);
    const Spec spec = split_spec(arg.vol);
    Volume& vol = *find_volume(*img, spec.volume).mount();
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);  // file contents, not text
#endif
    vol.read_file(spec.path, [](std::span<const uint8_t> chunk) {
        std::cout.write(reinterpret_cast<const char*>(chunk.data()), chunk.size());
    });
    std::cout.flush();
    return 0;
}

int cmd_extract(const std::string& image, const std::string& volume, const std::string& dest,
                bool recursive) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image);
    const Spec spec = split_spec(arg.vol);
    Volume& vol = *find_volume(*img, spec.volume).mount();
    return extract_from(vol, spec.path, dest, recursive);
}

// ------------------------------------------------------------- put / cp

int cmd_put(const std::string& image, const std::string& src, const std::optional<std::string>& dest,
            const std::string& volume, const CopyOptions& options) {
    std::string target = image, source = src, path = dest.value_or("");
    bool two_args = false;
    if (!dest) {
        // 'image:dest' split at the first colon that ends an existing file name
        auto scp = [](const std::string& s) -> std::optional<std::pair<std::string, std::string>> {
            for (size_t i = 0; i < s.size(); ++i)
                if (s[i] == ':' && host_exists(s.substr(0, i)))
                    return std::pair(s.substr(0, i), s.substr(i + 1));
            return std::nullopt;
        };
        if (auto second = scp(src)) {  // put src image:dest
            source = image;
            target = second->first;
            path = second->second;
            two_args = true;
        } else if (auto first = scp(image)) {  // put image:dest src
            target = first->first;
            path = first->second;
            two_args = true;
        } else if (!volume.empty()) {  // put -v VOL image src
            two_args = false;
        } else {
            return fail("invalid syntax or image not found. Use 'put image src dest' or "
                        "'put src image:dest'");
        }
    }

    const ImageArg arg = parse_image_arg(target, volume);
    auto img = open_image(arg.image, true);
    Spec spec = join_spec(arg.vol, path);
    // 'src image:DH0' names the volume; any other bare word is a file name
    if (two_args && arg.vol.empty() && path.find_first_of(":/") == std::string::npos) {
        try {
            find_volume(*img, path);
            spec = {path, ""};
        } catch (const ImageError&) {
        }
    }
    Volume& vol = *find_volume(*img, spec.volume).mount();
    return put_into(vol, source, spec.path, options);
}

int cmd_cp(const std::string& src, const std::string& dst, const CopyOptions& options) {
    const ImageArg a = parse_image_arg(src);
    const ImageArg b = parse_image_arg(dst);

    if (a.vol.empty() && !b.vol.empty()) {  // host -> image
        auto img = open_image(b.image, true);
        const Spec spec = split_spec(b.vol);
        Volume& vol = *find_volume(*img, spec.volume).mount();
        return put_into(vol, a.image, spec.path, options);
    }
    if (!a.vol.empty() && b.vol.empty())  // image -> host
        return cmd_extract(src, "", dst, options.recursive);
    if (a.vol.empty() && b.vol.empty())
        return fail("standard host-to-host transfer. Please use your operating system's 'cp' command.");

    // image -> image
    std::error_code ec;
    const bool same_image = stdfs::equivalent(host_path(a.image), host_path(b.image), ec);
    auto dst_img = open_image(b.image, true);
    std::unique_ptr<DiskImage> src_holder;
    if (!same_image) src_holder = open_image(a.image);
    const DiskImage& src_img = same_image ? *dst_img : *src_holder;

    const Spec from = split_spec(a.vol), to = split_spec(b.vol);
    Volume& src_vol = *find_volume(src_img, from.volume).mount();
    Volume& dst_vol = *find_volume(*dst_img, to.volume).mount();

    const auto start = std::chrono::steady_clock::now();
    const Entry entry = resolve(src_vol, from.path);
    std::string dst_path = to.path;
    if (entry.is_file()) {
        if (is_dir(dst_vol, dst_path))
            dst_path = join_path(clean_path(dst_path),
                                 truncate_name(entry.name_str(), dst_vol.name_limit()));
        const auto data = read_all(src_vol, from.path);
        dst_vol.write_file(dst_path, data, params_from(entry));
        const std::string name = amiga_to_utf8(dst_path);
        if (options.checksum)
            say(format("copied %s (md5: %s)", name.c_str(), md5_hex(data).c_str()));
        else
            say("copied " + name);
        return 0;
    }
    if (!options.recursive) return fail(amiga_to_utf8(from.path) + " is a directory (use -r)");

    const std::string base = clean_path(dst_path);
    // copying a directory below itself would never end
    if (&src_vol == &dst_vol) {
        const std::string inner = clean_path(from.path);
        if (inner.empty() || same_name(base, inner) ||
            (base.size() > inner.size() && base[inner.size()] == '/' &&
             same_name(base.substr(0, inner.size()), inner)))
            return fail("cannot copy a directory into itself");
    }
    uint32_t files = 0, dirs = 0;
    uint64_t bytes = 0;
    // shorten names the destination cannot hold, as put does
    auto fit = [&](const std::string& path) {
        std::string out;
        for (const auto& part : split_path(path))
            out = join_path(out, truncate_name(part, dst_vol.name_limit()));
        return out;
    };
    {
        const auto guard = bulk_guard(dst_vol, options.bulk);
        if (!base.empty()) dst_vol.makedirs(base);
        walk(src_vol, from.path, [&](const std::string& rel, const Entry& e) {
            const std::string dir = join_path(base, fit(rel));
            const std::string name = fit(e.name_str());
            if (e.is_dir()) {
                dst_vol.makedirs(join_path(dir, name));
                ++dirs;
            } else if (e.is_file()) {
                if (!dir.empty()) dst_vol.makedirs(dir);
                const auto data = read_all(src_vol, join_path(join_path(from.path, rel), e.name_str()));
                dst_vol.write_file(join_path(dir, name), data, params_from(e));
                bytes += e.size;
                ++files;
                print_progress(bytes, bytes, amiga_to_utf8(e.name_str()));
            }
        });
    }
    print_transfer_stats(files, dirs, bytes, seconds_since(start));
    return 0;
}

// ------------------------------------------------------------- sync

namespace {

struct SyncItem {
    bool dir = false;
    uint64_t size = 0;
    int64_t mtime = 0;  // Amiga (local) time on both sides
    std::string own{};  // the name on this side, when it was shortened
};

// One side of a sync: a host tree or a directory of a volume.
struct SyncSide {
    std::string host;               // host root, when not an image
    std::unique_ptr<DiskImage> img;
    Volume* vol = nullptr;
    std::string path;               // directory inside the volume

    std::string host_of(const std::string& rel) const {
        std::string out = host;
        for (const auto& part : split_path(rel)) out = host_join(out, part);
        return out;
    }
    std::string amiga_of(const std::string& rel) const { return join_path(path, rel); }

    std::vector<uint8_t> read(const std::string& rel) const {
        return vol ? read_all(*vol, amiga_of(rel)) : read_host_file(host_of(rel));
    }
};

// Relative paths are keyed in Amiga form (Latin-1, '/') on both sides.
std::map<std::string, SyncItem> sync_items(const SyncSide& side) {
    std::map<std::string, SyncItem> items;
    if (side.vol) {
        const auto root = lookup(*side.vol, side.path);
        if (!root) return items;
        if (root->is_file()) {
            items[""] = {false, root->size, stamp_or_epoch(root->mtime_unix)};
            return items;
        }
        walk(*side.vol, side.path, [&](const std::string& rel, const Entry& e) {
            if (e.is_dir())
                items[join_path(rel, e.name_str())] = {true, 0, stamp_or_epoch(e.mtime_unix)};
            else if (e.is_file())
                items[join_path(rel, e.name_str())] = {false, e.size, stamp_or_epoch(e.mtime_unix)};
        });
        return items;
    }
    if (host_is_file(side.host)) {
        items[""] = {false, stdfs::file_size(host_path(side.host)), host_stamp(side.host)};
        return items;
    }
    if (!host_is_dir(side.host)) return items;
    for (const auto& entry : stdfs::recursive_directory_iterator(host_path(side.host))) {
        std::string rel;
        for (const auto& part : stdfs::relative(entry.path(), host_path(side.host)))
            rel = join_path(rel, utf8_to_amiga(utf8_of(part)));
        const std::string host = utf8_of(entry.path());
        if (entry.is_directory())
            items[rel] = {true, 0, host_stamp(host)};
        else if (entry.is_regular_file())
            items[rel] = {false, entry.file_size(), host_stamp(host)};
    }
    return items;
}

// Host names are UTF-8: undo the Latin-1 keys when building host paths.
std::string host_rel(const std::string& rel) { return amiga_to_utf8(rel); }

} // namespace

int cmd_sync(const std::string& src_arg, const std::string& dst_arg, const SyncOptions& options) {
    const ImageArg a = parse_image_arg(src_arg);
    const ImageArg b = parse_image_arg(dst_arg);
    if (a.vol.empty() && b.vol.empty())
        return fail("standard host-to-host sync. Please use rsync or other native tools.");

    SyncSide src, dst;
    std::error_code ec;
    const bool same_image = !a.vol.empty() && !b.vol.empty() &&
                            stdfs::equivalent(host_path(a.image), host_path(b.image), ec);
    auto attach = [](SyncSide& side, DiskImage& img, const std::string& vol_spec) {
        const Spec spec = split_spec(vol_spec);
        side.vol = find_volume(img, spec.volume).mount();
        side.path = clean_path(spec.path);
    };
    if (!b.vol.empty()) {
        dst.img = open_image(b.image, !options.dry_run);
        attach(dst, *dst.img, b.vol);
    } else {
        dst.host = b.image;
    }
    if (!a.vol.empty()) {
        if (!same_image) src.img = open_image(a.image);
        attach(src, same_image ? *dst.img : *src.img, a.vol);
    } else {
        src.host = a.image;
    }

    auto src_items = sync_items(src);
    if (src_items.empty()) return fail("source path not found or empty.");
    for (auto& [rel, item] : src_items) item.own = rel;
    // names too long for the destination volume are shortened, as put does
    if (dst.vol) {
        std::map<std::string, SyncItem> fitted;
        for (const auto& [rel, item] : src_items) {
            std::string shorter;
            for (const auto& part : split_path(rel))
                shorter = join_path(shorter, truncate_name(part, dst.vol->name_limit()));
            const auto [it, added] = fitted.emplace(shorter, item);
            if (!added)
                std::cerr << "warning: skipping " << amiga_to_utf8(rel) << ": same short name as "
                          << amiga_to_utf8(it->second.own) << "\n";
        }
        src_items = std::move(fitted);
    }
    const auto dst_items = sync_items(dst);

    // find the destination item for a source name, ignoring case inside images
    auto find_in = [](const std::map<std::string, SyncItem>& items, const std::string& rel,
                      bool fold) -> std::optional<std::string> {
        if (items.count(rel)) return rel;
        if (fold)
            for (const auto& [name, item] : items)
                if (same_name(name, rel)) return name;
        return std::nullopt;
    };
    const bool fold = src.vol || dst.vol;

    auto changed = [&](const SyncItem& s, const std::string& other,
                       const SyncItem& d) {
        if (options.checksum) return src.read(src.vol ? s.own : host_rel(s.own)) !=
                                     dst.read(dst.vol ? other : host_rel(other));
        if (s.size != d.size) return true;
        if (options.update) return s.mtime > d.mtime;
        return s.mtime != d.mtime;
    };

    std::vector<std::pair<std::string, bool>> to_delete;  // (name, is directory)
    std::vector<std::string> to_create;
    std::vector<std::pair<std::string, const char*>> to_copy;

    if (options.del)
        for (auto it = dst_items.rbegin(); it != dst_items.rend(); ++it)
            if (!find_in(src_items, it->first, fold)) to_delete.emplace_back(it->first, it->second.dir);

    for (const auto& [rel, item] : src_items) {
        const auto other = find_in(dst_items, rel, fold);
        if (item.dir && !rel.empty()) {
            if (!other) {
                to_create.push_back(rel);
            } else if (!dst_items.at(*other).dir) {
                to_delete.emplace_back(*other, false);
                to_create.push_back(rel);
            }
        } else if (!other) {
            to_copy.emplace_back(rel, "create");
        } else if (dst_items.at(*other).dir && !rel.empty()) {
            to_delete.emplace_back(*other, true);
            to_copy.emplace_back(rel, "create");
        } else if (changed(item, *other, dst_items.at(*other))) {
            to_copy.emplace_back(rel, "update");
        }
    }

    uint32_t deleted = 0;
    for (const auto& [rel, was_dir] : to_delete) {
        const std::string name = amiga_to_utf8(rel);
        if (options.dry_run) {
            say(format("[DRY RUN] delete %s: %s", was_dir ? "directory" : "file", name.c_str()));
        } else if (dst.vol) {
            if (lookup(*dst.vol, dst.amiga_of(rel))) dst.vol->delete_path(dst.amiga_of(rel), true);
            say("deleted from image: " + name);
        } else {
            stdfs::remove_all(host_path(dst.host_of(host_rel(rel))));
            say("deleted from host: " + name);
        }
        ++deleted;
    }

    uint32_t created = 0;
    for (const auto& rel : to_create) {
        const std::string name = amiga_to_utf8(rel);
        if (options.dry_run) {
            say("[DRY RUN] create directory: " + name);
        } else if (dst.vol) {
            dst.vol->makedirs(dst.amiga_of(rel));
            say("created directory in image: " + name);
        } else {
            stdfs::create_directories(host_path(dst.host_of(host_rel(rel))));
            say("created directory on host: " + name);
        }
        ++created;
    }

    uint32_t copied = 0;
    uint64_t copied_bytes = 0;
    const auto start = std::chrono::steady_clock::now();
    {
        std::unique_ptr<BulkGuard> guard;
        if (dst.vol && !options.dry_run) guard = bulk_guard(*dst.vol, options.bulk);
        for (const auto& [rel, op] : to_copy) {
            const std::string name = amiga_to_utf8(rel);
            if (options.dry_run) {
                const SyncItem& item = src_items.at(rel);
                say(format("[DRY RUN] %s file: %s (%s)", op, name.c_str(),
                           human_size(item.size).c_str()));
                ++copied;
                copied_bytes += item.size;
                continue;
            }
            const std::string& own = src_items.at(rel).own;
            const auto data = src.read(src.vol ? own : host_rel(own));
            if (dst.vol) {
                WriteParams params;
                if (src.vol)
                    params = params_from(resolve(*src.vol, src.amiga_of(own)));
                else
                    params.mtime = src_items.at(rel).mtime;
                const std::string target = dst.amiga_of(rel);
                const size_t slash = target.rfind('/');
                if (slash != std::string::npos) dst.vol->makedirs(target.substr(0, slash));
                dst.vol->write_file(target, data, params);
            } else {
                const std::string target = dst.host_of(host_rel(rel));
                const auto parent = host_path(target).parent_path();
                if (!parent.empty()) stdfs::create_directories(parent);
                write_host_file(target, data);
                set_host_mtime(target, src_items.at(rel).mtime);
            }
            say(format("synced: %s (%s)", name.c_str(), human_size(data.size()).c_str()));
            ++copied;
            copied_bytes += data.size();
        }
    }

    if (options.dry_run) {
        say(format("\n[DRY RUN] Summary: would sync %u files (%s), create %u directories, "
                   "delete %u items.", copied, human_size(copied_bytes).c_str(), created, deleted));
    } else {
        print_transfer_stats(copied, created, copied_bytes, seconds_since(start));
        if (deleted) say(format("Deleted %u extraneous items from destination.", deleted));
    }
    return 0;
}

// ------------------------------------------------------------- bench

int cmd_bench(const std::string& image, const std::string& path, uint64_t limit_files,
              uint64_t limit_bytes, const std::string& filter) {
    const ImageArg arg = parse_image_arg(image);
    auto img = open_image(arg.image);
    const Spec spec = join_spec(arg.vol, path);
    Volume& vol = *find_volume(*img, spec.volume).mount();

    const auto start = std::chrono::steady_clock::now();
    uint64_t bytes = 0, files = 0;
    bool done = false;
    say("Benchmarking read on " + amiga_to_utf8(vol.get_label()) + "...");
    const std::string wanted = utf8_to_amiga(filter);
    walk(vol, spec.path, [&](const std::string& rel, const Entry& e) {
        if (done || !e.is_file()) return;
        if (!wanted.empty() && e.name_str().find(wanted) == std::string::npos) return;
        if (limit_files && files >= limit_files) {
            done = true;
            return;
        }
        const std::string name = join_path(join_path(spec.path, rel), e.name_str());
        try {
            vol.read_file(name, [&](std::span<const uint8_t> chunk) { bytes += chunk.size(); });
        } catch (const std::exception& ex) {
            std::cerr << "error reading " << amiga_to_utf8(name) << ": " << ex.what() << "\n";
        }
        ++files;
        if (limit_bytes && bytes >= limit_bytes) done = true;
    });
    const double elapsed = seconds_since(start);
    say(format("Read %llu files, %llu bytes in %.4f seconds.",
               static_cast<unsigned long long>(files), static_cast<unsigned long long>(bytes),
               elapsed));
    if (elapsed > 0) say(format("Throughput: %.2f MB/s", bytes / elapsed / 1024 / 1024));
    return 0;
}

// ------------------------------------------------------------- mkdir / rm / mv

int cmd_mkdir(const std::string& image, const std::string& volume, bool parents) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image, true);
    const Spec spec = split_spec(arg.vol);
    Volume& vol = *find_volume(*img, spec.volume).mount();
    if (parents) vol.makedirs(spec.path);
    else vol.mkdir(spec.path);
    say("created " + image);
    return 0;
}

int cmd_rm(const std::string& image, const std::string& volume, bool recursive, bool force) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image, true);
    const Spec spec = split_spec(arg.vol);
    Volume& vol = *find_volume(*img, spec.volume).mount();
    if (force && !lookup(vol, spec.path)) return 0;
    vol.delete_path(spec.path, recursive);
    say("deleted " + image);
    return 0;
}

int cmd_mv(const std::string& src_arg, const std::string& dst_arg) {
    const ImageArg a = parse_image_arg(src_arg);
    ImageArg b = parse_image_arg(dst_arg);
    // a bare destination is a path on the source volume
    const bool bare = b.vol.empty() && b.image == dst_arg && !host_exists(dst_arg);
    if (!bare && b.image != a.image) return fail("mv works within one image");

    auto img = open_image(a.image, true);
    const Spec from = split_spec(a.vol);
    VolumeRef& ref = find_volume(*img, from.volume);
    std::string target;
    if (bare) {
        target = utf8_to_amiga(dst_arg);
    } else {
        const Spec to = split_spec(b.vol);
        if (&find_volume(*img, to.volume) != &ref) return fail("mv works within one volume");
        target = to.path;
    }
    ref.mount()->rename(from.path, target);
    say("renamed " + src_arg + " -> " + dst_arg);
    return 0;
}

int cmd_mv_in(const std::string& image, const std::string& volume, const std::string& src,
              const std::string& dst) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image, true);
    Volume& vol = *find_volume(*img, split_spec(arg.vol).volume).mount();
    vol.rename(utf8_to_amiga(src), utf8_to_amiga(dst));
    say("renamed " + src + " -> " + dst);
    return 0;
}

// ------------------------------------------------------------- check / repair

int cmd_check(const std::string& image, const std::string& volume, bool deep) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image);
    std::vector<VolumeRef*> volumes;
    if (!arg.vol.empty()) volumes.push_back(&find_volume(*img, split_spec(arg.vol).volume));
    else
        for (const auto& v : img->volumes()) volumes.push_back(v.get());

    int rc = 0;
    for (VolumeRef* v : volumes) {
        Volume* vol = nullptr;
        try {
            vol = v->mount();
        } catch (const std::exception& ex) {
            say(v->name() + ": cannot mount: " + ex.what());
            rc = 1;
            continue;
        }
        const CheckReport rep = vol->check(deep);
        const std::string used =
            rep.used_blocks ? format("%u blocks used", rep.used_blocks) : "structure only";
        say(format("%s (%s): %s  -- %u files, %u dirs, %s", v->name().c_str(),
                   amiga_to_utf8(vol->get_label()).c_str(), rep.ok ? "OK" : "ERRORS", rep.files,
                   rep.dirs, used.c_str()));
        for (const auto& w : rep.warnings) say("  warning: " + amiga_to_utf8(w));
        for (const auto& e : rep.errors) say("  error: " + amiga_to_utf8(e));
        if (!rep.ok) rc = 1;
    }
    return rc;
}

int cmd_repair(const std::string& image, const std::string& volume, bool deep, bool write) {
    const ImageArg arg = parse_image_arg(image, volume);
    if (!host_exists(arg.image)) throw ImageError("no such file: " + arg.image);
    // every fix is applied to a RAM overlay first and checked there
    auto overlay = std::make_shared<OverlayBlockDevice>(open_blkdev(arg.image, true));
    DiskImage sim(overlay, arg.image, true);
    std::vector<VolumeRef*> volumes;
    if (!arg.vol.empty()) volumes.push_back(&find_volume(sim, split_spec(arg.vol).volume));
    else
        for (const auto& v : sim.volumes()) volumes.push_back(v.get());

    int rc = 0;
    bool touched = false;
    for (VolumeRef* v : volumes) {
        Volume* mounted = nullptr;
        try {
            mounted = v->mount();
        } catch (const std::exception& ex) {
            say(v->name() + ": cannot mount: " + ex.what());
            rc = 1;
            continue;
        }
        try {
            Volume& vol = *mounted;
            const std::string label = amiga_to_utf8(vol.get_label());
            const RepairStats* stats = vol.repair_stats();
            if (!stats) {
                say(format("%s (%s): %s volumes are read-only here -- use the original handler "
                           "(or SFSsalv/pfsDoctor) to repair",
                           v->name().c_str(), label.c_str(), vol.get_info().filesystem.c_str()));
                continue;
            }
            const CheckReport before = vol.check(false);
            const uint64_t free_before = vol.get_info().free_bytes;
            const size_t dirty_before = overlay->dirty_blocks().size();
            const uint32_t fixes = vol.repair(true);
            const CheckReport after = vol.check(deep);
            const uint64_t free_after = vol.get_info().free_bytes;
            touched = touched || fixes || overlay->dirty_blocks().size() != dirty_before;
            say(format("%s (%s): %u blocks in tree, %u in-use-but-free fixed, %u lost blocks "
                       "reclaimed", v->name().c_str(), label.c_str(), stats->used_blocks,
                       stats->alloc_missing, stats->lost_blocks));
            say(format("  check: %zu errors, %zu warnings before -> %zu errors, %zu warnings "
                       "after (simulated); free space %s -> %s",
                       before.errors.size(), before.warnings.size(), after.errors.size(),
                       after.warnings.size(), human_size(free_before).c_str(),
                       human_size(free_after).c_str()));
            if (!after.ok) {
                say("  simulation still has errors -- NOT safe to write");
                rc = 1;
            }
        } catch (const std::exception& ex) {
            say(v->name() + ": cannot repair: " + ex.what());
            rc = 1;
        }
    }
    if (rc == 0 && touched && write) {
        if (!commit_overlay(*overlay, arg.image)) return 1;
    } else if (touched && !write) {
        say("dry run complete (" + human_size(overlay->dirty_bytes()) +
            " of changes simulated and verified). Use --write to apply.");
    } else if (!touched) {
        say("nothing to repair");
    }
    return rc;
}

// ------------------------------------------------------------- create / format / bootblock

int cmd_create(const std::string& image, const CreateOptions& options) {
    if (host_exists(image) && !options.force) return fail(image + " exists (use --force)");
    uint64_t size = ADF_SIZE_DD;
    if (!options.adf) {
        size = parse_size(options.size);
        size -= size % 512;
        if (size < 512 * 1024) return fail("minimum image size is 512K");
    }
    {
        std::ofstream out(host_path(image), std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + image);
    }
    stdfs::resize_file(host_path(image), size);  // sparse where the host filesystem supports it
    say("created " + image + " (" + human_size(size) + ")");

    if (!options.layout.empty()) {
        std::string layout = options.layout;
        std::string lower = layout;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (lower == "default") layout = "DH0:*:ffs-intl:Empty:boot";
        {
            auto dev = open_blkdev(image, false);
            auto rdisk = RDisk::create(dev);
            const RDBlock& r = *rdisk->rdsk();
            say("initialized RDB: " +
                human_size(uint64_t(r.hi_cylinder - r.lo_cylinder + 1) * r.cyl_blocks *
                           r.block_bytes) + " partitionable");
        }
        auto split = [](const std::string& text, char sep) {
            std::vector<std::string> out(1);
            for (char c : text) {
                if (c == sep) out.emplace_back();
                else out.back() += c;
            }
            return out;
        };
        auto is_word = [](std::string s, const char* word) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            return s == word;
        };
        for (const auto& item : split(layout, ',')) {
            if (item.find_first_not_of(" \t") == std::string::npos) continue;
            const auto fields = split(item, ':');
            const std::string name = fields[0];
            const std::string size_str = fields.size() > 1 ? fields[1] : "*";
            const std::string dostype = fields.size() > 2 ? fields[2] : "ffs-intl";
            std::string label = fields.size() > 3 ? fields[3] : "";
            bool bootable = fields.size() > 4 && is_word(fields[4], "boot");
            if (!bootable && is_word(label, "boot")) {
                bootable = true;
                label.clear();
            }
            const uint64_t part_size =
                size_str == "*" || is_word(size_str, "auto") ? 0 : parse_size(size_str);
            {
                auto img = open_image(image, true);
                const Partition* part = img->rdisk()->add_partition(
                    name, part_size, dostype_or(dostype, kFfsIntl), 1, bootable, 0);
                say("added " + part->drv_name() + ": " + human_size(part->get_byte_size()) + ", " +
                    part->get_dos_type_str());
            }
            if (!label.empty()) {
                const int rc = cmd_format(image, name, label, "");
                if (rc) return rc;
            }
        }
        return 0;
    }

    if (!options.format_label.empty()) {
        const std::string dostype =
            !options.dostype.empty() ? options.dostype : (options.adf ? "ofs" : "ffs-intl");
        return cmd_format(image, "", options.format_label, dostype);
    }
    return 0;
}

int cmd_format(const std::string& image, const std::string& volume, const std::string& label,
               const std::string& dostype) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image, true);
    VolumeRef& ref = find_volume(*img, split_spec(arg.vol).volume);
    const Partition* part = ref.partition();
    const uint32_t dos_type = dostype_or(dostype, part ? part->dos_env().dos_type : kFfsIntl);

    uint32_t spb = 1, reserved = 2;
    std::optional<DosEnvec> env;
    if (part) {
        env = part->dos_env();
        spb = std::max<uint32_t>(env->sec_per_blk, 1);
        reserved = env->reserved;
    }
    auto engine = create_engine_for_dostype(ref.create_blkdev(), dos_type, spb, reserved, env);
    engine->format(utf8_to_amiga(label), dos_type);
    engine->open();
    const VolumeInfo info = engine->get_info();
    say(format("formatted %s as %s (%s, %s free)", ref.name().c_str(),
               quoted(amiga_to_utf8(info.label)).c_str(), info.dos_type.c_str(),
               human_size(info.free_bytes).c_str()));
    return 0;
}

int cmd_bootblock(const std::string& image, const std::string& volume, const std::string& bootcode) {
    const ImageArg arg = parse_image_arg(image, volume);
    auto img = open_image(arg.image, true);
    VolumeRef& ref = find_volume(*img, split_spec(arg.vol).volume);
    const auto payload = read_host_file(bootcode);
    auto dev = ref.create_blkdev();
    const size_t size = dev->sector_size() * 2;  // the bootblock is two blocks
    if (payload.size() > size - 12)
        return fail(format("bootcode payload too large (%zu > %zu bytes)", payload.size(), size - 12));

    std::vector<uint8_t> block(size, 0);
    write_be32(block, 0, ref.partition() ? ref.partition()->dos_env().dos_type : kFfsIntl);
    std::copy(payload.begin(), payload.end(), block.begin() + 12);
    uint64_t acc = 0;
    for (size_t i = 0; i < size; i += 4) {
        if (i == 4) continue;  // the checksum itself
        acc += read_be32(block, i);
        if (acc > 0xFFFFFFFFULL) acc = (acc & 0xFFFFFFFFULL) + 1;
    }
    const uint32_t checksum = static_cast<uint32_t>(~acc);
    write_be32(block, 4, checksum);
    dev->write(0, block);
    say(format("installed bootblock (%zu bytes, checksum 0x%08X) to %s", payload.size(), checksum,
               ref.name().c_str()));
    return 0;
}

// ------------------------------------------------------------- RDB

int cmd_rdb_init(const std::string& image, uint32_t sectors, uint32_t heads, uint32_t rdb_cyls,
                 bool force) {
    if (!host_exists(image)) throw ImageError("no such file: " + image);
    auto dev = open_blkdev(image, false);
    if (RDisk::peek(dev) && !force) return fail("image already has an RDB (use --force)");
    auto rdisk = RDisk::create(dev, sectors, heads, rdb_cyls);
    const RDBlock& r = *rdisk->rdsk();
    say(format("initialized RDB: %u cylinders x %u blocks (%s partitionable)", r.cylinders,
               r.cyl_blocks,
               human_size(uint64_t(r.hi_cylinder - r.lo_cylinder + 1) * r.cyl_blocks *
                          r.block_bytes).c_str()));
    return 0;
}

int cmd_part_add(const std::string& image, const std::string& name, const PartAddOptions& options) {
    uint32_t dos_type = 0;
    {
        auto img = open_image(image, true);
        if (!img->rdisk()) return fail("image has no RDB (run rdb-init first)");
        dos_type = dostype_or(options.dostype, kFfsIntl);
        if (options.bs < 512 || options.bs % 512 || options.bs > 32768)
            return fail("block size must be a multiple of 512 (512..32768 bytes)");
        const Partition* part = img->rdisk()->add_partition(
            name, options.size.empty() ? 0 : parse_size(options.size), dos_type,
            static_cast<uint32_t>(options.bs / 512), options.bootable, options.pri);
        say(format("added %s: cyl %u-%u, %s, %s bs=%u", part->drv_name().c_str(),
                   part->dos_env().low_cyl, part->dos_env().high_cyl,
                   human_size(part->get_byte_size()).c_str(), part->get_dos_type_str().c_str(),
                   part->get_block_size()));

        // a dostype the ROM cannot serve needs its handler embedded in the RDB
        if ((dos_type >> 8) != 0x444F53 && !options.no_auto_fs) {
            const std::string type_str = part->get_dos_type_str();
            bool have = false;
            for (const auto& f : img->rdisk()->filesystems())
                have = have || f->fshd_blk().type == dos_type;
            if (!have) {
                if (const auto driver = collection_lookup(dos_type)) {
                    try {
                        const FileSystem& added = embed_driver(
                            *img->rdisk(), driver->path, dos_type,
                            std::pair(driver->version, driver->revision), 0x180);
                        say("embedded " + added.get_dos_type_str() + " driver " + driver->name +
                            " v" + added.get_version_string() + " from collection");
                    } catch (const std::exception& ex) {
                        std::cerr << "warning: could not embed driver: " << ex.what() << "\n";
                    }
                } else {
                    say("note: no " + type_str + " driver in the RDB or collection -- the "
                        "partition will not boot on a real machine (use fs-add)");
                }
            }
        }
    }
    if (!options.format_label.empty())
        return cmd_format(image, name, options.format_label, format("0x%08X", dos_type));
    return 0;
}

int cmd_part_del(const std::string& image, const std::string& name, bool write) {
    if (!host_exists(image)) throw ImageError("no such file: " + image);
    auto overlay = std::make_shared<OverlayBlockDevice>(open_blkdev(image, true));
    {
        DiskImage sim(overlay, image, true);
        if (!sim.rdisk()) return fail("image has no RDB");
        const Partition* target = nullptr;
        for (const auto& p : sim.rdisk()->partitions())
            if (same_name(p->drv_name(), name)) target = p.get();
        if (!target) return fail("no partition " + quoted(name));
        const std::string drive = target->drv_name();
        say(format("will delete %s: cyl %u-%u, %s, %s (partition entry only; data blocks stay "
                   "on disk and rdb-scan can recover them)",
                   drive.c_str(), target->dos_env().low_cyl, target->dos_env().high_cyl,
                   human_size(target->get_byte_size()).c_str(),
                   target->get_dos_type_str().c_str()));
        sim.rdisk()->delete_partition(drive);
    }
    DiskImage after(overlay, image, true);
    say("simulated result -- remaining volumes:");
    const bool has_volumes = after.rdisk() && !after.rdisk()->partitions().empty();
    bool all_ok = true;
    if (has_volumes) {
        const auto [lines, ok] = volume_report(after, false);
        print_report(lines);
        all_ok = ok;
    } else {
        say("  (none)");
    }
    if (!all_ok) {
        std::cerr << "simulation shows problems -- NOT safe to write\n";
        return 1;
    }
    if (!write) {
        say("dry run complete. Use --write to apply.");
        return 0;
    }
    return commit_overlay(*overlay, image) ? 0 : 1;
}

int cmd_rdb_scan(const std::string& image, uint64_t rdb_area_secs, bool progress) {
    const ImageArg arg = parse_image_arg(image);
    if (!host_exists(arg.image)) throw ImageError("no such file: " + arg.image);
    auto dev = open_blkdev(arg.image, true);
    if (RDisk::peek(dev)) say("note: image still has a valid RDB; scan continues anyway");
    std::function<void(uint64_t, uint64_t)> report;
    if (progress)
        report = [](uint64_t done, uint64_t total) {
            if (total) std::cerr << "\r  scanning... " << done * 100 / total << "%";
        };
    const auto [candidates, notes] = Rescue::scan(dev, rdb_area_secs, report);
    if (progress) std::cerr << "\n";
    for (const auto& n : notes) say("note: " + n);
    if (candidates.empty()) return 1;
    say("recovered partition candidates:");
    for (const auto& c : candidates) say("  " + describe(c));
    say("run 'amidisk rdb-rebuild " + arg.image + " --write' to rebuild the RDB");
    return 0;
}

int cmd_rdb_rebuild(const std::string& image, bool write, const std::string& backup, bool deep) {
    if (!host_exists(image)) throw ImageError("no such file: " + image);
    auto base = open_blkdev(image, true);  // the base is never written directly
    {
        DiskImage before(base, image);
        size_t mountable = 0;
        for (const auto& v : before.volumes()) {
            try {
                v->mount();
                ++mountable;
            } catch (const std::exception&) {
            }
        }
        say(format("before: image kind '%s', %zu mountable volume(s)", before.kind().c_str(),
                   mountable));
    }
    const auto [candidates, notes] = Rescue::scan(base);
    for (const auto& n : notes) say("note: " + n);
    if (candidates.empty()) return fail("no partitions found to rebuild");
    say("evidence found:");
    for (const auto& c : candidates) say("  " + describe(c));

    // simulate the whole rebuild on a RAM overlay and inspect the result
    auto overlay = std::make_shared<OverlayBlockDevice>(base);
    Rescue::rebuild(overlay, candidates);
    bool all_ok = true;
    {
        DiskImage sim(overlay, image, true);
        say("simulated result (" + human_size(overlay->dirty_bytes()) +
            " of changes, nothing written yet):");
        const auto [lines, ok] = volume_report(sim, true, deep);
        print_report(lines);
        all_ok = ok;
    }
    if (!all_ok) {
        std::cerr << "simulation shows problems -- NOT safe to write\n";
        return 1;
    }
    if (!write) {
        say("dry run complete: all volumes verified in simulation. Use --write to apply.");
        return 0;
    }
    if (!commit_overlay(*overlay, image, backup.empty() ? image + ".rdb-backup.bin" : backup))
        return 1;
    auto img = open_image(image);  // final proof on the real image
    const auto [lines, ok] = volume_report(*img, false);
    say("post-commit verification:");
    print_report(lines);
    return ok ? 0 : 1;
}

// ------------------------------------------------------------- filesystem drivers

int cmd_fs_add(const std::string& image, const std::string& driver, const std::string& dostype,
               const std::string& version, std::optional<uint16_t> revision,
               const std::string& patch_flags) {
    auto img = open_image(image, true);
    if (!img->rdisk()) return fail("image has no RDB (run rdb-init first)");
    if (dostype.empty()) return fail("--dostype is required");
    const uint32_t dos_type = dostype_or(dostype, 0);
    std::optional<std::pair<uint16_t, uint16_t>> ver;
    if (!version.empty()) {
        unsigned major = 0, minor = revision.value_or(0);
        if (std::sscanf(version.c_str(), "%u.%u", &major, &minor) < 1 || major > 0xFFFF ||
            minor > 0xFFFF)
            return fail("invalid --version " + quoted(version) + " (use M.R)");
        ver = std::pair<uint16_t, uint16_t>(major, minor);
    }
    const FileSystem& added = embed_driver(*img->rdisk(), driver, dos_type, ver,
                                           std::stoul(patch_flags, nullptr, 0));
    const uint64_t size = stdfs::file_size(host_path(driver));
    say(format("embedded %s v%s (%llu bytes, %llu LSEG blocks)", added.get_dos_type_str().c_str(),
               added.get_version_string().c_str(), static_cast<unsigned long long>(size),
               static_cast<unsigned long long>((size + 491) / 492)));
    return 0;
}

int cmd_fs_extract(const std::string& image, std::optional<uint32_t> num, const std::string& out,
                   const std::string& dostype) {
    auto img = open_image(image);
    if (!img->rdisk()) return fail("image has no RDB");
    if (img->rdisk()->filesystems().empty()) return fail("RDB carries no embedded filesystems");
    const uint32_t wanted = dostype.empty() ? 0 : dostype_or(dostype, 0);
    size_t written = 0;
    for (const auto& f : img->rdisk()->filesystems()) {
        if (num && f->num() != *num) continue;
        if (wanted && f->fshd_blk().type != wanted) continue;
        const auto data = f->get_data();
        std::string name = out;
        if (name.empty()) {
            std::string type = f->get_dos_type_str();
            std::replace(type.begin(), type.end(), '\\', '_');
            name = type + "_v" + f->get_version_string() + ".fs";
        }
        write_host_file(name, data);
        say(format("wrote %s (%zu bytes, %s v%s)", name.c_str(), data.size(),
                   f->get_dos_type_str().c_str(), f->get_version_string().c_str()));
        ++written;
    }
    return written ? 0 : fail("no matching filesystem in the RDB");
}

} // namespace amidisk::cli
