#include "compose/compose.h"
#include "compose/yaml.h"
#include "compose/hostpath.h"

#include "cli_util.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <iomanip>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace amidisk::compose {

namespace stdfs = std::filesystem;
using nlohmann::json;

namespace {

void only_keys(const json& j, const std::set<std::string>& allowed, const std::string& where) {
    if (!j.is_object()) throw ComposeError(where + ": an object is expected");
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!allowed.count(it.key())) throw ComposeError(where + ": unknown key '" + it.key() + "'");
    }
}

std::string str(const json& j, const std::string& key, const std::string& where,
                const std::string& def = "") {
    if (!j.contains(key)) return def;
    if (!j[key].is_string()) throw ComposeError(where + "." + key + ": a string is expected");
    return j[key].get<std::string>();
}

std::vector<std::string> strs(const json& j, const std::string& key, const std::string& where) {
    std::vector<std::string> out;
    if (!j.contains(key)) return out;
    const json& a = j[key];
    if (a.is_string()) return {a.get<std::string>()};
    if (!a.is_array()) throw ComposeError(where + "." + key + ": a list of strings is expected");
    for (const auto& e : a) {
        if (!e.is_string()) throw ComposeError(where + "." + key + ": a list of strings is expected");
        out.push_back(e.get<std::string>());
    }
    return out;
}

uint64_t size_of(const json& j, const std::string& key, const std::string& where) {
    if (!j.contains(key)) return 0;
    // JSON numbers are unsigned, those of the YAML reader signed
    if (j[key].is_number_integer() && (j[key].is_number_unsigned() || j[key].get<int64_t>() >= 0))
        return j[key].get<uint64_t>();
    const std::string s = str(j, key, where);
    if (s == "*" || s.empty()) return 0;
    try {
        return parse_size(s);
    } catch (const std::exception& e) {
        throw ComposeError(where + "." + key + ": " + e.what());
    }
}

// "DOS\3", "SFS\2", "NGF\0", amidisk names ("ffs-intl", "sfs2"), hex "0x444F5303"
uint32_t dos_type_of(const std::string& text, const std::string& where) {
    if (text.size() == 5 && text[3] == '\\' && std::isdigit(static_cast<unsigned char>(text[4]))) {
        return uint32_t(uint8_t(text[0])) << 24 | uint32_t(uint8_t(text[1])) << 16 |
               uint32_t(uint8_t(text[2])) << 8 | uint32_t(text[4] - '0');
    }
    const uint32_t v = parse_dostype(text);
    if (!v) throw ComposeError(where + ": unknown dostype '" + text + "'");
    return v;
}

// "2026-12-11T00:00:00Z" or Unix seconds
int64_t time_of(const json& j, const std::string& where) {
    if (j.is_number_integer()) return j.get<int64_t>();
    if (!j.is_string()) throw ComposeError(where + ": a date is expected");
    std::tm tm{};
    std::istringstream in(j.get<std::string>());
    in >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (in.fail()) throw ComposeError(where + ": expected YYYY-MM-DDTHH:MM:SSZ");
#ifdef _WIN32
    return _mkgmtime(&tm);
#else
    return timegm(&tm);
#endif
}

std::string resolve(const std::string& path, const std::string& base) {
    if (path.empty()) return path;
    stdfs::path p;
    if (path[0] == '~') {
        const char* home = std::getenv("HOME");
#ifdef _WIN32
        if (!home) home = std::getenv("USERPROFILE");
#endif
        p = stdfs::path(home ? home : "") / to_path(path.substr(path.size() > 1 ? 2 : 1));
    } else {
        p = to_path(path);
        if (p.is_relative()) p = to_path(base) / p;
    }
    return from_path(p.lexically_normal());
}

std::string amiga_path(const std::string& utf8) {
    std::string p = utf8_to_amiga(utf8);
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    while (!p.empty() && p.back() == '/') p.pop_back();
    return p;
}

