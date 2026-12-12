#pragma once

// UTF-8 host paths for C++20 (u8path is deprecated, u8string() is u8string).

#include <filesystem>
#include <string>

namespace amidisk::compose {

inline std::filesystem::path to_path(const std::string& utf8) {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

inline std::string from_path(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

}  // namespace amidisk::compose
