#include "sfs.h"

#include <algorithm>
#include <unordered_set>

#include "util.h"

namespace amidisk {

using meta::be16;
using meta::be32;
using meta::be64;
using meta::put16;
using meta::put32;
using meta::put64;

namespace {

constexpr uint32_t DOSTYPE_SFS0 = 0x53465300;
constexpr uint32_t DOSTYPE_SFS2 = 0x53465302;

constexpr uint32_t OBJC_ID = 0x4F424A43;
constexpr uint32_t BNDC_ID = 0x424E4443;
constexpr uint32_t HTAB_ID = 0x48544142;
constexpr uint32_t SLNK_ID = 0x534C4E4B;
constexpr uint32_t ADMC_ID = 0x41444D43;
constexpr uint32_t NODC_ID = 0x4E444320;
constexpr uint32_t BTMP_ID = 0x42544D50;
constexpr uint32_t TROK_ID = 0x54524F4B;
constexpr uint32_t TRFA_ID = 0x54524641;
constexpr uint32_t TRST_ID = 0x54525354;

constexpr uint8_t OTYPE_HIDDEN = 0x01;
constexpr uint8_t OTYPE_UNDELETABLE = 0x02;
constexpr uint8_t OTYPE_QUICKDIR = 0x04;
constexpr uint8_t OTYPE_HARDLINK = 0x20;
constexpr uint8_t OTYPE_LINK = 0x40;
constexpr uint8_t OTYPE_DIR = 0x80;

constexpr uint8_t ROOTBITS_CASESENSITIVE = 0x80;
constexpr uint8_t ROOTBITS_RECYCLED = 0x40;

constexpr uint32_t ROOTNODE = 1;
constexpr uint32_t RECYCLEDNODE = 2;
constexpr uint32_t RESERVED_NODE = 0xFFFFFFFF;

constexpr uint32_t ROOTINFO_SIZE = 36;
constexpr uint32_t OBJC_FIRST = 24;
constexpr uint32_t ADMIN_AREA = 32;
constexpr uint32_t DATA_RESERVE = 8;
constexpr uint32_t MAX_NAME = 107;
constexpr uint32_t MAX_COMMENT = 79;
constexpr int MAX_DEPTH = 512;  // directory nesting accepted by recursive delete

std::string hex(uint32_t v) {
    static const char* digits = "0123456789abcdef";
    std::string s = "0x";
    for (int shift = 28; shift >= 0; shift -= 4) s += digits[(v >> shift) & 15];
    return s;
}

}  // namespace

std::string SFSEntry::type_str() const {
    if (bits & OTYPE_LINK) return (bits & OTYPE_HARDLINK) ? "hardlink" : "softlink";
    return (bits & OTYPE_DIR) ? "dir" : "file";
}

SFSVolume::Variant SFSVolume::variant_for(uint32_t dos_type) {
    Variant v;
    if (dos_type == DOSTYPE_SFS2) {
        v.v2 = true;
        v.root_id = DOSTYPE_SFS2;
        v.version = 4;
        v.k = 2;
        v.hdr = 27;
        v.date_off = 22;
        v.bits_off = 26;
        v.leaf_size = 16;
        v.max_extent = 0x7FFFFFFF;
        v.max_file = (1ULL << 48) - 1;
    }
    return v;
}

SFSVolume::SFSVolume(std::shared_ptr<BlockDevice> blkdev, uint32_t dos_type, uint32_t sec_per_blk,
                     uint32_t reserved, std::optional<DosEnvec> env)
    : blkdev_(std::move(blkdev)),
      dos_type_(dos_type),
      env_(env),
      format_spb_(std::max<uint32_t>(1, sec_per_blk)),
      reserved_start_(std::max<uint32_t>(1, reserved)),
      reserved_end_(std::max<uint32_t>(1, env ? env->pre_alloc : 0)),
      v_(variant_for(dos_type)) {}

uint32_t SFSVolume::node_shift() const {
    if (v_.v2) return 1;
    uint32_t log = 0;
    while ((1u << (log + 1)) <= bs_) ++log;
    return log - 5;
}

int64_t SFSVolume::now() const { return fixed_time_ >= 0 ? fixed_time_ : meta::amiga_now(); }

void SFSVolume::reset_state() {
    cache_.clear();
    names_.clear();
    frees_.clear();
    replay_.clear();
    rover_ = 0;
}

// ===================================================================== blocks
SFSVolume::Buf SFSVolume::read_raw(uint32_t blk, uint32_t count) {
    if (uint64_t(blk) + count > total_) throw SFSError("SFS block " + std::to_string(blk) + " out of volume");
    Buf out(size_t(count) * bs_);
    blkdev_->read(uint64_t(blk) * bs_, out);
    return out;
}

void SFSVolume::write_raw(uint32_t blk, std::span<const uint8_t> data) {
    if (uint64_t(blk) * bs_ + data.size() > uint64_t(total_) * bs_)
        throw SFSError("SFS write outside the volume at block " + std::to_string(blk));
    blkdev_->write(uint64_t(blk) * bs_, data);
}

bool SFSVolume::checksum_ok(const Buf& raw) const {
    return uint32_t(meta::long_sum(raw.data(), raw.size()) + v_.k) == 0;
}

void SFSVolume::seal(Buf& raw) const {
    put32(raw, 4, 0);
    put32(raw, 4, 0u - (v_.k + meta::long_sum(raw.data(), raw.size())));
}

void SFSVolume::validate(const Buf& raw, uint32_t blk, uint32_t id) const {
    if (be32(raw, 0) != id)
        throw SFSError("SFS block " + std::to_string(blk) + " has id " + hex(be32(raw, 0)) +
                       ", expected " + hex(id));
    if (!checksum_ok(raw)) throw SFSError("SFS block " + std::to_string(blk) + " checksum invalid");
    if (be32(raw, 8) != blk)
        throw SFSError("SFS block " + std::to_string(blk) + " ownblock mismatch (" +
                       std::to_string(be32(raw, 8)) + ")");
}

SFSVolume::Block SFSVolume::get(uint32_t blk, uint32_t id) {
    Block raw = cache_.find(blk);
    if (!raw) {
        auto it = replay_.find(blk);
        if (it != replay_.end()) {
            raw = std::make_shared<Buf>(it->second);
        } else {
            raw = std::make_shared<Buf>(read_raw(blk));
            validate(*raw, blk, id);
        }
        cache_.insert(blk, raw);
    }
    if (be32(*raw, 0) != id)
        throw SFSError("SFS block " + std::to_string(blk) + " has id " + hex(be32(*raw, 0)) +
                       ", expected " + hex(id));
    return raw;
}

SFSVolume::Block SFSVolume::mod(uint32_t blk, uint32_t id) {
    get(blk, id);
    cache_.remember(blk);
    cache_.mark_dirty(blk);
    return get(blk, id);
}

SFSVolume::Block SFSVolume::fresh(uint32_t blk, uint32_t id) {
    Block raw = cache_.fresh(blk, bs_);
    put32(*raw, 0, id);
    put32(*raw, 8, blk);
    return raw;
}

void SFSVolume::commit() {
    for (uint64_t blk : cache_.dirty()) {
        Block raw = cache_.find(blk);
        if (!raw) throw SFSError("lost a modified block");
        seal(*raw);
        write_raw(uint32_t(blk), *raw);
    }
    cache_.clean();
    blkdev_->flush();
}

// =============================================================== transactions
void SFSVolume::require_writable() const {
    if (blkdev_->is_read_only()) throw SFSError("SFS volume is read-only");
    if (!total_) throw SFSError("SFS volume is not open");
}

void SFSVolume::operation(const std::function<void()>& body) {
    require_writable();
    if (cache_.active()) {
        body();
        return;
    }
    if (!replay_.empty()) apply_replay();
    cache_.begin();
    frees_.clear();
    const uint32_t saved_free = freeblocks_, saved_dblocks = deletedblocks_,
                   saved_dfiles = deletedfiles_;
    try {
        body();
        for (const Run& r : frees_) mark(r.start, r.count, true);
        write_rootinfo();
    } catch (...) {
        cache_.rollback();
        freeblocks_ = saved_free;
        deletedblocks_ = saved_dblocks;
        deletedfiles_ = saved_dfiles;
        names_.clear();
        throw;
    }
    cache_.end();
    commit();
}

void SFSVolume::write_rootinfo() {
    Block raw = get(rootobjectcontainer_, OBJC_ID);
    const uint32_t off = bs_ - ROOTINFO_SIZE;
    if (be32(*raw, off) == deletedblocks_ && be32(*raw, off + 4) == deletedfiles_ &&
        be32(*raw, off + 8) == freeblocks_)
        return;
    raw = mod(rootobjectcontainer_, OBJC_ID);
    put32(*raw, off, deletedblocks_);
    put32(*raw, off + 4, deletedfiles_);
    put32(*raw, off + 8, freeblocks_);
}

void SFSVolume::load_transaction() {
    const uint32_t marker = rootobjectcontainer_ + 2;
    Buf raw = read_raw(marker);
    const uint32_t ident = be32(raw, 0);
    if (ident != TRFA_ID && ident != TRST_ID) return;
    validate(raw, marker, ident);
    uint32_t blk = ident == TRFA_ID ? be32(raw, 12) : marker;
    Buf stream;
    std::unordered_set<uint32_t> seen;
    while (blk) {
        if (!seen.insert(blk).second) throw SFSError("cyclic SFS transaction chain");
        Buf part = read_raw(blk);
        validate(part, blk, TRST_ID);
        stream.insert(stream.end(), part.begin() + 16, part.end());
        blk = be32(part, 12);
    }
    size_t pos = 0;
    while (pos + 7 <= stream.size()) {
        const uint32_t length = be16(stream, pos);
        const uint32_t target = be32(stream, pos + 2);
        const uint8_t flags = stream[pos + 6];
        if (!length) {
            if (flags == 2 && target) {  // freed block
                pos += 8;
                continue;
            }
            break;
        }
        const size_t avail = std::min<size_t>(length, stream.size() - pos - 7);
        Buf buf;
        if (flags & 1) {
            buf.assign(bs_, 0);
        } else {
            auto it = replay_.find(target);
            buf = it != replay_.end() ? it->second : read_raw(target);
        }
        apply_diff(buf, std::span<const uint8_t>(stream.data() + pos + 7, avail));
        if (target >= total_) throw SFSError("SFS transaction targets a block outside the volume");
        replay_[target] = std::move(buf);
        pos += (length | 1) + 7;
    }
}

void SFSVolume::apply_diff(Buf& buf, std::span<const uint8_t> diff) const {
    size_t i = 0, off = 0;
    while (i < diff.size() && off < bs_) {
        const uint8_t op = diff[i] >> 6;
        const size_t n = (diff[i] & 0x3F) + 1;
        ++i;
        const size_t size = std::min<size_t>(4 * n, bs_ - off);
        if (op == 0) {
            meta::clear_range(buf, off, size);
        } else if (op == 2) {
            std::fill_n(buf.begin() + off, size, uint8_t(0xFF));
        } else if (op == 3) {
            const size_t have = i < diff.size() ? std::min(size, diff.size() - i) : 0;
            meta::put_bytes(buf, off, diff.data() + i, have);
            i += size;
        }
        off += size;
    }
}

void SFSVolume::apply_replay() {
    for (const auto& [blk, data] : replay_) write_raw(blk, data);
    blkdev_->flush();
    const uint32_t marker = rootobjectcontainer_ + 2;
    Buf raw(bs_, 0);
    put32(raw, 0, TROK_ID);
    put32(raw, 8, marker);
    seal(raw);
    write_raw(marker, raw);
    blkdev_->flush();
    replay_.clear();
    cache_.clear();
}

// ====================================================================== mount
void SFSVolume::open() {
    reset_state();
    total_ = 0;
    const uint32_t sector = blkdev_->sector_size();
    Buf head(sector);
    blkdev_->read(0, head);
    const uint32_t ident = be32(head, 0);
    if (ident != DOSTYPE_SFS0 && ident != DOSTYPE_SFS2)
        throw SFSError("no SFS root block (id " + hex(ident) + ")");
    v_ = variant_for(ident);
    if (be16(head, 12) != v_.version)
        throw SFSError("unsupported SFS structure version " + std::to_string(be16(head, 12)));
    const uint32_t total = be32(head, 48), bs = be32(head, 52);
    if (bs < 512 || bs > 65536 || (bs & (bs - 1)) || bs % sector)
        throw SFSError("invalid SFS block size " + std::to_string(bs));
    bs_ = bs;
    spb_ = bs / sector;
    if (total < 40 || uint64_t(total) * spb_ > blkdev_->num_blocks())
        throw SFSError("SFS volume of " + std::to_string(total) + " blocks does not fit the device");
    total_ = total;
    try {
        Buf root = read_raw(0);
        validate(root, 0, ident);
        datecreated_ = be32(root, 16);
        case_sensitive_ = (root[20] & ROOTBITS_CASESENSITIVE) != 0;
        firstbyte_ = be64(root, 32);
        lastbyte_ = be64(root, 40);
        bitmapbase_ = be32(root, 96);
        adminspacecontainer_ = be32(root, 100);
        rootobjectcontainer_ = be32(root, 104);
        extentbnoderoot_ = be32(root, 108);
        objectnoderoot_ = be32(root, 112);
        load_transaction();
        Block cont = get(rootobjectcontainer_, OBJC_ID);
        deletedblocks_ = be32(*cont, bs_ - ROOTINFO_SIZE);
        deletedfiles_ = be32(*cont, bs_ - ROOTINFO_SIZE + 4);
        freeblocks_ = be32(*cont, bs_ - ROOTINFO_SIZE + 8);
        label_ = root_entry().name;
    } catch (...) {
        total_ = 0;
        throw;
    }
    read_only_ = blkdev_->is_read_only();
}

SFSEntry SFSVolume::root_entry() {
    auto all = records(rootobjectcontainer_);
    if (all.empty()) throw SFSError("SFS root object is missing");
    return all.front().entry;
}

std::string SFSVolume::dos_type_str() const {
    return dos_type_to_str(dos_type_ >> 8 == 0x534653 && !total_ ? dos_type_ : v_.root_id);
}

VolumeInfo SFSVolume::get_info() const {
    VolumeInfo info;
    info.label = label_;
    info.filesystem = "SFS";
    info.dos_type = dos_type_str();
    info.block_size = bs_;
    info.total_blocks = total_;
    info.free_blocks = freeblocks_;
    info.free_bytes = uint64_t(freeblocks_) * bs_;
    info.used_blocks = total_ - std::min(total_, freeblocks_);
    info.root_block = 0;
    info.read_only = read_only_;
    return info;
}

// ===================================================================== format
void SFSVolume::format(const std::string& name, uint32_t dos_type) {
    if (blkdev_->is_read_only()) throw SFSError("SFS volume is read-only");
    const std::string label = name.substr(0, MAX_NAME);
    for (unsigned char c : label)
        if (c == ':' || c == '/' || c < 32 || (c >= 0x7F && c <= 0x9F))
            throw SFSError("invalid volume name");
    if (label.empty()) throw SFSError("invalid volume name");
    uint32_t dt = dos_type ? dos_type : (dos_type_ ? dos_type_ : DOSTYPE_SFS0);
    reset_state();
    total_ = 0;
    v_ = variant_for(dt);
    dos_type_ = dt;
    const uint32_t sector = blkdev_->sector_size();
    spb_ = format_spb_;
    if (uint64_t(sector) * spb_ > 65536 || (spb_ & (spb_ - 1))) throw SFSError("invalid SFS block size");
    bs_ = sector * spb_;
    const uint32_t bs = bs_;
    const uint64_t total64 = blkdev_->num_blocks() / spb_;
    const uint32_t R = reserved_start_, P = reserved_end_;
    const uint64_t bits_per = uint64_t(bs - 12) * 8;
    const uint64_t nb64 = (total64 + bits_per - 1) / bits_per;
    if (total64 < uint64_t(R) + ADMIN_AREA + nb64 + P + DATA_RESERVE)
        throw SFSError("partition too small for SFS");
    if (total64 > std::min<uint64_t>(1ULL << (32 - node_shift()), 0xFFFFFFFFULL))
        throw SFSError("partition too large for SFS");
    const uint32_t total = uint32_t(total64), nb = uint32_t(nb64);
    total_ = total;
    case_sensitive_ = false;
    const uint32_t stamp = uint32_t(now());
    const uint64_t start = blkdev_->start_byte();
    const uint64_t end = start + blkdev_->num_blocks() * sector;
    const uint16_t rec_hash = hash(".recycled");

    auto block = [&](uint32_t id, uint32_t own) {
        Buf raw(bs, 0);
        put32(raw, 0, id);
        put32(raw, 8, own);
        return raw;
    };
    auto put = [&](uint32_t blk, Buf& raw) {
        seal(raw);
        write_raw(blk, raw);
    };
    auto set_node_slot = [](Buf& raw, uint32_t off, uint32_t data, uint16_t h) {
        put32(raw, off, data);
        put32(raw, off + 4, 0);
        put16(raw, off + 8, h);
    };

    Buf admc = block(ADMC_ID, R);
    admc[20] = ADMIN_AREA;
    put32(admc, 24, R);
    put32(admc, 28, 0xFE000000);
    put(R, admc);

    Buf objc = block(OBJC_ID, R + 1);
    Buf rec = build_record(label, ROOTNODE, 0x0F, R + 2, R + 6, stamp, OTYPE_DIR, "");
    meta::put_bytes(objc, OBJC_FIRST, rec.data(), rec.size());
    put32(objc, bs - ROOTINFO_SIZE + 8, total - ADMIN_AREA - R - P - nb);
    put32(objc, bs - ROOTINFO_SIZE + 12, stamp);
    put(R + 1, objc);

    Buf htab = block(HTAB_ID, R + 2);
    put32(htab, 12, ROOTNODE);
    put32(htab, 16 + 4 * (rec_hash % ((bs - 16) / 4)), RECYCLEDNODE);
    put(R + 2, htab);

    Buf trok = block(TROK_ID, R + 3);
    put(R + 3, trok);

    Buf bndc = block(BNDC_ID, R + 4);
    put16(bndc, 12, 0);
    bndc[14] = 1;
    bndc[15] = uint8_t(v_.leaf_size);
    put(R + 4, bndc);

    Buf ndc = block(NODC_ID, R + 5);
    put32(ndc, 12, 1);
    put32(ndc, 16, 1);
    set_node_slot(ndc, 20, R + 1, 0);
    set_node_slot(ndc, 30, R + 6, rec_hash);
    for (uint32_t node = 3; node < 7; ++node) set_node_slot(ndc, 20 + (node - 1) * 10, RESERVED_NODE, 0);
    put(R + 5, ndc);

    Buf recy = block(OBJC_ID, R + 6);
    put32(recy, 12, ROOTNODE);
    rec = build_record(".recycled", RECYCLEDNODE, 0x0C, 0, 0, stamp,
                       OTYPE_DIR | OTYPE_QUICKDIR | OTYPE_UNDELETABLE | OTYPE_HIDDEN, "");
    meta::put_bytes(recy, OBJC_FIRST, rec.data(), rec.size());
    put(R + 6, recy);

    const uint64_t first_free = uint64_t(R) + ADMIN_AREA + nb, end_free = total - P;
    for (uint32_t i = 0; i < nb; ++i) {
        const uint64_t lo = i * bits_per;
        Buf bm = block(BTMP_ID, R + ADMIN_AREA + i);
        const uint64_t a = first_free > lo ? first_free - lo : 0;
        const uint64_t b = end_free > lo ? std::min(end_free - lo, bits_per) : 0;
        for (uint64_t bit = a; bit < b; ++bit) bm[12 + bit / 8] |= uint8_t(0x80 >> (bit % 8));
        put(R + ADMIN_AREA + i, bm);
    }

    for (uint32_t blk : {0u, total - 1}) {
        Buf root = block(v_.root_id, blk);
        put16(root, 12, v_.version);
        put32(root, 16, stamp);
        root[20] = ROOTBITS_RECYCLED;
        put64(root, 32, start);
        put64(root, 40, end);
        put32(root, 48, total);
        put32(root, 52, bs);
        put32(root, 96, R + ADMIN_AREA);
        put32(root, 100, R);
        put32(root, 104, R + 1);
        put32(root, 108, R + 4);
        put32(root, 112, R + 5);
        put(blk, root);
    }
    blkdev_->flush();
    open();
}

// ==================================================================== records
SFSVolume::Buf SFSVolume::build_record(const std::string& name, uint32_t node, uint32_t protect_disk,
                                       uint32_t data, uint64_t size_or_dirblock, uint32_t secs,
                                       uint8_t bits, const std::string& comment, uint16_t uid,
                                       uint16_t gid) const {
    Buf raw(v_.hdr, 0);
    put16(raw, 0, uid);
    put16(raw, 2, gid);
    put32(raw, 4, node);
    put32(raw, 8, protect_disk);
    put32(raw, 12, data);
    if (!(bits & OTYPE_DIR) && v_.v2) {
        put16(raw, 16, uint16_t(size_or_dirblock >> 32));
        put32(raw, 18, uint32_t(size_or_dirblock));
    } else {
        put32(raw, 16, uint32_t(size_or_dirblock));
    }
    put32(raw, v_.date_off, secs);
    raw[v_.bits_off] = bits;
    raw.insert(raw.end(), name.begin(), name.end());
    raw.push_back(0);
    raw.insert(raw.end(), comment.begin(), comment.end());
    raw.push_back(0);
    if (raw.size() & 1) raw.push_back(0);
    return raw;
}

std::vector<SFSVolume::Record> SFSVolume::records(uint32_t blk) {
    Block raw = get(blk, OBJC_ID);
    const Buf& b = *raw;
    std::vector<Record> out;
    size_t off = OBJC_FIRST;
    const size_t limit = bs_ - (v_.hdr + 1) - 2;
    while (off < limit && b[off + v_.hdr]) {
        Record r;
        SFSEntry& e = r.entry;
        e.objc_block = blk;
        e.objc_offset = uint32_t(off);
        e.uid = be16(b, off);
        e.gid = be16(b, off + 2);
        e.objectnode = be32(b, off + 4);
        e.protect = be32(b, off + 8) ^ 0x0F;
        const uint32_t a = be32(b, off + 12);
        e.bits = b[off + v_.bits_off];
        e.secs = be32(b, off + v_.date_off);
        if ((e.bits & OTYPE_DIR) && !(e.bits & OTYPE_LINK)) {
            e.hashtable = a;
            e.firstdirblock = be32(b, off + 16);
        } else {
            e.data = a;
            e.size = v_.v2 ? (uint64_t(be16(b, off + 16)) << 32) | be32(b, off + 18)
                           : be32(b, off + 16);
        }
        const auto name_at = b.begin() + off + v_.hdr;
        const auto end = std::find(name_at, b.end(), uint8_t(0));
        const auto end2 = end == b.end() ? b.end() : std::find(end + 1, b.end(), uint8_t(0));
        if (end2 == b.end())
            throw SFSError("unterminated object record in block " + std::to_string(blk));
        e.name.assign(name_at, end);
        e.comment.assign(end + 1, end2);
        size_t length = size_t(end2 - b.begin()) + 1 - off;
        length += length & 1;
        r.length = uint32_t(length);
        out.push_back(std::move(r));
        off += length;
    }
    return out;
}

std::vector<uint32_t> SFSVolume::containers(uint32_t first) {
    std::vector<uint32_t> out;
    std::unordered_set<uint32_t> seen;
    for (uint32_t blk = first; blk; blk = be32(*get(blk, OBJC_ID), 16)) {
        if (!seen.insert(blk).second)
            throw SFSError("cyclic SFS object container chain at " + std::to_string(blk));
        out.push_back(blk);
    }
    return out;
}

std::vector<SFSEntry> SFSVolume::dir_entries(const SFSEntry& dir) {
    std::vector<SFSEntry> out;
    for (uint32_t blk : containers(dir.firstdirblock))
        for (Record& r : records(blk)) out.push_back(std::move(r.entry));
    return out;
}

SFSEntry SFSVolume::entry_of(uint32_t node) {
    const uint32_t blk = get_node(node).data;
    for (Record& r : records(blk))
        if (r.entry.objectnode == node) return r.entry;
    throw SFSError("object " + std::to_string(node) + " is not in its container " +
                   std::to_string(blk));
}

// ====================================================================== paths
std::string SFSVolume::key(const std::string& name) const {
    if (case_sensitive_) return name;
    std::string out = name;
    for (char& c : out) c = char(upper_char(uint8_t(c), true));
    return out;
}

SFSVolume::Names& SFSVolume::dir_names(const SFSEntry& dir) {
    auto it = names_.find(dir.objectnode);
    if (it != names_.end()) return it->second;
    Names names;
    for (const SFSEntry& e : dir_entries(dir)) names[key(e.name)] = e.objectnode;
    return names_[dir.objectnode] = std::move(names);
}

std::optional<SFSEntry> SFSVolume::lookup(const SFSEntry& dir, const std::string& name) {
    Names& names = dir_names(dir);
    auto it = names.find(key(name));
    if (it == names.end()) return std::nullopt;
    return entry_of(it->second);
}

SFSEntry SFSVolume::resolve(const std::string& path) {
    if (!total_) throw SFSError("SFS volume is not open");
    SFSEntry cur = root_entry();
    for (const std::string& seg : meta::split_path(path)) {
        if (!cur.is_dir() || cur.is_link()) throw SFSError("'" + cur.name + "' is not a directory");
        auto next = lookup(cur, seg);
        if (!next) throw SFSError("path not found: " + path);
        cur = std::move(*next);
    }
    return cur;
}

std::vector<Entry> SFSVolume::list_dir(const std::string& path) {
    const SFSEntry dir = resolve(path);
    if (!dir.is_dir()) throw SFSError("not a directory");
    auto all = dir_entries(dir);
    std::stable_sort(all.begin(), all.end(), [](const SFSEntry& a, const SFSEntry& b) {
        return meta::ascii_lower(a.name) < meta::ascii_lower(b.name);
    });
    std::vector<Entry> out;
    out.reserve(all.size());
    for (const SFSEntry& e : all) {
        Entry gen;
        gen.name.assign(e.name.begin(), e.name.end());
        gen.comment.assign(e.comment.begin(), e.comment.end());
        gen.type = e.is_link() ? 3 : (e.is_dir() ? 2 : 1);
        gen.size = e.is_file() ? e.size : 0;
        gen.blk = e.objectnode;
        gen.protect = e.protect;
        gen.mtime_unix = meta::to_unix(e.secs);
        out.push_back(std::move(gen));
    }
    return out;
}

void SFSVolume::walk(const std::string& path,
                     std::function<void(const std::string&, const SFSEntry&)> callback) {
    SFSEntry start = resolve(path);
    if (!start.is_dir()) throw SFSError("not a directory");
    const auto parts = meta::split_path(path);
    std::vector<std::pair<std::string, SFSEntry>> stack{{meta::join_path(parts, parts.size()), start}};
    std::unordered_set<uint32_t> seen;
    while (!stack.empty()) {
        auto [prefix, dir] = std::move(stack.back());
        stack.pop_back();
        if (!seen.insert(dir.objectnode).second)
            throw SFSError("directory loop at object " + std::to_string(dir.objectnode));
        for (const SFSEntry& e : dir_entries(dir)) {
            callback(prefix, e);
            if (e.is_dir() && !e.is_link())
                stack.emplace_back(prefix.empty() ? e.name : prefix + "/" + e.name, e);
        }
    }
}

// =============================================================== object nodes
SFSVolume::NodePos SFSVolume::node_descend(uint32_t node) {
    const uint32_t shift = node_shift();
    const uint32_t leafcap = (bs_ - 20) / 10, idxcap = (bs_ - 20) / 4;
    NodePos pos{{}, objectnoderoot_, 0};
    for (int depth = 0; depth < 32; ++depth) {
        Block raw = get(pos.blk, NODC_ID);
        const uint32_t first = be32(*raw, 12), nodes = be32(*raw, 16);
        if (node < first || !nodes) break;
        if (nodes == 1) {
            if (node - first >= leafcap) break;
            pos.off = 20 + (node - first) * 10;
            return pos;
        }
        const uint32_t slot = (node - first) / nodes;
        if (slot >= idxcap) break;
        const uint32_t ptr = be32(*raw, 20 + slot * 4);
        if (!ptr) break;
        pos.path.push_back({pos.blk, slot});
        pos.blk = ptr >> shift;
    }
    throw SFSError("object node " + std::to_string(node) + " not present in the node tree");
}

SFSVolume::Node SFSVolume::get_node(uint32_t node) {
    const NodePos pos = node_descend(node);
    Block raw = get(pos.blk, NODC_ID);
    return {be32(*raw, pos.off), be32(*raw, pos.off + 4), be16(*raw, pos.off + 8)};
}

void SFSVolume::set_node(uint32_t node, const Node& value) {
    const NodePos pos = node_descend(node);
    Block raw = mod(pos.blk, NODC_ID);
    put32(*raw, pos.off, value.data);
    put32(*raw, pos.off + 4, value.next);
    put16(*raw, pos.off + 8, value.hash);
}

uint32_t SFSVolume::alloc_node(uint32_t data) {
    const uint32_t shift = node_shift();
    const uint32_t leafcap = (bs_ - 20) / 10, idxcap = (bs_ - 20) / 4;
    for (int attempt = 0; attempt < 8; ++attempt) {
        uint32_t blk = objectnoderoot_;
        std::vector<Step> path;
        Block raw;
        uint32_t first = 0;
        bool full_index = false;
        for (int depth = 0;; ++depth) {
            if (depth > 32) throw SFSError("object node tree too deep");
            raw = get(blk, NODC_ID);
            first = be32(*raw, 12);
            const uint32_t nodes = be32(*raw, 16);
            if (nodes == 1) break;
            if (!nodes) throw SFSError("object node index covers nothing");
            uint32_t slot = idxcap, ptr = 0;
            for (uint32_t i = 0; i < idxcap; ++i) {
                const uint32_t p = be32(*raw, 20 + i * 4);
                if (p && !(p & 1)) {
                    slot = i;
                    ptr = p;
                    break;
                }
            }
            if (slot == idxcap) {
                for (uint32_t i = 0; i < idxcap; ++i)
                    if (!be32(*raw, 20 + i * 4)) {
                        slot = i;
                        break;
                    }
                if (slot == idxcap) {
                    full_index = true;
                    break;
                }
                const uint32_t child = alloc_admin();
                Block c = fresh(child, NODC_ID);
                put32(*c, 12, first + slot * nodes);
                put32(*c, 16, nodes == leafcap ? 1 : nodes / idxcap);
                ptr = child << shift;
                put32(*mod(blk, NODC_ID), 20 + slot * 4, ptr);
            }
            path.push_back({blk, slot});
            blk = ptr >> shift;
        }
        if (!full_index) {
            uint32_t chosen = leafcap, free_count = 0;
            for (uint32_t i = 0; i < leafcap; ++i)
                if (!be32(*raw, 20 + i * 10)) {
                    if (chosen == leafcap) chosen = i;
                    ++free_count;
                }
            if (chosen != leafcap) {
                Block leaf = mod(blk, NODC_ID);
                put32(*leaf, 20 + chosen * 10, data);
                put32(*leaf, 24 + chosen * 10, 0);
                put16(*leaf, 28 + chosen * 10, 0);
                if (free_count == 1) mark_node_full(path);
                return first + chosen;
            }
            mark_node_full(path);
            if (!path.empty()) continue;
        }
        add_node_level();
    }
    throw SFSError("object node tree is full");
}

void SFSVolume::mark_node_full(const std::vector<Step>& path) {
    const uint32_t idxcap = (bs_ - 20) / 4;
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
        Block raw = mod(it->blk, NODC_ID);
        put32(*raw, 20 + it->index * 4, be32(*raw, 20 + it->index * 4) | 1);
        for (uint32_t i = 0; i < idxcap; ++i)
            if (!(be32(*raw, 20 + i * 4) & 1)) return;
    }
}

