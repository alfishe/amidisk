// Regressions found while hardening the older FFS engine.

#include <string>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

namespace {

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
INSTANTIATE_TEST_SUITE_P(Ffs0, EngineRandom, ::testing::Values(Fs{0x444F5300, 1, 3520}),
                         fs_name);
INSTANTIATE_TEST_SUITE_P(Ffs3, EngineRandom, ::testing::Values(Fs{0x444F5303, 1, 3520}, Fs{0x444F5303, 4, 16000}),
                         fs_name);
INSTANTIATE_TEST_SUITE_P(Ffs7, EngineRandom, ::testing::Values(Fs{0x444F5307, 1, 3520}),
                         fs_name);

}  // namespace
