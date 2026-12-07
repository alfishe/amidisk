// NGFS.

#include <string>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

namespace {

INSTANTIATE_TEST_SUITE_P(Ngfs, Engine, ::testing::Values(Fs{NGFS, 1, 8000}, Fs{NGFS, 1, 40000}),
                         fs_name);
INSTANTIATE_TEST_SUITE_P(Ngfs, EngineRandom, ::testing::Values(Fs{NGFS, 1, 8000}, Fs{NGFS, 1, 40000}),
                         fs_name);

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

#ifdef AMIDISK_PYTHON
TEST(Ngfs, PythonAndCppWriteTheSameBytes) { expect_same_bytes_as_python(NGFS); }
#endif

}  // namespace