void SFSVolume::add_node_level() {
    const uint32_t leafcap = (bs_ - 20) / 10, idxcap = (bs_ - 20) / 4;
    const Buf old = *get(objectnoderoot_, NODC_ID);
    const uint32_t copy = alloc_admin();
    Block raw = fresh(copy, NODC_ID);
    std::copy(old.begin() + 12, old.end(), raw->begin() + 12);
    const uint32_t first = be32(old, 12), nodes = be32(old, 16);
    raw = mod(objectnoderoot_, NODC_ID);
    meta::clear_range(*raw, 12, bs_ - 12);
    put32(*raw, 12, first);
    put32(*raw, 16, nodes == 1 ? leafcap : nodes * idxcap);
    put32(*raw, 20, (copy << node_shift()) | 1);
}

void SFSVolume::free_node(uint32_t node) {
    const NodePos pos = node_descend(node);
    Block raw = mod(pos.blk, NODC_ID);
    put32(*raw, pos.off, 0);
    const uint32_t leafcap = (bs_ - 20) / 10;
    uint32_t free_count = 0;
    for (uint32_t i = 0; i < leafcap; ++i)
        if (!be32(*raw, 20 + i * 10)) ++free_count;
    if (free_count == 1) {
        for (auto it = pos.path.rbegin(); it != pos.path.rend(); ++it) {
            Block iraw = mod(it->blk, NODC_ID);
            const uint32_t ptr = be32(*iraw, 20 + it->index * 4);
            if (!(ptr & 1)) break;
            put32(*iraw, 20 + it->index * 4, ptr & ~1u);
        }
    }
    if (free_count == leafcap) {
        uint32_t child = pos.blk;
        for (auto it = pos.path.rbegin(); it != pos.path.rend(); ++it) {
            free_admin(child);
            Block iraw = mod(it->blk, NODC_ID);
            put32(*iraw, 20 + it->index * 4, 0);
            if (std::any_of(iraw->begin() + 20, iraw->end(), [](uint8_t c) { return c != 0; })) break;
            child = it->blk;
            if (child == objectnoderoot_) break;
        }
    }
}

