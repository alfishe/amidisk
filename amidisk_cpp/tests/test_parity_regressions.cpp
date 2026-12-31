// Defects found by running the Python and C++ tools against each other
// (amidisk_python/tests/test_cli_parity.py), pinned down without Python.
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../fuzz/fuzz_common.h"
#include "archives/inflate.h"
#include "archives/zip.h"
#include "cli_util.h"
#include "fs/ffs.h"
#include "fs/pfs3.h"
#include "image.h"
#include "rdb/rdisk.h"

using namespace amidisk;

namespace {

std::shared_ptr<fuzz::Disk> disk(size_t mb) { return std::make_shared<fuzz::Disk>(mb << 20); }

std::vector<uint8_t> bytes(const std::string& s) { return {s.begin(), s.end()}; }

uint32_t be32(const fuzz::Disk& d, size_t off) {
    return (uint32_t(d.data[off]) << 24) | (uint32_t(d.data[off + 1]) << 16) |
           (uint32_t(d.data[off + 2]) << 8) | d.data[off + 3];
}

constexpr int64_t kOld = 1000000000;  // 2001-09-09 01:46:40

}  // namespace

TEST(ParityRegression, EmbeddedDriverUsesTheHardblocksLayout) {
    auto dev = disk(8);
    auto rdb = RDisk::create(dev);
    const std::string driver = fuzz::temp_file("driver");
    const std::vector<uint8_t> code(2000, 0x5A);
    fuzz::put_file(driver, code.data(), code.size());
    rdb->add_filesystem(driver, 0x50465303, 19, 2);
    rdb->add_partition("DH0", 1 << 20);  // must still find a free RDB block

    size_t fshd = 0;
    while (fshd < 256 && be32(*dev, fshd * 512) != 0x46534844) ++fshd;
    ASSERT_LT(fshd, 256u);
    const size_t at = fshd * 512;
    EXPECT_EQ(be32(*dev, at + 8 * 4), 0x50465303u);   // DosType
    EXPECT_EQ(be32(*dev, at + 9 * 4), (19u << 16) | 2);
    EXPECT_EQ(be32(*dev, at + 10 * 4), 0x180u);       // patch flags
    EXPECT_NE(be32(*dev, at + 18 * 4), 0u);           // SegList
    EXPECT_EQ(be32(*dev, at + 19 * 4), 0xFFFFFFFFu);  // GlobalVec
}

TEST(ParityRegression, DeletedPartitionBlockIsScrubbed) {
    auto dev = disk(8);
    auto rdb = RDisk::create(dev);
    rdb->add_partition("DH0", 1 << 20);
    rdb->delete_partition("DH0");
    for (size_t blk = 1; blk < 256; ++blk) EXPECT_NE(be32(*dev, blk * 512), 0x50415254u);
}

TEST(ParityRegression, LongNamesKeepNameCommentAndDate) {
    auto dev = disk(4);
    FFSVolume vol(dev, 1, 2, 0x444F5307);
    vol.format("Long", 0x444F5307);
    const std::string name(100, 'n');
    const std::string comment(60, 'c');
    vol.write_file(name, bytes("data"), {.comment = comment, .mtime = kOld});
    const auto entries = vol.list_dir("");
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].name_str(), name);
    EXPECT_EQ(entries[0].comment_str(), comment);
    EXPECT_EQ(entries[0].mtime_unix, kOld);
    EXPECT_TRUE(vol.check(true).errors.empty());
}

// A backslash is an ordinary character of an Amiga name; only '/' separates.
template <class V>
void backslash_belongs_to_the_name(V& vol) {
    vol.mkdir("d");
    vol.write_file("d/blue\\box", bytes("x"));
    auto entries = vol.list_dir("d");
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].name_str(), "blue\\box");
    EXPECT_THROW(vol.delete_path("d/blue/box"), std::exception);
    vol.rename("d/blue\\box", "a\\b");
    EXPECT_TRUE(vol.list_dir("d").empty());
    vol.delete_path("a\\b");
    EXPECT_EQ(vol.list_dir("").size(), 1u);
    EXPECT_TRUE(vol.check(true).errors.empty());
}

TEST(ParityRegression, FfsBackslashBelongsToTheName) {
    FFSVolume vol(disk(4), 1, 2, 0x444F5303);
    vol.format("Slash", 0x444F5303);
    backslash_belongs_to_the_name(vol);
}

TEST(ParityRegression, Pfs3BackslashBelongsToTheName) {
    PFS3Volume vol(disk(8), 1, 0x50465303);
    vol.format("Slash", 0x50465303);
    vol.open();
    backslash_belongs_to_the_name(vol);
}

TEST(ParityRegression, DirCacheFollowsEveryChange) {
    auto dev = disk(4);
    FFSVolume vol(dev, 1, 2, 0x444F5305);
    vol.format("Cache", 0x444F5305);
    vol.mkdir("d");
    for (int i = 0; i < 80; ++i) vol.write_file("d/file" + std::to_string(i), bytes("x"));
    for (int i = 0; i < 80; i += 2) vol.delete_path("d/file" + std::to_string(i));
    vol.rename("d/file1", "moved");
    EXPECT_TRUE(vol.check(true).errors.empty());
    vol.delete_path("d", true);
    EXPECT_TRUE(vol.check(true).errors.empty());
}

