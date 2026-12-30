// VMDK (VMware): sparse and flat images in one or several files, read and
// write; stream-optimized images read-only. The counterpart of
// containers/vmdk.py.
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <sstream>

#include "archives/inflate.h"
#include "container.h"

namespace amidisk {
namespace {

constexpr uint32_t kRedundant = 2, kZeroGte = 4, kCompressed = 1u << 16;
constexpr uint64_t kAtEnd = ~uint64_t(0);
constexpr uint64_t kMaxDescriptor = 1u << 20;

// zlib stream (RFC 1950) of at most `limit` bytes; the checksum is not used
Bytes inflate_zlib(std::span<const uint8_t> in, uint64_t limit) {
    if (in.size() < 2 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 0x20)
        throw std::runtime_error("damaged compressed data");
    Bytes out;
    inflate_raw(in.subspan(2), [&](std::span<const uint8_t> part) {
        out.insert(out.end(), part.begin(), part.end());
    }, limit);
    return out;
}

// One file or gap of the disk.
class Extent {
public:
    virtual ~Extent() = default;
    virtual void read_at(uint64_t off, std::span<uint8_t> out) const = 0;
    virtual void write_at(uint64_t off, std::span<const uint8_t> data) = 0;
    virtual void flush_file() {}
    virtual void close_file() {}
    uint64_t bytes = 0;
};

class FlatExtent : public Extent {
public:
    FlatExtent(const std::string& path, bool read_only, uint64_t offset, uint64_t size)
        : file_(path, !read_only), offset_(offset) {
        bytes = size;
        if (offset > file_.size() || size > file_.size() - offset)
            throw BlockDeviceError(path + ": VMDK extent is shorter than the descriptor says");
    }
    void read_at(uint64_t off, std::span<uint8_t> out) const override { file_.read(offset_ + off, out); }
    void write_at(uint64_t off, std::span<const uint8_t> data) override {
        file_.write(offset_ + off, data);
    }
    void flush_file() override { file_.flush(); }
    void close_file() override { file_.close(); }

private:
    HostFile file_;
    uint64_t offset_;
};

class ZeroExtent : public Extent {
public:
    explicit ZeroExtent(uint64_t size) { bytes = size; }
    void read_at(uint64_t, std::span<uint8_t> out) const override {
        std::fill(out.begin(), out.end(), uint8_t(0));
    }
    void write_at(uint64_t, std::span<const uint8_t>) override {
        throw BlockDeviceError("a ZERO extent of a VMDK image cannot be written");
    }
};

// The part of the backing image that lies under one extent.
class Window : public Backing {
public:
    Window(std::shared_ptr<Backing> base, uint64_t start) : base_(std::move(base)), start_(start) {}
    void read_bytes(uint64_t off, std::span<uint8_t> out) const override {
        base_->read_bytes(start_ + off, out);
    }

private:
    std::shared_ptr<Backing> base_;
    uint64_t start_;
};

// One file with grain tables.
class SparseExtent : public BlockMappedBlkDev, public Extent {
public:
    SparseExtent(const std::string& path, bool read_only) : BlockMappedBlkDev(path, read_only) {
        file_ = std::make_unique<HostFile>(path, !read_only);
        Bytes head = header(0);
        if (le64(head, 56) == kAtEnd) {     // stream-optimized: the real header is at the end
            if (file().size() < 1536) throw bad("no footer");
            head = header(file().size() - 1024);
            if (le64(head, 56) == kAtEnd) throw bad("no grain directory");
        }
        const uint32_t version = le32(head, 4), flags = le32(head, 8), per_gt = le32(head, 44);
        const uint64_t capacity = le64(head, 12), grain = le64(head, 20);
        const uint64_t rgd = le64(head, 48), gd = le64(head, 56);
        if (version < 1 || version > 3)
            throw refuse("VMDK version " + std::to_string(version) + " is not supported");
        compressed_ = flags & kCompressed;
        zero_grains_ = flags & kZeroGte;
        if (compressed_ && le16(head, 77) != 1)
            throw refuse("VMDK compression type " + std::to_string(le16(head, 77)) +
                         " is not supported");
        if (!read_only) {
            if (compressed_) throw refuse("stream-optimized VMDK images can only be read");
            if (version == 3) throw refuse("VMDK version 3 images can only be read");
            if (head[72])
                throw refuse("the VMDK image was not closed properly, it can only be read");
        }
        if (grain < 1 || grain > 1u << 15 || (grain & (grain - 1))) throw bad("grain size");
        if (per_gt < 1 || per_gt > 4096 || capacity >= uint64_t(1) << 50) throw bad("grain tables");
        unit_ = grain * 512;
        per_table_ = per_gt;
        bytes = size_ = capacity * 512;
        descriptor_at = le64(head, 28) * 512;
        descriptor_len_ = le64(head, 36);
        const uint64_t tables = div_up(capacity, grain * per_gt);
        auto directory = [&](uint64_t at, const char* what) {
            if (at > file().size() / 512 || tables * 4 > file().size() - at * 512)
                throw bad(std::string(what) + " behind the end of the file");
            return words(at * 512, tables);
        };
        gd_ = directory(gd, "grain directory");
        if (flags & kRedundant && rgd && !read_only) rgd_ = directory(rgd, "redundant grain directory");
    }

