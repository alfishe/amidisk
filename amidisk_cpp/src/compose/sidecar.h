#pragma once

// Amiga metadata stored next to host files (doc/layered-volumes-design.md §4).
//
//   .amimeta.json   this module's own, one per folder
//   <file>.uaem     FS-UAE / Amiberry, one text line per file:
//                   "hsparwed YYYY-MM-DD HH:MM:SS.cc comment" -- a letter means
//                   the bit is set for h/s/p/a and the access is allowed for
//                   r/w/e/d (Amiga protection = flags ^ 0xF)
//                   [code: FS-UAE od-fs/fsdb_host.cpp, filesys_parse_mask]
//   _UAEFSDB.___    WinUAE's generic fsdb, one per folder: 600-byte records,
//                   valid(1) mode(4, BE, Amiga protection) aname(257, Latin-1)
//                   nname(257, host) comment(81) [code: WinUAE fsdb.cpp]
//
// Precedence per field: .amimeta.json, then .uaem, then _UAEFSDB.___.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace amidisk::compose {

struct Meta {
    std::optional<std::string> amiga_name;   // Latin-1
    std::optional<uint32_t> protect;         // Amiga protection bits
    std::optional<std::string> comment;      // Latin-1
    std::optional<int64_t> mtime;            // Unix seconds (Amiga clock as UTC)
    std::optional<std::string> softlink;     // target, Latin-1

    void fill_from(const Meta& lower);       // take lower's fields this one lacks
};

// Metadata of the entries of one host folder, keyed by host name (UTF-8).
std::map<std::string, Meta> load_folder_meta(const std::filesystem::path& dir);

// Parsers, exposed for the tests.
std::optional<Meta> parse_uaem(const std::string& text);
std::map<std::string, Meta> parse_uaefsdb(const std::string& bytes);
std::map<std::string, Meta> parse_amimeta(const std::string& json_text, const std::string& where);

// "hsparwed"-style string (letters as in .uaem) <-> Amiga protection
std::optional<uint32_t> protect_from_flags(const std::string& s);
std::string flags_from_protect(uint32_t protect);

}  // namespace amidisk::compose
