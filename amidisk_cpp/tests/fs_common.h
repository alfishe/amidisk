// Helpers and the fixtures shared by the filesystem engine tests.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>

#include "blkdev/blkdev.h"
#include "fs/ngfs.h"
#include "fs/sfs.h"
#include "image.h"

namespace amidisk_test {

using namespace amidisk;

class MemDisk : public BlockDevice {
public:
    std::vector<uint8_t> data;
    uint64_t start = 0;
    bool read_only = false;

    explicit MemDisk(uint64_t sectors, uint64_t start_sector = 0)
        : data(sectors * 512, 0), start(start_sector) {}
    Geometry geometry() const override { return {uint32_t(data.size() / 512 / 32), 1, 32}; }
    uint32_t sector_size() const override { return 512; }
    uint64_t size_bytes() const override { return data.size(); }
    uint64_t start_byte() const override { return start * 512; }
    void read(uint64_t off, std::span<uint8_t> buf) const override {
        if (off > data.size() || buf.size() > data.size() - off) throw BlockDeviceError("read out of range");
        std::memcpy(buf.data(), data.data() + off, buf.size());
    }
    void write(uint64_t off, std::span<const uint8_t> buf) override {
        if (off > data.size() || buf.size() > data.size() - off) throw BlockDeviceError("write out of range");
        std::memcpy(data.data() + off, buf.data(), buf.size());
    }
    void flush() override {}
    void close() override {}
    DeviceKind kind() const override { return DeviceKind::Image; }
    bool is_read_only() const override { return read_only; }
};

constexpr uint32_t SFS0 = 0x53465300, SFS2 = 0x53465302, NGFS = 0x4E474600;

struct Fs {
    uint32_t dos_type;
    uint32_t spb;
    uint64_t sectors;
};

inline std::unique_ptr<Volume> make(const std::shared_ptr<MemDisk>& dev, const Fs& fs) {
    return create_engine_for_dostype(dev, fs.dos_type, fs.spb, 2);
}
inline std::unique_ptr<Volume> mount(const std::shared_ptr<MemDisk>& dev, const Fs& fs) {
    auto vol = make(dev, fs);
    vol->open();
    return vol;
}
inline std::vector<uint8_t> pattern(size_t n, uint32_t seed = 0) {
    std::vector<uint8_t> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = uint8_t(i * 31 + seed + (i >> 9));
    return out;
}
inline std::vector<uint8_t> read_all(Volume& vol, const std::string& path) {
    std::vector<uint8_t> out;
    vol.read_file(path, [&](std::span<const uint8_t> c) { out.insert(out.end(), c.begin(), c.end()); });
    return out;
}
inline std::vector<std::string> names(Volume& vol, const std::string& path) {
    std::vector<std::string> out;
    for (const Entry& e : vol.list_dir(path)) out.push_back(e.name_str());
    return out;
}

#define EXPECT_CLEAN(vol)                                                         \
    do {                                                                          \
        const CheckReport report_ = (vol).check(true);                            \
        EXPECT_TRUE(report_.ok) << (report_.errors.empty() ? "" : report_.errors[0]); \
        EXPECT_TRUE(report_.warnings.empty()) << report_.warnings[0];             \
    } while (0)

// Format, file, directory, full disk and damage tests (test_engine_common.cpp);
// each filesystem instantiates them in its own file.
class Engine : public ::testing::TestWithParam<Fs> {
protected:
    std::shared_ptr<MemDisk> dev = std::make_shared<MemDisk>(GetParam().sectors, 2016);
    std::unique_ptr<Volume> vol = make(dev, GetParam());
    void SetUp() override { vol->format("Test", GetParam().dos_type); }
    void remount() { vol = mount(dev, GetParam()); }
};

class EngineRandom : public Engine {};

inline std::string fs_name(const ::testing::TestParamInfo<Fs>& info) {
    const Fs& f = info.param;
    return std::to_string(f.spb) + "_" + std::to_string(f.sectors);
}

#ifdef AMIDISK_PYTHON
// The same operations through both implementations give identical images.
inline void expect_same_bytes_as_python(uint32_t dos_type) {
    namespace fs = std::filesystem;
    const int64_t when = 1000000000;
    {
        const fs::path dir = fs::temp_directory_path() / ("amidisk_parity_" + std::to_string(dos_type));
        fs::create_directories(dir);
        const fs::path script = dir / "run.py", image = dir / "py.img";
        {
            std::ofstream out(script);
            out << R"PY(
import datetime, sys
sys.path.insert(0, sys.argv[1])
from amidisk.blkdev import BlockDevice
from amidisk.fs import sfs, ngfs
from amidisk.fs.util import EPOCH

class Fixed(datetime.datetime):
    @classmethod
    def now(cls, tz=None):
        return EPOCH + datetime.timedelta(seconds=1000000000)
sfs.datetime = ngfs.datetime = Fixed

class Mem(BlockDevice):
    num_blocks, read_only, data = 8192, False, bytearray(8192 * 512)
    def read(self, lba, count=1):
        return bytes(self.data[lba * 512:(lba + count) * 512])
    def write(self, lba, data):
        self.data[lba * 512:lba * 512 + len(data)] = bytes(data)

def pattern(n):
    return bytes((i * 31 + (i >> 9)) & 255 for i in range(n))

dt = int(sys.argv[3])
dev = Mem()
v = ngfs.NGFSVolume(dev) if dt == 0x4E474600 else sfs.SFSVolume(dev, dos_type=dt)
v.format("Parity")
v.makedirs("a/b")
for i in range(150):
    v.write_file("a/f%d" % i, pattern(i * 53), comment=b"x" * (i % 5))
for i in range(0, 150, 3):
    v.delete("a/f%d" % i)
v.write_file("a/b/big", pattern(300000))
v.rename("a/f1", "a/b/renamed")
v.make_softlink("soft", "Parity:a/b")
open(sys.argv[2], "wb").write(dev.data)
)PY";
        }
        const std::string command = std::string("\"") + AMIDISK_PYTHON + "\" \"" + script.string() + "\" \"" +
                                    AMIDISK_PYTHON_SRC + "\" \"" + image.string() + "\" " +
                                    std::to_string(dos_type);
#ifdef _WIN32
        ASSERT_EQ(std::system(("\"" + command + "\"").c_str()), 0);
#else
        ASSERT_EQ(std::system(command.c_str()), 0);
#endif
        std::ifstream in(image, std::ios::binary);
        const std::vector<uint8_t> expected((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        auto dev = std::make_shared<MemDisk>(8192);
        auto vol = create_engine_for_dostype(dev, dos_type);
        auto* sfs = dynamic_cast<SFSVolume*>(vol.get());
        auto* ng = dynamic_cast<NGFSVolume*>(vol.get());
        if (sfs) sfs->set_fixed_time(when);
        else ng->set_fixed_time(when);
        vol->format("Parity", dos_type);
        vol->makedirs("a/b");
        for (int i = 0; i < 150; ++i)
            vol->write_file("a/f" + std::to_string(i), pattern(size_t(i) * 53),
                            {.comment = std::string(i % 5, 'x')});
        for (int i = 0; i < 150; i += 3) vol->delete_path("a/f" + std::to_string(i));
        vol->write_file("a/b/big", pattern(300000));
        vol->rename("a/f1", "a/b/renamed");
        if (sfs) sfs->make_softlink("soft", "Parity:a/b");
        else ng->make_softlink("soft", "Parity:a/b");

        ASSERT_EQ(expected.size(), dev->data.size()) << std::hex << dos_type;
        const auto diff = std::mismatch(expected.begin(), expected.end(), dev->data.begin());
        EXPECT_TRUE(diff.first == expected.end())
            << std::hex << dos_type << std::dec << " differs at sector " << (diff.first - expected.begin()) / 512;
        in.close();
        fs::remove_all(dir);
    }
}
#endif

}  // namespace amidisk_test
