// Sessions over composed disks (phase C4, doc/layered-volumes-design.md §3.6).
//
// Delta file (big-endian): "AMICDLT1", the base image's content key (32
// ASCII hex digits), the sector size (u32), the number of sectors (u64),
// then per sector its number (u64) and its bytes.  It is loaded only onto
// the base it was made for.

#include "compose/compose.h"
#include "compose/hostpath.h"

#include "blkdev/image_file.h"
#include "blkdev/overlay.h"

#include <cstring>
#include <filesystem>
#include <fstream>

namespace amidisk::compose {

namespace stdfs = std::filesystem;

namespace {

constexpr char kMagic[8] = {'A', 'M', 'I', 'C', 'D', 'L', 'T', '1'};

void put_be(std::ostream& o, uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) o.put(char(v >> (8 * i)));
}

uint64_t get_be(std::istream& in, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) {
        const int c = in.get();
        if (c == EOF) throw ComposeError("delta file truncated");
        v = v << 8 | uint8_t(c);
    }
    return v;
}

std::string beside(const DiskSpec& s, const std::string& suffix) {
    if (s.descriptor_path.empty()) throw ComposeError("no descriptor file to put the " + suffix + " beside");
    return s.descriptor_path + suffix;
}

}  // namespace

ComposedSession::ComposedSession(const DiskSpec& spec, const std::string& cache_dir) : spec_(spec) {
    key_ = content_key(spec);
    base_ = build_cached(spec, cache_dir);
    overlay_ = std::make_shared<OverlayBlockDevice>(std::make_shared<ImageFileBlkDev>(base_, true));
    if (spec.writes.session != DiskSpec::Session::Delta) return;
    std::error_code ec;
    const std::string path = delta_path();
    if (!stdfs::is_regular_file(to_path(path), ec)) return;
    std::ifstream in(to_path(path), std::ios::binary);
    char magic[8];
    in.read(magic, 8);
    if (!in || std::memcmp(magic, kMagic, 8) != 0) throw ComposeError(path + ": not a delta file");
    std::string key(32, '\0');
    in.read(key.data(), 32);
    if (key != key_)
        throw ComposeError(path + " was made for another base image (key " + key + ", now " + key_ +
                           "): the layers changed; flatten or remove it");
    const uint32_t ss = uint32_t(get_be(in, 4));
    if (ss != overlay_->sector_size()) throw ComposeError(path + ": sector size " + std::to_string(ss));
    const uint64_t n = get_be(in, 8);
    std::vector<uint8_t> block(ss);
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t lba = get_be(in, 8);
        in.read(reinterpret_cast<char*>(block.data()), ss);
        if (!in) throw ComposeError(path + ": truncated");
        overlay_->write(lba * ss, block);
    }
    restored_ = n;
}

ComposedSession::~ComposedSession() = default;

std::shared_ptr<BlockDevice> ComposedSession::device() const { return overlay_; }

uint64_t ComposedSession::dirty_blocks() const { return overlay_->dirty_blocks().size(); }

std::string ComposedSession::delta_path() const {
    return spec_.writes.delta.empty() ? beside(spec_, ".delta") : spec_.writes.delta;
}

std::string ComposedSession::flat_path() const {
    return spec_.writes.flat.empty() ? beside(spec_, ".flat.hdf") : spec_.writes.flat;
}

void ComposedSession::save_delta(const std::string& path) const {
    const auto blocks = overlay_->dirty_blocks();
    const uint32_t ss = overlay_->sector_size();
    const stdfs::path tmp = to_path(path + ".tmp");
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) throw ComposeError("cannot write " + path);
        o.write(kMagic, 8);
        o.write(key_.data(), 32);
        put_be(o, ss, 4);
        put_be(o, blocks.size(), 8);
        std::vector<uint8_t> block(ss);
        for (uint64_t lba : blocks) {
            overlay_->read(lba * ss, block);
            put_be(o, lba, 8);
            o.write(reinterpret_cast<const char*>(block.data()), ss);
        }
        if (!o) throw ComposeError("cannot write " + path);
    }
    stdfs::rename(tmp, to_path(path));
}

void ComposedSession::flatten(const std::string& path) const {
    std::error_code ec;
    stdfs::remove(to_path(path), ec);
    stdfs::copy_file(to_path(base_), to_path(path), ec);   // a clone where the host can
    if (ec) throw ComposeError("cannot copy the base image to " + path + ": " + ec.message());
    ImageFileBlkDev out(path, false);
    overlay_->commit(out);
    out.close();
}

WritebackResult ComposedSession::write_back(const WritebackOptions& options) const {
    WritebackOptions o = options;
    if (o.journal.empty() && !spec_.descriptor_path.empty()) o.journal = spec_.descriptor_path + ".writeback.log";
    return compose::write_back(spec_, base_, overlay_, o);
}

std::string ComposedSession::finish() {
    switch (spec_.writes.session) {
    case DiskSpec::Session::WriteBack:
        write_back();
        return spec_.descriptor_path.empty() ? "" : spec_.descriptor_path + ".writeback.log";
    case DiskSpec::Session::Delta:
        save_delta(delta_path());
        return delta_path();
    case DiskSpec::Session::Flat:
        flatten(flat_path());
        return flat_path();
    case DiskSpec::Session::Discard:
        break;
    }
    return "";
}

}  // namespace amidisk::compose
