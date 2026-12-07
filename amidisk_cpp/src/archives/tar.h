#pragma once

#include <string>
#include <cstdint>
#include <functional>
#include "../fs/volume.h"

namespace amidisk {

struct TarOptions {
    uint32_t protect = 0;
    std::string comment;
    uint32_t max_name_len = 0;  // 0 = keep names as they are
    // Converts the archive's Unix time into WriteParams::mtime.
    std::function<int64_t(int64_t)> mtime;
    // Called after each file with (bytes written, name).
    std::function<void(uint64_t, const std::string&)> progress;
};

struct TarStats {
    uint32_t files = 0;
    uint32_t dirs = 0;
    uint64_t bytes = 0;
};

class TarExtractor {
public:
    TarExtractor(const std::string& tar_path);
    ~TarExtractor();

    // Does the file start with a tar header (POSIX/GNU/v7)?
    static bool is_tar(const std::string& path);

    // With vol == nullptr nothing is written: the archive is only verified.
    TarStats extract_to(Volume* vol, const std::string& dest_path, const TarOptions& options = {});

private:
    std::string tar_path_;
};

} // namespace amidisk
