// Whole images: RDB parsing, volume detection, identification, partition rescue
// and VHD containers.

#include <memory>

#include "blkdev/vhd.h"
#include "fuzz_common.h"
#include "image.h"
#include "rdb/rescue.h"

using namespace amidisk;

namespace {

void walk_image(const std::shared_ptr<BlockDevice>& dev) {
    try {
        DiskImage img(dev);
        img.get_info();
        for (const auto& ref : img.volumes()) {
            try {
                ref->identify();
                ref->label();
                Volume* vol = ref->mount();
                vol->check(false);
                vol->list_dir("");
            } catch (const std::exception&) {
            }
        }
    } catch (const std::exception&) {
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    const uint8_t mode = data[0];
    ++data;
    --size;
    if (mode % 4 == 3) {  // VHD container
        static const std::string path = fuzz::temp_file("vhd");
        fuzz::put_file(path, data, size);
        try {
            auto dev = std::make_shared<VHDBlkDev>(path, true);
            std::vector<uint8_t> buf(1024);
            if (dev->size_bytes() >= buf.size()) {
                dev->read(0, buf);
                dev->read(dev->size_bytes() / 512 * 512 - buf.size(), buf);
            }
        } catch (const std::exception&) {
        }
        return 0;
    }
    auto dev = std::make_shared<fuzz::Disk>(std::max<size_t>((size + 511) / 512, 4) * 512);
    std::memcpy(dev->data.data(), data, size);
    walk_image(dev);
    if (mode % 4 == 1) {
        try {
            Rescue::scan(dev);
        } catch (const std::exception&) {
        }
    }
    if (mode % 4 == 2) {
        try {
            auto found = Rescue::scan(dev);
            if (!found.first.empty()) Rescue::rebuild(dev, found.first);
        } catch (const std::exception&) {
        }
    }
    return 0;
}
