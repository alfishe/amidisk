#pragma once

#include <string>
#include <cstdint>
#include <iosfwd>
#include <map>

namespace amidisk {

// human_size — format bytes as human-readable (B, KB, MB, GB, TB)
std::string human_size(uint64_t n);

// parse_size — parse a size string with K/M/G suffixes (e.g. "10M", "512K", "2G");
// anything else is a std::invalid_argument
uint64_t parse_size(const std::string& text);

// DOS_TYPES — accepted dostype name → 32-bit value
const std::map<std::string, uint32_t>& dos_types();

// parse_dostype — accept named dostype (ffs, pfs3, sfs, etc.) or hex
// Returns 0 on unknown
uint32_t parse_dostype(const std::string& s);

// truncate_name — truncate a filename to max_len, preserving extension with "..." notation
std::string truncate_name(const std::string& name, uint32_t max_len);

// progress_stream — where progress, statistics and the messages of an archive
// import go: stdout, or stderr while a ProgressToStderr lives. For callers whose
// stdout carries a result (compose) or belongs to a program using the library.
std::ostream& progress_stream();
class ProgressToStderr {
public:
    ProgressToStderr();
    ~ProgressToStderr();
    ProgressToStderr(const ProgressToStderr&) = delete;
    ProgressToStderr& operator=(const ProgressToStderr&) = delete;

private:
    bool previous_;
};

// print_progress — dynamic progress bar (throttled)
void print_progress(uint64_t current_bytes, uint64_t total_bytes, const std::string& current_file = "");

// print_transfer_stats — summary of a file transfer operation
void print_transfer_stats(uint32_t file_count, uint32_t dir_count, uint64_t total_bytes, double elapsed);

// Amiga names are Latin-1 bytes, host names UTF-8.
std::string amiga_to_utf8(const std::string& latin1);
// Text without a Latin-1 form (or not UTF-8 at all) is returned unchanged.
std::string utf8_to_amiga(const std::string& utf8);

} // namespace amidisk
