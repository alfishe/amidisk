// Image containers (qcow2, VHD, VDI, VMDK, ...) and the decoders below them.

#include <memory>

#include "archives/dms.h"
#include "archives/lzma.h"
#include "archives/zstd.h"
#include "blkdev/container.h"
#include "fuzz_common.h"

using namespace amidisk;

namespace {

void use_container(const std::string& path, bool read_only) {
    const auto dev = open_container(path, read_only);
    if (!dev || dev->size_bytes() < 8192) return;
    dev->describe();
    Bytes buf(8192);
    const uint64_t last = dev->size_bytes() - buf.size();
    for (const uint64_t off : {uint64_t(0), last / 1024 * 512, last}) {
        try {
            dev->read(off, buf);
        } catch (const BlockDeviceError&) {
        }
        if (read_only) continue;
        try {
            dev->write(off, Bytes(1024, 'w'));
            dev->read(off, buf);
        } catch (const BlockDeviceError&) {
        }
    }
}

// One DMS track with valid checksums around the fuzzer's bytes: otherwise the
// decoders are never reached.
Bytes dms_file(uint8_t mode, uint8_t flags, uint16_t middle, std::span<const uint8_t> body) {
    Bytes out(76);
    std::memcpy(out.data(), "DMS!", 4);
    write_be16(out, 54, dms_crc16(std::span<const uint8_t>(out).subspan(4, 50)));
    const auto track = std::span<uint8_t>(out).subspan(56);
    track[0] = 'T';
    track[1] = 'R';
    write_be16(track, 6, uint16_t(body.size()));
    write_be16(track, 8, middle);
    write_be16(track, 10, 11264);
    track[12] = flags;
    track[13] = mode;
    write_be16(track, 16, dms_crc16(body));
    write_be16(track, 18, dms_crc16(track.first(18)));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 4) return 0;
    const uint8_t mode = data[0];
    const std::span<const uint8_t> in(data + 1, size - 1);
    try {
        switch (mode % 8) {
            case 0: unzstd(in, 65536); break;
            case 1: unlzma_raw(in, 4096); break;
            case 2: chd_decode(0x68756666, in, 4096); break;    // huff
            case 3: chd_decode(0x666C6163, in, 4096); break;    // flac
            case 4:
                if (in.size() < 65000)
                    undms(dms_file(uint8_t(in[0] % 7), uint8_t(mode >> 3), uint16_t(in[1] << 6), in.subspan(2)));
                break;
            default: {
                static const std::string path = fuzz::temp_file("container");
                fuzz::put_file(path, in.data(), in.size());
                use_container(path, mode % 8 == 5);
            }
        }
    } catch (const std::exception&) {
    }
    return 0;
}