// =============================================================== bitmap/admin
uint32_t SFSVolume::bitmap_count() const {
    const uint64_t bits_per = uint64_t(bs_ - 12) * 8;
    return uint32_t((total_ + bits_per - 1) / bits_per);
}

// Visit maximal runs of free blocks starting with the bitmap block that holds
// `start`, wrapping around once; stops when `visit` returns false.  A run is
// handed over as soon as it holds `enough` blocks (read at every step: the
// visitor may lower it), and `visit` must then stop: the callers take the first
// `enough` blocks of a run, so they choose exactly what a full scan would.
// Without this a nearly empty volume rescans its whole free tail per file.
void SFSVolume::free_runs(uint32_t start, const uint64_t& enough,
                          const std::function<bool(uint32_t, uint32_t)>& visit) {
    const uint32_t bits_per = (bs_ - 12) * 8;
    const uint32_t nb = bitmap_count();
    const uint32_t first = std::min(start / bits_per, nb - 1);
    uint64_t run_start = 0, run_len = 0;
    auto emit = [&]() {
        const bool more = visit(uint32_t(run_start), uint32_t(run_len));
        run_len = 0;
        return more;
    };
    for (uint32_t n = 0; n < nb; ++n) {
        const uint32_t i = (first + n) % nb;
        Block raw = get(bitmapbase_ + i, BTMP_ID);
        const uint64_t base = uint64_t(i) * bits_per;
        if (run_len && run_start + run_len != base && !emit()) return;
        uint32_t bit = 0;
        bool any = false;
        while (bit < bits_per) {
            if (run_len >= enough) {
                if (emit()) throw SFSError("free_runs: the visitor went on past enough blocks");
                return;
            }
            const size_t byte = 12 + bit / 8;
            if (!(bit % 8) && (*raw)[byte] == 0) {
                bit += 8;
                continue;
            }
            if (!((*raw)[byte] & (0x80 >> (bit % 8)))) {
                ++bit;
                continue;
            }
            const uint64_t a = base + bit;
            if (run_len && run_start + run_len == a) {
                if (!(bit % 8) && (*raw)[byte] == 0xFF && bit + 8 <= bits_per) {   // 8 free at once
                    run_len += 8;
                    bit += 8;
                    any = true;
                    continue;
                }
                ++run_len;
            } else {
                if (run_len && !emit()) return;
                run_start = a;
                run_len = 1;
            }
            any = true;
            ++bit;
        }
        if (!any && run_len && !emit()) return;
    }
    if (run_len) emit();
}