TEST(ParityRegression, Pfs3WritesRenamesAndReopens) {
    auto dev = disk(8);
    {
        PFS3Volume vol(dev, 1, 0x50465303);
        vol.format("P", 0x50465303);
    }
    PFS3Volume vol(dev, 1, 0x50465303);
    vol.open();  // an existing volume must be writable
    vol.mkdir("a");
    vol.mkdir("b");
    // enough names for several directory blocks
    for (int i = 0; i < 150; ++i)
        vol.write_file("a/file-" + std::to_string(i), bytes("x"), {.mtime = kOld});
    EXPECT_EQ(vol.list_dir("a").size(), 150u);
    vol.rename("a", "b/a");
    EXPECT_THROW(vol.rename("b", "b/a/loop"), std::exception);
    vol.rename("b/a/file-7", "seven");
    const auto root = vol.list_dir("");
    ASSERT_EQ(root.size(), 2u);
    EXPECT_EQ(root[1].name_str(), "seven");
    EXPECT_EQ(root[1].mtime_unix, kOld);
    EXPECT_EQ(vol.list_dir("b/a").size(), 149u);
    vol.delete_path("b", true);
    EXPECT_EQ(vol.list_dir("").size(), 1u);
    EXPECT_TRUE(vol.check(true).errors.empty());
}

TEST(ParityRegression, Pfs3WriteRejectsDamagedStructures) {
    auto dev = disk(8);
    {
        PFS3Volume vol(dev, 1, 0x50465303);
        vol.format("P", 0x50465303);
        vol.write_file("file", bytes("x"));
    }
    const auto good = dev->data;
    auto put32 = [&](size_t off, uint32_t v) {
        for (int i = 0; i < 4; ++i) dev->data[off + i] = uint8_t(v >> (24 - 8 * i));
    };
    auto write_fails = [&] {
        try {
            PFS3Volume vol(dev, 1, 0x50465303);
            vol.open();
            for (int i = 0; i < 400; ++i) vol.mkdir("d" + std::to_string(i));
        } catch (const std::exception&) {
            return true;
        }
        return false;
    };
    // a reserved area far larger than its bitmap, with no free bit set in it
    const size_t root = 2 * 512;
    put32(root + 52, 15000);  // lastreserved
    for (size_t off = root + 512 + 12; off < root + 1024; off += 4) put32(off, 0);
    EXPECT_TRUE(write_fails());

    // a directory entry that claims to be longer than what is left of the block
    dev->data = good;
    for (size_t blk = 2; blk < 600; ++blk) {
        const size_t at = blk * 512;
        if (dev->data[at] == 'D' && dev->data[at + 1] == 'B') dev->data[at + 20 + 17] = 250;
    }
    EXPECT_TRUE(write_fails());
}

TEST(ParityRegression, Pfs3DeleteSurvivesADamagedName) {
    auto dev = disk(8);
    {
        PFS3Volume vol(dev, 1, 0x50465303);
        vol.format("P", 0x50465303);
        vol.mkdir("outer");
        vol.mkdir("outer/inner");
    }
    // give "inner" an empty name
    const std::string name = "inner";
    auto at = std::search(dev->data.begin(), dev->data.end(), name.begin(), name.end());
    ASSERT_NE(at, dev->data.end());
    *(at - 1) = 0;
    PFS3Volume vol(dev, 1, 0x50465303);
    vol.open();
    EXPECT_THROW(vol.delete_path("outer", true), std::exception);
}

TEST(ParityRegression, NamesOutsideLatin1) {
    EXPECT_EQ(utf8_to_amiga("caf\xC3\xA9"), "caf\xE9");
    EXPECT_EQ(utf8_to_amiga("\xD0\xB6.txt"), "?.txt");
    EXPECT_EQ(utf8_to_amiga("caf\xE9"), "caf\xE9");  // already Latin-1
}

TEST(Inflate, GzipRoundTrip) {
    // python3: gzip.compress(b"abcabcabcabc\n", mtime=0)
    const std::vector<uint8_t> packed = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
                                         0x13, 0x4b, 0x4c, 0x4a, 0x4e, 0x84, 0x21, 0x2e, 0x00,
                                         0x0c, 0x9c, 0x39, 0x13, 0x0d, 0x00, 0x00, 0x00};
    std::vector<uint8_t> out;
    auto sink = [&](std::span<const uint8_t> part) { out.insert(out.end(), part.begin(), part.end()); };
    gunzip(packed, sink);
    EXPECT_EQ(out, bytes("abcabcabcabc\n"));
    auto broken = packed;
    broken.resize(12);
    EXPECT_THROW(gunzip(broken, sink), std::runtime_error);
    EXPECT_EQ(crc32(bytes("123456789")), 0xCBF43926u);
}
