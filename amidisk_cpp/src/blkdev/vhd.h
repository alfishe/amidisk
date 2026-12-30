#pragma once

#include "container.h"

namespace amidisk {

// VHD (Virtual PC / Hyper-V version 1): fixed and dynamic images read and
// write, differencing images read-only.
class VHDBlkDev : public BlockMappedBlkDev {
public:
    VHDBlkDev(const std::string& path, bool read_only = true, const BackingOpener& opener = {});

    DeviceKind kind() const override { return DeviceKind::Vhd; }
    std::string container() const override { return "vhd"; }
    std::string describe() const override;

protected:
    Place map(uint64_t index) const override;
    void allocate(uint64_t index, std::span<const uint8_t> block) override;
    void pread(uint64_t off, std::span<uint8_t> out) const override;
    void pwrite(uint64_t off, std::span<const uint8_t> data) override;

private:
    void parse_dynamic(const BackingOpener& opener);
    void open_parent(std::span<const uint8_t> dyn, const BackingOpener& opener);
    void pread_diff(uint64_t off, std::span<uint8_t> out) const;
    void mark_written(uint64_t index, uint64_t start, uint64_t end);

    uint32_t disk_type_ = 0;
    Bytes footer_;
    uint64_t footer_at_ = 0;
    uint64_t table_offset_ = 0;
    uint32_t bitmap_secs_ = 0;
    std::vector<uint32_t> bat_;
};

} // namespace amidisk