void SFSVolume::mark(uint32_t start, uint32_t count, bool free) {
    const uint32_t bits_per = (bs_ - 12) * 8;
    if (uint64_t(start) + count > total_)
        throw SFSError("block range " + std::to_string(start) + "+" + std::to_string(count) +
                       " outside the volume");
    uint32_t pos = start, left = count;
    while (left) {
        const uint32_t i = pos / bits_per, off = pos % bits_per;
        const uint32_t n = std::min(left, bits_per - off);
        Block raw = mod(bitmapbase_ + i, BTMP_ID);
        for (uint32_t bit = off; bit < off + n; ++bit) {
            uint8_t& byte = (*raw)[12 + bit / 8];
            const uint8_t mask = uint8_t(0x80 >> (bit % 8));
            if (((byte & mask) != 0) == free)
                throw SFSError("block " + std::to_string(i * bits_per + bit) +
                               (free ? " freed twice" : " allocated twice"));
            byte ^= mask;
        }
        pos += n;
        left -= n;
    }
    freeblocks_ = free ? freeblocks_ + count : freeblocks_ - count;
}

std::vector<SFSVolume::Run> SFSVolume::alloc_data(uint64_t count) {
    if (count + DATA_RESERVE > freeblocks_)
        throw SFSError("disk full: need " + std::to_string(count) + " blocks, " +
                       std::to_string(freeblocks_) + " free");
    std::vector<Run> runs;
    uint64_t left = count;
    free_runs(rover_, left, [&](uint32_t start, uint32_t length) {
        const uint32_t n = uint32_t(std::min<uint64_t>(length, left));
        runs.push_back({start, n});
        left -= n;
        return left != 0;
    });
    if (left || runs.empty()) throw SFSError("disk full: bitmap holds fewer free blocks than counted");
    for (const Run& r : runs) mark(r.start, r.count, false);
    rover_ = runs.back().start + runs.back().count;
    return runs;
}

