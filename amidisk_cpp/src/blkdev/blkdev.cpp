#include "blkdev.h"
#include "image_file.h"
#include "container.h"
#include <cstring>
#include <cstdlib>

namespace amidisk {

static IOStrategy get_io_strategy() {
    const char* env = std::getenv("AMIDISK_IO");
    if (env) {
        if (std::strcmp(env, "mmap") == 0) return IOStrategy::Mmap;
        if (std::strcmp(env, "fstream") == 0) return IOStrategy::Fstream;
    }
    return IOStrategy::Posix;  // Default
}

std::shared_ptr<BlockDevice> open_blkdev(const std::string& path, bool read_only) {
    if (auto dev = open_container(path, read_only)) return dev;

    // Default to plain image file with configurable I/O strategy
    return std::make_shared<ImageFileBlkDev>(path, read_only, 512, get_io_strategy());
}

} // namespace amidisk
