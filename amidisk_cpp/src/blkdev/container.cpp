#include "container.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

#include "image_file.h"
#include "vhd.h"

namespace amidisk {

namespace stdfs = std::filesystem;

bool is_zero(std::span<const uint8_t> data) {
    if (data.empty()) return true;
    return data[0] == 0 && std::memcmp(data.data(), data.data() + 1, data.size() - 1) == 0;
}

std::string text_of(std::span<const uint8_t> data) {
    return {data.begin(), std::find(data.begin(), data.end(), uint8_t(0))};
}

// ------------------------------------------------------------- HostFile

HostFile::HostFile(const std::string& path, bool writable)
    : path_(path), writable_(writable),
      dev_(std::make_shared<ImageFileBlkDev>(path, !writable, 512, IOStrategy::Posix)) {}

HostFile::~HostFile() = default;

uint64_t HostFile::size() const { return dev_->size_bytes(); }

void HostFile::check(uint64_t off, uint64_t n) const {
    if (off > size() || n > size() - off)
        throw BlockDeviceError(path_ + ": read past the end of the file (truncated image?)");
}

void HostFile::read(uint64_t off, std::span<uint8_t> out) const {
    check(off, out.size());
    // a single system call can be limited to 2 GB
    for (size_t pos = 0; pos < out.size();) {
        const size_t n = std::min<size_t>(out.size() - pos, 1u << 30);
        dev_->read(off + pos, out.subspan(pos, n));
        pos += n;
    }
}

Bytes HostFile::read(uint64_t off, uint64_t n) const {
    check(off, n);
    Bytes out(n);
    read(off, std::span<uint8_t>(out));
    return out;
}

void HostFile::read_padded(uint64_t off, std::span<uint8_t> out) const {
    const uint64_t have = off < size() ? std::min<uint64_t>(out.size(), size() - off) : 0;
    if (have) read(off, out.first(have));
    std::fill(out.begin() + std::ptrdiff_t(have), out.end(), uint8_t(0));
}

Bytes HostFile::read_padded(uint64_t off, uint64_t n) const {
    Bytes out(n);
    read_padded(off, std::span<uint8_t>(out));
    return out;
}

void HostFile::write(uint64_t off, std::span<const uint8_t> data) {
    if (!writable_) throw BlockDeviceError(path_ + " is open read-only");
    dev_->write(off, data);
}

void HostFile::flush() {
    if (writable_) dev_->flush();
}

void HostFile::close() { dev_->close(); }

// ------------------------------------------------------------- ContainerBlkDev

Geometry ContainerBlkDev::geometry() const {
    Geometry g{uint32_t(size_ / 512 / (16 * 63)), 16, 63};
    if (g.cylinders == 0 && size_ >= 512) g.cylinders = 1;
    return g;
}

BlockDeviceError ContainerBlkDev::bad(const std::string& text) const {
    return BlockDeviceError(path_ + ": damaged " + container() + " image: " + text);
}

BlockDeviceError ContainerBlkDev::refuse(const std::string& text) const {
    return BlockDeviceError(path_ + ": " + text);
}

void ContainerBlkDev::no_writing(const std::string& what) const {
    if (!read_only_) throw refuse(what + " can only be read");
}

void ContainerBlkDev::read(uint64_t offset, std::span<uint8_t> buffer) const {
    if (offset % 512 || buffer.size() % 512) throw BlockDeviceError("read is not sector aligned");
    if (offset > size_bytes() || buffer.size() > size_bytes() - offset)
        throw BlockDeviceError("read past the end of the image");
    if (!buffer.empty()) pread(offset, buffer);
}

void ContainerBlkDev::write(uint64_t offset, std::span<const uint8_t> buffer) {
    if (read_only_) throw BlockDeviceError("device is read-only");
    if (offset % 512 || buffer.size() % 512)
        throw BlockDeviceError("write size not sector aligned");
    if (offset > size_bytes() || buffer.size() > size_bytes() - offset)
        throw BlockDeviceError("write past the end of the image");
    constexpr size_t kChunk = 16u << 20;
    for (size_t pos = 0; pos < buffer.size(); pos += kChunk)
        pwrite(offset + pos, buffer.subspan(pos, std::min(kChunk, buffer.size() - pos)));
}

void ContainerBlkDev::pwrite(uint64_t, std::span<const uint8_t>) {
    throw BlockDeviceError("device is read-only");
}

void ContainerBlkDev::read_bytes(uint64_t off, std::span<uint8_t> out) const {
    const uint64_t have = off < size_ ? std::min<uint64_t>(out.size(), size_ - off) : 0;
    if (have) pread(off, out.first(have));
    std::fill(out.begin() + std::ptrdiff_t(have), out.end(), uint8_t(0));
}

void ContainerBlkDev::read_backing(uint64_t off, std::span<uint8_t> out) const {
    if (backing_) backing_->read_bytes(off, out);
    else std::fill(out.begin(), out.end(), uint8_t(0));
}

void ContainerBlkDev::flush() {
    if (file_) file_->flush();
}

void ContainerBlkDev::close() {
    if (file_) file_->close();
}

// ------------------------------------------------------------- BlockMappedBlkDev

std::shared_ptr<const Bytes> BlockMappedBlkDev::load(uint64_t) const {
    throw BlockDeviceError("no packed blocks in this image");
}

void BlockMappedBlkDev::allocate(uint64_t, std::span<const uint8_t>) {
    throw BlockDeviceError("device is read-only");
}

void BlockMappedBlkDev::pread(uint64_t off, std::span<uint8_t> out) const {
    for (size_t pos = 0; pos < out.size();) {
        const uint64_t index = (off + pos) / unit_, inner = (off + pos) % unit_;
        uint64_t run = std::min<uint64_t>(out.size() - pos, unit_ - inner);
        const Place place = map(index);
        if (place.kind == Place::Data) {
            // neighbours in the guest are often neighbours in the file
            for (uint64_t next = index + 1; pos + run < out.size(); ++next) {
                const Place p = map(next);
                if (p.kind != Place::Data || p.offset != place.offset + (next - index) * unit_) break;
                run = std::min<uint64_t>(out.size() - pos, run + unit_);
            }
            file().read(place.offset + inner, out.subspan(pos, run));
        } else if (place.kind == Place::Packed) {
            const auto block = load(index);
            std::memcpy(out.data() + pos, block->data() + inner, run);
        } else if (place.kind == Place::InBacking) {
            read_backing(off + pos, out.subspan(pos, run));
        } else {
            std::memset(out.data() + pos, 0, run);
        }
        pos += run;
    }
}

void BlockMappedBlkDev::pwrite(uint64_t off, std::span<const uint8_t> data) {
    for (size_t pos = 0; pos < data.size();) {
        const uint64_t index = (off + pos) / unit_, inner = (off + pos) % unit_;
        const uint64_t run = std::min<uint64_t>(data.size() - pos, unit_ - inner);
        const auto part = data.subspan(pos, run);
        const Place place = map(index);
        if (place.kind == Place::Data) {
            file().write(place.offset + inner, part);
        } else {
            const bool zero =
                place.kind == Place::Zero || (place.kind == Place::InBacking && !backing_);
            if (!zero || !is_zero(part)) {
                Bytes block(unit_);
                if (!zero && run < unit_) read_backing(index * unit_, block);
                std::memcpy(block.data() + inner, part.data(), run);
                allocate(index, block);
            }
        }
        pos += run;
    }
}

// ------------------------------------------------------------- detection

namespace {

struct Signature {
    size_t offset;
    std::string_view magic;
    const char* name;
};

using namespace std::string_view_literals;

// formats that are recognized in order to refuse them
constexpr Signature kRefused[] = {
    {0, "QED\0"sv, "QED"},
    {0, "COWD"sv, "VMDK (ESX sparse)"},
    {0, "\xbe\xba\xfe\xca\0\0\0\0"sv, "VMDK (SE sparse)"},
    {0, "WithoutFreeSpace"sv, "Parallels"},
    {0, "WithouFreSpacExt"sv, "Parallels"},
    {0, "Bochs Virtual HD Image"sv, "Bochs"},
    {0, "LUKS\xba\xbe"sv, "LUKS (encrypted)"},
    {0, "sprs"sv, "Apple sparse image"},
    {0, "shdw"sv, "Apple sparse image"},
    {0, "EVF\x09\x0d\x0a\xff\0"sv, "EnCase"},
    {0, "AFF10\r\n"sv, "AFF"},
    {0, "UAE--ADF"sv, "extended ADF"},
    {0, "UAE-1ADF"sv, "extended ADF"},
    {0, "CAPS\0\0\0\x0c"sv, "IPF"},
    {0, "HXCPICFE"sv, "HFE"},
    {0, "HXCHFEV3"sv, "HFE"},
    {0, "PK\x03\x04"sv, "zip archive"},
    {0, "7z\xbc\xaf\x27\x1c"sv, "7z archive"},
    {0, "Rar!\x1a\x07"sv, "RAR archive"},
    {0, "\xfd" "7zXZ\0"sv, "xz compressed"},
    {0, "\x28\xb5\x2f\xfd"sv, "zstd compressed"},
    {2, "-lh5-"sv, "LhA archive"},
    {2, "-lh6-"sv, "LhA archive"},
    {2, "-lh7-"sv, "LhA archive"},
};

struct Format {
    std::string name;       // empty: not a container
    std::string refused;    // name of an unsupported format
};

Format detect(const std::string& path) {
    const HostFile file(path);
    const uint64_t size = file.size();
    const Bytes head = file.read(0, std::min<uint64_t>(size, 512));
    const Bytes tail = file.read(size - head.size(), uint64_t(head.size()));
    auto at = [](const Bytes& data, size_t off, std::string_view magic) {
        return off + magic.size() <= data.size() &&
               std::memcmp(data.data() + off, magic.data(), magic.size()) == 0;
    };
    if (at(head, 0, "QFI\xfb"sv))
        return {head.size() >= 8 && read_be32(head, 4) == 1 ? "qcow" : "qcow2", ""};
    if (at(head, 0, "KDMV"sv) || at(head, 0, "# Disk DescriptorFile"sv)) return {"vmdk", ""};
    if (at(head, 0x40, "\x7f\x10\xda\xbe"sv)) return {"vdi", ""};
    if (at(head, 0, "vhdxfile"sv)) return {"vhdx", ""};
    if (at(head, 0, "MComprHD"sv)) return {"chd", ""};
    if (at(head, 0, "\x1f\x8b\x08"sv)) return {"gzip", ""};
    if (at(head, 0, "DMS!"sv)) return {"dms", ""};
    if (tail.size() == 512 && at(tail, 0, "conectix"sv)) return {"vhd", ""};
    for (const Signature& s : kRefused)
        if (at(head, s.offset, s.magic)) return {"", s.name};
    if (tail.size() == 512 && at(tail, 0, "koly"sv)) return {"", "Apple disk image (UDIF)"};
    if (at(head, 0, "conectix"sv) || (size >= 511 && at(tail, tail.size() - 511, "conectix"sv)))
        return {"", "VHD without a valid footer at its end (truncated?)"};
    return {};
}

std::string dir_of(const std::string& path) {
    const size_t cut = path.find_last_of(
#ifdef _WIN32
        "/\\"
#else
        "/"
#endif
    );
    return cut == std::string::npos ? "" : path.substr(0, cut + 1);
}

std::string real_path(const std::string& path) {
    std::error_code ec;
    const auto p = stdfs::weakly_canonical(path, ec);
    return ec ? path : p.string();
}

constexpr size_t kMaxChain = 64;

std::shared_ptr<ContainerBlkDev> open_format(const std::string& path, bool read_only,
                                             std::string format,
                                             const std::vector<std::string>& chain);

std::shared_ptr<Backing> open_backing(const std::string& path, std::string name,
                                      const std::string& format,
                                      const std::vector<std::string>& chain) {
    static const std::pair<const char*, const char*> kFormats[] = {
        {"raw", "raw"}, {"qcow2", "qcow2"}, {"qcow", "qcow"}, {"vpc", "vhd"},
        {"vdi", "vdi"}, {"vmdk", "vmdk"},   {"vhdx", "vhdx"}};
    std::string ours;
    for (const auto& [theirs, own] : kFormats)
        if (format == theirs) ours = own;
    if (!format.empty() && ours.empty())
        throw BlockDeviceError(path + ": backing file format '" + format + "' is not supported");
    if (name.starts_with("file:")) name = name.substr(5);
    else if (name.starts_with("json:") || name.starts_with("nbd:") ||
             name.find("://") != std::string::npos)
        throw BlockDeviceError(path + ": the backing file '" + name + "' is not a plain file");
    const std::string full = stdfs::path(name).is_absolute() ? name : dir_of(path) + name;
    std::error_code ec;
    if (!stdfs::is_regular_file(full, ec))
        throw BlockDeviceError(path + ": the backing file is missing: " + full);
    if (chain.size() >= kMaxChain ||
        std::find(chain.begin(), chain.end(), real_path(full)) != chain.end())
        throw BlockDeviceError(path + ": the chain of backing files has a loop or is too long");
    if (ours == "raw") return std::make_shared<RawBacking>(full);
    if (!ours.empty() && detect(full).name != ours)
        throw BlockDeviceError(path + ": the backing file " + full + " is not a " + ours + " image");
    if (auto dev = open_format(full, true, ours, chain)) return dev;
    return std::make_shared<RawBacking>(full);
}

std::shared_ptr<ContainerBlkDev> construct(const std::string& path, bool read_only,
                                           const std::string& format, const BackingOpener& opener) {
    if (format == "qcow2") return open_qcow2(path, read_only, opener);
    if (format == "vhd") return std::make_shared<VHDBlkDev>(path, read_only, opener);
    if (format == "vdi") return open_vdi(path, read_only);
    if (format == "vmdk") return open_vmdk(path, read_only, opener);
    if (format == "qcow") return open_qcow(path, read_only, opener);
    if (format == "vhdx") return open_vhdx(path, read_only);
    if (format == "chd") return open_chd(path, read_only);
    if (format == "gzip") return open_gzip(path, read_only);
    return open_dms(path, read_only);
}

std::shared_ptr<ContainerBlkDev> open_format(const std::string& path, bool read_only,
                                             std::string format,
                                             const std::vector<std::string>& chain) {
    if (format.empty()) {
        const Format found = detect(path);
        if (!found.refused.empty())
            throw BlockDeviceError(path + ": unsupported image format: " + found.refused);
        if (found.name.empty()) return nullptr;
        format = found.name;
    }
    auto longer = chain;
    longer.push_back(real_path(path));
    try {
        return construct(path, read_only, format,
                         [path, longer](const std::string& name, const std::string& fmt) {
                             return open_backing(path, name, fmt, longer);
                         });
    } catch (const BlockDeviceError&) {
        throw;
    } catch (const std::exception& ex) {  // a value from the file led out of range
        throw BlockDeviceError(path + ": damaged " + format + " image: " + ex.what());
    }
}

}  // namespace

std::shared_ptr<ContainerBlkDev> open_container(const std::string& path, bool read_only) {
    std::error_code ec;
    if (!stdfs::is_regular_file(path, ec)) return nullptr;
    return open_format(path, read_only, "", {});
}

}  // namespace amidisk
