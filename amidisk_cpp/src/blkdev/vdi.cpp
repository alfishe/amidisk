// VDI (VirtualBox): dynamic and fixed images, read and write.
#include "container.h"

namespace amidisk {
namespace {

constexpr uint32_t kFree = 0xFFFFFFFF, kZeroed = 0xFFFFFFFE;

class VDIBlkDev : public BlockMappedBlkDev {
public:
    VDIBlkDev(const std::string& path, bool read_only) : BlockMappedBlkDev(path, read_only) {
        file_ = std::make_unique<HostFile>(path, !read_only);
        if (file().size() < 512) throw bad("no header");
        const Bytes head = file().read(0, uint64_t(512));
        if (le32(head, 0x40) != 0xBEDA107F) throw bad("no header");
        const uint32_t version = le32(head, 0x44);
        if (version != 0x00010001)
            throw refuse("VDI version " + std::to_string(version >> 16) + "." +
                         std::to_string(version & 0xFFFF) + " is not supported");
        kind_ = le32(head, 0x4C);
        if (kind_ != 1 && kind_ != 2)
            throw refuse((kind_ == 4 ? std::string("differencing VDI images")
                                     : "VDI images of type " + std::to_string(kind_)) +
                         " are not supported");
        if (!is_zero(std::span<const uint8_t>(head).subspan(0x1A8, 16)))
            throw refuse("VDI images with a parent are not supported");
        map_offset_ = le32(head, 0x154);
        data_offset_ = le32(head, 0x158);
        size_ = le64(head, 0x170);
        unit_ = le32(head, 0x178);
        extra_ = le32(head, 0x17C);
        const uint64_t blocks = le32(head, 0x180);
        allocated_ = le32(head, 0x184);
        if (unit_ < 512 || unit_ > 1u << 28 || (unit_ & (unit_ - 1)) || extra_ % 512 || extra_ > unit_)
            throw bad("block size");
        if (map_offset_ % 512 || data_offset_ % 512) throw bad("offsets are not aligned");
        if (map_offset_ + blocks * 4 > std::min(file().size(), data_offset_) ||
            blocks * unit_ < size_ || allocated_ > blocks)
            throw bad("block map");
        const Bytes raw = file().read(map_offset_, blocks * 4);
        map_.resize(blocks);
        for (size_t i = 0; i < blocks; ++i) map_[i] = le32(raw, i * 4);
    }

    std::string container() const override { return "vdi"; }
    std::string describe() const override {
        return std::string("vdi, ") + (kind_ == 1 ? "dynamic" : "fixed") + ", " +
               std::to_string(unit_ / 1024) + " KB blocks";
    }

protected:
    Place map(uint64_t index) const override {
        const uint32_t entry = map_.at(index);
        if (entry == kFree) return {Place::InBacking};
        if (entry == kZeroed) return {Place::Zero};
        if (entry >= allocated_) throw bad("block " + std::to_string(entry) + " is not allocated");
        return {Place::Data, data_offset_ + entry * (unit_ + extra_) + extra_};
    }

    void allocate(uint64_t index, std::span<const uint8_t> block) override {
        const uint32_t place = uint32_t(allocated_);
        Bytes out(extra_);
        out.insert(out.end(), block.begin(), block.end());
        file().write(data_offset_ + place * (unit_ + extra_), out);
        file().write(0x184, le32_bytes(uint32_t(++allocated_)));
        map_.at(index) = place;
        file().write(map_offset_ + index * 4, le32_bytes(place));
    }

private:
    uint32_t kind_ = 0;
    uint64_t map_offset_ = 0, data_offset_ = 0, extra_ = 0, allocated_ = 0;
    std::vector<uint32_t> map_;
};

}  // namespace

std::shared_ptr<ContainerBlkDev> open_vdi(const std::string& path, bool read_only) {
    return std::make_shared<VDIBlkDev>(path, read_only);
}

}  // namespace amidisk