    std::string container() const override { return "vmdk"; }

    Bytes descriptor() const {
        if (!descriptor_at || descriptor_len_ > kMaxDescriptor / 512) return {};
        return file().read(descriptor_at, descriptor_len_ * 512);
    }
    void set_backing(std::shared_ptr<Backing> backing) { backing_ = std::move(backing); }
    void write_descriptor(uint64_t at, std::span<const uint8_t> data) { file().write(at, data); }

    void read_at(uint64_t off, std::span<uint8_t> out) const override { BlockMappedBlkDev::pread(off, out); }
    void write_at(uint64_t off, std::span<const uint8_t> data) override {
        BlockMappedBlkDev::pwrite(off, data);
    }
    void flush_file() override { flush(); }
    void close_file() override { close(); }

    uint64_t descriptor_at = 0;

protected:
    Place map(uint64_t index) const override {
        const uint32_t entry = grain_entry(index);
        if (entry == 0) return {Place::InBacking};
        if (entry == 1 && zero_grains_) return {Place::Zero};
        if (compressed_) return {Place::Packed};
        return {Place::Data, uint64_t(entry) * 512};
    }

    std::shared_ptr<const Bytes> load(uint64_t index) const override {
        const uint64_t at = uint64_t(grain_entry(index)) * 512;
        if (auto data = unpacked_.get(at)) return data;
        const uint64_t size = le32(file().read(at, uint64_t(12)), 8);
        if (size > 2 * unit_ + 1024) throw bad("size of a compressed grain");
        const Bytes packed = file().read(at + 12, size);
        auto data = std::make_shared<Bytes>();
        try {
            *data = inflate_zlib(packed, unit_);
        } catch (const std::exception& ex) {
            throw bad(std::string("compressed grain: ") + ex.what());
        }
        // the last grain of a disk can be shorter
        if (data->size() < std::min(unit_, size_ - index * unit_))
            throw bad("compressed grain is too short");
        data->resize(unit_);
        return unpacked_.put(at, data, unit_);
    }

    void allocate(uint64_t index, std::span<const uint8_t> block) override {
        const uint64_t number = index / per_table_, slot = index % per_table_;
        const auto entries = table(number);
        if (!entries || (!rgd_.empty() && !rgd_[number]))
            throw refuse("the VMDK image has no grain table for this place");
        const uint64_t at = div_up(file().size(), unit_) * unit_;
        if (at / 512 >= 0xFFFFFFFF) throw refuse("the VMDK extent cannot grow any further");
        file().write(at, block);
        const Bytes raw = le32_bytes(uint32_t(at / 512));
        if (!rgd_.empty()) file().write(uint64_t(rgd_[number]) * 512 + slot * 4, raw);
        file().write(uint64_t(gd_[number]) * 512 + slot * 4, raw);
        (*entries)[slot] = uint32_t(at / 512);
    }

private:
    Bytes header(uint64_t at) const {
        if (file().size() < at + 512) throw bad("no header");
        Bytes raw = file().read(at, uint64_t(512));
        if (std::memcmp(raw.data(), "KDMV", 4) != 0) throw bad("no header");
        return raw;
    }
    std::vector<uint32_t> words(uint64_t at, uint64_t count) const {
        const Bytes raw = file().read(at, count * 4);
        std::vector<uint32_t> out(count);
        for (size_t i = 0; i < count; ++i) out[i] = le32(raw, i * 4);
        return out;
    }
    std::shared_ptr<std::vector<uint32_t>> table(uint64_t number) const {
        if (auto t = tables_.get(number)) return t;
        const uint64_t at = gd_.at(number);
        if (!at) return nullptr;
        return tables_.put(number,
                           std::make_shared<std::vector<uint32_t>>(words(at * 512, per_table_)),
                           per_table_ * 4);
    }
    uint32_t grain_entry(uint64_t index) const {
        const auto t = table(index / per_table_);
        return t ? (*t)[index % per_table_] : 0;
    }

