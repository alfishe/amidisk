#pragma once

#include <cstdint>
#include <optional>
#include <string>

// The command set of the CLI. It mirrors amidisk_python/src/amidisk/cli.py:
// same arguments, same behaviour, same exit codes. Every function returns the
// process exit code and throws on errors that main() reports.
#include <utility>

namespace amidisk {
class Volume;
class RDisk;
}

namespace amidisk::cli {

// Unpack an archive (tar, tar.gz, LHA, ZIP, 7z, RAR) into `vol` at `path`;
// false when `src` is not an archive this build reads.
bool put_archive(Volume& vol, const std::string& src, const std::string& path);

// Embed a file system driver (hunk executable) into the RDB; the version
// comes from the file's $VER string when not given.
void add_fs_driver(RDisk& rdisk, const std::string& path, uint32_t dos_type,
                   std::optional<std::pair<uint16_t, uint16_t>> version);

struct CopyOptions {
    bool recursive = false;
    bool bulk = false;
    bool checksum = false;
    std::string protect;
    std::string comment;
};

struct SyncOptions {
    bool del = false;
    bool dry_run = false;
    bool update = false;
    bool checksum = false;
    bool bulk = false;
};

struct PartAddOptions {
    std::string size;
    std::string dostype;
    int64_t bs = 512;
    bool bootable = false;
    int32_t pri = 0;
    std::string format_label;
    bool no_auto_fs = false;
};

struct CreateOptions {
    std::string size = "10M";
    bool adf = false;
    std::string format_label;
    std::string dostype;
    std::string layout;
    bool force = false;
};

int cmd_info(const std::string& image, const std::string& volume, bool json, bool deep);
// `path` is the legacy separate argument; empty = take it from `image`
int cmd_ls(const std::string& image, const std::string& volume, const std::string& path, bool json);
int cmd_cat(const std::string& image, const std::string& volume);
int cmd_extract(const std::string& image, const std::string& volume, const std::string& dest, bool recursive);
// put image src dest | put src image:dest | put image:dest src
int cmd_put(const std::string& image, const std::string& src, const std::optional<std::string>& dest,
            const std::string& volume, const CopyOptions& options);
int cmd_cp(const std::string& src, const std::string& dst, const CopyOptions& options);
int cmd_sync(const std::string& src, const std::string& dst, const SyncOptions& options);
int cmd_bench(const std::string& image, const std::string& path, uint64_t limit_files,
              uint64_t limit_bytes, const std::string& filter);
int cmd_mkdir(const std::string& image, const std::string& volume, bool parents);
int cmd_rm(const std::string& image, const std::string& volume, bool recursive, bool force);
int cmd_mv(const std::string& src, const std::string& dst);
// legacy form: mv image src dst
int cmd_mv_in(const std::string& image, const std::string& volume,
              const std::string& src, const std::string& dst);
int cmd_check(const std::string& image, const std::string& volume, bool deep);
int cmd_repair(const std::string& image, const std::string& volume, bool deep, bool write);
int cmd_create(const std::string& image, const CreateOptions& options);
int cmd_format(const std::string& image, const std::string& volume, const std::string& label,
               const std::string& dostype);
int cmd_bootblock(const std::string& image, const std::string& volume, const std::string& bootcode);
int cmd_rdb_init(const std::string& image, uint32_t sectors, uint32_t heads, uint32_t rdb_cyls, bool force);
int cmd_part_add(const std::string& image, const std::string& name, const PartAddOptions& options);
int cmd_part_del(const std::string& image, const std::string& name, bool write);
int cmd_rdb_scan(const std::string& image, uint64_t rdb_area_secs, bool progress);
int cmd_rdb_rebuild(const std::string& image, bool write, const std::string& backup, bool deep);
// version: "M" or "M.R", empty = take it from the driver's $VER string
int cmd_fs_add(const std::string& image, const std::string& driver, const std::string& dostype,
               const std::string& version, std::optional<uint16_t> revision,
               const std::string& patch_flags);
int cmd_fs_extract(const std::string& image, std::optional<uint32_t> num, const std::string& out,
                   const std::string& dostype);

} // namespace amidisk::cli
