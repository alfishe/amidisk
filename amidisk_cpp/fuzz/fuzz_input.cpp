// Untrusted text and archives: TAR, zip and gzip files, the listings of external
// archivers, names, paths, sizes and DOS types.

#include <memory>

#include "archives/inflate.h"
#include "archives/lha.h"
#include "archives/rar.h"
#include "archives/sevenz.h"
#include "archives/tar.h"
#include "archives/zip.h"
#include "cli_util.h"
#include "fuzz_common.h"
#include "image.h"

using namespace amidisk;

namespace {

template <class Handler>
struct Listing : Handler {
    Listing() : Handler("unused") {}
    using Handler::parse_list_output;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    const uint8_t mode = data[0];
    ++data;
    --size;
    const std::string text(reinterpret_cast<const char*>(data), size);
    try {
        switch (mode % 7) {
            case 0: Listing<LhaHandler>().parse_list_output(text); break;
            case 1: Listing<RarHandler>().parse_list_output(text); break;
            case 2: Listing<SevenZHandler>().parse_list_output(text); break;
            case 3: {
                static const std::string path = fuzz::temp_file("zip");
                fuzz::put_file(path, data, size);
                auto dev = std::make_shared<fuzz::Disk>(2048 * 512);
                auto vol = create_engine_for_dostype(dev, 0x444F5303);
                vol->format("Z", 0x444F5303);
                ZipHandler(path).stream_to_volume(vol.get(), "", 30, 0, "");
                vol->check(true);
                break;
            }
            case 6:
                gunzip({data, size}, [](std::span<const uint8_t>) {}, 4 << 20);
                break;
            case 4: {
                utf8_to_amiga(text);
                amiga_to_utf8(text);
                truncate_name(text, 1 + mode);
                parse_dostype(text);
                parse_size(text);
                break;
            }
            default: {
                static const std::string path = fuzz::temp_file("tar");
                fuzz::put_file(path, data, size);
                auto dev = std::make_shared<fuzz::Disk>(2048 * 512);
                auto vol = create_engine_for_dostype(dev, mode & 8 ? 0x53465302 : 0x4E474600);
                vol->format("T", mode & 8 ? 0x53465302 : 0x4E474600);
                TarExtractor(path).extract_to(vol.get(), "");
                vol->check(true);
                break;
            }
        }
    } catch (const std::exception&) {
    }
    return 0;
}