LayerSpec parse_layer(const json& j, const std::string& where, const std::string& base) {
    only_keys(j, {"name", "source", "mount", "from", "include", "exclude", "whiteout", "opaque",
                  "conflict", "writable", "on_delete"},
              where);
    LayerSpec l;
    l.name = str(j, "name", where);
    if (j.contains("source")) {
        const json& s = j["source"];
        only_keys(s, {"folder", "image", "partition", "archive"}, where + ".source");
        l.folder = resolve(str(s, "folder", where + ".source"), base);
        l.image = resolve(str(s, "image", where + ".source"), base);
        l.partition = str(s, "partition", where + ".source");
        l.archive = resolve(str(s, "archive", where + ".source"), base);
        l.stage_dir = from_path(to_path(base) / ".amicompose-cache");
        if (int(!l.folder.empty()) + int(!l.image.empty()) + int(!l.archive.empty()) != 1)
            throw ComposeError(where + ".source: one of 'folder', 'image' or 'archive' is required");
        if (!l.partition.empty() && l.image.empty())
            throw ComposeError(where + ".source: 'partition' goes with 'image'");
    }
    l.mount = amiga_path(str(j, "mount", where));
    l.from = str(j, "from", where);
    l.include = strs(j, "include", where);
    l.exclude = strs(j, "exclude", where);
    for (const auto& w : strs(j, "whiteout", where)) l.whiteout.push_back(amiga_path(w));
    for (const auto& o : strs(j, "opaque", where)) l.opaque.push_back(amiga_path(o));
    const std::string c = str(j, "conflict", where, "shadow");
    if (c != "shadow" && c != "error") throw ComposeError(where + ".conflict: shadow or error");
    l.conflict_error = c == "error";
    if (j.contains("writable")) {
        if (!j["writable"].is_boolean()) throw ComposeError(where + ".writable: true or false");
        l.writable = j["writable"].get<bool>();
    }
    const std::string od = str(j, "on_delete", where, "whiteout");
    if (od == "whiteout") l.on_delete = LayerSpec::OnDelete::Whiteout;
    else if (od == "delete") l.on_delete = LayerSpec::OnDelete::Delete;
    else if (od == "trash") l.on_delete = LayerSpec::OnDelete::Trash;
    else if (od == "ignore") l.on_delete = LayerSpec::OnDelete::Ignore;
    else throw ComposeError(where + ".on_delete: whiteout, delete, trash or ignore");
    if (l.writable && l.folder.empty())
        throw ComposeError(where + ".writable: only a folder layer can be written back");
    if (l.writable && (!l.include.empty() || !l.exclude.empty()))
        throw ComposeError(where + ".writable: a filtered layer (include/exclude) cannot be written back");
    if (l.name.empty()) {
        const std::string src = !l.folder.empty() ? l.folder : !l.image.empty() ? l.image : l.archive;
        l.name = src.empty() ? "layer" : from_path(to_path(src).filename());
    }
    return l;
}

}  // namespace

