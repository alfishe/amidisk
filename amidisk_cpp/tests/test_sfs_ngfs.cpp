// SFS\0, SFS\2 and NGFS: formats, block sizes, random operations against a
// model, full disks, links, journals, damage and parity with the Python engines.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "blkdev/blkdev.h"
#include "fs/ngfs.h"
#include "fs/sfs.h"
#include "image.h"

using namespace amidisk;

namespace {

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

std::unique_ptr<Volume> make(const std::shared_ptr<MemDisk>& dev, const Fs& fs) {
    return create_engine_for_dostype(dev, fs.dos_type, fs.spb, 2);
}

std::unique_ptr<Volume> mount(const std::shared_ptr<MemDisk>& dev, const Fs& fs) {
    auto vol = make(dev, fs);
    vol->open();
    return vol;
}

std::vector<uint8_t> pattern(size_t n, uint32_t seed = 0) {
    std::vector<uint8_t> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = uint8_t(i * 31 + seed + (i >> 9));
    return out;
}

std::vector<uint8_t> read_all(Volume& vol, const std::string& path) {
    std::vector<uint8_t> out;
    vol.read_file(path, [&](std::span<const uint8_t> c) { out.insert(out.end(), c.begin(), c.end()); });
    return out;
}

std::vector<std::string> names(Volume& vol, const std::string& path) {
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

class SfsNgfs : public ::testing::TestWithParam<Fs> {
protected:
    std::shared_ptr<MemDisk> dev = std::make_shared<MemDisk>(GetParam().sectors, 2016);
    std::unique_ptr<Volume> vol = make(dev, GetParam());
    void SetUp() override { vol->format("Test", GetParam().dos_type); }
    void remount() { vol = mount(dev, GetParam()); }
};

TEST_P(SfsNgfs, FormatAndInfo) {
    remount();
    EXPECT_EQ(vol->get_label(), "Test");
    const VolumeInfo info = vol->get_info();
    EXPECT_EQ(info.filesystem, GetParam().dos_type == NGFS ? "NGFS" : "SFS");
    EXPECT_GT(info.free_blocks, info.total_blocks / 3);
    EXPECT_EQ(names(*vol, ""), std::vector<std::string>{GetParam().dos_type == NGFS ? ".restored" : ".recycled"});
    EXPECT_CLEAN(*vol);
}

TEST_P(SfsNgfs, FilesSurviveRemount) {
    vol->makedirs("a/b");
    const uint32_t bs = vol->get_info().block_size;
    const std::vector<size_t> sizes = {0, 1, bs - 1, bs, bs + 1, 5 * bs + 7};
    for (size_t n : sizes) {
        WriteParams p;
        p.comment = "note";
        p.protect = 0x41;
        p.mtime = 1000000000;
        vol->write_file("a/b/f" + std::to_string(n), pattern(n), p);
    }
    remount();
    for (size_t n : sizes) EXPECT_EQ(read_all(*vol, "A/B/F" + std::to_string(n)), pattern(n)) << n;
    for (const Entry& e : vol->list_dir("a/b")) {
        EXPECT_EQ(e.comment_str(), "note");
        EXPECT_EQ(e.protect, 0x41u);
        EXPECT_EQ(e.mtime_unix, 1000000000);
    }
    EXPECT_CLEAN(*vol);
}

TEST_P(SfsNgfs, OverwriteRenameDelete) {
    vol->mkdir("d");
    vol->mkdir("d/e");
    vol->write_file("d/f", pattern(5000));
    vol->write_file("d/f", pattern(100, 5));
    EXPECT_EQ(read_all(*vol, "d/f"), pattern(100, 5));
    vol->rename("d/f", "d/e/g");
    vol->rename("d/e", "moved");
    EXPECT_EQ(read_all(*vol, "moved/g"), pattern(100, 5));
    EXPECT_ANY_THROW(vol->rename("moved", "moved/inside"));
    EXPECT_ANY_THROW(vol->mkdir("d"));
    EXPECT_ANY_THROW(vol->delete_path("moved"));
    vol->delete_path("moved", true);
    vol->delete_path("d");
    EXPECT_ANY_THROW(read_all(*vol, "moved/g"));
    EXPECT_CLEAN(*vol);
}

TEST_P(SfsNgfs, RejectsBadNames) {
    EXPECT_ANY_THROW(vol->mkdir("a:b"));
    EXPECT_ANY_THROW(vol->write_file(std::string(300, 'n'), pattern(1)));
    vol->write_file(std::string(107, 'n'), pattern(1));
    EXPECT_CLEAN(*vol);
}

class SfsNgfsRandom : public SfsNgfs {};

TEST_P(SfsNgfsRandom, OperationsMatchModel) {
    std::mt19937 rnd(GetParam().spb + GetParam().dos_type + uint32_t(GetParam().sectors));
    std::map<std::string, std::vector<uint8_t>> files;
    std::set<std::string> dirs{""};
    auto pick = [&](size_t n) { return std::uniform_int_distribution<size_t>(0, n - 1)(rnd); };
    auto new_name = [&] {
        auto it = dirs.begin();
        std::advance(it, pick(dirs.size()));
        // short name FFS flavors cut names at 30 characters
        const bool short_names = GetParam().dos_type >> 8 == 0x444F53 && (GetParam().dos_type & 0xFF) < 6;
        std::string n = std::string(1 + pick(short_names ? 26 : 40), char('a' + pick(26))) + std::to_string(pick(1000));
        return it->empty() ? n : *it + "/" + n;
    };
    auto any_file = [&] {
        auto it = files.begin();
        std::advance(it, pick(files.size()));
        return it->first;
    };
    for (int step = 0; step < 700; ++step) {
        const size_t r = pick(100);
        try {
            if (r < 50) {
                const std::string p = files.empty() || pick(6) ? new_name() : any_file();
                if (dirs.count(p)) continue;
                const auto data = pattern(pick(20000), uint32_t(step));
                vol->write_file(p, data);
                files[p] = data;
            } else if (r < 60) {
                const std::string p = new_name();
                if (!files.count(p) && !dirs.count(p) && std::count(p.begin(), p.end(), '/') < 4) {
                    vol->mkdir(p);
                    dirs.insert(p);
                }
            } else if (r < 85 && !files.empty()) {
                const std::string p = any_file();
                vol->delete_path(p);
                files.erase(p);
            } else if (!files.empty()) {
                const std::string from = any_file(), to = new_name();
                if (!files.count(to) && !dirs.count(to)) {
                    vol->rename(from, to);
                    files[to] = files[from];
                    files.erase(from);
                }
            }
        } catch (const std::runtime_error& ex) {
            const std::string what = ex.what();
            ASSERT_TRUE(what.find("disk full") != std::string::npos || what.find("volume full") != std::string::npos ||
                        what.find("volume is full") != std::string::npos)
                << what;
        }
        if (step % 100 == 99) {
            remount();
            EXPECT_CLEAN(*vol);
        }
    }
    for (const auto& [path, data] : files) EXPECT_EQ(read_all(*vol, path), data) << path;
}

TEST_P(SfsNgfs, FullDiskRollsBackAndFragmentedFilesWork) {
    const uint32_t bs = vol->get_info().block_size;
    int count = 0;
    try {
        for (;; ++count) vol->write_file("s" + std::to_string(count), pattern(bs));
    } catch (const std::runtime_error& ex) {
        ASSERT_NE(std::string(ex.what()).find("disk full"), std::string::npos) << ex.what();
    }
    EXPECT_CLEAN(*vol);
    for (int i = 0; i < count; i += 2) vol->delete_path("s" + std::to_string(i));
    const uint64_t free = vol->get_info().free_blocks;
    const auto data = pattern(size_t(free * 3 / 4) * bs - 7, 9);
    vol->write_file("huge", data);
    remount();
    EXPECT_EQ(read_all(*vol, "huge"), data);
    EXPECT_CLEAN(*vol);
    vol->delete_path("huge");
    EXPECT_EQ(vol->get_info().free_blocks, free);
    EXPECT_CLEAN(*vol);
}

TEST_P(SfsNgfs, ManyFilesGrowAndShrinkDirectories) {
    vol->mkdir("d");
    for (int i = 0; i < 600; ++i) vol->write_file("d/f" + std::to_string(i), pattern(i % 700 + 1));
    EXPECT_EQ(vol->list_dir("d").size(), 600u);
    EXPECT_CLEAN(*vol);
    for (int i = 0; i < 600; ++i) vol->delete_path("d/f" + std::to_string((i * 7) % 600));
    EXPECT_TRUE(vol->list_dir("d").empty());
    EXPECT_CLEAN(*vol);
}

TEST_P(SfsNgfs, ReadOnlyDevice) {
    dev->read_only = true;
    remount();
    EXPECT_TRUE(vol->is_read_only());
    EXPECT_ANY_THROW(vol->mkdir("x"));
    EXPECT_ANY_THROW(vol->format("x", GetParam().dos_type));
}

// Flipping bytes anywhere in the metadata must never crash; operations either
// work or throw.
TEST_P(SfsNgfs, SurvivesDamage) {
    vol->makedirs("d/e");
    for (int i = 0; i < 60; ++i) vol->write_file("d/f" + std::to_string(i), pattern(i * 97));
    const std::vector<uint8_t> good = dev->data;
    std::vector<size_t> used;
    for (size_t s = 0; s < good.size() / 512; ++s)
        if (std::any_of(good.begin() + s * 512, good.begin() + (s + 1) * 512, [](uint8_t c) { return c; }))
            used.push_back(s);
    std::mt19937 rnd(1234);
    for (int round = 0; round < 150; ++round) {
        dev->data = good;
        for (int k = 0; k <= round % 4; ++k) {
            const size_t at = used[rnd() % used.size()] * 512 + rnd() % 512;
            dev->data[at] ^= uint8_t(1 + rnd() % 255);
        }
        try {
            auto v = mount(dev, GetParam());
            v->check(true);
            for (const Entry& e : v->list_dir("d"))
                if (e.is_file()) read_all(*v, "d/" + e.name_str());
            v->write_file("d/new", pattern(3000));
            v->delete_path("d", true);
        } catch (const std::exception&) {
        }
    }
}

INSTANTIATE_TEST_SUITE_P(
    All, SfsNgfsRandom,
    ::testing::Values(Fs{SFS0, 1, 8000}, Fs{SFS2, 1, 8000}, Fs{SFS2, 8, 16000}, Fs{SFS0, 64, 64000},
                      Fs{NGFS, 1, 8000}, Fs{NGFS, 1, 40000}));

INSTANTIATE_TEST_SUITE_P(
    All, SfsNgfs,
    ::testing::Values(Fs{SFS0, 1, 8000}, Fs{SFS2, 1, 8000}, Fs{SFS2, 8, 16000}, Fs{SFS0, 64, 64000},
                      Fs{NGFS, 1, 8000}, Fs{NGFS, 1, 40000}),
    [](const ::testing::TestParamInfo<Fs>& info) {
        const Fs& f = info.param;
        const std::string name = f.dos_type == NGFS ? "NGFS" : (f.dos_type == SFS2 ? "SFS2" : "SFS0");
        return name + "_" + std::to_string(f.spb) + "_" + std::to_string(f.sectors);
    });

TEST(Ngfs, BlockSizeTableAndLayout) {
    EXPECT_EQ(ngfs_block_size_for(1 << 20), 512u);
    EXPECT_EQ(ngfs_block_size_for(11 << 20), 1024u);
    EXPECT_EQ(ngfs_block_size_for(2ULL << 30), 2048u);
    EXPECT_EQ(ngfs_block_size_for(200ULL << 30), 4096u);
    EXPECT_ANY_THROW(ngfs_block_size_for(1000000));
    for (const auto& [total, bs] : std::vector<std::pair<uint64_t, uint32_t>>{
             {2048, 512}, {8192, 512}, {100000, 1024}, {1 << 20, 2048}}) {
        const NGFSLayout lay = ngfs_layout(total, bs, 2);
        const uint64_t covered = uint64_t(lay.n - 1) * lay.bpm + lay.r;
        EXPECT_EQ(covered + lay.n + 33 + lay.first_alloc + 1, total);
    }
}

TEST(Ngfs, CaseRules) {
    EXPECT_EQ(ngfs_name_key("abc"), ngfs_name_key("ABC"));
    EXPECT_EQ(ngfs_name_key("\xc3\xa9"), ngfs_name_key("\xc3\x89"));  // UTF-8
    EXPECT_NE(ngfs_name_key("\xe9"), ngfs_name_key("\xc9"));          // Latin-1
}

TEST(Ngfs, HardAndSoftLinks) {
    auto dev = std::make_shared<MemDisk>(8192);
    NGFSVolume vol(dev);
    vol.format("T");
    vol.mkdir("d");
    vol.write_file("target", pattern(700), {.comment = "c"});
    vol.make_hardlink("one", "target");
    vol.make_hardlink("d/two", "one");
    EXPECT_EQ(read_all(vol, "d/two"), pattern(700));
    EXPECT_CLEAN(vol);
    vol.delete_path("one");
    vol.make_hardlink("three", "target");
    vol.delete_path("target");  // survives as the newest link
    EXPECT_EQ(names(vol, ""), (std::vector<std::string>{".restored", "d", "three"}));
    EXPECT_EQ(read_all(vol, "d/two"), pattern(700));
    EXPECT_CLEAN(vol);
    vol.mkdir("dir");
    vol.write_file("dir/in", pattern(3));
    vol.make_hardlink("alias", "dir");
    EXPECT_ANY_THROW(vol.make_hardlink("dir/self", "dir"));
    vol.delete_path("dir", true);
    EXPECT_EQ(read_all(vol, "alias/in"), pattern(3));
    vol.make_softlink("soft", "T:some/where");
    EXPECT_EQ(vol.read_softlink("soft"), "T:some/where");
    EXPECT_TRUE(vol.resolve("soft").is_link());
    vol.set_comment("soft", "linked");
    EXPECT_CLEAN(vol);
}

TEST(Ngfs, JournalIsReplayed) {
    auto dev = std::make_shared<MemDisk>(8192);
    NGFSVolume vol(dev);
    vol.format("T");
    const auto before = dev->data;
    vol.write_file("journaled", pattern(100));
    const auto after = dev->data;
    // leave one changed cluster only in the journal, as after a crash
    size_t changed = 0;
    while (std::memcmp(&before[changed * 512], &after[changed * 512], 512) == 0) ++changed;
    const size_t home = changed & ~size_t(31);
    const NGFSLayout lay = ngfs_layout(8192, 512, 2);
    std::copy(before.begin() + home * 512, before.begin() + (home + 32) * 512, dev->data.begin() + home * 512);
    std::copy(after.begin() + home * 512, after.begin() + (home + 32) * 512,
              dev->data.begin() + lay.journal * 512);
    meta::Buf head(512, 0);
    meta::put64(head, 0, lay.journal + 32);
    meta::put64(head, 0x28, home);
    meta::put32(head, 0x30, 0x4072B926);
    meta::put32(head, 0x34, 32);
    meta::put32(head, 0x14, 0u - meta::long_sum(head.data(), head.size()));
    std::copy(head.begin(), head.end(), dev->data.begin() + (lay.journal + 32) * 512);

    const auto crashed = dev->data;
    NGFSVolume again(dev);
    again.open();
    EXPECT_TRUE(again.pending_transaction());
    EXPECT_EQ(read_all(again, "journaled"), pattern(100));
    EXPECT_EQ(dev->data, crashed);  // reading changes nothing
    again.mkdir("after");
    NGFSVolume last(dev);
    last.open();
    EXPECT_FALSE(last.pending_transaction());
    EXPECT_EQ(read_all(last, "journaled"), pattern(100));
    EXPECT_CLEAN(last);
}

TEST(Sfs, RootBlockDescribesThePartition) {
    for (uint32_t dos_type : {SFS0, SFS2}) {
        auto dev = std::make_shared<MemDisk>(8192, 2016);
        SFSVolume vol(dev, dos_type);
        vol.format("T", dos_type);
        const meta::Buf root(dev->data.begin(), dev->data.begin() + 512);
        EXPECT_EQ(meta::be32(root, 0), dos_type);
        EXPECT_EQ(meta::be16(root, 12), dos_type == SFS2 ? 4 : 3);
        EXPECT_EQ(meta::be64(root, 32), 2016u * 512);
        EXPECT_EQ(meta::be64(root, 40), (2016u + 8192) * 512);
    }
}

TEST(Sfs, SoftLink) {
    auto dev = std::make_shared<MemDisk>(8192);
    SFSVolume vol(dev, SFS2);
    vol.format("T", SFS2);
    vol.make_softlink("link", "T:some/where");
    EXPECT_EQ(vol.read_softlink("link"), "T:some/where");
    EXPECT_CLEAN(vol);
    vol.delete_path("link");
    EXPECT_CLEAN(vol);
}

#ifdef AMIDISK_PYTHON
// The same operations through both implementations give identical images.
TEST(Parity, PythonAndCppWriteTheSameBytes) {
    namespace fs = std::filesystem;
    const int64_t when = 1000000000;
    for (uint32_t dos_type : {SFS0, SFS2, NGFS}) {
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

}  // namespace

namespace {

// Regressions found while hardening the older FFS engine.
TEST(FfsRegression, RepairKeepsDataBlocksOfAHealthyVolume) {
    auto dev = std::make_shared<MemDisk>(1760);
    auto vol = create_engine_for_dostype(dev, 0x444F5303);
    vol->format("T", 0x444F5303);
    vol->write_file("f", pattern(100000));
    EXPECT_EQ(vol->repair(true), 0u);
    EXPECT_CLEAN(*vol);
}

TEST(FfsRegression, RenameOnLongNameVolume) {
    for (uint32_t dos_type : {0x444F5303u, 0x444F5307u}) {
        auto dev = std::make_shared<MemDisk>(1760);
        auto vol = create_engine_for_dostype(dev, dos_type);
        vol->format("T", dos_type);
        vol->write_file("before", pattern(10), {.comment = "note"});
        vol->rename("before", "after");
        auto again = create_engine_for_dostype(dev, dos_type);
        again->open();
        EXPECT_EQ(names(*again, ""), std::vector<std::string>{"after"}) << std::hex << dos_type;
        EXPECT_EQ(read_all(*again, "after"), pattern(10));
        EXPECT_EQ(again->list_dir("").at(0).comment_str(), "note");
        EXPECT_CLEAN(*again);
    }
}

TEST(FfsRegression, DeletedDirectoriesLeaveTheCaches) {
    auto dev = std::make_shared<MemDisk>(1760);
    auto vol = create_engine_for_dostype(dev, 0x444F5303);
    vol->format("T", 0x444F5303);
    vol->makedirs("a/b");
    vol->write_file("a/b/one", pattern(600));
    vol->delete_path("a", true);
    vol->write_file("reuse", pattern(5000));
    vol->makedirs("a/b");
    vol->write_file("a/b/two", pattern(700));
    EXPECT_EQ(read_all(*vol, "a/b/two"), pattern(700));
    vol->rename("a", "c");
    EXPECT_ANY_THROW(vol->write_file("a/b/three", pattern(1)));
    EXPECT_EQ(read_all(*vol, "reuse"), pattern(5000));
    EXPECT_CLEAN(*vol);
}

TEST(FfsRegression, FullDiskLeaksNothing) {
    auto dev = std::make_shared<MemDisk>(1760);
    auto vol = create_engine_for_dostype(dev, 0x444F5303);
    vol->format("T", 0x444F5303);
    const uint64_t free = vol->get_info().free_blocks;
    EXPECT_ANY_THROW(vol->write_file("big", pattern(2000000)));
    EXPECT_EQ(vol->get_info().free_blocks, free);
    vol->write_file("small", pattern(10));
    EXPECT_CLEAN(*vol);
}

}  // namespace

namespace {

TEST(FfsRegression, LongCommentNextToALongName) {
    auto dev = std::make_shared<MemDisk>(1760);
    auto vol = create_engine_for_dostype(dev, 0x444F5307);
    vol->format("T", 0x444F5307);
    const std::string name(100, 'n'), comment(70, 'c');
    vol->write_file(name, pattern(10), {.comment = comment});
    EXPECT_EQ(vol->list_dir("").at(0).comment_str(), comment);
    EXPECT_CLEAN(*vol);
    vol->rename(name, "short");
    EXPECT_EQ(vol->list_dir("").at(0).comment_str(), comment);
    EXPECT_CLEAN(*vol);
    vol->rename("short", name);
    EXPECT_EQ(vol->list_dir("").at(0).comment_str(), comment);
    EXPECT_CLEAN(*vol);
    vol->delete_path(name);
    EXPECT_CLEAN(*vol);
}

// The same random operations as for the other filesystems.
INSTANTIATE_TEST_SUITE_P(
    Ffs, SfsNgfsRandom,
    ::testing::Values(Fs{0x444F5300, 1, 3520}, Fs{0x444F5303, 1, 3520}, Fs{0x444F5307, 1, 3520},
                      Fs{0x444F5303, 4, 16000}));

}  // namespace

namespace {

// Independent volumes used from several threads at once: the engines must not
// share mutable state (run under ThreadSanitizer).
TEST(Threads, IndependentVolumesInParallel) {
    const std::vector<Fs> kinds = {{0x444F5303, 1, 3520}, {0x444F5307, 1, 3520}, {SFS0, 1, 8000},
                                   {SFS2, 1, 8000},       {NGFS, 1, 8000},       {SFS2, 8, 16000},
                                   {NGFS, 1, 8000},       {SFS2, 1, 8000}};
    std::vector<std::string> failures(kinds.size());
    std::vector<std::thread> workers;
    for (size_t k = 0; k < kinds.size(); ++k) {
        workers.emplace_back([&, k] {
            try {
                auto dev = std::make_shared<MemDisk>(kinds[k].sectors);
                auto vol = make(dev, kinds[k]);
                vol->format("T", kinds[k].dos_type);
                for (int i = 0; i < 60; ++i) vol->write_file("f" + std::to_string(i), pattern(size_t(i) * 97, k));
                for (int i = 0; i < 60; i += 2) vol->delete_path("f" + std::to_string(i));
                for (const Entry& e : vol->list_dir("")) e.mtime_str();
                if (!vol->check(true).ok) failures[k] = "check failed";
                if (read_all(*vol, "f59") != pattern(59 * 97, k)) failures[k] = "wrong data";
            } catch (const std::exception& ex) {
                failures[k] = ex.what();
            }
        });
    }
    for (auto& w : workers) w.join();
    for (size_t k = 0; k < kinds.size(); ++k) EXPECT_EQ(failures[k], "") << k;
}

}  // namespace
