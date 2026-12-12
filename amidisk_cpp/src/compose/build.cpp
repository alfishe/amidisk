#include "compose/compose.h"
#include "compose/hostpath.h"

#include "blkdev/blkdev.h"
#include "blkdev/bulk_cache.h"
#include "cli_util.h"
#include "commands.h"
#include "fs/meta_cache.h"
#include "fs/volume.h"
#include "image.h"
#include "rdb/rdisk.h"

#include <deque>
#include <filesystem>
#include <fstream>

namespace amidisk::compose {

namespace stdfs = std::filesystem;

namespace {

// Every date the engines write while it lives is the descriptor's fixed time.
class FixedClock {
public:
    explicit FixedClock(const std::optional<int64_t>& unix_time) {
        prev_ = meta::fixed_amiga_now().load();
        if (unix_time) meta::fixed_amiga_now() = meta::from_unix(*unix_time);
    }
    ~FixedClock() { meta::fixed_amiga_now() = prev_; }

private:
    int64_t prev_;
};

std::vector<uint8_t> read_host(const std::string& path, uint64_t expect) {
    std::ifstream in(to_path(path), std::ios::binary);
    if (!in) throw ComposeError("cannot read " + path);
    std::vector<uint8_t> data(expect);
    in.read(reinterpret_cast<char*>(data.data()), std::streamsize(expect));
    if (uint64_t(in.gcount()) != expect)
        throw ComposeError(path + " changed size since the scan");
    return data;
}

std::string join(const std::string& dir, const std::string& name) {
    return dir.empty() ? name : dir + "/" + name;
}

// Directories breadth-first, then files, each level byte-wise by name: the
// same inputs give the same block allocation.
void fill(Volume& vol, const Node& root, const PartitionSpec& part, const BuildOptions& o,
          Sources& sources, UnionReport& report) {
    std::deque<std::pair<const Node*, std::string>> dirs{{&root, ""}};
    std::vector<std::pair<const Node*, std::string>> files, links, made_dirs;
    while (!dirs.empty()) {
        auto [d, path] = dirs.front();
        dirs.pop_front();
        for (const Node* c : ordered_children(*d)) {
            const std::string p = join(path, c->name);
            if (c->is_dir) {
                WriteParams wp;
                wp.protect = c->protect;
                wp.comment = c->comment;
                wp.mtime = c->mtime;
                vol.mkdir_with(p, wp);
                made_dirs.emplace_back(c, p);
                dirs.emplace_back(c, p);
            } else if (!c->softlink.empty()) {
                links.emplace_back(c, p);
            } else {
                files.emplace_back(c, p);
            }
        }
    }
    uint64_t done = 0;
    for (const auto& [f, p] : files) {
        WriteParams wp;
        wp.protect = f->protect;
        wp.comment = f->comment;
        wp.mtime = f->mtime;
        std::vector<uint8_t> data;
        if (!f->src_path.empty()) {
            Volume* src = sources.opened(f->layer);
            if (!src) throw ComposeError(part.name + ": layer source not open");
            data.reserve(f->size);
            src->read_file(f->src_path, [&](std::span<const uint8_t> c) {
                data.insert(data.end(), c.begin(), c.end());
            });
        } else {
            data = read_host(f->host_path, f->size);
        }
        try {
            vol.write_file(p, data, wp);
        } catch (const std::exception& e) {
            throw ComposeError(part.name + ":" + amiga_to_utf8(p) + ": " + e.what());
        }
        if (o.log && ++done % 1000 == 0)
            o.log(part.name + ": " + std::to_string(done) + "/" + std::to_string(files.size()) +
                  " files");
    }
    for (const auto& [n, p] : links) {
        bool made = false;
        try {
            made = make_softlink(vol, p, n->softlink);
        } catch (const std::exception& e) {
            throw ComposeError(part.name + ":" + amiga_to_utf8(p) + ": " + e.what());
        }
        if (!made)
            report.lines.push_back("skip " + part.name + ":" + amiga_to_utf8(p) +
                                   ": a soft link, which " + vol.dos_type_str() +
                                   " cannot store here");
    }
    // Folder dates last, deepest first: every write into a folder dated it
    // "now", as the handlers do.
    for (auto it = made_dirs.rbegin(); it != made_dirs.rend(); ++it) {
        if (it->first->mtime && !vol.set_date(it->second, it->first->mtime)) {
            report.lines.push_back("note " + part.name + ": " + vol.dos_type_str() +
                                   " folder dates are not set by this build");
            break;
        }
    }
}

std::vector<uint8_t> read_all(const std::string& path) {
    std::ifstream in(to_path(path), std::ios::binary);
    if (!in) throw ComposeError("cannot read " + path);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

std::string data_dir() {
    if (const char* e = std::getenv("AMIDISK_DATA")) return e;
#ifdef AMIDISK_DATA_DIR
    return AMIDISK_DATA_DIR;
#else
    return "data";
#endif
}

// The two boot blocks of a DOS\n volume: dos type, checksum, boot code
// [code: amidisk commands.cpp cmd_bootblock].
void write_bootblock(Volume& vol, const PartitionSpec& part) {
    if ((part.dos_type & 0xFFFFFF00u) != 0x444F5300u)
        throw ComposeError(part.name + ": a boot block is only written to DOS\\n volumes "
                                       "(the others keep their own first blocks)");
    std::string file = part.bootblock;
    if (file == "1x" || file == "2x3x")
        file = from_path(to_path(data_dir()) / "bootblocks" / ("std_boot_" + file + ".bin"));
    const auto payload = read_all(file);
    auto& dev = vol.blkdev_ref();
    const size_t size = dev->sector_size() * 2;
    if (payload.size() > size - 12)
        throw ComposeError(part.name + ": boot code too large (" + std::to_string(payload.size()) + " bytes)");
    std::vector<uint8_t> b(size, 0);
    auto put = [&](size_t off, uint32_t v) {
        b[off] = uint8_t(v >> 24); b[off + 1] = uint8_t(v >> 16); b[off + 2] = uint8_t(v >> 8); b[off + 3] = uint8_t(v);
    };
    put(0, part.dos_type);
    std::copy(payload.begin(), payload.end(), b.begin() + 12);
    uint64_t acc = 0;
    for (size_t i = 0; i < size; i += 4) {
        if (i == 4) continue;
        acc += uint32_t(b[i]) << 24 | uint32_t(b[i + 1]) << 16 | uint32_t(b[i + 2]) << 8 | b[i + 3];
        if (acc > 0xFFFFFFFFull) acc = (acc & 0xFFFFFFFFull) + 1;
    }
    put(4, uint32_t(~acc));
    dev->write(0, b);
}

void fill_partition(Volume& vol, const PartitionSpec& part, BuildResult& result,
                    const BuildOptions& o) {
    vol.format(part.label, part.dos_type);
    vol.open();
    NameRules rules = NameRules::for_dos_type(part.dos_type);
    rules.max_len = std::min(rules.max_len, vol.name_limit());
    UnionReport report;
    Sources sources;
    auto root = build_union(part, rules, report, &sources);
    {
        // a new image (cache builds go to a temporary name): one flush at the
        // end, not one per file (NGFS flushes at every commit)
        BulkGuard bulk(vol.blkdev_ref(), true);
        vol.set_batch(true);
        fill(vol, *root, part, o, sources, report);
        vol.set_batch(false);
    }
    vol.blkdev_ref()->flush();
    vol.open();     // reread what the bulk cache wrote
    if (!part.bootblock.empty()) write_bootblock(vol, part);
    if (o.check) {
        const CheckReport cr = vol.check(false);
        if (!cr.errors.empty())
            throw ComposeError(part.name + ": the built volume does not check: " + cr.errors.front());
    }
    if (o.log)
        o.log(part.name + ": " + std::to_string(report.files) + " files, " +
              std::to_string(report.dirs) + " folders, " + human_size(report.bytes));
    result.reports.push_back(std::move(report));
}

}  // namespace

BuildResult build_image(const DiskSpec& spec, const std::string& image_path,
                        const BuildOptions& options) {
    const stdfs::path out = to_path(image_path);
    std::error_code ec;
    if (stdfs::exists(out, ec) && !options.force)
        throw ComposeError(image_path + " exists (force to overwrite)");
    {
        std::ofstream f(out, std::ios::binary | std::ios::trunc);
        if (!f) throw ComposeError("cannot create " + image_path);
    }
    stdfs::resize_file(out, spec.size);     // sparse where the host supports it

    FixedClock clock(spec.fixed_time);
    BuildResult result;
    result.image_size = spec.size;

    if (spec.kind == DiskKind::Rdb) {
        {
            auto dev = open_blkdev(image_path, false);
            auto rdisk = RDisk::create(dev, spec.sectors, spec.heads);
            for (const auto& p : spec.partitions) {
                if (!rdisk->add_partition(p.name, p.size, p.dos_type, p.block_size / 512,
                                          p.bootable, p.boot_pri))
                    throw ComposeError(p.name + ": does not fit");
            }
            for (const auto& p : spec.partitions) {
                if (!p.fs_driver) continue;
                try {
                    cli::add_fs_driver(*rdisk, p.fs_driver->path,
                                       p.fs_driver->dos_type ? p.fs_driver->dos_type : p.dos_type,
                                       p.fs_driver->version);
                } catch (const std::exception& e) {
                    throw ComposeError(p.name + ": fs_driver: " + e.what());
                }
            }
        }
        auto img = DiskImage::open(image_path, false);
        for (const auto& p : spec.partitions) {
            VolumeRef* ref = img->get_volume(p.name);
            if (!ref || !ref->partition()) throw ComposeError(p.name + ": partition not found");
            const DosEnvec env = ref->partition()->dos_env();
            auto vol = create_engine_for_dostype(ref->create_blkdev(), p.dos_type,
                                                 std::max<uint32_t>(env.sec_per_blk, 1),
                                                 env.reserved, env);
            fill_partition(*vol, p, result, options);
        }
    } else {
        if (spec.partitions[0].fs_driver)
            throw ComposeError("fs_driver needs an RDB disk (disk.kind rdb)");
        auto dev = open_blkdev(image_path, false);
        auto vol = create_engine_for_dostype(dev, spec.partitions[0].dos_type);
        fill_partition(*vol, spec.partitions[0], result, options);
    }
    return result;
}

}  // namespace amidisk::compose
