// SFS\0.

#include <string>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

namespace {

INSTANTIATE_TEST_SUITE_P(Sfs0, Engine, ::testing::Values(Fs{SFS0, 1, 8000}, Fs{SFS0, 64, 64000}),
                         fs_name);
INSTANTIATE_TEST_SUITE_P(Sfs0, EngineRandom, ::testing::Values(Fs{SFS0, 1, 8000}, Fs{SFS0, 64, 64000}),
                         fs_name);

TEST(Sfs0, RootBlockDescribesThePartition) {
    auto dev = std::make_shared<MemDisk>(8192, 2016);
    SFSVolume vol(dev, SFS0);
    vol.format("T", SFS0);
    const meta::Buf root(dev->data.begin(), dev->data.begin() + 512);
    EXPECT_EQ(meta::be32(root, 0), SFS0);
    EXPECT_EQ(meta::be16(root, 12), 3);
    EXPECT_EQ(meta::be64(root, 32), 2016u * 512);
    EXPECT_EQ(meta::be64(root, 40), (2016u + 8192) * 512);
}

#ifdef AMIDISK_PYTHON
TEST(Sfs0, PythonAndCppWriteTheSameBytes) { expect_same_bytes_as_python(SFS0); }
#endif

}  // namespace
