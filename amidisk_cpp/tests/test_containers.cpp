// Image containers: qcow2, VHD, VDI, VMDK, VHDX, qcow, CHD, gzip and DMS.
//
// qemu-img and chdman are the independent judges: they make the images that we
// read, and they check and read the images that we write. Without them only the
// tests with the images in data/test/containers run.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>

#include "archives/inflate.h"
#include "archives/lzma.h"
#include "archives/zstd.h"
#include "blkdev/container.h"
#include "blkdev/vhd.h"
#include "image.h"

using namespace amidisk;
namespace fs = std::filesystem;

namespace {

constexpr size_t kSize = 6u << 20;

Bytes read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in) << path;
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path& path, std::span<const uint8_t> data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

Bytes noise(std::mt19937& rnd, size_t n) {
    Bytes out(n);
    for (auto& b : out) b = uint8_t(rnd());
    return out;
}

// Disk content with holes, text, noise and runs.
Bytes content(size_t size = kSize, uint32_t seed = 1) {
    std::mt19937 rnd(seed);
    std::string text;
    for (int i = 0; i < 9000; ++i) text += "line " + std::to_string(i) + " of a text that packs well\n";
    Bytes out(size);
    for (int i = 0; i < 24; ++i) {
        const size_t at = rnd() % size & ~size_t(511);
        const size_t n = std::min<size_t>(512 + rnd() % 180000, size - at);
        for (size_t k = 0; k < n; ++k)
            out[at + k] = i % 3 == 0 ? uint8_t(rnd()) : i % 3 == 1 ? uint8_t(text[k]) : uint8_t(i);
    }
    return out;
}