    bool compressed_ = false, zero_grains_ = false;
    uint64_t per_table_ = 0, descriptor_len_ = 0;
    std::vector<uint32_t> gd_, rgd_;
    mutable LruCache<std::vector<uint32_t>> tables_;
    mutable LruCache<Bytes> unpacked_;
};

struct ExtentLine {
    std::string access, kind, name;
    uint64_t sectors = 0, offset = 0;
    bool has_name = false;
};

// RW 4192256 SPARSE "disk-s001.vmdk" [offset]
std::optional<ExtentLine> parse_extent(const std::string& line) {
    std::istringstream in(line);
    ExtentLine e;
    std::string sectors;
    if (!(in >> e.access >> sectors >> e.kind)) return std::nullopt;
    if (e.access != "RW" && e.access != "RDONLY" && e.access != "NOACCESS") return std::nullopt;
    if (sectors.size() > 15 || sectors.find_first_not_of("0123456789") != std::string::npos)
        return std::nullopt;
    e.sectors = std::stoull(sectors);
    std::string rest;
    std::getline(in, rest);
    const size_t open = rest.find_first_not_of(" \t");
    if (open == std::string::npos || rest[open] != '"') return e;
    const size_t shut = rest.find('"', open + 1);
    if (shut == std::string::npos) return e;
    e.name = rest.substr(open + 1, shut - open - 1);
    e.has_name = true;
    std::istringstream tail(rest.substr(shut + 1));
    std::string offset;
    if (tail >> offset && offset.size() <= 15 &&
        offset.find_first_not_of("0123456789") == std::string::npos)
        e.offset = std::stoull(offset);
    return e;
}

class VMDKBlkDev : public ContainerBlkDev {
public:
    VMDKBlkDev(const std::string& path, bool read_only, const BackingOpener& opener)
        : ContainerBlkDev(path, read_only) {
        Bytes text;
        {
            const HostFile probe(path);
            const Bytes head = probe.read(0, std::min<uint64_t>(probe.size(), 4));
            if (head.size() < 4 || std::memcmp(head.data(), "KDMV", 4) != 0)
                text = probe.read(0, std::min(probe.size(), kMaxDescriptor));
        }
        const bool sparse = text.empty();
        if (sparse) {
            single_ = std::make_shared<SparseExtent>(path, read_only);
            add(single_);
            text = single_->descriptor();
        }
        parse(text_of(text));
        const auto kind = fields_.find("createtype");
        kind_ = kind == fields_.end() ? "monolithicSparse" : kind->second;
        open_parent(opener);
        if (sparse) {
            if (!read_only && kind_ == "streamOptimized")
                throw refuse("stream-optimized VMDK images can only be read");
        } else {
            if (!read_only) file_ = std::make_unique<HostFile>(path, true);
            open_extents();
        }
        for (const auto& [start, extent] : extents_) size_ += extent->bytes;
        if (backing_)
            for (const auto& [start, extent] : extents_)
                if (auto* s = dynamic_cast<SparseExtent*>(extent.get()))
                    s->set_backing(std::make_shared<Window>(backing_, start));
    }

    std::string container() const override { return "vmdk"; }
    std::string describe() const override {
        std::string text = "vmdk, " + kind_;
        if (extents_.size() > 1) text += ", " + std::to_string(extents_.size()) + " extents";
        return backing_ ? text + ", backing file " + backing_name_ : text;
    }
    void flush() override {
        for (const auto& [start, extent] : extents_) extent->flush_file();
        ContainerBlkDev::flush();
    }
    void close() override {
        for (const auto& [start, extent] : extents_) extent->close_file();
        ContainerBlkDev::close();
    }

protected:
    void pread(uint64_t off, std::span<uint8_t> out) const override {
        each(off, out.size(), [&](Extent& e, uint64_t inner, size_t pos, size_t run) {
            e.read_at(inner, out.subspan(pos, run));
        });
    }
    void pwrite(uint64_t off, std::span<const uint8_t> data) override {
        if (!content_id_.empty() && !id_changed_) change_content_id();
        each(off, data.size(), [&](Extent& e, uint64_t inner, size_t pos, size_t run) {
            e.write_at(inner, data.subspan(pos, run));
        });
    }

private:
    void add(std::shared_ptr<Extent> extent) {
        const uint64_t start = extents_.empty()
                                   ? 0
                                   : extents_.back().first + extents_.back().second->bytes;
        extents_.emplace_back(start, std::move(extent));
    }

