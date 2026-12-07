#pragma once
#include "base.h"

namespace amidisk {

// Zip archives, read directly: stored and deflated members, zip64.
class ZipHandler : public ArchiveHandler {
public:
    explicit ZipHandler(const std::string& path);
    static bool can_handle(const std::string& path);

    bool test_archive() override;

protected:
    std::vector<ArchiveEntry> list() override;
    std::vector<uint8_t> extract(const ArchiveEntry& entry) override;

private:
    struct Member {
        uint16_t flags = 0, method = 0;
        uint32_t crc = 0;
        uint64_t packed = 0, size = 0, offset = 0;
    };

    void load();

    std::vector<uint8_t> data_;
    std::vector<Member> members_;
    std::vector<ArchiveEntry> entries_;
    uint64_t base_ = 0;  // bytes in front of the archive (self-extractors)
};

} // namespace amidisk
