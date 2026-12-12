// Argument parsing. The command set matches the Python CLI
// (amidisk_python/src/amidisk/cli.py); the extra short options (-v, -t, -s,
// -l) are conveniences of this build.

#include "commands.h"
#include "compose/compose_cli.h"

#include <CLI/CLI.hpp>

#include <functional>
#include <iostream>
#include <string>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace amidisk::cli;

namespace {

int run(int argc, char** argv) {
    CLI::App app{"amidisk - Amiga hard disk image tool: RDB partitions, FFS/OFS, PFS3, SFS and "
                 "NGFS volumes"};
    app.require_subcommand(1);
    app.set_version_flag("--version", "amidisk " AMIDISK_VERSION);
    std::function<int()> action;

    std::string image, volume, src, dst, path, dest, label, dostype, name, out, driver, bootcode;
    bool json = false, deep = false, recursive = false, force = false, write = false;
    bool parents = false, progress = false;
    CopyOptions copy;
    SyncOptions sync;
    PartAddOptions part;
    CreateOptions create;

    auto command = [&](const char* cmd, const char* help) { return app.add_subcommand(cmd, help); };
    auto image_arg = [&](CLI::App* sub, const char* help = "disk image") {
        sub->add_option("image", image, help)->required();
    };
    auto volume_opt = [&](CLI::App* sub) {
        sub->add_option("-v,--volume", volume, "volume (drive name, label or index)");
    };

    auto info = command("info", "show image, RDB and volume overview");
    image_arg(info, "image or image:Volume");
    volume_opt(info);
    info->add_flag("--json", json);
    info->add_flag("--deep", deep, "scan all directories to count files/dirs");
    info->callback([&] { action = [&] { return cmd_info(image, volume, json, deep); }; });

    auto bench = command("bench", "benchmark file read operations");
    image_arg(bench);
    bench->add_option("path", path);
    uint64_t limit_files = 0, limit_bytes = 0;
    std::string filter;
    bench->add_option("--limit-files", limit_files, "max files to read");
    bench->add_option("--limit-bytes", limit_bytes, "max bytes to read");
    bench->add_option("--filter", filter, "substring filter for file names");
    bench->callback([&] {
        action = [&] { return cmd_bench(image, path, limit_files, limit_bytes, filter); };
    });

    auto ls = command("ls", "list directory contents");
    image_arg(ls, "image.hdf:Volume[/path]");
    ls->add_option("path", path, "path (alternative to image:Volume/path)");
    volume_opt(ls);
    ls->add_flag("--json", json);
    bool long_format = false;
    ls->add_flag("-l,--long", long_format, "accepted for compatibility: the listing is always long");
    ls->callback([&] { action = [&] { return cmd_ls(image, volume, path, json); }; });

    auto cat = command("cat", "output file contents to stdout");
    image_arg(cat, "image.hdf:Volume/path");
    volume_opt(cat);
    cat->callback([&] { action = [&] { return cmd_cat(image, volume); }; });

    auto extract = command("extract", "extract files to host filesystem");
    image_arg(extract, "image.hdf:Volume/path");
    extract->add_option("dest", dest, "host destination path (optional)");
    volume_opt(extract);
    extract->add_flag("-r,--recursive", recursive, "extract directories recursively");
    extract->callback([&] { action = [&] { return cmd_extract(image, volume, dest, recursive); }; });

    auto copy_options = [&](CLI::App* sub) {
        sub->add_flag("--bulk", copy.bulk, "batch writes (faster for many small files)");
        sub->add_flag("-r,--recursive", copy.recursive, "copy directories recursively");
        sub->add_option("--protect", copy.protect, "e.g. 'hsparwed' subset like '----rwed'");
        sub->add_option("--comment", copy.comment, "file comment");
    };

    auto put = command("put", "copy a host file/dir/archive into the image");
    put->add_option("image", image)->required();
    put->add_option("src", src)->required();
    auto put_dest = put->add_option("dest", dest, "optional if SCP-style syntax used");
    volume_opt(put);
    copy_options(put);
    put->callback([&] {
        action = [&, put_dest] {
            std::optional<std::string> target;
            if (put_dest->count()) target = dest;
            return cmd_put(image, src, target, volume, copy);
        };
    });

    auto cp = command("cp", "copy files (host <-> image or image <-> image)");
    cp->add_option("src", src, "source host path or image.hdf:Volume/path")->required();
    cp->add_option("dst", dst, "destination host path or image.hdf:Volume/path")->required();
    copy_options(cp);
    cp->add_flag("--checksum", copy.checksum, "calculate MD5 checksum while copying");
    cp->callback([&] { action = [&] { return cmd_cp(src, dst, copy); }; });

    auto mkdir = command("mkdir", "create a directory");
    image_arg(mkdir, "image.hdf:Volume/path");
    volume_opt(mkdir);
    mkdir->add_flag("-p,--parents", parents);
    mkdir->callback([&] { action = [&] { return cmd_mkdir(image, volume, parents); }; });

    auto rm = command("rm", "remove files or directories");
    image_arg(rm, "image.hdf:Volume/path");
    volume_opt(rm);
    rm->add_flag("-r,--recursive", recursive);
    rm->add_flag("-f,--force", force, "ignore a missing path");
    rm->callback([&] { action = [&] { return cmd_rm(image, volume, recursive, force); }; });

    auto mv = command("mv", "rename a file or directory");
    std::vector<std::string> mv_args;
    mv->add_option("paths", mv_args,
                   "image.hdf:Volume/src_path image.hdf:Volume/dst_path (or just dst_path); "
                   "also accepted: image src_path dst_path")
        ->required()
        ->expected(2, 3);
    volume_opt(mv);
    mv->callback([&] {
        action = [&] {
            return mv_args.size() == 3 ? cmd_mv_in(mv_args[0], volume, mv_args[1], mv_args[2])
                                       : cmd_mv(mv_args[0], mv_args[1]);
        };
    });

    auto check = command("check", "verify filesystem structures and bitmap");
    image_arg(check);
    check->add_option("volume,-v,--volume", volume);
    check->add_flag("--deep", deep, "also verify OFS data blocks");
    check->callback([&] { action = [&] { return cmd_check(image, volume, deep); }; });

    auto rdb_init = command("rdb-init", "write a fresh RDB partition table");
    image_arg(rdb_init);
    uint32_t sectors = 63, heads = 0, rdb_cyls = 0;
    rdb_init->add_option("--sectors", sectors);
    rdb_init->add_option("--heads", heads);
    rdb_init->add_option("--rdb-cyls", rdb_cyls);
    rdb_init->add_flag("--force", force);
    rdb_init->callback([&] {
        action = [&] { return cmd_rdb_init(image, sectors, heads, rdb_cyls, force); };
    });

    auto part_add = command("part-add", "add a partition to the RDB");
    image_arg(part_add);
    part_add->add_option("name", name, "drive name, e.g. DH0")->required();
    part_add->add_option("-s,--size", part.size, "e.g. 500M (default: all remaining space)");
    part_add->add_option("-t,--dostype", part.dostype,
                         "ffs-intl|pfs3|sfs|sfs2|ngfs|... or a raw hex 32-bit identifier");
    part_add->add_option("--bs", part.bs, "fs block size in bytes (512..32768)");
    part_add->add_flag("--bootable", part.bootable);
    part_add->add_option("--pri", part.pri, "boot priority");
    part_add->add_option("--format", part.format_label, "format the new partition")
        ->type_name("LABEL");
    part_add->add_flag("--no-auto-fs", part.no_auto_fs,
                       "do not embed a driver from the collection");
    part_add->callback([&] { action = [&] { return cmd_part_add(image, name, part); }; });

    auto fs_add = command("fs-add", "embed a filesystem driver into the RDB");
    image_arg(fs_add);
    fs_add->add_option("driver", driver, "path to the driver, e.g. pfs3aio")->required();
    fs_add->add_option("-t,--dostype", dostype, "pfs3|sfs|... or a raw hex 32-bit identifier")
        ->required();
    std::string version, patch_flags = "0x180";
    uint16_t revision = 0;
    fs_add->add_option("--version", version, "M.R override (default: parse $VER)");
    auto revision_opt = fs_add->add_option("--revision", revision, "R, when --version gives only M");
    fs_add->add_option("--patch-flags", patch_flags);
    fs_add->callback([&] {
        action = [&, revision_opt] {
            std::optional<uint16_t> r;
            if (revision_opt->count()) r = revision;
            return cmd_fs_add(image, driver, dostype, version, r, patch_flags);
        };
    });

    auto part_del = command("part-del", "remove a partition from the RDB (simulates first)");
    image_arg(part_del);
    part_del->add_option("name", name)->required();
    part_del->add_flag("--write", write, "apply (default: dry run)");
    part_del->callback([&] { action = [&] { return cmd_part_del(image, name, write); }; });

    auto create_cmd = command("create", "create a new blank image (HDF or ADF)");
    image_arg(create_cmd);
    create_cmd->add_option("--size", create.size, "image size, e.g. 100M, 1G");
    create_cmd->add_flag("--adf", create.adf, "880K floppy image");
    create_cmd->add_option("--format", create.format_label, "format after creating")
        ->type_name("LABEL");
    create_cmd->add_option("--dostype", create.dostype,
                           "ffs-intl|pfs3|sfs|sfs2|ngfs|... or a raw hex 32-bit identifier");
    create_cmd->add_option("--layout", create.layout,
                           "init an RDB: NAME:SIZE|*:dostype:Label[:boot],... or 'default'");
    create_cmd->add_flag("--force", create.force);
    create_cmd->callback([&] { action = [&] { return cmd_create(image, create); }; });

    auto bootblock = command("bootblock", "install a custom bootblock to a partition");
    image_arg(bootblock, "e.g. disk.hdf:DH0");
    bootblock->add_option("bootcode", bootcode, "path to bootblock binary")->required();
    volume_opt(bootblock);
    bootblock->callback([&] { action = [&] { return cmd_bootblock(image, volume, bootcode); }; });

    auto format_cmd = command("format", "format a volume");
    image_arg(format_cmd);
    format_cmd->add_option("label", label)->required();
    volume_opt(format_cmd);
    format_cmd->add_option("-t,--dostype", dostype,
                           "ffs-intl|pfs3|sfs|sfs2|ngfs|... or a raw hex 32-bit identifier");
    format_cmd->callback([&] {
        action = [&] { return cmd_format(image, volume, label, dostype); };
    });

    auto scan = command("rdb-scan", "scan a disk for lost partitions (overwritten RDB)");
    image_arg(scan);
    uint64_t rdb_area = 0;
    scan->add_option("--rdb-area", rdb_area, "sectors to limit the PART block search");
    scan->add_flag("--progress", progress);
    scan->callback([&] { action = [&] { return cmd_rdb_scan(image, rdb_area, progress); }; });

    auto rebuild = command("rdb-rebuild", "rebuild a lost RDB from scan results (simulates first)");
    image_arg(rebuild);
    std::string backup;
    rebuild->add_flag("--write", write, "apply (default: dry run)");
    rebuild->add_option("--backup", backup, "backup file for the old RDB area");
    rebuild->add_flag("--deep", deep, "read every file during verification");
    rebuild->callback([&] {
        action = [&] { return cmd_rdb_rebuild(image, write, backup, deep); };
    });

    auto repair = command("repair", "repair the allocation bitmap (simulates first)");
    image_arg(repair);
    repair->add_option("volume,-v,--volume", volume);
    repair->add_flag("--write", write, "apply fixes (default: dry run)");
    repair->add_flag("--deep", deep, "read every file during verification");
    repair->callback([&] { action = [&] { return cmd_repair(image, volume, deep, write); }; });

    auto fs_extract = command("fs-extract", "extract embedded RDB filesystem drivers");
    image_arg(fs_extract);
    fs_extract->add_option("out,--out", out, "output file");
    uint32_t num = 0;
    auto num_opt = fs_extract->add_option("--num", num);
    fs_extract->add_option("-t,--dostype", dostype, "only the driver for this dostype");
    fs_extract->callback([&] {
        action = [&, num_opt] {
            std::optional<uint32_t> wanted;
            if (num_opt->count()) wanted = num;
            return cmd_fs_extract(image, wanted, out, dostype);
        };
    });

    auto sync_cmd = command("sync", "incrementally synchronize directories (rsync-style)");
    sync_cmd->add_option("src", src, "source host path or image.hdf:Volume/path")->required();
    sync_cmd->add_option("dst", dst, "destination host path or image.hdf:Volume/path")->required();
    sync_cmd->add_flag("--delete", sync.del, "delete extraneous files from destination");
    sync_cmd->add_flag("-n,--dry-run", sync.dry_run, "perform a trial run with no changes made");
    sync_cmd->add_flag("-u,--update", sync.update, "skip files that are newer on destination");
    sync_cmd->add_flag("--checksum", sync.checksum, "compare contents instead of size/mtime");
    sync_cmd->add_flag("--bulk", sync.bulk, "batch writes to the image (faster)");
    sync_cmd->callback([&] { action = [&] { return cmd_sync(src, dst, sync); }; });

    auto compose = command("compose", "build a disk image from layers of host folders "
                                      "(descriptor *.amicompose.json or .yaml)");
    compose->require_subcommand(1);
    std::string descriptor;
    bool no_check = false;
    auto c_plan = compose->add_subcommand("plan", "show what each partition gets from its layers");
    c_plan->add_option("descriptor", descriptor, "descriptor file")->required();
    c_plan->callback([&] { action = [&] { return amidisk::compose::cmd_compose_plan(descriptor); }; });
    auto c_ls = compose->add_subcommand("ls", "list a partition's merged tree");
    c_ls->add_option("descriptor", descriptor, "descriptor file")->required();
    c_ls->add_option("-p,--partition", name, "partition (default: the first)");
    c_ls->callback([&] { action = [&] { return amidisk::compose::cmd_compose_ls(descriptor, name); }; });
    std::string cache_dir;
    bool quiet = false;
    auto c_image = compose->add_subcommand(
        "image", "print the cached image's path, building it when the inputs changed");
    c_image->add_option("descriptor", descriptor, "descriptor file")->required();
    c_image->add_option("--cache", cache_dir, "cache folder (default: .amicompose-cache beside it)");
    c_image->add_flag("-q,--quiet", quiet, "print the path only");
    c_image->callback([&] {
        action = [&] { return amidisk::compose::cmd_compose_image(descriptor, cache_dir, quiet); };
    });
    auto c_session = compose->add_subcommand("session", "print the descriptor's session policy and file");
    c_session->add_option("descriptor", descriptor, "descriptor file")->required();
    c_session->callback([&] { action = [&] { return amidisk::compose::cmd_compose_session(descriptor); }; });
    std::string delta_file;
    auto c_flat = compose->add_subcommand("flatten", "write base image + delta as a new image");
    c_flat->add_option("descriptor", descriptor, "descriptor file")->required();
    c_flat->add_option("image", out, "output image")->required();
    c_flat->add_option("--delta", delta_file, "delta file (default: the descriptor's)");
    c_flat->add_option("--cache", cache_dir, "cache folder");
    c_flat->callback([&] {
        action = [&] {
            return amidisk::compose::cmd_compose_flatten(descriptor, out, delta_file, cache_dir);
        };
    });
    std::string wb_image, wb_key;
    bool wb_dry = false;
    auto c_wb = compose->add_subcommand(
        "writeback", "write the guest's changes back into the writable folder layers");
    c_wb->add_option("descriptor", descriptor, "descriptor file")->required();
    c_wb->add_option("--image", wb_image, "raw image of base + session (default: the descriptor's delta)");
    c_wb->add_option("--key", wb_key, "content key of the base the --image session ran on");
    c_wb->add_option("--cache", cache_dir, "cache folder");
    c_wb->add_flag("-n,--dry-run", wb_dry, "print the plan only");
    c_wb->callback([&] {
        action = [&] {
            return amidisk::compose::cmd_compose_writeback(descriptor, wb_image, wb_key, cache_dir, wb_dry);
        };
    });
    auto c_build = compose->add_subcommand("build", "build the image");
    c_build->add_option("descriptor", descriptor, "descriptor file")->required();
    c_build->add_option("image", out, "output image")->required();
    c_build->add_flag("--force", force, "overwrite an existing image");
    c_build->add_flag("--no-check", no_check, "skip the file system check after the build");
    c_build->callback([&] {
        action = [&] { return amidisk::compose::cmd_compose_build(descriptor, out, force, !no_check); };
    });

    auto help = command("help", "show detailed help for a specific command (or 'all')");
    std::string topic;
    help->add_option("command", topic, "command name, or 'all' for every command");
    help->callback([&] {
        action = [&, help] {
            app.clear();  // otherwise app.help() describes the `help` command
            if (topic.empty()) {
                std::cout << app.help();
                return 0;
            }
            if (topic == "all") {
                std::cout << app.help();
                for (CLI::App* sub : app.get_subcommands([](CLI::App*) { return true; }))
                    if (sub != help)
                        std::cout << "\n" << std::string(60, '=') << "\nCommand: "
                                  << sub->get_name() << "\n" << std::string(60, '=') << "\n"
                                  << sub->help();
                return 0;
            }
            for (CLI::App* sub : app.get_subcommands([](CLI::App*) { return true; })) {
                if (sub->get_name() != topic) continue;
                std::cout << sub->help();
                return 0;
            }
            std::cerr << "error: unknown command '" << topic << "'\n";
            return 1;
        };
    });

    if (argc == 1) {
        std::cout << app.help();
        return 0;
    }
    argv = app.ensure_utf8(argv);  // Windows hands over the ANSI code page otherwise
    CLI11_PARSE(app, argc, argv);
    try {
        return action ? action() : 0;
    } catch (const std::exception& e) {
        std::cout.flush();
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);  // names are printed as UTF-8
#endif
    return run(argc, argv);
}
