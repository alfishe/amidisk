#pragma once

// Helpers shared inside the compose module (not part of its interface).

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace amidisk::compose {

// A writable layer's deletions of lower entries: one partition-relative
// Amiga path (UTF-8) per line, '#' comments (phase C5).
inline constexpr const char* kWhiteoutFile = ".amicompose-whiteout";
// on_delete "trash": deleted host entries are moved here, in the layer folder.
inline constexpr const char* kTrashFolder = ".amicompose-trash";

int64_t host_mtime(const std::filesystem::path& p);
// An Amiga stamp is local wall-clock time, carried as if it were UTC.
int64_t amiga_from_host(int64_t t);
int64_t host_from_amiga(int64_t t);
// Sidecars, host litter and this module's own files.
bool service_file(const std::string& name);
std::vector<std::string> split(const std::string& path);
std::vector<std::string> whiteout_file(const std::filesystem::path& dir);

}  // namespace amidisk::compose