class Containers : public ::testing::Test {
protected:
    fs::path dir;

    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir = fs::path(AMIDISK_TEST_SCRATCH) / (std::string("containers-") + info->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    std::string path(const std::string& name) const { return (dir / name).string(); }

    // Runs a command in the folder of the test; returns its exit code.
    int run(const std::string& command) const {
#ifdef _WIN32
        const std::string all = "cd /d \"" + dir.string() + "\" && " + command + " >out.txt 2>&1";
#else
        const std::string all = "cd '" + dir.string() + "' && " + command + " >out.txt 2>&1";
#endif
        const int rc = std::system(all.c_str());
#ifdef _WIN32
        return rc;
#else
        return rc == -1 ? -1 : rc >> 8;
#endif
    }
    void must(const std::string& command) const {
        const int rc = run(command);
        const Bytes out = read_file(dir / "out.txt");
        ASSERT_EQ(rc, 0) << command << "\n" << std::string(out.begin(), out.end());
    }
    bool have(const std::string& program) const {
#ifdef _WIN32
        return run("where " + program) == 0;
#else
        return run("command -v " + program) == 0;
#endif
    }

    std::string fixture(const std::string& name) const {
        const Bytes packed = read_file(fs::path(AMIDISK_TEST_DATA) / "test/containers" / (name + ".gz"));
        Bytes data;
        gunzip(packed, [&](std::span<const uint8_t> p) { data.insert(data.end(), p.begin(), p.end()); });
        write_file(dir / name, data);
        return path(name);
    }

    void make(const std::string& name, const Bytes& data, const std::string& format,
              const std::string& options = "") {
        write_file(dir / "source.raw", data);
        const std::string command =
            "qemu-img convert -f raw -O " + format + " " + options + " source.raw " + name;
        // qemu-img 11.1 writes a good compressed qcow image and exits with 1
        if (format == "qcow") run(command);
        else must(command);
    }
    Bytes convert(const std::string& name, const std::string& format, const std::string& options = "") {
        must("qemu-img convert -f " + format + " -O raw " + options + " " + name + " converted.raw");
        return read_file(dir / "converted.raw");
    }

    static Bytes all_of(BlockDevice& dev) {
        Bytes out(dev.size_bytes());
        dev.read(0, out);
        return out;
    }

    // The whole image and random pieces of it.
    void expect_reads(const std::string& name, const Bytes& want) {
        const auto dev = open_blkdev(path(name));
        EXPECT_FALSE(dev->container().empty());
        const size_t size = dev->size_bytes();
        ASSERT_LE(size, want.size());
        EXPECT_TRUE(is_zero(std::span<const uint8_t>(want).subspan(size)));
        ASSERT_TRUE(std::equal(want.begin(), want.begin() + std::ptrdiff_t(size), all_of(*dev).begin()))
            << name;
        std::mt19937 rnd(7);
        for (int i = 0; i < 60; ++i) {
            const size_t blocks = size / 512, lba = rnd() % blocks;
            Bytes got((1 + rnd() % std::min<size_t>(700, blocks - lba)) * 512);
            dev->read(lba * 512, got);
            ASSERT_EQ(std::memcmp(got.data(), want.data() + lba * 512, got.size()), 0) << lba;
        }
    }

    // Random writes through amidisk; changes `want` accordingly.
    void change(const std::string& name, Bytes& want, uint32_t seed = 3, int count = 60) {
        std::mt19937 rnd(seed);
        const auto dev = open_blkdev(path(name), false);
        const size_t blocks = dev->num_blocks();
        for (int i = 0; i < count; ++i) {
            static constexpr size_t kMost[3] = {8, 130, 900};
            const size_t lba = rnd() % blocks;
            const size_t n = 512 * (1 + rnd() % std::min(kMost[i % 3], blocks - lba));
            const Bytes data = i % 7 == 0 ? Bytes(n) : noise(rnd, n);
            dev->write(lba * 512, data);
            std::copy(data.begin(), data.end(), want.begin() + std::ptrdiff_t(lba * 512));
            Bytes back(n);
            dev->read(lba * 512, back);
            ASSERT_TRUE(back == data);
        }
        dev->flush();
        const Bytes got = all_of(*dev);
        ASSERT_TRUE(std::equal(got.begin(), got.end(), want.begin()));
        dev->close();
    }

    void check_qcow2(const std::string& name, const Bytes& want) {
        must("qemu-img check " + name);
        ASSERT_TRUE(convert(name, "qcow2") == want) << "qemu-img reads something else";
    }

    void expect_error(const std::string& name, bool read_only, const std::string& part) {
        try {
            open_blkdev(path(name), read_only);
            FAIL() << name << " was opened, expected: " << part;
        } catch (const BlockDeviceError& ex) {
            EXPECT_NE(std::string(ex.what()).find(part), std::string::npos) << ex.what();
        }
    }

    void patch(const std::string& name, size_t at, const Bytes& data) {
        std::fstream f(dir / name, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(std::streamoff(at));
        f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    }
};

#define NEEDS_QEMU() \
    if (!have("qemu-img") || !have("qemu-io")) GTEST_SKIP() << "qemu-img and qemu-io not installed"

// ------------------------------------------------------------- qcow2

TEST_F(Containers, Qcow2ReadAndWriteVariants) {
    NEEDS_QEMU();
    const Bytes data = content();
    std::vector<std::string> variants = {
        "compat=1.1", "compat=0.10", "cluster_size=512", "cluster_size=4k", "cluster_size=2M",
        "extended_l2=on,cluster_size=128k", "extended_l2=on,cluster_size=16k",
        "preallocation=metadata", "preallocation=full,cluster_size=16k", "lazy_refcounts=on",
        "compression_type=zstd", "compression_type=zstd,cluster_size=4k",
        "compression_type=zstd,cluster_size=2M", "compression_type=zstd,extended_l2=on"};
    for (const char* bits : {"1", "2", "4", "8", "32", "64"})
        variants.push_back(std::string("cluster_size=1k,refcount_bits=") + bits);
    for (const std::string& options : variants)
        for (const bool packed : {false, true}) {
            if (packed && options.starts_with("preallocation")) continue;
            SCOPED_TRACE(options + (packed ? " compressed" : ""));
            make("a.qcow2", data, "qcow2", (packed ? "-c -o " : "-o ") + options);
            expect_reads("a.qcow2", data);
            Bytes want = data;
            change("a.qcow2", want);
            check_qcow2("a.qcow2", want);
            expect_reads("a.qcow2", want);
            if (HasFatalFailure()) return;
        }
}

TEST_F(Containers, Qcow2SizeThatIsNoMultipleOfTheCluster) {
    NEEDS_QEMU();
    const Bytes data = content((5u << 20) + 1536);
    for (const std::string options : {"-o cluster_size=64k", "-c -o cluster_size=2M",
                                      "-c -o cluster_size=2k", "-o cluster_size=2M"}) {
        SCOPED_TRACE(options);
        make("a.qcow2", data, "qcow2", options);
        expect_reads("a.qcow2", data);
        Bytes want = data;
        change("a.qcow2", want);
        check_qcow2("a.qcow2", want);
    }
}

TEST_F(Containers, Qcow2EmptyImageAndZeros) {
    NEEDS_QEMU();
    for (const std::string options : {"cluster_size=512", "cluster_size=64k", "compat=0.10", "extended_l2=on"}) {
        SCOPED_TRACE(options);
        must("qemu-img create -f qcow2 -o " + options + " a.qcow2 40M");
        const auto before = fs::file_size(dir / "a.qcow2");
        open_blkdev(path("a.qcow2"), false)->write(0, Bytes(8u << 20));
        EXPECT_EQ(fs::file_size(dir / "a.qcow2"), before);  // zeros need no space
        Bytes want(40u << 20);
        change("a.qcow2", want);
        check_qcow2("a.qcow2", want);
    }
}

TEST_F(Containers, Qcow2ZeroClusters) {
    NEEDS_QEMU();
    for (const std::string options : {"compat=1.1", "extended_l2=on", "cluster_size=4k"}) {
        SCOPED_TRACE(options);
        write_file(dir / "base.raw", content());
        must("qemu-img create -f qcow2 -o " + options + " -b base.raw -F raw a.qcow2");
        must("qemu-io -c \"write -z 1M 1M\" -c \"write -z -u 3M 200k\" -c \"write -P 7 4M 10k\" "
             "-c \"write -z 4100k 2k\" -c \"discard 5M 128k\" a.qcow2");
        Bytes want = convert("a.qcow2", "qcow2");
        expect_reads("a.qcow2", want);
        change("a.qcow2", want);
        check_qcow2("a.qcow2", want);
    }
}

TEST_F(Containers, Qcow2RefcountTableGrows) {
    NEEDS_QEMU();
    // 512-byte clusters: one table cluster covers 8 MB of the file
    for (const std::string bits : {"16", "64", "1"}) {
        SCOPED_TRACE(bits);
        must("qemu-img create -f qcow2 -o cluster_size=512,refcount_bits=" + bits + " a.qcow2 24M");
        const Bytes before = read_file(dir / "a.qcow2");
        std::mt19937 rnd(1);
        const Bytes want = noise(rnd, 24u << 20);
        std::vector<size_t> order;
        for (size_t at = 0; at < want.size(); at += 1u << 20) order.push_back(at);
        std::shuffle(order.begin(), order.end(), rnd);
        const auto dev = open_blkdev(path("a.qcow2"), false);
        for (const size_t at : order)
            dev->write(at, std::span<const uint8_t>(want).subspan(at, 1u << 20));
        dev->close();
        if (bits != "1") {
            const Bytes after = read_file(dir / "a.qcow2");
            EXPECT_FALSE(std::equal(before.begin() + 48, before.begin() + 60, after.begin() + 48));
        }
        check_qcow2("a.qcow2", want);
        expect_reads("a.qcow2", want);
    }
}

TEST_F(Containers, Qcow2BackingChain) {
    NEEDS_QEMU();
    fs::create_directory(dir / "sub");
    for (const std::string bottom : {"raw", "qcow2"}) {
        SCOPED_TRACE(bottom);
        make("base.img", content(), bottom, bottom == "qcow2" ? "-c" : "");
        // relative names, and an image larger than its base
        must("qemu-img create -f qcow2 -b ../base.img -F " + bottom + " sub/middle.qcow2");
        must("qemu-io -c \"write -P 3 100k 300k\" -c \"write -P 4 2M 1M\" sub/middle.qcow2");
        must("qemu-img create -f qcow2 -o cluster_size=4k -b middle.qcow2 -F qcow2 sub/top.qcow2 9M");
        Bytes want = convert("sub/top.qcow2", "qcow2");
        ASSERT_EQ(want.size(), 9u << 20);
        expect_reads("sub/top.qcow2", want);
        const Bytes base = read_file(dir / "base.img"), middle = read_file(dir / "sub/middle.qcow2");
        change("sub/top.qcow2", want);
        check_qcow2("sub/top.qcow2", want);
        EXPECT_TRUE(read_file(dir / "base.img") == base);
        EXPECT_TRUE(read_file(dir / "sub/middle.qcow2") == middle);
    }
}

TEST_F(Containers, Qcow2BadBacking) {
    NEEDS_QEMU();
    must("qemu-img create -f qcow2 a.qcow2 4M");
    must("qemu-img create -f qcow2 -b a.qcow2 -F qcow2 b.qcow2");
    must("qemu-img rebase -u -f qcow2 -b b.qcow2 -F qcow2 a.qcow2");
    expect_error("b.qcow2", true, "loop");
    must("qemu-img rebase -u -f qcow2 -b gone.raw -F raw a.qcow2");
    expect_error("b.qcow2", true, "missing");
    must("qemu-img rebase -u -f qcow2 -b nbd://host/x -F raw a.qcow2");
    expect_error("a.qcow2", true, "not a plain file");
}

TEST_F(Containers, Qcow2RawBaseThatLooksLikeAnImage) {
    NEEDS_QEMU();
    must("qemu-img create -f qcow2 base.raw 4M");
    Bytes want = read_file(dir / "base.raw");
    want.resize(div_up(want.size(), 512) * 512);
    must("qemu-img create -f qcow2 -b base.raw -F raw top.qcow2");
    expect_reads("top.qcow2", want);
}

TEST_F(Containers, Qcow2SnapshotsStay) {
    NEEDS_QEMU();
    for (const std::string options : {"-o cluster_size=64k", "-c -o cluster_size=64k", "-o cluster_size=1k",
                                      "-c -o cluster_size=1k", "-c -o extended_l2=on"}) {
        SCOPED_TRACE(options);
        const Bytes first = content();
        make("a.qcow2", first, "qcow2", options);
        must("qemu-img snapshot -c one a.qcow2");
        Bytes second = first;
        change("a.qcow2", second, 4, 20);
        must("qemu-img check a.qcow2");
        must("qemu-img snapshot -c two a.qcow2");
        Bytes third = second;
        change("a.qcow2", third, 5, 20);
        check_qcow2("a.qcow2", third);
        EXPECT_TRUE(convert("a.qcow2", "qcow2", "-l one") == first);
        EXPECT_TRUE(convert("a.qcow2", "qcow2", "-l two") == second);
        // going back must work on the image that we changed
        must("qemu-img snapshot -a one a.qcow2");
        expect_reads("a.qcow2", first);
        must("qemu-img snapshot -d two a.qcow2");
        Bytes want = first;
        change("a.qcow2", want, 6, 20);
        check_qcow2("a.qcow2", want);
    }
}

TEST_F(Containers, Qcow2BitmapsBecomeInvalid) {
    NEEDS_QEMU();
    Bytes want = content();
    make("a.qcow2", want, "qcow2");
    must("qemu-img bitmap --add a.qcow2 b0");
    EXPECT_EQ(read_file(dir / "a.qcow2")[95], 1);
    change("a.qcow2", want, 3, 5);
    EXPECT_EQ(read_file(dir / "a.qcow2")[95], 0);
    // qemu-img counts the clusters of the outdated bitmap as leaked (3)
    const int rc = run("qemu-img check a.qcow2");
    EXPECT_TRUE(rc == 0 || rc == 3) << rc;
    EXPECT_TRUE(convert("a.qcow2", "qcow2") == want);
}

TEST_F(Containers, Qcow2Refused) {
    NEEDS_QEMU();
    must("qemu-img create -f qcow2 -o data_file=a.data d.qcow2 4M");
    expect_error("d.qcow2", true, "external data file");
    auto fresh = [&] { must("qemu-img create -f qcow2 -o compat=1.1 a.qcow2 4M"); };
    fresh();
    patch("a.qcow2", 35, {1});
    expect_error("a.qcow2", true, "encrypted");
    fresh();
    patch("a.qcow2", 74, {1});
    expect_error("a.qcow2", true, "incompatible bits 40");
    fresh();
    patch("a.qcow2", 7, {4});
    expect_error("a.qcow2", true, "version 4");
    for (const auto& [bit, word] : {std::pair<uint8_t, const char*>{1, "dirty"}, {2, "corrupt"}}) {
        fresh();
        patch("a.qcow2", 79, {bit});
        open_blkdev(path("a.qcow2"));       // reading is allowed
        const Bytes before = read_file(dir / "a.qcow2");
        expect_error("a.qcow2", false, word);
        EXPECT_TRUE(read_file(dir / "a.qcow2") == before);
    }
}

TEST_F(Containers, Qcow2WrongRefcountsDoNotDestroyMetadata) {
    NEEDS_QEMU();
    make("a.qcow2", content(), "qcow2");
    const Bytes raw = read_file(dir / "a.qcow2");
    const uint64_t block = be64(raw, size_t(be64(raw, 48)));
    patch("a.qcow2", block + 2, Bytes(200));    // everything but the header looks free
    const auto dev = open_blkdev(path("a.qcow2"), false);
    bool refused = false;
    for (uint64_t off = 0; off < dev->size_bytes() && !refused; off += 65536) {
        try {
            dev->write(off, Bytes(512, 'y'));
        } catch (const BlockDeviceError& ex) {
            refused = std::string(ex.what()).find("refcount") != std::string::npos;
        }
    }
    EXPECT_TRUE(refused);
}

// ------------------------------------------------------------- the other formats

TEST_F(Containers, Vhd) {
    NEEDS_QEMU();
    for (const std::string options : {"subformat=dynamic", "subformat=fixed", "subformat=dynamic,force_size=on"}) {
        SCOPED_TRACE(options);
        Bytes want = content();
        make("a.vhd", want, "vpc", "-o " + options);
        want.resize(want.size() + (1u << 20));      // rounded up to whole cylinders
        expect_reads("a.vhd", want);
        change("a.vhd", want);
        const Bytes got = convert("a.vhd", "vpc");
        EXPECT_TRUE(std::equal(got.begin(), got.end(), want.begin()));
        expect_reads("a.vhd", want);
    }
    must("qemu-img create -f vpc -o force_size=on b.vhd 20M");
    Bytes want(20u << 20);
    change("b.vhd", want, 3, 20);
    EXPECT_TRUE(convert("b.vhd", "vpc") == want);
    // the footer moved to the new end and equals its copy at the start
    const Bytes raw = read_file(dir / "b.vhd");
    EXPECT_TRUE(std::equal(raw.begin(), raw.begin() + 512, raw.end() - 512));
}

TEST_F(Containers, Vdi) {
    NEEDS_QEMU();
    for (const std::string options : {"", "-o static=on"}) {
        SCOPED_TRACE(options);
        Bytes want = content((5u << 20) + 1024);
        make("a.vdi", want, "vdi", options);
        expect_reads("a.vdi", want);
        change("a.vdi", want);
        must("qemu-img check -f vdi a.vdi");
        EXPECT_TRUE(convert("a.vdi", "vdi") == want);
    }
    must("qemu-img create -f vdi b.vdi 20M");
    Bytes want(20u << 20);
    change("b.vdi", want, 3, 20);
    must("qemu-img check -f vdi b.vdi");
    EXPECT_TRUE(convert("b.vdi", "vdi") == want);
}

TEST_F(Containers, Vmdk) {
    NEEDS_QEMU();
    int n = 0;
    for (const std::string options :
         {"monolithicSparse", "monolithicFlat", "twoGbMaxExtentSparse", "twoGbMaxExtentFlat",
          "monolithicSparse,zeroed_grain=on"}) {
        SCOPED_TRACE(options);
        const std::string name = "a" + std::to_string(n++) + ".vmdk";
        Bytes want = content();
        make(name, want, "vmdk", "-o subformat=" + options);
        expect_reads(name, want);
        change(name, want);
        const int rc = run("qemu-img check -f vmdk " + name);
        EXPECT_TRUE(rc == 0 || rc == 63) << rc;     // 63: no check for flat files
        EXPECT_TRUE(convert(name, "vmdk") == want);
        expect_reads(name, want);
    }
    const Bytes data = content();
    make("s.vmdk", data, "vmdk", "-o subformat=streamOptimized");
    expect_reads("s.vmdk", data);
    expect_error("s.vmdk", false, "can only be read");
}

TEST_F(Containers, VmdkZeroGrainsAndParent) {
    NEEDS_QEMU();
    must("qemu-img create -f vmdk -o zeroed_grain=on a.vmdk 8M");
    must("qemu-io -f vmdk -c \"write -P 9 0 3M\" -c \"write -z 1M 1M\" a.vmdk");
    Bytes want = convert("a.vmdk", "vmdk");
    expect_reads("a.vmdk", want);
    change("a.vmdk", want, 3, 20);
    EXPECT_TRUE(convert("a.vmdk", "vmdk") == want);

    Bytes data = content();
    make("base.vmdk", data, "vmdk");
    must("qemu-img create -f vmdk -b base.vmdk -F vmdk top.vmdk");
    must("qemu-io -f vmdk -c \"write -P 8 1M 700k\" top.vmdk");
    expect_reads("top.vmdk", convert("top.vmdk", "vmdk"));
    expect_error("top.vmdk", false, "can only be read");
    // a write to the base gives it a new content id: the overlay is void
    change("base.vmdk", data, 3, 1);
    expect_error("top.vmdk", true, "changed after");
    must("qemu-img info base.vmdk");
}

TEST_F(Containers, VmdkExtentElsewhereIsReadOnly) {
    NEEDS_QEMU();
    const Bytes data = content();
    make("a.vmdk", data, "vmdk", "-o subformat=monolithicFlat");
    fs::create_directory(dir / "other");
    fs::rename(dir / "a-flat.vmdk", dir / "other/a-flat.vmdk");
    const Bytes raw = read_file(dir / "a.vmdk");
    std::string text(raw.begin(), raw.end());
    text.replace(text.find("a-flat.vmdk"), 0, "other/");
    write_file(dir / "a.vmdk", Bytes(text.begin(), text.end()));
    expect_reads("a.vmdk", data);
    expect_error("a.vmdk", false, "can only be read");
}

TEST_F(Containers, VhdxAndQcow1) {
    NEEDS_QEMU();
    const Bytes data = content();
    for (const std::string options : {"subformat=dynamic", "subformat=fixed", "block_size=1M",
                                      "block_size=2M,block_state_zero=off"}) {
        SCOPED_TRACE(options);
        make("a.vhdx", data, "vhdx", "-o " + options);
        expect_reads("a.vhdx", data);
        expect_error("a.vhdx", false, "can only be read");
    }
    for (const std::string options : {"", "-c"}) {
        make("a.qcow", data, "qcow", options);
        expect_reads("a.qcow", data);
        expect_error("a.qcow", false, "can only be read");
    }
    write_file(dir / "base.raw", data);
    must("qemu-img create -f qcow -b base.raw -F raw b.qcow");
    must("qemu-io -f qcow -c \"write -P 8 1M 700k\" b.qcow");
    expect_reads("b.qcow", convert("b.qcow", "qcow"));
}

// Truncated and altered images: an error or data, never a crash or an endless
// loop, for reading and writing.
TEST_F(Containers, DamagedImages) {
    NEEDS_QEMU();
    const Bytes data = content(3u << 20);
    const std::pair<std::string, std::string> kMade[] = {
        {"qcow2", "-o cluster_size=4k"}, {"qcow2", "-c"}, {"qcow2", "-c -o compression_type=zstd"},
        {"qcow2", "-o extended_l2=on,cluster_size=16k"}, {"vpc", ""}, {"vdi", ""}, {"vmdk", ""},
        {"vmdk", "-o subformat=streamOptimized"}, {"vhdx", ""}, {"qcow", "-c"}};
    std::mt19937 rnd(11);
    for (const auto& [format, options] : kMade) {
        make("good.img", data, format, options);
        const Bytes good = read_file(dir / "good.img");
        for (int i = 0; i < 80; ++i) {
            Bytes raw = good;
            if (i % 4 == 0) {
                raw.resize(rnd() % raw.size());
            } else {    // mostly the metadata at the start
                static constexpr size_t kSpan[3] = {512, 4096, 1u << 18};
                const size_t span = std::min(kSpan[i % 3], raw.size());
                for (int k = 1 + int(rnd() % 11); k; --k) {
                    const uint32_t v = rnd();
                    raw[rnd() % span] = v % 3 == 0 ? 0 : v % 3 == 1 ? 255 : uint8_t(v >> 8);
                }
            }
            for (const bool read_only : {true, false}) {
                write_file(dir / "bad.img", raw);
                std::shared_ptr<BlockDevice> dev;
                try {
                    dev = open_blkdev(path("bad.img"), read_only);
                } catch (const BlockDeviceError&) {
                    continue;
                }
                const uint64_t size = std::min<uint64_t>(dev->size_bytes(), 8u << 20);
                Bytes buf(32768);
                for (uint64_t off = 0; off + buf.size() <= size; off += 7 * buf.size()) {
                    try {
                        dev->read(off, buf);
                        if (!read_only) dev->write(off, Bytes(1024, 'w'));
                    } catch (const BlockDeviceError&) {
                    }
                }
            }
        }
    }
}

TEST_F(Containers, Chd) {
    if (!have("chdman")) GTEST_SKIP() << "chdman not installed";
    // FLAC takes the hunks only if they look like sound
    Bytes data = content(4u << 20);
    for (int i = 0; i < 1 << 17; ++i) {
        const int a = i * 37 % 4001 - 2000, b = a + 10;
        for (const int v : {a, a >> 8, b, b >> 8}) data.push_back(uint8_t(v));
    }
    const Bytes more = content(1u << 20, 5);
    data.insert(data.end(), more.begin(), more.end());
    data.resize(data.size() + (512u << 10));
    write_file(dir / "a.raw", data);
    for (const std::string codecs : {"none", "zlib", "zstd", "lzma", "huff", "flac", "lzma,zlib,huff,flac"}) {
        SCOPED_TRACE(codecs);
        must("chdman createhd -f -i a.raw -o a.chd -c " + codecs + " -chs " +
             std::to_string(data.size() / (8 * 64 * 512)) + ",8,64");
        expect_reads("a.chd", data);
    }
    expect_error("a.chd", false, "can only be read");
    const Bytes good = read_file(dir / "a.chd");
    std::mt19937 rnd(1);
    for (int i = 0; i < 100; ++i) {
        Bytes raw = good;
        for (int k = 0; k < 4; ++k) raw[8 + rnd() % (i % 2 ? raw.size() - 8 : 200)] = uint8_t(rnd());
        if (i % 5 == 0) raw.resize(9 + rnd() % (raw.size() - 9));
        write_file(dir / "bad.chd", raw);
        try {
            const auto dev = open_blkdev(path("bad.chd"));
            const uint64_t size = std::min<uint64_t>(dev->size_bytes(), data.size());
            Bytes buf(32768);
            for (uint64_t off = 0; off + buf.size() <= size; off += 10 * buf.size()) {
                try {
                    dev->read(off, buf);
                    ASSERT_EQ(std::memcmp(buf.data(), data.data() + off, buf.size()), 0);
                } catch (const BlockDeviceError&) {
                }
            }
        } catch (const BlockDeviceError&) {
        }
    }
}

// ------------------------------------------------------------- without other programs

const char* const kReadWrite[] = {"zlib.qcow2", "zstd.qcow2", "overlay.qcow2",
                                  "dynamic.vhd", "dynamic.vdi", "sparse.vmdk"};
const char* const kReadOnly[] = {"stream.vmdk", "dynamic.vhdx", "v1.qcow", "disk.chd"};

Bytes read_all(Volume& vol, const std::string& path) {
    Bytes out;
    vol.read_file(path, [&](std::span<const uint8_t> c) { out.insert(out.end(), c.begin(), c.end()); });
    return out;
}

TEST_F(Containers, FixturesHoldTheSameDisk) {
    fixture("disk.hdf");
    const Bytes want = read_file(dir / "disk.hdf");
    const std::string hello = "hello container\n";
    std::vector<std::string> names(std::begin(kReadWrite), std::end(kReadWrite));
    names.insert(names.end(), std::begin(kReadOnly), std::end(kReadOnly));
    for (const std::string& name : names) {
        SCOPED_TRACE(name);
        fixture(name);
        expect_reads(name, want);
        const auto img = DiskImage::open(path(name));
        EXPECT_EQ(img->kind(), img->blkdev()->container() + "+rdb");
        Volume* vol = img->get_volume("DH0")->mount();
        EXPECT_TRUE(vol->check(true).ok);
        EXPECT_EQ(read_all(*vol, "docs/hello.txt"), Bytes(hello.begin(), hello.end()));
    }
}

TEST_F(Containers, FixturesWrite) {
    fixture("disk.hdf");
    const Bytes base = read_file(dir / "disk.hdf");
    std::mt19937 rnd(1);
    const Bytes blob = noise(rnd, 230000);
    for (const std::string name : kReadWrite) {
        SCOPED_TRACE(name);
        fixture(name);
        DiskImage::open(path(name), false)->get_volume("DH0")->mount()->write_file("new", blob);
        const auto img = DiskImage::open(path(name));
        Volume* vol = img->get_volume("DH0")->mount();
        EXPECT_TRUE(read_all(*vol, "new") == blob);
        EXPECT_TRUE(vol->check(true).ok);
    }
    EXPECT_TRUE(read_file(dir / "disk.hdf") == base);
    for (const std::string name : kReadOnly) {
        fixture(name);
        const Bytes before = read_file(dir / name);
        expect_error(name, false, "can only be read");
        EXPECT_TRUE(read_file(dir / name) == before);
    }
}

TEST_F(Containers, SignaturesAreNeverRaw) {
    using namespace std::string_literals;
    for (const std::string& head :
         {"QFI\xfb"s, "QED\0"s, "KDMV"s, "COWD"s, "# Disk DescriptorFile\n"s, "vhdxfile"s, "MComprHD"s,
          "DMS!"s, "\x1f\x8b\x08"s, "WithoutFreeSpace"s, "PK\x03\x04"s, "UAE-1ADF"s, "conectix"s,
          "LUKS\xba\xbe"s, std::string(64, '\0') + "\x7f\x10\xda\xbe"s})
        for (const size_t size : {head.size(), size_t(512), size_t(1) << 20}) {
            Bytes raw(head.begin(), head.end());
            raw.resize(size);
            write_file(dir / "x", raw);
            for (const bool read_only : {true, false})
                EXPECT_THROW(open_blkdev(path("x"), read_only), BlockDeviceError) << head << size;
        }
    write_file(dir / "x", Bytes(1u << 20));
    EXPECT_EQ(open_blkdev(path("x"))->container(), "");
}

TEST_F(Containers, Gzip) {
    const Bytes want = read_file(fs::path(AMIDISK_TEST_DATA) / "test/ffs-intl-amidisk.adf");
    // stored blocks: this test needs no packer
    auto member = [](std::span<const uint8_t> data) {
        Bytes out = {0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 255};
        for (size_t at = 0; at < data.size(); at += 65535) {
            const uint32_t n = uint32_t(std::min<size_t>(65535, data.size() - at));
            const uint32_t inverse = n ^ 0xFFFF;
            for (const uint32_t v : {uint32_t(at + n == data.size()), n & 255, n >> 8, inverse & 255, inverse >> 8})
                out.push_back(uint8_t(v));
            out.insert(out.end(), data.begin() + std::ptrdiff_t(at), data.begin() + std::ptrdiff_t(at + n));
        }
        for (const uint32_t v : {crc32(data), uint32_t(data.size())}) {
            const Bytes raw = le32_bytes(v);
            out.insert(out.end(), raw.begin(), raw.end());
        }
        return out;
    };
    Bytes packed = member(std::span<const uint8_t>(want).first(500000));
    const Bytes second = member(std::span<const uint8_t>(want).subspan(500000));
    packed.insert(packed.end(), second.begin(), second.end());
    write_file(dir / "a.adz", packed);
    expect_reads("a.adz", want);
    EXPECT_EQ(DiskImage::open(path("a.adz"))->kind(), "adf");
    expect_error("a.adz", false, "can only be read");
    packed.resize(packed.size() - 6);
    write_file(dir / "a.adz", packed);
    expect_error("a.adz", true, "damaged gzip image");
    // larger than the part that is kept in memory
    Bytes large(70u << 20);
    std::mt19937 rnd(1);
    for (size_t i = 0; i < large.size(); i += 4096) large[i] = uint8_t(rnd());
    write_file(dir / "a.hdz", member(large));
    expect_reads("a.hdz", large);
}

TEST_F(Containers, Dms) {
    const Bytes want = read_file(fs::path(AMIDISK_TEST_DATA) / "test/ffs-intl-amidisk.adf");
    fixture("all-modes.dms");
    expect_reads("all-modes.dms", want);
    expect_error("all-modes.dms", false, "can only be read");
    const Bytes good = read_file(dir / "all-modes.dms");
    std::mt19937 rnd(3);
    for (int i = 0; i < 200; ++i) {
        Bytes raw = good;
        raw[rnd() % raw.size()] ^= uint8_t(1u << rnd() % 8);
        if (i % 3 == 0) raw.resize(100 + rnd() % (raw.size() - 100));
        if (std::memcmp(raw.data(), "DMS!", 4) != 0) continue;
        write_file(dir / "bad.dms", raw);
        EXPECT_THROW(open_blkdev(path("bad.dms")), BlockDeviceError) << i;
    }
}

TEST_F(Containers, VhdDifferencing) {
    // qemu-img does not know differencing VHDs: made here after the format
    // description
    constexpr size_t kUnit = 1u << 16, kBlocks = 32;
    struct Block {
        size_t index;
        Bytes bitmap, data;
    };
    auto image = [&](uint32_t type, uint8_t id, const std::vector<Block>& blocks, uint8_t parent,
                     const std::string& name, const std::string& relative) {
        Bytes footer(512);
        std::memcpy(footer.data(), "conectix", 8);
        put_be64(footer, 16, 512);
        put_be64(footer, 0x30, kUnit * kBlocks);
        write_be32(footer, 0x3C, type);
        std::fill_n(footer.begin() + 0x44, 16, id);
        Bytes out = footer;
        out.resize(2560);
        const auto head = std::span<uint8_t>(out).subspan(512, 1024);
        std::memcpy(head.data(), "cxsparse", 8);
        put_be64(head, 16, 2048);
        write_be32(head, 28, kBlocks);
        write_be32(head, 32, kUnit);
        std::fill_n(head.begin() + 40, 16, parent);
        for (size_t i = 0; i < name.size(); ++i) head[65 + i * 2] = uint8_t(name[i]);
        if (!relative.empty()) {
            std::memcpy(&head[576], "W2ru", 4);
            write_be32(head, 576 + 8, uint32_t(relative.size() * 2));
            put_be64(head, 576 + 16, 1536);
            for (size_t i = 0; i < relative.size(); ++i) out[1536 + i * 2] = uint8_t(relative[i]);
        }
        std::fill(out.begin() + 2048, out.end(), uint8_t(255));
        for (const Block& b : blocks) {
            write_be32(out, 2048 + b.index * 4, uint32_t(out.size() / 512));
            const size_t at = out.size();
            out.insert(out.end(), b.bitmap.begin(), b.bitmap.end());
            out.resize(at + 512);
            out.insert(out.end(), b.data.begin(), b.data.end());
        }
        out.insert(out.end(), footer.begin(), footer.end());
        return out;
    };
    std::mt19937 rnd(1);
    Bytes want(kUnit * kBlocks);
    std::vector<Block> base, top;
    for (const size_t i : {0u, 2u, 3u}) {
        base.push_back({i, Bytes(16, 255), noise(rnd, kUnit)});
        std::copy(base.back().data.begin(), base.back().data.end(), want.begin() + std::ptrdiff_t(i * kUnit));
    }
    for (const size_t i : {1u, 2u, 5u}) {
        Block b{i, Bytes(16), noise(rnd, kUnit)};
        for (size_t s = 0; s < 128; ++s)
            if (rnd() % 5 < 2) {
                b.bitmap[s / 8] |= uint8_t(0x80 >> s % 8);
                std::copy_n(b.data.begin() + std::ptrdiff_t(s * 512), 512,
                            want.begin() + std::ptrdiff_t(i * kUnit + s * 512));
            }
        top.push_back(b);
    }
    write_file(dir / "base.vhd", image(3, 'A', base, 0, "", ""));
    write_file(dir / "top.vhd", image(4, 'B', top, 'A', "base.vhd", ""));
    expect_reads("top.vhd", want);
    write_file(dir / "top.vhd", image(4, 'B', top, 'A', "C:\\gone\\x.vhd", ".\\base.vhd"));
    expect_reads("top.vhd", want);
    expect_error("top.vhd", false, "can only be read");
    write_file(dir / "top.vhd", image(4, 'B', top, 'C', "base.vhd", ""));
    expect_error("top.vhd", true, "is not the parent");
    write_file(dir / "top.vhd", image(4, 'B', top, 'A', "gone.vhd", ""));
    expect_error("top.vhd", true, "not found");
    // a write marks its sectors and no others
    write_file(dir / "a.vhd", image(3, 'A', {{0, {0x80}, Bytes(kUnit)}}, 0, "", ""));
    VHDBlkDev(path("a.vhd"), false).write(9 * 512, Bytes(1024, 'x'));
    const Bytes raw = read_file(dir / "a.vhd");
    EXPECT_EQ(raw[2560], 0x80);
    EXPECT_EQ(raw[2561], 0x60);
}

TEST_F(Containers, Zstd) {
    // published test values of xxHash
    EXPECT_EQ(xxh64({}), 0xEF46DB3751D8E999u);
    EXPECT_EQ(xxh64(Bytes{'a', 'b', 'c'}), 0x44BC2CF5AD770999u);
    if (!have("zstd")) GTEST_SKIP() << "zstd not installed";
    std::mt19937 rnd(3);
    const Bytes data = content(2u << 20);
    std::vector<Bytes> samples = {{'x'}, {'a', 'b', 'a', 'b', 'a', 'b', 'a'}, data, Bytes(300000), Bytes(100000)};
    for (auto& b : samples.back()) b = uint8_t("abcdefgh"[rnd() % 8]);
    samples.push_back(Bytes(100000));
    for (auto& b : samples.back()) b = uint8_t(rnd() % 256 * (rnd() % 256) / 256);
    Bytes packed;
    for (const Bytes& want : samples)
        for (const std::string options : {"-1", "-3 --check", "-9 --no-content-size", "-19 --check", "--fast=5"}) {
            SCOPED_TRACE(options);
            write_file(dir / "z.raw", want);
            must("zstd -q -f " + options + " z.raw -o z.zst");
            packed = read_file(dir / "z.zst");
            Bytes in = packed;
            in.insert(in.end(), 5, 'r');    // what follows is ignored
            ASSERT_TRUE(unzstd(in, want.size()) == want);
        }
    for (int i = 0; i < 3000; ++i) {
        Bytes bad = packed;
        for (int k = 0; k < 3; ++k) bad[rnd() % bad.size()] = uint8_t(rnd());
        if (i % 3 == 0) bad.resize(rnd() % bad.size());
        try {
            unzstd(bad, samples.back().size());
        } catch (const std::runtime_error&) {
        }
    }
}

}  // namespace