std::vector<uint32_t> SFSVolume::admin_containers() {
    std::vector<uint32_t> out;
    std::unordered_set<uint32_t> seen;
    for (uint32_t blk = adminspacecontainer_; blk; blk = be32(*get(blk, ADMC_ID), 12)) {
        if (!seen.insert(blk).second) throw SFSError("cyclic admin space chain");
        out.push_back(blk);
    }
    return out;
}

uint32_t SFSVolume::alloc_admin() {
    const uint32_t entries = (bs_ - 24) / 8;
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint32_t last = 0, empty_blk = 0, empty_index = 0;
        for (uint32_t cblk : admin_containers()) {
            Block raw = get(cblk, ADMC_ID);
            for (uint32_t i = 0; i < entries; ++i) {
                const uint32_t space = be32(*raw, 24 + i * 8), bits = be32(*raw, 28 + i * 8);
                if (!space) {
                    if (!empty_blk) {
                        empty_blk = cblk;
                        empty_index = i;
                    }
                } else if (bits != 0xFFFFFFFF) {
                    uint32_t bit = 0;
                    while (bits & (0x80000000u >> bit)) ++bit;
                    put32(*mod(cblk, ADMC_ID), 28 + i * 8, bits | (0x80000000u >> bit));
                    return space + bit;
                }
            }
            last = cblk;
        }
        if (!last) throw SFSError("no admin space container");
        uint32_t area = 0;
        bool found = false;
        const uint64_t area_blocks = ADMIN_AREA;
        free_runs(0, area_blocks, [&](uint32_t start, uint32_t length) {
            if (length < ADMIN_AREA) return true;
            area = start;
            found = true;
            return false;
        });
        if (!found || freeblocks_ < ADMIN_AREA) throw SFSError("disk full: no room for a new admin area");
        mark(area, ADMIN_AREA, false);
        if (empty_blk) {
            Block raw = mod(empty_blk, ADMC_ID);
            put32(*raw, 24 + empty_index * 8, area);
            put32(*raw, 28 + empty_index * 8, 0);
        } else {
            put32(*mod(last, ADMC_ID), 12, area);
            Block raw = fresh(area, ADMC_ID);
            put32(*raw, 16, last);
            (*raw)[20] = ADMIN_AREA;
            put32(*raw, 24, area);
            put32(*raw, 28, 0x80000000u);
        }
    }
    throw SFSError("cannot allocate an admin block");
}

void SFSVolume::free_admin(uint32_t blk) {
    const uint32_t entries = (bs_ - 24) / 8;
    for (uint32_t cblk : admin_containers()) {
        Block raw = get(cblk, ADMC_ID);
        for (uint32_t i = 0; i < entries; ++i) {
            const uint32_t space = be32(*raw, 24 + i * 8), bits = be32(*raw, 28 + i * 8);
            if (space && space <= blk && blk - space < ADMIN_AREA) {
                put32(*mod(cblk, ADMC_ID), 28 + i * 8, bits & ~(0x80000000u >> (blk - space)));
                return;
            }
        }
    }
    throw SFSError("block " + std::to_string(blk) + " is not in any admin area");
}

// =============================================================== extent tree
SFSVolume::BHead SFSVolume::bhead(uint32_t blk) {
    Block raw = get(blk, BNDC_ID);
    const uint32_t count = be16(*raw, 12);
    const bool leaf = (*raw)[14] != 0;
    const uint32_t size = (*raw)[15];
    if (size != (leaf ? v_.leaf_size : 8) || 16 + uint64_t(count) * size > bs_)
        throw SFSError("bad extent tree node " + std::to_string(blk));
    return {raw, count, leaf, size};
}

uint32_t SFSVolume::bpick(const Buf& raw, uint32_t count, uint32_t size, uint32_t key) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (be32(raw, 16 + size_t(mid) * size) <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo ? lo - 1 : 0;
}

