#include "sevenz.h"
#include <fstream>
#include <sstream>
#include <chrono>

namespace amidisk {

SevenZHandler::SevenZHandler(const std::string& path) : ExternalExtractor(path) {}

bool SevenZHandler::can_handle(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    char buf[6];
    f.read(buf, 6);
    if (f.gcount() < 6) return false;
    std::string sig(buf, 6);
    return sig == "7z\xbc\xaf\x27\x1c";
}

std::string SevenZHandler::get_exe() const {
    if (cached_exe_.empty()) {
        cached_exe_ = find_executable({"7z", "7za"});
    }
    return cached_exe_;
}

std::vector<std::string> SevenZHandler::get_test_cmd() const {
    return {get_exe(), "t", path_};
}

std::vector<std::string> SevenZHandler::get_list_cmd() const {
    return {get_exe(), "l", "-slt", "-sccUTF-8", path_};
}

std::vector<std::string> SevenZHandler::get_extract_cmd(const std::string& raw_name) const {
    return {get_exe(), "x", "-so", path_, raw_name};
}

std::vector<ArchiveEntry> SevenZHandler::parse_list_output(const std::string& output) const {
    return parse_7z_list(output);
}

} // namespace amidisk