    template <class Fn>
    void each(uint64_t off, size_t n, const Fn& fn) const {
        size_t pos = 0;
        for (const auto& [start, extent] : extents_) {
            if (pos >= n) break;
            const uint64_t at = off + pos;
            if (at < start || at >= start + extent->bytes) continue;
            const size_t run = size_t(std::min<uint64_t>(n - pos, start + extent->bytes - at));
            fn(*extent, at - start, pos, run);
            pos += run;
        }
    }

    static std::string trim(const std::string& s) {
        const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    void parse(const std::string& text) {
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = trim(text.substr(at, end - at));
            const size_t eq = line.find('=');
            if (auto extent = parse_extent(line)) {
                lines_.push_back(*extent);
            } else if (eq != std::string::npos && line[0] != '#') {
                std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
                while (!value.empty() && value.front() == '"') value.erase(0, 1);
                while (!value.empty() && value.back() == '"') value.pop_back();
                const bool is_id = key == "CID" && value.size() == 8 &&
                                   value.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
                if (is_id && content_id_.empty()) {
                    content_id_ = lower(value);
                    id_at_ = text.find(value, text.find('=', at));
                }
                fields_[lower(key)] = value;
            }
            at = end + 1;
        }
    }

    static std::string lower(std::string s) {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    void open_parent(const BackingOpener& opener) {
        const auto parent = fields_.find("parentcid");
        if (parent == fields_.end() || lower(parent->second) == "ffffffff") return;
        if (!read_only_) throw refuse("VMDK images with a parent can only be read");
        backing_name_ = fields_["parentfilenamehint"];
        if (backing_name_.empty()) throw refuse("the VMDK image does not name its parent");
        backing_ = opener(backing_name_, "vmdk");
        const auto* base = dynamic_cast<const VMDKBlkDev*>(backing_.get());
        if (!base || base->content_id_ != lower(parent->second))
            throw refuse(backing_name_ + " changed after this VMDK image was made from it");
    }

    void open_extents() {
        if (lines_.empty()) throw bad("no extents in the descriptor");
        if (lines_.size() > 4096) throw bad("too many extents");
        const size_t cut = path_.find_last_of("/\\");
        const std::string folder = cut == std::string::npos ? "" : path_.substr(0, cut + 1);
        for (const ExtentLine& e : lines_) {
            const uint64_t size = e.sectors * 512;
            if (e.kind == "ZERO") {
                add(std::make_shared<ZeroExtent>(size));
                continue;
            }
            if (e.access == "NOACCESS" || (e.kind != "SPARSE" && e.kind != "FLAT") || !e.has_name)
                throw refuse("VMDK extents of type " + e.access + " " + e.kind + " are not supported");
            if (!read_only_ && (e.access != "RW" || e.name.find_first_of("/\\:") != std::string::npos))
                // do not let a descriptor choose a file somewhere else
                throw refuse("the VMDK extent " + e.name + " can only be read");
            const std::string full =
                std::filesystem::path(e.name).is_absolute() ? e.name : folder + e.name;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(full, ec))
                throw refuse("the VMDK extent " + e.name + " is missing");
            if (e.kind == "FLAT") {
                add(std::make_shared<FlatExtent>(full, read_only_, e.offset * 512, size));
                continue;
            }
            auto extent = std::make_shared<SparseExtent>(full, read_only_);
            if (extent->bytes < size)
                throw bad("extent " + e.name + " is smaller than the descriptor says");
            extent->bytes = size;
            add(extent);
        }
    }

    // A new content id tells images made from this one that it changed.
    void change_content_id() {
        const std::string old = content_id_;
        std::random_device random;
        while (content_id_ == old || content_id_ == "ffffffff") {
            char text[9];
            std::snprintf(text, sizeof text, "%08x", unsigned(random()));
            content_id_ = text;
        }
        const Bytes raw(content_id_.begin(), content_id_.end());
        if (single_) single_->write_descriptor(single_->descriptor_at + id_at_, raw);
        else file().write(id_at_, raw);
        id_changed_ = true;
    }

    std::vector<std::pair<uint64_t, std::shared_ptr<Extent>>> extents_;     // (first byte, extent)
    std::shared_ptr<SparseExtent> single_;
    std::map<std::string, std::string> fields_;
    std::vector<ExtentLine> lines_;
    std::string kind_, content_id_;
    uint64_t id_at_ = 0;
    bool id_changed_ = false;
};

}  // namespace

std::shared_ptr<ContainerBlkDev> open_vmdk(const std::string& path, bool read_only,
                                           const BackingOpener& opener) {
    return std::make_shared<VMDKBlkDev>(path, read_only, opener);
}

}  // namespace amidisk
