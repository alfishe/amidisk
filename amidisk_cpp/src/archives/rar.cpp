#include "rar.h"
#include <fstream>
#include <sstream>
#include <chrono>
#include <cstdlib>
#include <regex>

namespace amidisk {

RarHandler::RarHandler(const std::string& path) : ExternalExtractor(path) {}

bool RarHandler::can_handle(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    char buf[7];
    f.read(buf, 7);
    if (f.gcount() < 7) return false;
    std::string sig(buf, 7);
    return sig == std::string("Rar!\x1a\x07\x00", 7) || sig == "Rar!\x1a\x07\x01";
}

std::string RarHandler::get_exe() const {
    if (cached_exe_.empty()) {
        cached_exe_ = find_executable({"7z", "7za", "unrar"});
        if (cached_exe_.find("unrar") != std::string::npos) {
            exe_type_ = "unrar";
        } else {
            exe_type_ = "7z";
        }
    }
    return cached_exe_;
}

std::vector<std::string> RarHandler::get_test_cmd() const {
    return {get_exe(), "t", path_};
}

std::vector<std::string> RarHandler::get_list_cmd() const {
    if (exe_type_ == "7z") {
        return {get_exe(), "l", "-slt", "-sccUTF-8", path_};
    } else {
        return {get_exe(), "v", path_};
    }
}

std::vector<std::string> RarHandler::get_extract_cmd(const std::string& raw_name) const {
    if (exe_type_ == "7z") {
        return {get_exe(), "x", "-so", path_, raw_name};
    } else {
        return {get_exe(), "p", "-inul", path_, raw_name};
    }
}

std::vector<ArchiveEntry> RarHandler::parse_list_output(const std::string& output) const {
    if (exe_type_ == "7z") return parse_7z_list(output);

    // attributes, size, packed, ratio, date, time, checksum, name
    static const std::regex row(
        R"(^\s*(\S+)\s+(\d+)\s+\S+\s+\S+\s+(\d+)-(\d+)-(\d+)\s+(\d+):(\d+)\s+\S+\s+(.*)$)");
    std::vector<ArchiveEntry> entries;
    std::stringstream ss(output);
    std::string line;
    bool in_table = false;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("-------------")) {
            if (in_table) break;
            in_table = true;
            continue;
        }
        std::smatch m;
        if (!in_table || !std::regex_match(line, m, row)) continue;
        auto number = [&](int i) { return std::atoi(m[i].str().c_str()); };
        ArchiveEntry e;
        e.isdir = m[1].str().starts_with("d") || m[1].str().starts_with("D");
        e.size = std::strtoull(m[2].str().c_str(), nullptr, 10);
        int year = number(3), day = number(5);
        if (m[3].length() != 4) {  // DD-MM-YY
            std::swap(year, day);
            year += year < 69 ? 2000 : 1900;
        }
        e.mtime = wall_clock(year, number(4), day, number(6), number(7), 0);
        e.name = e.raw_name = m[8];
        entries.push_back(std::move(e));
    }
    return entries;
}

} // namespace amidisk
