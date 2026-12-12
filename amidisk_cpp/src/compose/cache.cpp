#include "compose/compose.h"
#include "compose/hostpath.h"

#include "blkdev/image_file.h"
#include "blkdev/overlay.h"
#include "md5.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace amidisk::compose {

namespace stdfs = std::filesystem;

namespace {

void stat_line(std::ostringstream& o, const std::string& tag, const std::string& path) {
    struct stat st{};
    o << tag << ' ' << path;
    if (path.empty()) {
        o << " -\n";
        return;
    }
#ifdef _WIN32
    struct _stat64 w{};
    if (_wstat64(to_path(path).c_str(), &w) == 0) o << ' ' << w.st_size << ' ' << w.st_mtime;
#else
    if (::stat(path.c_str(), &st) == 0) o << ' ' << st.st_size << ' ' << st.st_mtime;
#endif
    else o << " missing";
    o << '\n';
}

bool sidecar_name(const std::string& n) {
    return n == "_UAEFSDB.___" || n == ".amimeta.json" || n == ".amicompose-whiteout" ||
           (n.size() > 5 && n.compare(n.size() - 5, 5, ".uaem") == 0);
}

std::string file_md5(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), {});
    return md5_hex(d);
}

// Names, kinds, sizes, dates (and link targets) of a folder tree; sidecar
// contents by hash.  Byte-wise order, independent of the host's listing.
void scan_folder(std::ostringstream& o, const stdfs::path& dir, const std::string& rel) {
    std::error_code ec;
    std::vector<stdfs::directory_entry> v;
    for (const auto& e : stdfs::directory_iterator(dir, ec)) v.push_back(e);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return from_path(a.path().filename()) < from_path(b.path().filename());
    });
    for (const auto& e : v) {
        const std::string n = from_path(e.path().filename());
        const std::string r = rel.empty() ? n : rel + "/" + n;
        if (n == ".amicompose-trash") continue;
        if (e.is_symlink(ec)) {
            o << "L " << r << ' ' << from_path(stdfs::read_symlink(e.path(), ec)) << '\n';
        } else if (e.is_directory(ec)) {
            struct stat st{};
            o << "D " << r;         // stat the full path; the key holds the relative one
            if (::stat(from_path(e.path()).c_str(), &st) == 0) o << ' ' << st.st_mtime;
            o << '\n';
            scan_folder(o, e.path(), r);
        } else if (sidecar_name(n)) {
            o << "M " << r << ' ' << file_md5(e.path()) << '\n';
        } else {
            struct stat st{};
            o << "F " << r;
            if (::stat(from_path(e.path()).c_str(), &st) == 0) o << ' ' << st.st_size << ' ' << st.st_mtime;
            o << '\n';
        }
    }
}

}  // namespace

std::string content_key(const DiskSpec& d) {
    std::ostringstream o;
    o << kComposeFormat << '\n'
      << "disk " << int(d.kind) << ' ' << d.size << ' ' << d.adf_hd << ' ' << d.heads << ' '
      << d.sectors << ' ' << (d.fixed_time ? std::to_string(*d.fixed_time) : "-") << '\n';
    for (const auto& p : d.partitions) {
        o << "part " << p.name << '|' << p.label << '|' << p.dos_type << '|' << p.block_size << '|'
          << p.bootable << '|' << p.boot_pri << '|' << p.size << '|' << p.utc << '\n';
        if (!p.bootblock.empty()) {
            if (p.bootblock == "1x" || p.bootblock == "2x3x") o << "boot " << p.bootblock << '\n';
            else stat_line(o, "boot", p.bootblock);
        }
        if (p.fs_driver) {
            stat_line(o, "driver", p.fs_driver->path);
            o << "driver-type " << p.fs_driver->dos_type << ' '
              << (p.fs_driver->version ? std::to_string(p.fs_driver->version->first) + "." +
                                             std::to_string(p.fs_driver->version->second)
                                       : "-")
              << '\n';
        }
        for (const auto& l : p.layers) {
            o << "layer " << l.name << '|' << l.mount << '|' << l.from << '|' << l.conflict_error << '|'
              << l.partition;
            for (const auto* list : {&l.include, &l.exclude, &l.whiteout, &l.opaque}) {
                o << "|[";
                for (const auto& x : *list) o << x << ',';
                o << ']';
            }
            o << '\n';
            if (!l.image.empty()) stat_line(o, "image", l.image);
            if (!l.archive.empty()) stat_line(o, "archive", l.archive);
            if (!l.folder.empty()) {
                stdfs::path src = to_path(l.folder);
                if (!l.from.empty()) src /= to_path(l.from);
                o << "folder " << from_path(src) << '\n';
                scan_folder(o, src, "");
            }
        }
    }
    const std::string text = o.str();
    if (const char* dump = std::getenv("AMICOMPOSE_KEY_DUMP")) {   // what the key is made of
        std::ofstream(to_path(dump), std::ios::binary) << text;
    }
    return md5_hex(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

std::string build_cached(const DiskSpec& spec, const std::string& cache_dir,
                         const BuildOptions& options, bool* built) {
    const stdfs::path dir = cache_dir.empty() ? to_path(spec.base_dir) / ".amicompose-cache"
                                              : to_path(cache_dir);
    std::error_code ec;
    stdfs::create_directories(dir, ec);
    const std::string key = content_key(spec);
    const stdfs::path image = dir / (key + ".hdf");
    if (built) *built = false;
    if (stdfs::is_regular_file(image, ec) && stdfs::file_size(image, ec) == spec.size)
        return from_path(image);
    // build beside it, then rename: a crash never leaves a half image under the key
    const stdfs::path tmp = dir / (key + ".tmp-" + std::to_string(::getpid()) + ".hdf");
    BuildOptions o = options;
    o.force = true;
    try {
        build_image(spec, from_path(tmp), o);
    } catch (...) {
        stdfs::remove(tmp, ec);
        throw;
    }
    stdfs::rename(tmp, image);
    if (built) *built = true;
    return from_path(image);
}

std::shared_ptr<BlockDevice> open_composed(const DiskSpec& spec, const std::string& cache_dir) {
    const std::string base = build_cached(spec, cache_dir);
    auto dev = std::make_shared<ImageFileBlkDev>(base, true);
    return std::make_shared<OverlayBlockDevice>(dev);
}

}  // namespace amidisk::compose
