// Filesystem engines against damaged volumes: the input selects a filesystem,
// patches its metadata (optionally repairing block checksums, so that the
// damage gets past them) and then runs operations on the result.

#include <memory>

#include "fuzz_common.h"
#include "image.h"

using namespace amidisk;

namespace {

struct Kind {
    uint32_t dos_type;
    uint32_t spb;
    uint32_t sectors;
};

constexpr Kind kKinds[] = {
    {0x444F5300, 1, 1760},  {0x444F5303, 1, 1760},  {0x444F5305, 1, 1760},  {0x444F5307, 1, 1760},
    {0x50465303, 1, 4096},  {0x53465300, 1, 4096},  {0x53465302, 1, 4096},  {0x53465302, 8, 8192},
    {0x4E474600, 1, 4096},
};
constexpr size_t kCount = sizeof(kKinds) / sizeof(kKinds[0]);

struct Base {
    std::shared_ptr<fuzz::Disk> disk;
    std::vector<uint32_t> used;  // sectors holding something
};

std::vector<uint8_t> bytes(size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t(i * 7 + n);
    return v;
}

Base& base_for(size_t k) {
    static Base bases[kCount];
    Base& b = bases[k];
    if (b.disk) return b;
    const Kind& kind = kKinds[k];
    b.disk = std::make_shared<fuzz::Disk>(size_t(kind.sectors) * 512);
    auto vol = create_engine_for_dostype(b.disk, kind.dos_type, kind.spb, 2);
    vol->format("Fuzz", kind.dos_type);
    try {
        vol->mkdir("d");
        vol->mkdir("d/e");
        for (int i = 0; i < 40; ++i)
            vol->write_file("d/file" + std::to_string(i), bytes(size_t(i) * 131), {.comment = i % 3 ? "" : "note"});
        for (int i = 0; i < 40; i += 4) vol->delete_path("d/file" + std::to_string(i));
        vol->write_file("d/e/big", bytes(100000));
        vol->write_file("top", bytes(10));
    } catch (const std::exception&) {
    }
    for (uint32_t s = 0; s < kind.sectors; ++s) {
        const uint8_t* p = b.disk->data.data() + size_t(s) * 512;
        // skip file contents: keep the sectors that do not look like bytes()
        const bool empty = std::all_of(p, p + 512, [](uint8_t c) { return c == 0; });
        const bool content = uint8_t(p[1] - p[0]) == 7 && uint8_t(p[2] - p[1]) == 7 && uint8_t(p[3] - p[2]) == 7;
        if (!empty && !content) b.used.push_back(s);
    }
    b.disk->snapshot();
    return b;
}

uint32_t long_sum(const uint8_t* p, size_t n) {
    uint32_t s = 0;
    for (size_t o = 0; o + 4 <= n; o += 4)
        s += uint32_t(p[o]) << 24 | uint32_t(p[o + 1]) << 16 | uint32_t(p[o + 2]) << 8 | p[o + 3];
    return s;
}

void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i));
}

// Recompute the checksum of the filesystem block that contains `sector`.
void repair_checksum(fuzz::Disk& disk, const Kind& kind, uint32_t sector) {
    const uint32_t family = kind.dos_type >> 8;
    size_t bs = size_t(kind.spb) * 512;
    const size_t start = size_t(sector) * 512 / bs * bs;
    if (start + bs > disk.data.size()) return;
    uint8_t* b = disk.data.data() + start;
    std::vector<uint8_t> copy(b, b + bs);
    if (family == 0x534653) {  // SFS
        const uint32_t k = kind.dos_type == 0x53465302 ? 2 : 1;
        put32(copy.data() + 4, 0);
        put32(copy.data() + 4, 0u - (k + long_sum(copy.data(), bs)));
    } else if (family == 0x4E4746) {  // NGFS
        if (start == 0) {
            put32(copy.data() + 4, 0);
            put32(copy.data() + 4, 0u - long_sum(copy.data(), 512));
        } else {
            put32(copy.data() + 0x14, 0);
            const uint32_t want = uint32_t(copy[0x12]) << 8 | copy[0x13];
            put32(copy.data() + 0x14, want - long_sum(copy.data(), bs));
        }
    } else if (family == 0x444F53) {  // OFS/FFS
        put32(copy.data() + 20, 0);
        put32(copy.data() + 20, 0u - long_sum(copy.data(), bs));
    } else {
        return;
    }
    disk.write(start, copy);
}

void exercise(Volume& vol, fuzz::Input& in) {
    static const char* const paths[] = {"",       "d",          "d/e",     "d/e/big", "d/file1", "d/file2",
                                        "top",    "d/new",      "d/e/new", "x",       "d/file39", "x/y"};
    auto path = [&] { return std::string(paths[in.u8() % (sizeof(paths) / sizeof(paths[0]))]); };
    for (int op = 0; op < 24 && in.n; ++op) {
        try {
            switch (in.u8() % 9) {
                case 0: vol.check(true); break;
                case 1:
                    for (const Entry& e : vol.list_dir(path())) e.protect_str();
                    break;
                case 2: {
                    size_t total = 0;
                    vol.read_file(path(), [&](std::span<const uint8_t> c) {
                        total += c.size();
                        if (total > (8u << 20)) throw std::runtime_error("file larger than the disk");
                    });
                    break;
                }
                case 3: {
                    const std::string p = path();
                    vol.write_file(p, bytes(in.u16()));
                    break;
                }
                case 4: vol.mkdir(path()); break;
                case 5: {
                    const std::string p = path();
                    vol.delete_path(p, in.u8() & 1);
                    break;
                }
                case 6: {
                    const std::string a = path(), b = path();
                    vol.rename(a, b);
                    break;
                }
                case 7: vol.makedirs(path() + "/m/n"); break;
                default: vol.get_info(); break;
            }
        } catch (const std::exception&) {
        }
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fuzz::Input in{data, size};
    const size_t k = in.u8() % kCount;
    const bool repair = in.u8() & 1;
    Base& base = base_for(k);
    const Kind& kind = kKinds[k];
    fuzz::Disk& disk = *base.disk;

    const int patches = in.u8() % 12;
    for (int i = 0; i < patches; ++i) {
        const uint32_t sector = base.used[in.u16() % base.used.size()];
        const uint16_t where = in.u16();
        const size_t off = size_t(sector) * 512 + (where & 0x1FF);
        const uint32_t value = in.u32();
        const size_t len = 1 + ((where >> 9) & 3);
        std::vector<uint8_t> patch(len);
        for (size_t j = 0; j < len; ++j) patch[j] = uint8_t(value >> (8 * (len - 1 - j)));
        if (off + len <= disk.data.size()) disk.write(off, patch);
        if (repair) repair_checksum(disk, kind, sector);
    }
    try {
        auto vol = create_engine_for_dostype(base.disk, kind.dos_type, kind.spb, 2);
        vol->open();
        exercise(*vol, in);
        vol->check(true);
    } catch (const std::exception&) {
    }
    disk.restore();
    return 0;
}
