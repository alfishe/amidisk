#include "cli_util.h"
#include <cstdio>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iostream>

namespace amidisk {

std::string human_size(uint64_t n) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double dn = static_cast<double>(n);
    int i = 0;
    while (dn >= 1024.0 && i < 4) {
        dn /= 1024.0;
        i++;
    }
    char buf[64];
    if (i == 0) {
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)n);
    } else {
        snprintf(buf, sizeof(buf), "%.1f %s", dn, units[i]);
    }
    return std::string(buf);
}

uint64_t parse_size(const std::string& text) {
    std::string t = text;
    // Trim whitespace
    while (!t.empty() && std::isspace((unsigned char)t.back())) t.pop_back();
    while (!t.empty() && std::isspace((unsigned char)t.front())) t.erase(0, 1);

    // Lowercase
    std::transform(t.begin(), t.end(), t.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    uint64_t mult = 1;
    if (!t.empty()) {
        char suffix = t.back();
        if (suffix == 'k') { mult = 1024ULL; t.pop_back(); }
        else if (suffix == 'm') { mult = 1024ULL * 1024; t.pop_back(); }
        else if (suffix == 'g') { mult = 1024ULL * 1024 * 1024; t.pop_back(); }
    }

    // the whole text must be the number: "4:G" is not 4, and std::stod also takes "0x10", "nan" and "inf"
    size_t used = 0;
    double number = -1;
    if (t.find_first_not_of("0123456789.eE+- \t") == std::string::npos) {
        try {
            number = std::stod(t, &used);
        } catch (const std::exception&) {
            // no number at all, or out of range
        }
    }
    while (used < t.size() && std::isspace((unsigned char)t[used])) used++;
    const double bytes = number * static_cast<double>(mult);
    if (used != t.size() || !(bytes >= 0 && bytes < 9.0e18)) throw std::invalid_argument("invalid size: " + text);
    return static_cast<uint64_t>(bytes);
}

const std::map<std::string, uint32_t>& dos_types() {
    static const std::map<std::string, uint32_t> types = {
        {"ofs", 0x444F5300}, {"dos0", 0x444F5300},
        {"ffs", 0x444F5301}, {"dos1", 0x444F5301},
        {"ofs-intl", 0x444F5302}, {"dos2", 0x444F5302},
        {"ffs-intl", 0x444F5303}, {"dos3", 0x444F5303},
        {"ofs-dc", 0x444F5304}, {"dos4", 0x444F5304},
        {"ffs-dc", 0x444F5305}, {"dos5", 0x444F5305},
        {"ofs-intl-lnfs", 0x444F5306}, {"dos6", 0x444F5306},
        {"ffs-intl-lnfs", 0x444F5307}, {"dos7", 0x444F5307},
        {"sfs", 0x53465300}, {"sfs0", 0x53465300},
        {"sfs2", 0x53465302},
        {"ngfs", 0x4E474600}, {"ngf0", 0x4E474600},
        {"pfs0", 0x50465300},
        {"pfs1", 0x50465301},
        {"pfs2", 0x50465302},
        {"pfs3", 0x50465303}, {"pds3", 0x50445303},
        {"pfs3-modern", 0x50465333},
        {"jxfs", 0x4A584604},
        {"swap", 0x53574150},
    };
    return types;
}

uint32_t parse_dostype(const std::string& s) {
    // Try named dostype (case-insensitive)
    std::string lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    const auto& types = dos_types();
    auto it = types.find(lower);
    if (it != types.end()) return it->second;

    // 0x-prefixed hex, a bare 8-digit hex identifier, or decimal
    const bool prefixed = lower.size() > 2 && lower[0] == '0' && lower[1] == 'x';
    const std::string digits = prefixed ? lower.substr(2) : lower;
    if (digits.empty()) return 0;
    const bool hex = prefixed || digits.size() == 8;
    for (unsigned char c : digits)
        if (!(hex ? std::isxdigit(c) : std::isdigit(c))) return 0;
    try {
        const unsigned long long value = std::stoull(digits, nullptr, hex ? 16 : 10);
        return value <= 0xFFFFFFFFULL ? static_cast<uint32_t>(value) : 0;
    } catch (...) {
        return 0;
    }
}

std::string amiga_to_utf8(const std::string& latin1) {
    std::string out;
    for (unsigned char c : latin1) {
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::string utf8_to_amiga(const std::string& utf8) {
    std::string out;
    for (size_t i = 0; i < utf8.size();) {
        const unsigned char c = utf8[i];
        const size_t len = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3
                         : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        // not UTF-8: take the bytes as they are (already in the Amiga charset)
        if (!len || len > utf8.size() - i) return utf8;
        uint32_t code = len == 1 ? c : c & (0x7F >> len);
        for (size_t k = 1; k < len; ++k) {
            const unsigned char next = utf8[i + k];
            if ((next & 0xC0) != 0x80) return utf8;
            code = (code << 6) | (next & 0x3F);
        }
        out += code <= 0xFF ? static_cast<char>(code) : '?';  // no Latin-1 form
        i += len;
    }
    return out;
}

std::string truncate_name(const std::string& name, uint32_t max_len) {
    if (name.length() <= max_len) return name;

    // Split into base and extension
    auto dot_pos = name.find_last_of('.');
    std::string base, ext;
    if (dot_pos != std::string::npos && dot_pos > 0) {
        base = name.substr(0, dot_pos);
        ext = name.substr(dot_pos);
    } else {
        base = name;
    }

    if (ext.length() >= max_len) {
        return name.substr(0, max_len);
    }

    uint32_t allowed_base_len = max_len - ext.length() - 3;  // 3 for "..."
    if (allowed_base_len < 2) {
        return name.substr(0, max_len);
    }

    uint32_t left = allowed_base_len / 2 + (allowed_base_len % 2);
    uint32_t right = allowed_base_len / 2;
    return base.substr(0, left) + "..." + base.substr(base.length() - right) + ext;
}

// --- Progress output ---
static thread_local bool g_progress_to_stderr = false;

std::ostream& progress_stream() { return g_progress_to_stderr ? std::cerr : std::cout; }
ProgressToStderr::ProgressToStderr() : previous_(g_progress_to_stderr) { g_progress_to_stderr = true; }
ProgressToStderr::~ProgressToStderr() { g_progress_to_stderr = previous_; }

static uint64_t g_last_bytes = 0;
static double g_last_time = 0;

static double now_seconds() {
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration<double>(now.time_since_epoch()).count();
}

void print_progress(uint64_t current_bytes, uint64_t total_bytes, const std::string& current_file) {
    uint64_t step = std::max<uint64_t>(262144, total_bytes / 500);

    if (current_bytes < total_bytes && (current_bytes - g_last_bytes < step)) return;

    double now = now_seconds();
    if (current_bytes < total_bytes && (now - g_last_time < 0.20)) return;

    g_last_time = now;
    g_last_bytes = current_bytes;

    double percent = total_bytes > 0 ? (static_cast<double>(current_bytes) / total_bytes) * 100.0 : 0;
    int bar_len = 30;
    int filled = percent <= 100 ? static_cast<int>(percent / 100 * bar_len) : bar_len;

    std::string bar(filled, '#');
    bar += std::string(bar_len - filled, '-');

    std::string file_display = current_file.substr(0, std::min((size_t)40, current_file.length()));

    char text[32];
    snprintf(text, sizeof(text), "%5.1f%%", percent);
    progress_stream() << "\x1b[2K\r[" << bar << "] " << text << " (" << human_size(current_bytes) << " / "
                      << human_size(total_bytes) << ") " << file_display << std::flush;
}

void print_transfer_stats(uint32_t file_count, uint32_t dir_count, uint64_t total_bytes, double elapsed) {
    if (elapsed <= 0) elapsed = 0.001;
    double speed = (total_bytes / 1024.0 / 1024.0) / elapsed;
    char times[96];
    snprintf(times, sizeof(times), "Time taken:  %.2f seconds\nAvg speed:   %.2f MB/s\n", elapsed, speed);
    progress_stream() << "\x1b[2K\rTransferred: " << file_count << " files, " << dir_count << " dirs\n"
                      << "Total size:  " << human_size(total_bytes) << "\n" << times;
}

} // namespace amidisk
