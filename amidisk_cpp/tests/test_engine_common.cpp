// Tests every filesystem runs; instantiated in the per-filesystem files.

#include <string>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

namespace amidisk_test {

TEST_P(Engine, FormatAndInfo) {
    remount();
    EXPECT_EQ(vol->get_label(), "Test");
    const VolumeInfo info = vol->get_info();
    EXPECT_EQ(info.filesystem, GetParam().dos_type == NGFS ? "NGFS" : "SFS");
    EXPECT_GT(info.free_blocks, info.total_blocks / 3);
    EXPECT_EQ(names(*vol, ""), std::vector<std::string>{GetParam().dos_type == NGFS ? ".restored" : ".recycled"});
    EXPECT_CLEAN(*vol);
}

TEST_P(Engine, FilesSurviveRemount) {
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

TEST_P(Engine, OverwriteRenameDelete) {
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

TEST_P(Engine, BackslashBelongsToTheName) {
    vol->mkdir("d");
    vol->mkdir("d/x\\y");
    vol->write_file("d/x\\y/blue\\box", pattern(700));
    remount();
    EXPECT_EQ(names(*vol, "d"), std::vector<std::string>{"x\\y"});
    EXPECT_EQ(names(*vol, "d/x\\y"), std::vector<std::string>{"blue\\box"});
    EXPECT_EQ(read_all(*vol, "d/x\\y/blue\\box"), pattern(700));
    EXPECT_ANY_THROW(read_all(*vol, "d/x/y/blue/box"));
    vol->rename("d/x\\y/blue\\box", "a\\b");
    EXPECT_EQ(read_all(*vol, "a\\b"), pattern(700));
    vol->delete_path("a\\b");
    vol->delete_path("d", true);
    EXPECT_CLEAN(*vol);
}

TEST_P(Engine, RejectsBadNames) {
    EXPECT_ANY_THROW(vol->mkdir("a:b"));
    EXPECT_ANY_THROW(vol->write_file(std::string(300, 'n'), pattern(1)));
    vol->write_file(std::string(107, 'n'), pattern(1));
    EXPECT_CLEAN(*vol);
}

TEST_P(EngineRandom, OperationsMatchModel) {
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

TEST_P(Engine, FullDiskRollsBackAndFragmentedFilesWork) {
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

TEST_P(Engine, ManyFilesGrowAndShrinkDirectories) {
    vol->mkdir("d");
    for (int i = 0; i < 600; ++i) vol->write_file("d/f" + std::to_string(i), pattern(i % 700 + 1));
    EXPECT_EQ(vol->list_dir("d").size(), 600u);
    EXPECT_CLEAN(*vol);
    for (int i = 0; i < 600; ++i) vol->delete_path("d/f" + std::to_string((i * 7) % 600));
    EXPECT_TRUE(vol->list_dir("d").empty());
    EXPECT_CLEAN(*vol);
}

TEST_P(Engine, ReadOnlyDevice) {
    dev->read_only = true;
    remount();
    EXPECT_TRUE(vol->is_read_only());
    EXPECT_ANY_THROW(vol->mkdir("x"));
    EXPECT_ANY_THROW(vol->format("x", GetParam().dos_type));
}

// Flipping bytes anywhere in the metadata must never crash; operations either
// work or throw.
TEST_P(Engine, SurvivesDamage) {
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

}  // namespace amidisk_test