SFSVolume::BPos SFSVolume::bdescend(uint32_t key) {
    BPos pos{{}, extentbnoderoot_, -1};
    for (int depth = 0; depth < 32; ++depth) {
        const BHead h = bhead(pos.blk);
        if (h.leaf) {
            if (h.count) {
                const uint32_t i = bpick(*h.raw, h.count, h.size, key);
                if (be32(*h.raw, 16 + size_t(i) * h.size) == key) pos.index = int(i);
            }
            return pos;
        }
        if (!h.count) throw SFSError("empty extent index node " + std::to_string(pos.blk));
        const uint32_t i = bpick(*h.raw, h.count, h.size, key);
        pos.path.push_back({pos.blk, i});
        pos.blk = be32(*h.raw, 16 + size_t(i) * h.size + 4);
    }
    throw SFSError("extent tree too deep");
}

SFSVolume::Extent SFSVolume::extent(uint32_t key) {
    const BPos pos = bdescend(key);
    if (pos.index < 0) throw SFSError("SFS extent for block " + std::to_string(key) + " not found");
    const BHead h = bhead(pos.blk);
    const size_t off = 16 + size_t(pos.index) * h.size;
    return {be32(*h.raw, off + 4), be32(*h.raw, off + 8),
            v_.v2 ? be32(*h.raw, off + 12) : be16(*h.raw, off + 12)};
}

void SFSVolume::extent_insert(uint32_t key, uint32_t next, uint32_t prev, uint32_t blocks) {
    Buf entry(v_.leaf_size, 0);
    put32(entry, 0, key);
    put32(entry, 4, next);
    put32(entry, 8, prev);
    if (v_.v2) put32(entry, 12, blocks);
    else put16(entry, 12, uint16_t(blocks));
    for (int attempt = 0; attempt < 64; ++attempt) {
        const BPos pos = bdescend(key);
        if (pos.index >= 0) throw SFSError("extent " + std::to_string(key) + " already exists");
        const BHead h = bhead(pos.blk);
        if (h.count < (bs_ - 16) / h.size) {
            bput(pos.blk, key, entry);
            return;
        }
        bsplit(pos.path, pos.blk);
    }
    throw SFSError("extent tree split failed");
}

void SFSVolume::bput(uint32_t blk, uint32_t key, const Buf& entry) {
    Block raw = mod(blk, BNDC_ID);
    const uint32_t count = be16(*raw, 12), size = (*raw)[15];
    if (size != entry.size() || 16 + uint64_t(count + 1) * size > bs_)
        throw SFSError("extent tree node " + std::to_string(blk) + " cannot take an entry");
    uint32_t pos = 0;
    while (pos < count && be32(*raw, 16 + size_t(pos) * size) < key) ++pos;
    const size_t a = 16 + size_t(pos) * size, end = 16 + size_t(count) * size;
    std::memmove(raw->data() + a + size, raw->data() + a, end - a);
    meta::put_bytes(*raw, a, entry.data(), size);
    put16(*raw, 12, uint16_t(count + 1));
}

void SFSVolume::bsplit(std::vector<Step> path, uint32_t blk) {
    if (path.size() > 32) throw SFSError("extent tree too deep");
    if (path.empty()) {  // the root keeps its block
        const uint32_t child = alloc_admin();
        Block c = fresh(child, BNDC_ID);
        {
            Block old = get(blk, BNDC_ID);
            std::copy(old->begin() + 12, old->end(), c->begin() + 12);
        }
        Block r = mod(blk, BNDC_ID);
        meta::clear_range(*r, 12, bs_ - 12);
        put16(*r, 12, 1);
        (*r)[14] = 0;
        (*r)[15] = 8;
        put32(*r, 16, 0);
        put32(*r, 20, child);
        path = {{blk, 0}};
        blk = child;
    }
    const uint32_t parent = path.back().blk;
    const BHead ph = bhead(parent);
    if (ph.count >= (bs_ - 16) / ph.size) {
        path.pop_back();
        bsplit(path, parent);
        return;
    }
    const BHead h = bhead(blk);
    const uint32_t keep = (bs_ - 16) / h.size / 2;
    if (h.count <= keep) throw SFSError("splitting an extent node that is not full");
    const uint32_t added = alloc_admin();
    Block n = fresh(added, BNDC_ID);
    Block raw = mod(blk, BNDC_ID);
    const size_t from = 16 + size_t(keep) * h.size, len = size_t(h.count - keep) * h.size;
    put16(*n, 12, uint16_t(h.count - keep));
    (*n)[14] = h.leaf ? 1 : 0;
    (*n)[15] = uint8_t(h.size);
    meta::put_bytes(*n, 16, raw->data() + from, len);
    meta::clear_range(*raw, from, len);
    put16(*raw, 12, uint16_t(keep));
    const uint32_t key = be32(*n, 16);
    Buf link(8, 0);
    put32(link, 0, key);
    put32(link, 4, added);
    bput(parent, key, link);
}

void SFSVolume::bremove(uint32_t blk, uint32_t index) {
    Block raw = mod(blk, BNDC_ID);
    const uint32_t count = be16(*raw, 12), size = (*raw)[15];
    if (index >= count || 16 + uint64_t(count) * size > bs_)
        throw SFSError("no entry to remove in extent node " + std::to_string(blk));
    const size_t a = 16 + size_t(index) * size, end = 16 + size_t(count) * size;
    std::memmove(raw->data() + a, raw->data() + a + size, end - a - size);
    meta::clear_range(*raw, end - size, size);
    put16(*raw, 12, uint16_t(count - 1));
}

void SFSVolume::extent_delete(uint32_t key) {
    const BPos pos = bdescend(key);
    if (pos.index < 0) throw SFSError("SFS extent for block " + std::to_string(key) + " not found");
    bremove(pos.blk, uint32_t(pos.index));
    brebalance(pos.path, pos.blk);
}

void SFSVolume::brebalance(std::vector<Step> path, uint32_t blk) {
    BHead h = bhead(blk);
    const uint32_t maximum = (bs_ - 16) / h.size;
    if (path.empty()) {
        for (int depth = 0; !h.leaf && h.count == 1; ++depth) {  // shrink the tree
            if (depth > 32) throw SFSError("extent tree too deep");
            const uint32_t child = be32(*h.raw, 20);
            const Buf content = *get(child, BNDC_ID);
            Block raw = mod(blk, BNDC_ID);
            std::copy(content.begin() + 12, content.end(), raw->begin() + 12);
            free_admin(child);
            h = bhead(blk);
        }
        return;
    }
    if (h.count >= (maximum + 1) / 2) return;
    const uint32_t parent = path.back().blk, i = path.back().index;
    const BHead ph = bhead(parent);
    if (ph.count < 2 || ph.size != 8) return;
    const uint32_t j = i + 1 < ph.count ? i + 1 : i - 1;
    const uint32_t li = std::min(i, j), ri = std::max(i, j);
    const uint32_t left = be32(*ph.raw, 20 + size_t(li) * 8), right = be32(*ph.raw, 20 + size_t(ri) * 8);
    const BHead lh = bhead(left), rh = bhead(right);
    if (lh.size != h.size || rh.size != h.size || left == right)
        throw SFSError("inconsistent extent tree siblings under " + std::to_string(parent));
    Buf items(lh.raw->begin() + 16, lh.raw->begin() + 16 + size_t(lh.count) * h.size);
    items.insert(items.end(), rh.raw->begin() + 16, rh.raw->begin() + 16 + size_t(rh.count) * h.size);
    const uint32_t total = lh.count + rh.count;
    Block lraw = mod(left, BNDC_ID);
    meta::clear_range(*lraw, 16, bs_ - 16);
    if (total > maximum) {
        const uint32_t mine = total / 2;
        const uint32_t nleft = blk == left ? mine : total - mine;
        meta::put_bytes(*lraw, 16, items.data(), size_t(nleft) * h.size);
        put16(*lraw, 12, uint16_t(nleft));
        Block rraw = mod(right, BNDC_ID);
        meta::clear_range(*rraw, 16, bs_ - 16);
        meta::put_bytes(*rraw, 16, items.data() + size_t(nleft) * h.size,
                        items.size() - size_t(nleft) * h.size);
        put16(*rraw, 12, uint16_t(total - nleft));
        put32(*mod(parent, BNDC_ID), 16 + size_t(ri) * 8, be32(items, size_t(nleft) * h.size));
    } else {
        meta::put_bytes(*lraw, 16, items.data(), items.size());
        put16(*lraw, 12, uint16_t(total));
        free_admin(right);
        bremove(parent, ri);
        path.pop_back();
        brebalance(path, parent);
    }
}