DiskSpec parse_descriptor(const std::string& text, const std::string& base_dir, bool yaml) {
    json j;
    if (yaml) {
        j = parse_yaml(text);
        if (!j.is_object()) throw ComposeError("descriptor: a mapping is expected at the top");
    } else {
        try {
            j = json::parse(text);
        } catch (const json::parse_error& e) {
            throw ComposeError(std::string("descriptor: ") + e.what());
        }
    }
    only_keys(j, {"version", "disk", "fixed_time", "timezone", "partitions", "writes"}, "descriptor");
    const std::string tz = str(j, "timezone", "descriptor", "local");
    if (tz != "local" && tz != "utc") throw ComposeError("timezone: local or utc");
    if (j.value("version", 1) != 1) throw ComposeError("descriptor: only version 1 is known");

    DiskSpec d;
    d.base_dir = base_dir;
    if (j.contains("disk")) {
        const json& k = j["disk"];
        only_keys(k, {"kind", "size", "heads", "sectors"}, "disk");
        const std::string kind = str(k, "kind", "disk", "rdb");
        if (kind == "rdb") d.kind = DiskKind::Rdb;
        else if (kind == "single") d.kind = DiskKind::Single;
        else if (kind == "adf" || kind == "adf-dd") d.kind = DiskKind::Adf;
        else if (kind == "adf-hd") { d.kind = DiskKind::Adf; d.adf_hd = true; }
        else throw ComposeError("disk.kind: rdb, single, adf, adf-hd");
        d.size = size_of(k, "size", "disk");
        d.heads = k.value("heads", 0u);
        d.sectors = k.value("sectors", 63u);
    }
    if (d.kind == DiskKind::Adf) d.size = d.adf_hd ? 1802240 : 901120;
    if (j.contains("fixed_time")) d.fixed_time = time_of(j["fixed_time"], "fixed_time");
    if (j.contains("writes")) {
        const json& w = j["writes"];
        only_keys(w, {"session", "delta", "flat"}, "writes");
        const std::string ses = str(w, "session", "writes", "discard");
        if (ses == "discard") d.writes.session = DiskSpec::Session::Discard;
        else if (ses == "delta") d.writes.session = DiskSpec::Session::Delta;
        else if (ses == "flat") d.writes.session = DiskSpec::Session::Flat;
        else if (ses == "writeback") d.writes.session = DiskSpec::Session::WriteBack;
        else throw ComposeError("writes.session: discard, delta, flat or writeback");
        d.writes.delta = resolve(str(w, "delta", "writes"), base_dir);
        d.writes.flat = resolve(str(w, "flat", "writes"), base_dir);
    }

    if (!j.contains("partitions") || !j["partitions"].is_array() || j["partitions"].empty())
        throw ComposeError("descriptor: 'partitions' (a non-empty list) is required");
    std::set<std::string> names;
    int n = 0;
    for (const auto& pj : j["partitions"]) {
        const std::string where = "partitions[" + std::to_string(n++) + "]";
        only_keys(pj, {"name", "label", "dostype", "block_size", "bootable", "bootpri", "size",
                       "layers", "bootblock", "fs_driver"},
                  where);
        PartitionSpec p;
        p.name = str(pj, "name", where, "DH" + std::to_string(n - 1));
        p.label = utf8_to_amiga(str(pj, "label", where, "Empty"));
        p.dos_type = dos_type_of(str(pj, "dostype", where, d.kind == DiskKind::Adf ? "DOS\\0" : "DOS\\3"),
                                 where + ".dostype");
        p.block_size = pj.value("block_size", 512u);
        if (p.block_size < 512 || p.block_size > 32768 || p.block_size % 512)
            throw ComposeError(where + ".block_size: 512..32768, a multiple of 512");
        p.bootable = pj.value("bootable", false);
        p.boot_pri = pj.value("bootpri", 0);
        p.size = size_of(pj, "size", where);
        p.bootblock = str(pj, "bootblock", where);
        if (!p.bootblock.empty() && p.bootblock != "1x" && p.bootblock != "2x3x")
            p.bootblock = resolve(p.bootblock, base_dir);
        if (pj.contains("fs_driver")) {
            const json& f = pj["fs_driver"];
            PartitionSpec::Driver drv;
            if (f.is_string()) {
                drv.path = resolve(f.get<std::string>(), base_dir);
            } else {
                only_keys(f, {"path", "dostype", "version"}, where + ".fs_driver");
                drv.path = resolve(str(f, "path", where + ".fs_driver"), base_dir);
                if (f.contains("dostype"))
                    drv.dos_type = dos_type_of(str(f, "dostype", where + ".fs_driver"), where + ".fs_driver.dostype");
                if (f.contains("version")) {
                    unsigned a = 0, b = 0;
                    if (std::sscanf(str(f, "version", where + ".fs_driver").c_str(), "%u.%u", &a, &b) < 1)
                        throw ComposeError(where + ".fs_driver.version: M.R");
                    drv.version = std::pair<uint16_t, uint16_t>(uint16_t(a), uint16_t(b));
                }
            }
            if (drv.path.empty()) throw ComposeError(where + ".fs_driver: a path is required");
            p.fs_driver = drv;
        }
        p.utc = tz == "utc";
        if (pj.contains("layers")) {
            if (!pj["layers"].is_array()) throw ComposeError(where + ".layers: a list is expected");
            int m = 0;
            for (const auto& lj : pj["layers"])
                p.layers.push_back(parse_layer(lj, where + ".layers[" + std::to_string(m++) + "]",
                                               base_dir));
        }
        std::string key = p.name;
        for (auto& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (!names.insert(key).second) throw ComposeError(where + ": duplicate name " + p.name);
        d.partitions.push_back(std::move(p));
    }
    if (d.kind != DiskKind::Rdb && d.partitions.size() != 1)
        throw ComposeError("descriptor: an " +
                           std::string(d.kind == DiskKind::Adf ? "ADF" : "RDB-less") +
                           " disk holds exactly one partition");
    if (d.kind != DiskKind::Adf && !d.size) throw ComposeError("disk.size is required");
    return d;
}

bool is_yaml_descriptor(const std::string& path) {
    std::string ext = from_path(to_path(path).extension());
    for (auto& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".yaml" || ext == ".yml";
}

DiskSpec load_descriptor(const std::string& path) {
    std::ifstream in(to_path(path), std::ios::binary);
    if (!in) throw ComposeError("cannot read " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    const stdfs::path p = stdfs::absolute(to_path(path)).lexically_normal();
    DiskSpec d = parse_descriptor(ss.str(), from_path(p.parent_path()), is_yaml_descriptor(path));
    d.descriptor_path = from_path(p);
    return d;
}

}  // namespace amidisk::compose
