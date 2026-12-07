#include "lha.h"
#include <fstream>
#include <sstream>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <regex>

namespace amidisk {

LhaHandler::LhaHandler(const std::string& path) : ExternalExtractor(path) {}

bool LhaHandler::can_handle(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    char buf[21];
    f.read(buf, 21);
    if (f.gcount() < 21) return false;
    std::string sig(buf + 2, 5);
    return sig == "-lh0-" || sig == "-lh1-" || sig == "-lh2-" || 
           sig == "-lh3-" || sig == "-lh4-" || sig == "-lh5-" || 
           sig == "-lh6-" || sig == "-lh7-" || sig == "-lhd-";
}

std::string LhaHandler::get_exe() const {
    if (cached_exe_.empty()) {
        cached_exe_ = find_executable({"lha", "7z", "7za"});
        if (cached_exe_.find("7z") != std::string::npos) {
            is_7z_ = true;
        }
    }
    return cached_exe_;
}

std::vector<std::string> LhaHandler::get_test_cmd() const {
    return {get_exe(), "t", path_};
}

std::vector<std::string> LhaHandler::get_list_cmd() const {
    if (is_7z_) {
        return {get_exe(), "l", "-slt", "-sccUTF-8", path_};
    } else {
        return {get_exe(), "v", path_};
    }
}

std::vector<std::string> LhaHandler::get_extract_cmd(const std::string& raw_name) const {
    if (is_7z_) {
        return {get_exe(), "x", "-so", path_, raw_name};
    } else {
        return {get_exe(), "pq", path_, raw_name};
    }
}

std::vector<ArchiveEntry> LhaHandler::parse_list_output(const std::string& output) const {
    if (is_7z_) return parse_7z_list(output);

    // permissions, [uid/gid], packed, size, ratio, method, crc, stamp, name
    static const std::regex row(
        R"(^(\S+)\s.*?(\d+)\s+\S+\s+-[a-z0-9]{3}-\s+[0-9a-fA-F]{4}\s+([A-Z][a-z]{2})\s+(\d+)\s+(\d{4}|\d+:\d+) (.*)$)");
    static const std::string months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const std::time_t now = std::time(nullptr);
    const int this_year = std::localtime(&now)->tm_year + 1900;

    std::vector<ArchiveEntry> entries;
    std::stringstream ss(output);
    std::string line;
    int borders = 0;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("----------")) {
            if (++borders == 2) break;
            continue;
        }
        std::smatch m;
        if (borders != 1 || !std::regex_match(line, m, row)) continue;
        ArchiveEntry e;
        const std::string perm = m[1];
        e.isdir = perm.starts_with("d") || perm == "[dir]";
        e.size = std::strtoull(m[2].str().c_str(), nullptr, 10);
        const int month = static_cast<int>(months.find(m[3].str()) / 3) + 1;
        const int day = std::atoi(m[4].str().c_str());
        int year = this_year, hour = 0, minute = 0;
        if (std::sscanf(m[5].str().c_str(), "%d:%d", &hour, &minute) != 2) {
            year = std::atoi(m[5].str().c_str());
            hour = 0;
        }
        e.mtime = wall_clock(year, month, day, hour, minute, 0);
        e.name = m[6];
        e.name.erase(0, e.name.find_first_not_of(' '));
        if (!e.name.empty() && e.name.back() == '/') {
            e.isdir = true;
            e.name.pop_back();
        }
        e.raw_name = e.name;
        entries.push_back(std::move(e));
    }
    return entries;
}

} // namespace amidisk
