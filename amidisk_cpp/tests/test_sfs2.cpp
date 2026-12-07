// SFS\2.

#include <string>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

namespace {

INSTANTIATE_TEST_SUITE_P(Sfs2, Engine, ::testing::Values(Fs{SFS2, 1, 8000}, Fs{SFS2, 8, 16000}),
                         fs_name);
INSTANTIATE_TEST_SUITE_P(Sfs2, EngineRandom, ::testing::Values(Fs{SFS2, 1, 8000}, Fs{SFS2, 8, 16000}),
                         fs_name);

TEST(Sfs2, RootBlockDescribesThePartition) {
    auto dev = std::make_shared<MemDisk>(8192, 2016);
    SFSVolume vol(dev, SFS2);
    vol.format("T", SFS2);
    const meta::Buf root(dev->data.begin(), dev->data.begin() + 512);
    EXPECT_EQ(meta::be32(root, 0), SFS2);
    EXPECT_EQ(meta::be16(root, 12), 4);
    EXPECT_EQ(meta::be64(root, 32), 2016u * 512);
    EXPECT_EQ(meta::be64(root, 40), (2016u + 8192) * 512);
}

TEST(Sfs2, SoftLink) {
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
TEST(Sfs2, PythonAndCppWriteTheSameBytes) { expect_same_bytes_as_python(SFS2); }
#endif

}  // namespace