// ================================================================= file data
std::vector<SFSVolume::Run> SFSVolume::chain(const SFSEntry& entry) {
    std::vector<Run> out;
    std::unordered_set<uint32_t> seen;
    for (uint32_t key = entry.data; key;) {
        if (!seen.insert(key).second) throw SFSError("cyclic SFS extent chain");
        const Extent x = extent(key);
        if (!x.blocks || uint64_t(key) + x.blocks > total_)
            throw SFSError(entry.name + ": extent " + std::to_string(key) + "+" +
                           std::to_string(x.blocks) + " out of range");
        out.push_back({key, x.blocks});
        key = x.next;
    }
    return out;
}

SFSEntry SFSVolume::file_entry(const std::string& path) {
    SFSEntry e = resolve(path);
    if (e.is_link()) throw SFSError("link: open the link target instead");
    if (!e.is_file()) throw SFSError("not a file: " + e.name);
    return e;
}

void SFSVolume::read_data(const SFSEntry& entry,
                          const std::function<void(std::span<const uint8_t>)>& callback) {
    uint64_t remaining = entry.size;
    const uint32_t step = std::max<uint32_t>(1, (1u << 20) / bs_);
    for (const Run& r : chain(entry)) {
        uint32_t done = 0;
        while (done < r.count && remaining) {
            const uint64_t want = (remaining + bs_ - 1) / bs_;
            const uint32_t n = uint32_t(std::min<uint64_t>({r.count - done, step, want}));
            const Buf data = read_raw(r.start + done, n);
            const size_t len = size_t(std::min<uint64_t>(data.size(), remaining));
            callback(std::span<const uint8_t>(data.data(), len));
            remaining -= len;
            done += n;
        }
        if (!remaining) break;
    }
    if (remaining)
        throw SFSError("truncated SFS file " + entry.name + " (" + std::to_string(remaining) +
                       " bytes missing)");
}

void SFSVolume::read_file(const std::string& path,
                          std::function<void(std::span<const uint8_t>)> callback) {
    read_data(file_entry(path), callback);
}

std::string SFSVolume::read_softlink(const std::string& path) {
    const SFSEntry e = resolve(path);
    if (!e.is_link() || e.is_hardlink()) throw SFSError("not a soft link: " + path);
    Block raw = get(e.data, SLNK_ID);
    const auto end = std::find(raw->begin() + 24, raw->end(), uint8_t(0));
    return std::string(raw->begin() + 24, end);
}

// ========================================================= directory updates
uint16_t SFSVolume::hash(const std::string& name) const {
    const std::string part = name.substr(0, name.find('/'));
    uint16_t h = uint16_t(part.size());
    for (unsigned char c : part) {
        const uint8_t u = case_sensitive_ ? c : upper_char(c, true);
        h = uint16_t(h * 13 + u);
    }
    return h;
}

void SFSVolume::hash_insert(const SFSEntry& dir, uint32_t node, const std::string& name) {
    const uint16_t h = hash(name);
    Node value = get_node(node);
    value.hash = h;
    if (dir.hashtable) {
        const size_t off = 16 + 4 * (h % ((bs_ - 16) / 4));
        value.next = be32(*get(dir.hashtable, HTAB_ID), off);
        set_node(node, value);
        put32(*mod(dir.hashtable, HTAB_ID), off, node);
    } else {
        set_node(node, value);
    }
}

void SFSVolume::hash_remove(const SFSEntry& dir, const SFSEntry& entry) {
    if (!dir.hashtable) return;
    const size_t off = 16 + 4 * (hash(entry.name) % ((bs_ - 16) / 4));
    uint32_t node = be32(*get(dir.hashtable, HTAB_ID), off), prev = 0;
    std::unordered_set<uint32_t> seen;
    while (node && node != entry.objectnode) {
        if (!seen.insert(node).second) throw SFSError("cyclic hash chain");
        prev = node;
        node = get_node(node).next;
    }
    if (!node) return;
    const uint32_t next = get_node(node).next;
    if (prev) {
        Node value = get_node(prev);
        value.next = next;
        set_node(prev, value);
    } else {
        put32(*mod(dir.hashtable, HTAB_ID), off, next);
    }
}

void SFSVolume::set_firstdirblock(uint32_t node, uint32_t value) {
    const SFSEntry e = entry_of(node);
    put32(*mod(e.objc_block, OBJC_ID), e.objc_offset + 16, value);
}

void SFSVolume::touch(uint32_t node) {
    const SFSEntry e = entry_of(node);
    Block raw = mod(e.objc_block, OBJC_ID);
    put32(*raw, e.objc_offset + v_.date_off, uint32_t(now()));
    if (node != ROOTNODE) put32(*raw, e.objc_offset + 8, be32(*raw, e.objc_offset + 8) & ~0x10u);
}

uint32_t SFSVolume::container_end(uint32_t blk) {
    uint32_t end = OBJC_FIRST;
    for (const Record& r : records(blk)) end = r.entry.objc_offset + r.length;
    return end;
}

uint32_t SFSVolume::add_record(uint32_t dirnode, const std::string& name, const std::string& comment,
                               const Buf& record) {
    const SFSEntry d = entry_of(dirnode);
    const uint64_t need = name.size() + comment.size() + v_.hdr + 1 + 2;
    const bool quick = (d.bits & OTYPE_QUICKDIR) != 0;
    uint32_t blk = 0;
    for (uint32_t cblk : containers(d.firstdirblock)) {
        const uint32_t end = container_end(cblk);
        if (end <= bs_ && need <= bs_ - end) {
            blk = cblk;
            break;
        }
        if (quick) break;
    }
    if (!blk) {
        if (need > bs_ - OBJC_FIRST)
            throw SFSError("name and comment do not fit a " + std::to_string(bs_) + " byte block");
        blk = alloc_admin();
        Block raw = fresh(blk, OBJC_ID);
        put32(*raw, 12, dirnode);
        put32(*raw, 16, d.firstdirblock);
        if (d.firstdirblock) put32(*mod(d.firstdirblock, OBJC_ID), 20, blk);
        set_firstdirblock(dirnode, blk);
    }
    const uint32_t end = container_end(blk);
    Block raw = mod(blk, OBJC_ID);
    meta::put_bytes(*raw, end, record.data(), record.size());
    return blk;
}

void SFSVolume::remove_record(uint32_t dirnode, const SFSEntry& entry) {
    if (dirnode == RECYCLEDNODE) {
        if (deletedfiles_) --deletedfiles_;
        const uint64_t blocks = (entry.size + bs_ - 1) / bs_;
        deletedblocks_ = blocks < deletedblocks_ ? deletedblocks_ - uint32_t(blocks) : 0;
    }
    const SFSEntry e = entry_of(entry.objectnode);
    const uint32_t blk = e.objc_block, off = e.objc_offset;
    const auto all = records(blk);
    if (all.size() == 1) {  // drop the empty container
        Block raw = get(blk, OBJC_ID);
        const uint32_t next = be32(*raw, 16), prev = be32(*raw, 20);
        if (next) put32(*mod(next, OBJC_ID), 20, prev);
        if (prev) put32(*mod(prev, OBJC_ID), 16, next);
        else set_firstdirblock(dirnode, next);
        free_admin(blk);
        return;
    }
    uint32_t length = 0;
    for (const Record& r : all)
        if (r.entry.objc_offset == off) length = r.length;
    const uint32_t end = all.back().entry.objc_offset + all.back().length;
    if (!length || end > bs_ || off + length > end) throw SFSError("damaged object container");
    Block raw = mod(blk, OBJC_ID);
    std::memmove(raw->data() + off, raw->data() + off + length, end - off - length);
    meta::clear_range(*raw, end - length, length);
}

void SFSVolume::check_name(const std::string& name) {
    if (name.empty() || name.size() > MAX_NAME)
        throw SFSError("invalid SFS name length (1..107)");
    for (unsigned char c : name)
        if (c == '/' || c == ':' || c < 32) throw SFSError("invalid characters in name");
}

std::pair<SFSEntry, std::string> SFSVolume::split_parent(const std::string& path) {
    auto parts = meta::split_path(path);
    if (parts.empty()) throw SFSError("empty path");
    SFSEntry parent = resolve(meta::join_path(parts, parts.size() - 1));
    if (!parent.is_dir() || parent.is_link()) throw SFSError("parent is not a directory");
    return {std::move(parent), parts.back()};
}

