// Engines used from several threads.

#include <string>
#include <thread>

#include "fs_common.h"

using namespace amidisk;
using namespace amidisk_test;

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