uint32_t SFSVolume::create(const SFSEntry& parent, const std::string& name, uint8_t bits,
                           uint32_t protect, const std::string& comment_in, uint32_t secs,
                           uint32_t data, uint64_t size) {
    if (parent.objectnode == RECYCLEDNODE) throw SFSError("cannot create objects inside .recycled");
    check_name(name);
    const std::string comment = comment_in.substr(0, MAX_COMMENT);
    dir_names(parent);
    touch(parent.objectnode);
    const uint32_t node = alloc_node(RESERVED_NODE);
    names_.erase(node);
    if (bits & OTYPE_DIR) {
        const uint32_t table = alloc_admin();
        put32(*fresh(table, HTAB_ID), 12, node);
        data = table;
    }
    const Buf record = build_record(name, node, protect ^ 0x0F, data, (bits & OTYPE_DIR) ? 0 : size,
                                    secs, bits, comment);
    const uint32_t blk = add_record(parent.objectnode, name, comment, record);
    Node value = get_node(node);
    value.data = blk;
    set_node(node, value);
    hash_insert(parent, node, name);
    dir_names(parent)[key(name)] = node;
    return node;
}

// ================================================================ public API
void SFSVolume::write_file(const std::string& path, std::span<const uint8_t> data,
                           const WriteParams& params) {
    require_writable();
    const uint64_t size = data.size();
    if (size > v_.max_file) throw SFSError("file is too large for this SFS variant");
    operation([&] {
        auto [parent, name] = split_parent(path);
        auto old = lookup(parent, name);
        if (old) {
            if (!old->is_file()) throw SFSError("exists and is not a file: " + path);
            remove_object(parent, *old, false, 0);
            parent = entry_of(parent.objectnode);
        }
        std::vector<Run> runs;
        const uint64_t blocks = (size + bs_ - 1) / bs_;
        if (blocks) {
            for (Run r : alloc_data(blocks)) {
                while (r.count) {
                    const uint32_t part = uint32_t(std::min<uint64_t>(r.count, v_.max_extent));
                    runs.push_back({r.start, part});
                    r.start += part;
                    r.count -= part;
                }
            }
        }
        const uint32_t node = create(parent, name, 0, params.protect, params.comment,
                                     uint32_t(params.mtime ? meta::from_unix(params.mtime) : now()),
                                     runs.empty() ? 0 : runs[0].start, size);
        for (size_t i = 0; i < runs.size(); ++i)
            extent_insert(runs[i].start, i + 1 < runs.size() ? runs[i + 1].start : 0,
                          i ? runs[i - 1].start : 0x80000000u | node, runs[i].count);
        size_t written = 0;
        for (const Run& r : runs) {
            const size_t want = std::min<uint64_t>(uint64_t(r.count) * bs_, size - written);
            const size_t full = want - want % bs_;
            if (full) write_raw(r.start, data.subspan(written, full));
            if (want > full) {
                Buf last(bs_, 0);
                meta::put_bytes(last, 0, data.data() + written + full, want - full);
                write_raw(r.start + uint32_t(full / bs_), last);
            }
            written += want;
        }
    });
}

void SFSVolume::mkdir(const std::string& path) { mkdir_with(path, {}); }

void SFSVolume::mkdir_with(const std::string& path, const WriteParams& params) {
    operation([&] {
        auto [parent, name] = split_parent(path);
        if (lookup(parent, name)) throw SFSError("already exists: " + path);
        create(parent, name, OTYPE_DIR, params.protect, params.comment,
               uint32_t(params.mtime ? meta::from_unix(params.mtime) : now()));
    });
}

bool SFSVolume::set_date(const std::string& path, int64_t mtime_unix) {
    operation([&] {
        const SFSEntry e = resolve(path);
        put32(*mod(e.objc_block, OBJC_ID), e.objc_offset + v_.date_off,
              uint32_t(meta::from_unix(mtime_unix)));
    });
    return true;
}

void SFSVolume::makedirs(const std::string& path) {
    const auto parts = meta::split_path(path);
    for (size_t i = 0; i < parts.size(); ++i) {
        const SFSEntry parent = resolve(meta::join_path(parts, i));
        const auto e = lookup(parent, parts[i]);
        if (!e) mkdir(meta::join_path(parts, i + 1));
        else if (!e->is_dir()) throw SFSError("'" + meta::join_path(parts, i + 1) + "' exists and is not a directory");
    }
}

void SFSVolume::make_softlink(const std::string& path, const std::string& target) {
    require_writable();
    if (target.empty() || target.size() > bs_ - 25 || target.find('\0') != std::string::npos)
        throw SFSError("invalid link target");
    operation([&] {
        auto [parent, name] = split_parent(path);
        if (lookup(parent, name)) throw SFSError("already exists: " + path);
        const uint32_t blk = alloc_admin();
        const uint32_t node = create(parent, name, OTYPE_LINK, 0, "", uint32_t(now()), blk);
        Block raw = fresh(blk, SLNK_ID);
        put32(*raw, 12, node);
        meta::put_bytes(*raw, 24, target.data(), target.size());
    });
}

SFSEntry SFSVolume::parent_of(const SFSEntry& entry) {
    const SFSEntry e = entry_of(entry.objectnode);
    const uint32_t node = be32(*get(e.objc_block, OBJC_ID), 12);
    return entry_of(node ? node : ROOTNODE);
}

void SFSVolume::delete_path(const std::string& path, bool recursive) {
    operation([&] {
        auto [parent, name] = split_parent(path);
        const auto entry = lookup(parent, name);
        if (!entry) throw SFSError("path not found: " + path);
        remove_object(parent, *entry, recursive, 0);
    });
}

void SFSVolume::remove_object(const SFSEntry& parent, SFSEntry entry, bool recursive, int depth) {
    if ((entry.bits & OTYPE_UNDELETABLE) || entry.objectnode == RECYCLEDNODE ||
        entry.objectnode == ROOTNODE)
        throw SFSError("'" + entry.name + "' cannot be deleted");
    if (entry.is_dir() && !entry.is_link()) {
        if (depth > MAX_DEPTH) throw SFSError("directory tree too deep");
        const auto kids = dir_entries(entry);
        if (!kids.empty() && !recursive) throw SFSError("directory not empty: " + entry.name);
        for (const SFSEntry& kid : kids)
            remove_object(entry_of(entry.objectnode), entry_of(kid.objectnode), true, depth + 1);
        entry = entry_of(entry.objectnode);
    }
    dir_names(parent);
    hash_remove(parent, entry);
    remove_record(parent.objectnode, entry);
    touch(parent.objectnode);
    dir_names(parent).erase(key(entry.name));
    free_node(entry.objectnode);
    names_.erase(entry.objectnode);
    if (entry.is_link()) {
        if (entry.data && !(entry.bits & OTYPE_HARDLINK)) free_admin(entry.data);
    } else if (entry.is_dir()) {
        if (entry.hashtable) free_admin(entry.hashtable);
    } else {
        for (const Run& r : chain(entry)) {
            extent_delete(r.start);
            frees_.push_back(r);
        }
    }
}

void SFSVolume::rename(const std::string& old_path, const std::string& new_path) {
    operation([&] {
        const SFSEntry entry = resolve(old_path);
        if (entry.objectnode == ROOTNODE || entry.objectnode == RECYCLEDNODE)
            throw SFSError("this directory cannot be renamed");
        auto [new_parent, new_name] = split_parent(new_path);
        check_name(new_name);
        if (new_parent.objectnode == RECYCLEDNODE) throw SFSError("cannot move objects into .recycled");
        const auto clash = lookup(new_parent, new_name);
        if (clash && clash->objectnode != entry.objectnode)
            throw SFSError("destination exists: " + new_path);
        SFSEntry p = new_parent;
        std::unordered_set<uint32_t> seen;
        while (p.objectnode != ROOTNODE && seen.insert(p.objectnode).second) {
            if (p.objectnode == entry.objectnode) throw SFSError("cannot move a directory into itself");
            p = parent_of(p);
        }
        const SFSEntry old_parent = parent_of(entry);
        const uint32_t node = entry.objectnode;
        dir_names(old_parent).erase(key(entry.name));
        hash_remove(old_parent, entry);
        remove_record(old_parent.objectnode, entry);
        touch(old_parent.objectnode);
        new_parent = entry_of(new_parent.objectnode);
        dir_names(new_parent);
        const bool is_dir = entry.is_dir() && !entry.is_link();
        const Buf record = build_record(
            new_name, node, entry.protect ^ 0x0F, is_dir ? entry.hashtable : entry.data,
            is_dir ? entry.firstdirblock : entry.size, entry.secs, entry.bits, entry.comment,
            entry.uid, entry.gid);
        const uint32_t blk = add_record(new_parent.objectnode, new_name, entry.comment, record);
        Node value = get_node(node);
        value.data = blk;
        set_node(node, value);
        hash_insert(new_parent, node, new_name);
        dir_names(new_parent)[key(new_name)] = node;
        touch(new_parent.objectnode);
    });
}

uint32_t SFSVolume::repair(bool) { throw SFSError("repair is not supported for SFS volumes"); }

}  // namespace amidisk
