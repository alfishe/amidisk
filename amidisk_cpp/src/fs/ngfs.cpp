#include "ngfs.h"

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

constexpr uint32_t DOSTYPE_NGF0 = 0x4E474600;

constexpr uint16_t T_JOURNAL = 0x0000;
constexpr uint16_t T_FILE = 0x0001;
constexpr uint16_t T_DIR = 0x0002;
constexpr uint16_t T_ROOT = 0x000B;
constexpr uint16_t T_BITMAP = 0x000C;
constexpr uint16_t T_DIREXT = 0x000D;
constexpr uint16_t T_FILEEXT = 0x000E;
constexpr uint16_t T_COMMENT = 0x000F;
constexpr uint16_t T_SOFTLINK = 0x0100;
constexpr uint16_t T_LINKFILE = 0x0101;
constexpr uint16_t T_LINKDIR = 0x0102;

#define NGFS_OBJECT_TYPES {T_FILE, T_SOFTLINK, T_LINKFILE, T_DIR, T_LINKDIR}
#define NGFS_FILE_TYPES {T_FILE, T_SOFTLINK, T_LINKFILE}

constexpr uint32_t NAME_MAX_LEN = 254;
constexpr uint32_t VOLNAME_MAX = 255;
constexpr uint32_t JOURNAL_BLOCKS = 33;
constexpr uint32_t CLUSTER = 32;
constexpr uint32_t DIR_SLOTS = 0x178, DIREXT_SLOTS = 0x38;
constexpr uint32_t FILE_EXTENTS = 0x188, FILEEXT_EXTENTS = 0x30;
constexpr uint32_t JOURNAL_MAGIC = 0x4072B926;
constexpr int MAX_DEPTH = 512;
const char* const MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

std::pair<uint32_t, uint32_t> magic_of(uint16_t type) {
    switch (type) {
        case T_JOURNAL: return {0x30, JOURNAL_MAGIC};
        case T_FILE:
        case T_SOFTLINK:
        case T_LINKFILE: return {0x180, 0x4729C275};
        case T_DIR:
        case T_LINKDIR: return {0x170, 0x83B56271};
        case T_ROOT: return {0x1D0, 0x58204F52};
        case T_BITMAP: return {0x34, 0x7036E259};
        case T_DIREXT: return {0x34, 0x50672A44};
        case T_FILEEXT: return {0x2C, 0x370C2195};
        case T_COMMENT: return {0x20, 0x1075F243};
        default: throw NGFSError("unknown NGFS block type");
    }
}

void put_stamp(meta::Buf& b, size_t off, int64_t secs) {
    const int64_t days = std::min<int64_t>(secs / 86400, 0xFFFF);
    put16(b, off, uint16_t(days));
    put16(b, off + 2, uint16_t(secs % 86400 / 60));
    put16(b, off + 4, uint16_t(secs % 60 * 50));
}

int64_t get_stamp(const meta::Buf& b, size_t off) {
    return int64_t(be16(b, off)) * 86400 + int64_t(be16(b, off + 2)) * 60 + be16(b, off + 4) / 50;
}

uint32_t sum_of(const meta::Buf& b) { return meta::long_sum(b.data(), b.size()); }

std::string num(uint64_t n) { return std::to_string(n); }

bool parse_uint(const std::string& s, uint64_t& out) {
    if (s.empty() || s.size() > 18) return false;
    out = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        out = out * 10 + uint64_t(c - '0');
    }
    return true;
}

// Strict UTF-8 decoding (as Python): returns false on any invalid sequence.
bool decode_utf8(const std::string& s, std::vector<uint32_t>& out) {
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        uint32_t code;
        size_t len;
        uint32_t min;
        if (c < 0x80) { code = c; len = 1; min = 0; }
        else if ((c & 0xE0) == 0xC0) { code = c & 0x1F; len = 2; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { code = c & 0x0F; len = 3; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { code = c & 0x07; len = 4; min = 0x10000; }
        else return false;
        if (i + len > s.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            const uint8_t d = uint8_t(s[i + k]);
            if ((d & 0xC0) != 0x80) return false;
            code = (code << 6) | (d & 0x3F);
        }
        if (code < min || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return false;
        out.push_back(code);
        i += len;
    }
    return true;
}

void encode_utf8(uint32_t c, std::string& out) {
    if (c < 0x80) {
        out += char(c);
    } else if (c < 0x800) {
        out += char(0xC0 | (c >> 6));
        out += char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += char(0xE0 | (c >> 12));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    } else {
        out += char(0xF0 | (c >> 18));
        out += char(0x80 | ((c >> 12) & 0x3F));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
}

}  // namespace

std::string ngfs_name_key(const std::string& name) {
    std::vector<uint32_t> codes;
    std::string out;
    if (!decode_utf8(name, codes)) {
        out = name;
        for (char& c : out)
            if (c >= 'a' && c <= 'z') c = char(c - 32);
        return out;
    }
    for (uint32_t c : codes) {
        if ((c >= 0x61 && c <= 0x7A) || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) c -= 32;
        else if (c == 0xB5) c = 0x39C;
        else if (c == 0xFF) c = 0x178;
        encode_utf8(c, out);
    }
    return out;
}

uint32_t ngfs_block_size_for(uint64_t size_bytes, uint32_t sector) {
    if (size_bytes < (1ULL << 20)) throw NGFSError("NGFS needs a partition of at least 1 MB");
    const std::pair<uint64_t, uint32_t> table[] = {
        {1ULL << 20, 512},    {10ULL << 20, 512},   {100ULL << 20, 1024}, {1ULL << 30, 1024},
        {10ULL << 30, 2048},  {100ULL << 30, 2048}, {1ULL << 40, 4096},   {10ULL << 40, 4096},
        {100ULL << 40, 8192}, {1ULL << 50, 8192},   {10ULL << 50, 16384}, {100ULL << 50, 16384}};
    for (const auto& [limit, bs] : table)
        if (size_bytes <= limit) return std::max(sector, bs);
    throw NGFSError("partition too large for NGFS");
}

NGFSLayout ngfs_layout(uint64_t total, uint32_t bs, uint32_t root_no) {
    NGFSLayout lay;
    lay.first_alloc = uint64_t(root_no) + 1;
    lay.longs = (bs - 0x40) / 4;
    lay.bpm = 32 * lay.longs;
    const uint64_t base = lay.first_alloc + 1 + JOURNAL_BLOCKS;
    if (total <= base + 2) throw NGFSError("partition too small for NGFS");
    uint64_t x = base, n = 0, r = 0;
    std::unordered_set<uint64_t> seen;
    for (;;) {
        if (x >= total) throw NGFSError("partition too small for NGFS");
        n = (total - x + lay.bpm - 1) / lay.bpm;
        r = (total - x) % lay.bpm;
        if (base + n == x) break;
        if (!seen.insert(x).second)
            throw NGFSError("NGFS cannot lay out this partition size; make it a few blocks smaller");
        x = base + n;
    }
    if (!r) throw NGFSError("NGFS cannot lay out this partition size; make it a few blocks smaller");
    if (n > 0xFFFFFFFFULL) throw NGFSError("partition too large for NGFS");
    lay.n = uint32_t(n);
    lay.r = uint32_t(r);
    const uint64_t half = lay.first_alloc + (n / 2) * lay.bpm;
    const uint64_t back = n % 2 == 0 ? lay.bpm - r : 0;
    if (half < back + lay.first_alloc) throw NGFSError("partition too small for NGFS");
    lay.bitmap = half - back;
    lay.journal = lay.bitmap + n;
    lay.rootdir = lay.journal + JOURNAL_BLOCKS;
    if (lay.rootdir >= total - 1) throw NGFSError("partition too small for NGFS");
    return lay;
}

uint64_t ngfs_map_first(uint32_t i, const NGFSLayout& lay) {
    if (i % 2 == 0) return lay.rootdir + uint64_t(i / 2) * lay.bpm;
    if (i != lay.n - 1) return lay.bitmap - uint64_t((i + 1) / 2) * lay.bpm;
    return lay.bitmap - uint64_t(i / 2) * lay.bpm - lay.r;
}

NGFSVolume::NGFSVolume(std::shared_ptr<BlockDevice> blkdev, uint32_t reserved,
                       std::optional<DosEnvec> env)
    : blkdev_(std::move(blkdev)), reserved_(env ? env->reserved : reserved), env_(env) {}

int64_t NGFSVolume::now() const { return fixed_time_ >= 0 ? fixed_time_ : meta::amiga_now(); }

void NGFSVolume::reset_state() {
    cache_.clear();
    names_.clear();
    frees_.clear();
    replay_.clear();
    heads_.clear();
    map_free_.clear();
}

// ===================================================================== blocks
NGFSVolume::Buf NGFSVolume::read_raw(uint64_t blk, uint64_t count) {
    if (blk >= total_ || count > total_ - blk) throw NGFSError("NGFS block " + num(blk) + " out of volume");
    if (count == 1) {
        auto it = replay_.find(blk);
        if (it != replay_.end()) return it->second;
    }
    Buf out(size_t(count) * bs_);
    blkdev_->read(blk * bs_, out);
    return out;
}

void NGFSVolume::write_raw(uint64_t blk, std::span<const uint8_t> data) {
    if (blk >= total_ || data.size() > (total_ - blk) * bs_)
        throw NGFSError("NGFS write outside the volume at block " + num(blk));
    blkdev_->write(blk * bs_, data);
}

NGFSVolume::Block NGFSVolume::load(uint64_t blk) {
    Block raw = cache_.find(blk);
    if (!raw) {
        raw = std::make_shared<Buf>(read_raw(blk));
        if (be64(*raw, 0) != blk)
            throw NGFSError("NGFS block " + num(blk) + ": own address says " + num(be64(*raw, 0)));
        if (sum_of(*raw) != be16(*raw, 0x12)) throw NGFSError("NGFS block " + num(blk) + ": bad checksum");
        cache_.insert(blk, raw);
    }
    return raw;
}

NGFSVolume::Block NGFSVolume::get(uint64_t blk, std::initializer_list<uint16_t> types) {
    Block raw = load(blk);
    const uint16_t type = be16(*raw, 0x10);
    if (std::find(types.begin(), types.end(), type) == types.end())
        throw NGFSError("NGFS block " + num(blk) + ": unexpected type " + num(type));
    const auto [off, magic] = magic_of(type);
    if (be32(*raw, off) != magic) throw NGFSError("NGFS block " + num(blk) + ": bad magic");
    return raw;
}

NGFSVolume::Block NGFSVolume::mod(uint64_t blk, std::initializer_list<uint16_t> types) {
    get(blk, types);
    cache_.remember(blk);
    cache_.mark_dirty(blk);
    return get(blk, types);
}

NGFSVolume::Buf NGFSVolume::blank(uint64_t blk, uint64_t parent, uint16_t type) const {
    Buf raw(bs_, 0);
    put64(raw, 0, blk);
    put64(raw, 8, parent);
    put16(raw, 0x10, type);
    const auto [off, magic] = magic_of(type);
    put32(raw, off, magic);
    return raw;
}

NGFSVolume::Block NGFSVolume::fresh(uint64_t blk, uint64_t parent, uint16_t type) {
    Block raw = cache_.fresh(blk, bs_);
    *raw = blank(blk, parent, type);
    return raw;
}

void NGFSVolume::seal(Buf& raw) {
    put32(raw, 0x14, 0);
    put32(raw, 0x14, uint32_t(be16(raw, 0x12)) - sum_of(raw));
}

void NGFSVolume::write_sealed(uint64_t blk, Buf& raw) {
    seal(raw);
    write_raw(blk, raw);
}

void NGFSVolume::commit() {
    for (uint64_t blk : cache_.dirty()) {
        Block raw = cache_.find(blk);
        if (!raw) throw NGFSError("lost a modified block");
        write_sealed(blk, *raw);
    }
    cache_.clean();
    blkdev_->flush();
}

// =============================================================== transactions
void NGFSVolume::require_writable() const {
    if (blkdev_->is_read_only()) throw NGFSError("NGFS volume is read-only");
    if (!total_) throw NGFSError("NGFS volume is not open");
}

void NGFSVolume::operation(const std::function<void()>& body) {
    require_writable();
    if (cache_.active()) {
        body();
        return;
    }
    if (!replay_.empty()) apply_journal();
    cache_.begin();
    frees_.clear();
    try {
        body();
        for (const Run& r : frees_) mark(r.start, r.count, false);
    } catch (...) {
        cache_.rollback();
        names_.clear();
        map_free_.clear();
        throw;
    }
    cache_.end();
    commit();
}

void NGFSVolume::load_journal() {
    if (!journal_blocks_) return;
    for (uint32_t cluster : {16u, 32u, 64u}) {
        if (journal_blocks_ < cluster + 1) continue;
        const uint64_t blk = lay_.journal + cluster;
        if (blk >= total_) continue;
        Buf raw = read_raw(blk);
        if (be64(raw, 0) != blk || be32(raw, 0x30) != JOURNAL_MAGIC || sum_of(raw) != be16(raw, 0x12))
            continue;
        const uint32_t count = be32(raw, 0x34);
        const uint64_t home = be64(raw, 0x28);
        if (!count) continue;
        if (count > cluster || home >= total_ || count > total_ - home)
            throw NGFSError("NGFS journal holds an invalid transaction");
        Buf data(size_t(count) * bs_);
        blkdev_->read(lay_.journal * bs_, data);
        for (uint32_t i = 0; i < count; ++i)
            replay_[home + i] = Buf(data.begin() + size_t(i) * bs_, data.begin() + size_t(i + 1) * bs_);
        heads_.emplace_back(blk, std::move(raw));
    }
}

void NGFSVolume::apply_journal() {
    for (const auto& [blk, data] : replay_) write_raw(blk, data);
    blkdev_->flush();
    for (auto& [blk, head] : heads_) {
        put32(head, 0x34, 0);
        write_sealed(blk, head);
    }
    blkdev_->flush();
    replay_.clear();
    heads_.clear();
    cache_.clear();
    map_free_.clear();
}

// ====================================================================== mount
void NGFSVolume::open() {
    reset_state();
    total_ = 0;
    const uint32_t sector = blkdev_->sector_size();
    Buf head(sector);
    blkdev_->read(0, head);
    if (be32(head, 0) != DOSTYPE_NGF0) throw NGFSError("no NGF\\0 header");
    if (sum_of(head) != 0) throw NGFSError("NGFS block 0 checksum invalid");
    const std::string text(head.begin() + 8, std::find(head.begin() + 8, head.end(), uint8_t(0)));
    if (text.rfind("Amiga Partition:", 0) != 0) throw NGFSError("unknown NGFS block 0 text");
    params_.clear();
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        const size_t eq = line.find(" = ");
        if (eq != std::string::npos) params_[line.substr(0, eq)] = line.substr(eq + 3);
        at = end + 1;
    }
    uint64_t sec_size = 0, spb = 0, variant = 0, reserved = 2;
    if (!parse_uint(params_["SectorSize"], sec_size) || !parse_uint(params_["SectorsPerBlock"], spb) ||
        !parse_uint(params_["Variant"], variant))
        throw NGFSError("NGFS block 0 parameters are incomplete");
    if (params_.count("Reserved") && !parse_uint(params_["Reserved"], reserved))
        throw NGFSError("NGFS block 0 parameters are incomplete");
    if (variant != 4) throw NGFSError("unsupported NGFS variant " + num(variant));
    const uint64_t bs = (sec_size <= 32768 && spb <= 64) ? sec_size * spb : 0;
    if (bs < 512 || bs > 32768 || (bs & (bs - 1)) || bs % sector)
        throw NGFSError("invalid NGFS block size " + num(bs));
    bs_ = uint32_t(bs);
    spb_ = bs_ / sector;
    root_no_ = reserved ? reserved : 2;
    total_ = blkdev_->num_blocks() / spb_;
    try {
        Buf root;
        std::string root_error = "not found";
        for (uint64_t at : {root_no_, total_ - 1}) {
            if (at >= total_) continue;
            Buf raw = read_raw(at);
            if (be64(raw, 0) == at && be16(raw, 0x10) == T_ROOT && be32(raw, 0x1D0) == 0x58204F52 &&
                !sum_of(raw) && be32(raw, 0x1C8) == bs_) {
                root = std::move(raw);
                break;
            }
            root_error = "block " + num(at) + " is not a valid root block";
        }
        if (root.empty()) throw NGFSError("no valid NGFS root block: " + root_error);
        const uint64_t total = be64(root, 0x168);
        if (total < 8 || total > total_)
            throw NGFSError("NGFS volume of " + num(total) + " blocks does not fit the device");
        total_ = total;
        const size_t n = std::min<size_t>(be16(root, 0x40), VOLNAME_MAX);
        label_.assign(root.begin() + 0x42, root.begin() + 0x42 + n);
        lay_.first_alloc = be64(root, 0x180);
        last_alloc_ = be64(root, 0x188);
        lay_.rootdir = be64(root, 0x190);
        lay_.bitmap = be64(root, 0x198);
        lay_.n = be32(root, 0x1A0);
        lay_.bpm = be32(root, 0x1A4);
        lay_.r = be32(root, 0x1A8);
        lay_.longs = be16(root, 0x1AC);
        lay_.journal = be64(root, 0x1B0);
        journal_blocks_ = be32(root, 0x1B8);
        if (!(lay_.n && lay_.bpm && uint64_t(lay_.longs) * 32 == lay_.bpm && 0x38 + 4 * lay_.longs <= bs_ &&
              lay_.n <= total_ && lay_.bitmap <= total_ - lay_.n && lay_.first_alloc < total_ &&
              lay_.rootdir < total_ && lay_.journal < total_))
            throw NGFSError("NGFS root block has an impossible layout");
        load_journal();
        get(lay_.rootdir, {T_DIR});
    } catch (...) {
        total_ = 0;
        throw;
    }
    read_only_ = blkdev_->is_read_only();
}

std::string NGFSVolume::dos_type_str() const { return dos_type_to_str(DOSTYPE_NGF0); }

uint64_t NGFSVolume::free_blocks() {
    uint64_t n = 0;
    for (uint32_t i = 0; i < lay_.n; ++i) n += map_free(i);
    return n;
}

VolumeInfo NGFSVolume::get_info() const {
    VolumeInfo info;
    info.label = label_;
    info.filesystem = "NGFS";
    info.dos_type = dos_type_str();
    info.block_size = bs_;
    info.total_blocks = total_;
    // counting free blocks only fills the block cache
    info.free_blocks = total_ ? const_cast<NGFSVolume*>(this)->free_blocks() : 0;
    info.free_bytes = info.free_blocks * bs_;
    info.used_blocks = total_ - std::min(total_, info.free_blocks);
    info.root_block = root_no_;
    info.read_only = read_only_;
    return info;
}

// ===================================================================== format
void NGFSVolume::format(const std::string& label, uint32_t) {
    if (blkdev_->is_read_only()) throw NGFSError("NGFS volume is read-only");
    if (label.empty() || label.size() > VOLNAME_MAX) throw NGFSError("invalid volume name");
    for (unsigned char c : label)
        if (c == ':' || c == '/' || c < 32) throw NGFSError("invalid volume name");

    // the partition as the handler sees it; bare hardfiles use 1 x 32 sectors
    const uint32_t sector = blkdev_->sector_size();
    uint32_t surfaces = 1, spt = 32, low = 0, prealloc = 0, reserved = reserved_;
    uint32_t high = uint32_t(std::min<uint64_t>(blkdev_->num_blocks() / 32, 0xFFFFFFFFULL)) - 1;
    if (env_) {
        surfaces = env_->surfaces;
        spt = env_->blk_per_trk;
        low = env_->low_cyl;
        high = env_->high_cyl;
        reserved = env_->reserved;
        prealloc = env_->pre_alloc;
    }
    const uint64_t cyls = high >= low ? uint64_t(high) - low + 1 : 0;
    const uint64_t sectors = cyls * surfaces * spt;
    if (!sectors || sectors > blkdev_->num_blocks()) throw NGFSError("partition geometry does not fit the device");
    const uint32_t bs = ngfs_block_size_for(sectors * sector, sector);
    reset_state();
    total_ = 0;
    bs_ = bs;
    spb_ = bs / sector;
    root_no_ = reserved ? reserved : 2;
    const uint64_t total = sectors / spb_;
    if (root_no_ >= total / 2) throw NGFSError("too many reserved blocks");
    const NGFSLayout lay = ngfs_layout(total, bs, uint32_t(root_no_));
    total_ = total;
    const int64_t stamp = now();

    const int64_t unix_days = (stamp + meta::kAmigaEpoch) / 86400;
    int64_t year = 1970 + unix_days / 366;
    while (meta::days_from_civil(year + 1, 1, 1) <= unix_days) ++year;
    unsigned month = 1;
    while (month < 12 && meta::days_from_civil(year, month + 1, 1) <= unix_days) ++month;
    const int64_t day = unix_days - meta::days_from_civil(year, month, 1) + 1;

    std::string text = "Amiga Partition:\n";
    const std::pair<const char*, uint64_t> fields[] = {
        {"SectorSize", sector},      {"Surfaces", surfaces},  {"SectorsPerBlock", spb_},
        {"SectorsPerTrack", spt},    {"JournalBlocks", JOURNAL_BLOCKS},
        {"Reserved", reserved},      {"PreAlloc", prealloc},  {"LowCyl", low},
        {"HighCyl", high},           {"Variant", 4}};
    for (const auto& [k, value] : fields) text += std::string(k) + " = " + num(value) + "\n";
    text += "Format date = " + num(day) + "-" + MONTHS[month - 1] + "-" + num(year) + " " +
            num(stamp % 86400 / 3600) + ":" + num(stamp % 3600 / 60) + ":" + num(stamp % 60) + "\n";
    Buf head(bs, 0);
    put32(head, 0, DOSTYPE_NGF0);
    meta::put_bytes(head, 8, text.data(), text.size());
    put32(head, 4, 0u - meta::long_sum(head.data(), sector));
    write_raw(0, head);

    const uint64_t first = uint64_t(low) * surfaces * spt;
    for (uint64_t blk : {total - 1, root_no_}) {
        Buf raw = blank(blk, 0, T_ROOT);
        put_stamp(raw, 0x34, stamp);
        put_stamp(raw, 0x3A, stamp);
        put16(raw, 0x40, uint16_t(label.size()));
        meta::put_bytes(raw, 0x42, label.data(), label.size());
        const uint64_t longs[10] = {sectors * sector, sectors, total, first, first + sectors - 1,
                                    lay.first_alloc, total - 2, lay.rootdir, lay.bitmap, 0};
        for (int i = 0; i < 10; ++i) put64(raw, 0x158 + 8 * i, longs[i]);
        put32(raw, 0x1A0, lay.n);
        put32(raw, 0x1A4, lay.bpm);
        put32(raw, 0x1A8, lay.r);
        put16(raw, 0x1AC, uint16_t(lay.longs));
        put16(raw, 0x1AE, uint16_t((lay.r + 31) / 32));
        put64(raw, 0x1B0, lay.journal);
        put32(raw, 0x1B8, JOURNAL_BLOCKS);
        uint16_t log_sector = 0, log_bs = 0;
        while ((1u << (log_sector + 1)) <= sector) ++log_sector;
        while ((1u << (log_bs + 1)) <= bs) ++log_bs;
        const uint16_t words[6] = {0, uint16_t(spb_), uint16_t(sector), 1, log_sector, log_bs};
        for (int i = 0; i < 6; ++i) put16(raw, 0x1BC + 2 * i, words[i]);
        put32(raw, 0x1C8, bs);
        put32(raw, 0x1CC, 0);
        put32(raw, 0x14, 0u - sum_of(raw));
        write_raw(blk, raw);
    }

    for (uint32_t i = 0; i < lay.n; ++i) {
        const uint32_t nbits = i == lay.n - 1 ? lay.r : lay.bpm;
        const uint32_t used_longs = (nbits + 31) / 32;
        Buf raw = blank(lay.bitmap + i, 0, T_BITMAP);
        put32(raw, 0x20, used_longs);
        put64(raw, 0x28, ngfs_map_first(i, lay));
        put32(raw, 0x30, nbits);
        if (i == lay.n - 1) {
            const uint32_t rest = nbits % 32;
            put32(raw, 0x38 + 4 * (used_longs - 1), rest ? 0xFFFFFFFFu >> rest : 0);
            for (uint32_t k = used_longs; k < lay.longs; ++k) put32(raw, 0x38 + 4 * k, 0xFFFFFFFFu);
        }
        if (i == 0) raw[0x38] |= 0x80;  // the root directory
        write_sealed(lay.bitmap + i, raw);
    }

    const Buf zero(bs, 0);
    write_raw(lay.journal + 16, zero);
    Buf jhead = blank(lay.journal + CLUSTER, 0, T_JOURNAL);
    write_sealed(lay.journal + CLUSTER, jhead);

    Buf rootdir = blank(lay.rootdir, 0, T_DIR);
    put_stamp(rootdir, 0x34, stamp);
    put_stamp(rootdir, 0x3A, stamp);
    put32(rootdir, 0x144, 1);
    const uint16_t slots = uint16_t((bs - DIR_SLOTS) / 8);
    put16(rootdir, 0x15C, slots);
    put16(rootdir, 0x15E, slots);
    write_sealed(lay.rootdir, rootdir);
    blkdev_->flush();
    open();
    mkdir(".restored");
}

// ===================================================================== bitmap
uint32_t NGFSVolume::map_index(uint64_t blk) const {
    if (blk >= lay_.first_alloc && blk < lay_.bitmap)
        return uint32_t(std::min<uint64_t>(2 * ((lay_.bitmap - blk - 1) / lay_.bpm) + 1, 0xFFFFFFFFULL));
    if (blk >= lay_.rootdir && blk + 1 < total_)
        return uint32_t(std::min<uint64_t>(2 * ((blk - lay_.rootdir) / lay_.bpm), 0xFFFFFFFFULL));
    throw NGFSError("block " + num(blk) + " is not covered by the bitmap");
}

NGFSVolume::Map NGFSVolume::map_at(uint32_t i) {
    if (i >= lay_.n) throw NGFSError("no bitmap block " + num(i));
    Block raw = get(lay_.bitmap + i, {T_BITMAP});
    const uint32_t longs = be32(*raw, 0x20), nbits = be32(*raw, 0x30);
    const uint64_t first = be64(*raw, 0x28);
    if (longs > lay_.longs || nbits > uint64_t(longs) * 32 || first >= total_ || nbits > total_ - first)
        throw NGFSError("bitmap block " + num(lay_.bitmap + i) + " is inconsistent");
    return {raw, first, nbits, longs};
}

uint64_t NGFSVolume::map_free(uint32_t i) {
    auto it = map_free_.find(i);
    if (it != map_free_.end()) return it->second;
    const Map m = map_at(i);
    uint64_t n = 0;
    for (uint32_t bit = 0; bit < m.nbits; ++bit)
        if (!((*m.raw)[0x38 + bit / 8] & (0x80 >> (bit % 8)))) ++n;
    map_free_[i] = n;
    return n;
}

void NGFSVolume::mark(uint64_t start, uint64_t count, bool used) {
    while (count) {
        const uint32_t i = map_index(start);
        const Map m = map_at(i);
        if (start < m.first || start - m.first >= m.nbits)
            throw NGFSError("block " + num(start) + " does not match bitmap block " + num(i));
        const uint64_t off = start - m.first;
        const uint64_t n = std::min<uint64_t>(count, m.nbits - off);
        Block raw = mod(lay_.bitmap + i, {T_BITMAP});
        for (uint64_t bit = off; bit < off + n; ++bit) {
            uint8_t& byte = (*raw)[0x38 + bit / 8];
            const uint8_t mask = uint8_t(0x80 >> (bit % 8));
            if (((byte & mask) != 0) == used)
                throw NGFSError("block " + num(m.first + bit) + (used ? " allocated twice" : " freed twice"));
            byte ^= mask;
        }
        put16(*raw, 0x12, 2);
        map_free_.erase(i);
        start += n;
        count -= n;
    }
}

// Allocate `count` blocks, contiguous when possible, starting from the bitmap
// of `hint`.
std::vector<NGFSVolume::Run> NGFSVolume::alloc(uint64_t count, uint64_t hint) {
    uint32_t h = 0;
    if (hint != lay_.rootdir) {
        try {
            h = map_index(hint);
        } catch (const NGFSError&) {
            h = 0;
        }
    }
    if (h >= lay_.n) h = 0;
    // order: h first, then the others by index
    auto at = [&](uint32_t k) { return k == 0 ? h : (k <= h ? k - 1 : k); };
    auto bit_set = [](const Map& m, uint32_t bit) {
        return ((*m.raw)[0x38 + bit / 8] & (0x80 >> (bit % 8))) != 0;
    };
    if (count > 1 && count <= lay_.bpm) {
        for (uint32_t k = 0; k < lay_.n; ++k) {
            const uint32_t i = at(k);
            if (map_free(i) < count) continue;
            const Map m = map_at(i);
            uint64_t len = 0;
            for (uint32_t bit = 0; bit < m.nbits; ++bit) {
                len = bit_set(m, bit) ? 0 : len + 1;
                if (len == count) {
                    const uint64_t start = m.first + bit + 1 - count;
                    mark(start, count, true);
                    return {{start, count}};
                }
            }
        }
    }
    std::vector<Run> runs;
    uint64_t left = count;
    for (uint32_t k = 0; k < lay_.n && left; ++k) {
        const uint32_t i = at(k);
        if (!map_free(i)) continue;
        const Map m = map_at(i);
        for (uint32_t bit = 0; bit < m.nbits && left;) {
            if (bit_set(m, bit)) {
                ++bit;
                continue;
            }
            uint32_t end = bit;
            while (end < m.nbits && !bit_set(m, end)) ++end;
            const uint64_t n = std::min<uint64_t>(left, end - bit);
            runs.push_back({m.first + bit, n});
            left -= n;
            bit = end;
        }
    }
    if (left) throw NGFSError("disk full: need " + num(count) + " blocks, " + num(count - left) + " free");
    for (const Run& r : runs) mark(r.start, r.count, true);
    return runs;
}

// ==================================================================== objects
NGFSVolume::Block NGFSVolume::obj(uint64_t blk) { return get(blk, NGFS_OBJECT_TYPES); }

std::string NGFSVolume::name_of(const Buf& raw) {
    const size_t n = be16(raw, 0x40);
    if (n > VOLNAME_MAX) throw NGFSError("name length " + num(n));
    meta::need(raw.size(), 0x42, n);
    return std::string(raw.begin() + 0x42, raw.begin() + 0x42 + n);
}

std::string NGFSVolume::comment_of(const Buf& raw) {
    const uint64_t blk = be64(raw, 0x20);
    if (!blk) return "";
    Block c = get(blk, {T_COMMENT});
    const size_t n = std::min<size_t>(be16(*c, 0x24), bs_ - 0x26);
    return std::string(c->begin() + 0x26, c->begin() + 0x26 + n);
}

std::pair<uint64_t, NGFSVolume::Block> NGFSVolume::target_of(uint64_t blk) {
    std::unordered_set<uint64_t> seen;
    for (;;) {
        Block raw = obj(blk);
        const uint16_t type = be16(*raw, 0x10);
        if (type != T_LINKFILE && type != T_LINKDIR) return {blk, raw};
        const uint64_t next = be64(*raw, 0x150);
        if (!next || !seen.insert(blk).second) throw NGFSError("broken hard link chain at block " + num(blk));
        blk = next;
    }
}

NGFSEntry NGFSVolume::entry_of(uint64_t blk, uint64_t parent) {
    Block raw = obj(blk);
    NGFSEntry e;
    e.blk = blk;
    e.type = be16(*raw, 0x10);
    e.name = name_of(*raw);
    e.parent = parent;
    Block t = raw;
    e.target = blk;
    if (e.type == T_LINKFILE || e.type == T_LINKDIR) std::tie(e.target, t) = target_of(blk);
    e.target_type = be16(*t, 0x10);
    const bool file = e.target_type == T_FILE || e.target_type == T_SOFTLINK;
    e.size = file ? be64(*t, 0x160) : 0;
    e.protect = be32(*t, 0x28);
    e.uid = be32(*t, 0x2C);
    e.gid = be32(*t, 0x30);
    e.secs = get_stamp(*t, 0x3A);
    e.comment = comment_of(*t);
    return e;
}

NGFSEntry NGFSVolume::root_entry() {
    NGFSEntry e = entry_of(lay_.rootdir, 0);
    e.name = label_;
    return e;
}

// ================================================================ directories
std::vector<NGFSVolume::ChainBlock> NGFSVolume::dir_chain(uint64_t dirblk) {
    std::vector<ChainBlock> out;
    Block raw = get(dirblk, {T_DIR});
    out.push_back({dirblk, DIR_SLOTS, raw});
    std::unordered_set<uint64_t> seen;
    for (uint64_t blk = be64(*raw, 0x18); blk; blk = be64(*raw, 0x18)) {
        if (!seen.insert(blk).second) throw NGFSError("directory extension chain loops at " + num(blk));
        raw = get(blk, {T_DIREXT});
        if (be64(*raw, 0x28) != dirblk)
            throw NGFSError("directory extension " + num(blk) + " belongs to another directory");
        out.push_back({blk, DIREXT_SLOTS, raw});
    }
    return out;
}

std::vector<uint64_t> NGFSVolume::children(uint64_t dirblk) {
    std::vector<uint64_t> out;
    for (const ChainBlock& c : dir_chain(dirblk))
        for (uint32_t off = c.base; off + 8 <= bs_; off += 8)
            if (const uint64_t child = be64(*c.raw, off)) out.push_back(child);
    return out;
}

NGFSVolume::Names& NGFSVolume::dir_names(uint64_t dirblk) {
    auto it = names_.find(dirblk);
    if (it != names_.end()) return it->second;
    Names names;
    for (uint64_t c : children(dirblk)) names[ngfs_name_key(name_of(*obj(c)))] = c;
    return names_[dirblk] = std::move(names);
}

NGFSEntry NGFSVolume::resolve(const std::string& path) {
    if (!total_) throw NGFSError("NGFS volume is not open");
    NGFSEntry cur = root_entry();
    for (const std::string& seg : meta::split_path(path)) {
        if (!cur.is_dir()) throw NGFSError("'" + cur.name + "' is not a directory");
        Names& names = dir_names(cur.target);
        auto it = names.find(ngfs_name_key(seg));
        if (it == names.end()) throw NGFSError("path not found: " + path);
        cur = entry_of(it->second, cur.target);
    }
    return cur;
}

std::vector<NGFSEntry> NGFSVolume::entries(const NGFSEntry& dir) {
    std::vector<NGFSEntry> out;
    for (uint64_t c : children(dir.target)) out.push_back(entry_of(c, dir.target));
    return out;
}

std::vector<Entry> NGFSVolume::list_dir(const std::string& path) {
    const NGFSEntry dir = resolve(path);
    if (!dir.is_dir()) throw NGFSError("not a directory");
    auto all = entries(dir);
    std::stable_sort(all.begin(), all.end(), [](const NGFSEntry& a, const NGFSEntry& b) {
        return meta::ascii_lower(a.name) < meta::ascii_lower(b.name);
    });
    std::vector<Entry> out;
    out.reserve(all.size());
    for (const NGFSEntry& e : all) {
        Entry gen;
        gen.name.assign(e.name.begin(), e.name.end());
        gen.comment.assign(e.comment.begin(), e.comment.end());
        gen.type = e.is_link() ? 3 : (e.is_dir() ? 2 : 1);
        gen.size = e.is_file() ? e.size : 0;
        gen.blk = uint32_t(e.blk);
        gen.protect = e.protect;
        gen.mtime_unix = meta::to_unix(e.secs);
        out.push_back(std::move(gen));
    }
    return out;
}

// Depth-first; directory hard links are listed but not entered.
void NGFSVolume::walk(const std::string& path,
                      std::function<void(const std::string&, const NGFSEntry&)> callback) {
    NGFSEntry start = resolve(path);
    if (!start.is_dir()) throw NGFSError("not a directory");
    const auto parts = meta::split_path(path);
    std::vector<std::pair<std::string, NGFSEntry>> stack{{meta::join_path(parts, parts.size()), start}};
    std::unordered_set<uint64_t> seen;
    while (!stack.empty()) {
        auto [prefix, dir] = std::move(stack.back());
        stack.pop_back();
        if (!seen.insert(dir.target).second) throw NGFSError("directory loop at block " + num(dir.target));
        for (const NGFSEntry& e : entries(dir)) {
            callback(prefix, e);
            if (e.type == T_DIR) stack.emplace_back(prefix.empty() ? e.name : prefix + "/" + e.name, e);
        }
    }
}

// ================================================================== file data
std::vector<NGFSVolume::ExtentBlock> NGFSVolume::extent_blocks(uint64_t blk) {
    std::vector<ExtentBlock> out;
    Block raw = get(blk, NGFS_FILE_TYPES);
    out.push_back({blk, raw, FILE_EXTENTS, be16(*raw, 0x158), be16(*raw, 0x15A)});
    std::unordered_set<uint64_t> seen;
    for (uint64_t next = be64(*raw, 0x18); next; next = be64(*raw, 0x18)) {
        if (!seen.insert(next).second) throw NGFSError("extent extension chain loops at " + num(next));
        raw = get(next, {T_FILEEXT});
        if (be64(*raw, 0x20) != blk)
            throw NGFSError("extent extension " + num(next) + " belongs to another file");
        out.push_back({next, raw, FILEEXT_EXTENTS, be16(*raw, 0x28), be16(*raw, 0x2A)});
    }
    return out;
}

std::vector<NGFSVolume::Run> NGFSVolume::extents(uint64_t blk) {
    std::vector<Run> out;
    uint64_t sum = 0;
    for (const ExtentBlock& x : extent_blocks(blk)) {
        if (x.base + 12ULL * x.max > bs_)
            throw NGFSError("block " + num(x.blk) + ": " + num(x.max) + " extent slots do not fit");
        for (uint32_t k = 0; k < std::min(x.used, x.max); ++k) {
            const uint64_t start = be64(*x.raw, x.base + 8 * k);
            const uint32_t length = be32(*x.raw, x.base + 8 * x.max + 4 * k);
            if (!length) break;
            if (start < lay_.first_alloc || start >= total_ - 1 || length > total_ - 1 - start)
                throw NGFSError("block " + num(x.blk) + ": extent " + num(start) + "+" + num(length) +
                                " out of range");
            // no file can use more blocks than the volume has
            sum += length;
            if (sum > total_) throw NGFSError("block " + num(x.blk) + ": extents overlap");
            out.push_back({start, length});
        }
    }
    return out;
}

NGFSEntry NGFSVolume::file_entry(const std::string& path) {
    NGFSEntry e = resolve(path);
    if (e.is_link()) throw NGFSError("link: open the link target instead");
    if (!e.is_file()) throw NGFSError("not a file: " + e.name);
    return e;
}

void NGFSVolume::read_data(uint64_t blk, uint64_t size, const std::string& name,
                           const std::function<void(std::span<const uint8_t>)>& callback) {
    uint64_t remaining = size;
    const uint64_t step = std::max<uint64_t>(1, (1u << 20) / bs_);
    for (const Run& r : extents(blk)) {
        uint64_t done = 0;
        while (done < r.count && remaining) {
            const uint64_t want = remaining / bs_ + (remaining % bs_ ? 1 : 0);
            const uint64_t n = std::min({r.count - done, step, want});
            Buf data;
            if (replay_.empty()) {
                data = read_raw(r.start + done, n);
            } else {
                for (uint64_t i = 0; i < n; ++i) {
                    const Buf one = read_raw(r.start + done + i);
                    data.insert(data.end(), one.begin(), one.end());
                }
            }
            const size_t len = size_t(std::min<uint64_t>(data.size(), remaining));
            callback(std::span<const uint8_t>(data.data(), len));
            remaining -= len;
            done += n;
        }
        if (!remaining) break;
    }
    if (remaining) throw NGFSError("truncated NGFS file " + name + " (" + num(remaining) + " bytes missing)");
}

void NGFSVolume::read_file(const std::string& path,
                           std::function<void(std::span<const uint8_t>)> callback) {
    const NGFSEntry e = file_entry(path);
    read_data(e.target, e.size, e.name, callback);
}

std::string NGFSVolume::read_softlink(const std::string& path) {
    const NGFSEntry e = resolve(path);
    if (!e.is_link()) throw NGFSError("not a soft link: " + path);
    if (e.size > bs_) throw NGFSError("soft link target too long");
    std::string target;
    read_data(e.blk, e.size, e.name, [&](std::span<const uint8_t> d) {
        target.append(reinterpret_cast<const char*>(d.data()), d.size());
    });
    return target.substr(0, target.find('\0'));
}

void NGFSVolume::release_extents(uint64_t blk) {
    for (const Run& r : extents(blk)) free_later(r.start, r.count);
    for (const ExtentBlock& x : extent_blocks(blk))
        if (x.base == FILEEXT_EXTENTS) free_later(x.blk);
}

void NGFSVolume::store_extents(uint64_t blk, const std::vector<Run>& runs) {
    Block raw = mod(blk, NGFS_FILE_TYPES);
    const uint64_t parent = be64(*raw, 8);
    uint32_t maximum = (bs_ - FILE_EXTENTS) / 12;
    meta::clear_range(*raw, FILE_EXTENTS, bs_ - FILE_EXTENTS);
    put16(*raw, 0x158, uint16_t(maximum));
    put64(*raw, 0x18, 0);
    uint32_t base = FILE_EXTENTS, count_off = 0x15A;
    uint64_t last = blk;
    size_t pos = 0;
    for (;;) {
        const size_t part = std::min<size_t>(maximum, runs.size() - pos);
        put16(*raw, count_off, uint16_t(part));
        for (size_t k = 0; k < part; ++k) {
            put64(*raw, base + 8 * k, runs[pos + k].start);
            put32(*raw, base + 8 * maximum + 4 * k, uint32_t(runs[pos + k].count));
        }
        pos += part;
        if (pos >= runs.size()) return;
        const uint64_t added = alloc_one(last);
        put64(*raw, 0x18, added);
        raw = fresh(added, parent, T_FILEEXT);
        put64(*raw, 0x20, blk);
        maximum = (bs_ - FILEEXT_EXTENTS) / 12;
        put16(*raw, 0x28, uint16_t(maximum));
        base = FILEEXT_EXTENTS;
        count_off = 0x2A;
        last = added;
    }
}

void NGFSVolume::write_data(uint64_t blk, std::span<const uint8_t> data) {
    const uint64_t size = data.size();
    const uint64_t count = std::max<uint64_t>(1, (size + bs_ - 1) / bs_);  // never zero extents
    std::vector<Run> runs;
    for (const Run& r : alloc(count, blk)) {
        if (!runs.empty() && runs.back().start + runs.back().count == r.start &&
            runs.back().count + r.count <= 0xFFFFFFFFULL)
            runs.back().count += r.count;
        else
            runs.push_back(r);
    }
    store_extents(blk, runs);
    put64(*mod(blk, NGFS_FILE_TYPES), 0x160, size);
    uint64_t written = 0;
    for (const Run& r : runs) {
        const size_t want = size_t(std::min<uint64_t>(r.count * bs_, size - written));
        const size_t full = want - want % bs_;
        if (full) write_raw(r.start, data.subspan(size_t(written), full));
        if (want > full) {
            Buf last(bs_, 0);
            meta::put_bytes(last, 0, data.data() + written + full, want - full);
            write_raw(r.start + full / bs_, last);
        }
        written += want;
    }
}

// ========================================================== directory updates
// The handler's "update with date": date and archive bit of the object and its
// parent, and the date of further ancestors.
void NGFSVolume::touch(uint64_t blk, bool parents) {
    const int64_t stamp = now();
    std::unordered_set<uint64_t> seen;
    for (int level = 0; blk && seen.insert(blk).second; ++level) {
        Block raw = mod(blk, NGFS_OBJECT_TYPES);
        put_stamp(*raw, 0x3A, stamp);
        if (level < 2) put32(*raw, 0x28, be32(*raw, 0x28) & ~0x10u);
        if (!parents) return;
        blk = be64(*raw, 8);
    }
}

void NGFSVolume::insert(uint64_t dirblk, uint64_t child) {
    const auto chain = dir_chain(dirblk);
    for (const ChainBlock& c : chain) {
        const uint32_t free_off = c.base == DIR_SLOTS ? 0x15E : 0x32;
        if (!be16(*c.raw, free_off)) continue;
        for (uint32_t off = c.base; off + 8 <= bs_; off += 8) {
            if (be64(*c.raw, off)) continue;
            Block raw = mod(c.blk, {T_DIR, T_DIREXT});
            put64(*raw, off, child);
            put16(*raw, free_off, uint16_t(be16(*raw, free_off) - 1));
            put64(*mod(child, NGFS_OBJECT_TYPES), 8, dirblk);
            if (c.base == DIR_SLOTS) touch(dirblk);
            return;
        }
    }
    const uint64_t prev = chain.back().blk;
    const uint64_t added = alloc_one(prev);
    const uint64_t parent = be64(*chain.back().raw, 8);
    put64(*mod(prev, {T_DIR, T_DIREXT}), 0x18, added);
    Block raw = fresh(added, parent, T_DIREXT);
    const uint16_t slots = uint16_t((bs_ - DIREXT_SLOTS) / 8);
    put64(*raw, 0x20, prev);
    put64(*raw, 0x28, dirblk);
    put16(*raw, 0x30, slots);
    put16(*raw, 0x32, uint16_t(slots - 1));
    put64(*raw, DIREXT_SLOTS, child);
    put64(*mod(child, NGFS_OBJECT_TYPES), 8, dirblk);
}

void NGFSVolume::remove(uint64_t dirblk, uint64_t child) {
    for (const ChainBlock& c : dir_chain(dirblk)) {
        for (uint32_t off = c.base; off + 8 <= bs_; off += 8) {
            if (be64(*c.raw, off) != child) continue;
            Block raw = mod(c.blk, {T_DIR, T_DIREXT});
            put64(*raw, off, 0);
            const uint32_t free_off = c.base == DIR_SLOTS ? 0x15E : 0x32;
            const uint16_t free = uint16_t(be16(*raw, free_off) + 1);
            put16(*raw, free_off, free);
            if (c.base == DIR_SLOTS) {
                touch(dirblk);
            } else if (free == be16(*raw, 0x30)) {
                const uint64_t prev = be64(*raw, 0x20), next = be64(*raw, 0x18);
                put64(*mod(prev, {T_DIR, T_DIREXT}), 0x18, next);
                if (next) put64(*mod(next, {T_DIREXT}), 0x20, prev);
                free_later(c.blk);
                if (prev == dirblk) touch(dirblk);
            }
            return;
        }
    }
    throw NGFSError("object " + num(child) + " is not in directory " + num(dirblk));
}

void NGFSVolume::set_name(uint64_t blk, const std::string& name) {
    Block raw = mod(blk, NGFS_OBJECT_TYPES);
    put16(*raw, 0x40, uint16_t(name.size()));
    meta::put_bytes(*raw, 0x42, name.c_str(), name.size() + 1);
}

void NGFSVolume::put_comment(uint64_t blk, const std::string& text) {
    uint64_t old = be64(*obj(blk), 0x20);
    const std::string comment = text.substr(0, bs_ - 0x27);
    if (comment.empty()) {
        if (old) {
            put64(*mod(blk, NGFS_OBJECT_TYPES), 0x20, 0);
            free_later(old);
        }
        return;
    }
    Block c;
    if (old) {
        c = mod(old, {T_COMMENT});
    } else {
        old = alloc_one(blk);
        c = fresh(old, blk, T_COMMENT);
        put64(*mod(blk, NGFS_OBJECT_TYPES), 0x20, old);
    }
    meta::clear_range(*c, 0x24, bs_ - 0x24);
    put16(*c, 0x24, uint16_t(comment.size()));
    meta::put_bytes(*c, 0x26, comment.data(), comment.size());
}

void NGFSVolume::check_name(const std::string& name) {
    if (name.empty() || name.size() > NAME_MAX_LEN) throw NGFSError("invalid NGFS name length (1..254)");
    for (unsigned char c : name)
        if (c == '/' || c == ':' || c < 32) throw NGFSError("invalid characters in name");
}

std::pair<uint64_t, std::string> NGFSVolume::split_parent(const std::string& path) {
    const auto parts = meta::split_path(path);
    if (parts.empty()) throw NGFSError("empty path");
    const NGFSEntry parent = resolve(meta::join_path(parts, parts.size() - 1));
    if (!parent.is_dir()) throw NGFSError("parent is not a directory");
    return {parent.target, parts.back()};
}

std::optional<uint64_t> NGFSVolume::exists(uint64_t dirblk, const std::string& name) {
    Names& names = dir_names(dirblk);
    auto it = names.find(ngfs_name_key(name));
    if (it == names.end()) return std::nullopt;
    return it->second;
}

uint64_t NGFSVolume::create(uint64_t dirblk, const std::string& name, uint16_t type,
                            uint32_t protect, int64_t stamp) {
    check_name(name);
    dir_names(dirblk);
    const uint64_t blk = alloc_one(dirblk);
    Block raw = fresh(blk, dirblk, type);
    put_stamp(*raw, 0x34, stamp);
    put_stamp(*raw, 0x3A, stamp);
    put32(*raw, 0x28, protect);
    put32(*raw, 0x144, 1);
    if (type == T_DIR || type == T_LINKDIR) {
        const uint16_t slots = uint16_t((bs_ - DIR_SLOTS) / 8);
        put16(*raw, 0x15C, slots);
        put16(*raw, 0x15E, slots);
    } else {
        put16(*raw, 0x158, uint16_t((bs_ - FILE_EXTENTS) / 12));
    }
    set_name(blk, name);
    insert(dirblk, blk);
    dir_names(dirblk)[ngfs_name_key(name)] = blk;
    return blk;
}

// ================================================================= public API
void NGFSVolume::write_file(const std::string& path, std::span<const uint8_t> data,
                            const WriteParams& params) {
    operation([&] {
        const auto [dirblk, name] = split_parent(path);
        const int64_t stamp = params.mtime ? meta::from_unix(params.mtime) : now();
        uint64_t blk;
        if (const auto old = exists(dirblk, name)) {
            const NGFSEntry e = entry_of(*old, dirblk);
            if (!e.is_file()) throw NGFSError("exists and is not a file: " + path);
            blk = e.target;  // keep the header (and its links)
            release_extents(blk);
            put32(*mod(blk, NGFS_FILE_TYPES), 0x28, params.protect);
        } else {
            blk = create(dirblk, name, T_FILE, params.protect, stamp);
        }
        put_comment(blk, params.comment);
        write_data(blk, data);
        touch(blk, false);
        put_stamp(*mod(blk, NGFS_FILE_TYPES), 0x3A, stamp);
    });
}

void NGFSVolume::mkdir(const std::string& path) { mkdir_with(path, {}); }

void NGFSVolume::mkdir_with(const std::string& path, const WriteParams& params) {
    operation([&] {
        const auto [dirblk, name] = split_parent(path);
        if (exists(dirblk, name)) throw NGFSError("already exists: " + path);
        const uint64_t blk = create(dirblk, name, T_DIR, params.protect,
                                    params.mtime ? meta::from_unix(params.mtime) : now());
        if (!params.comment.empty()) put_comment(blk, params.comment);
    });
}

bool NGFSVolume::set_date(const std::string& path, int64_t mtime_unix) {
    operation([&] {
        const NGFSEntry e = resolve(path);
        put_stamp(*mod(e.target, NGFS_OBJECT_TYPES), 0x3A, meta::from_unix(mtime_unix));
    });
    return true;
}

void NGFSVolume::makedirs(const std::string& path) {
    const auto parts = meta::split_path(path);
    for (size_t i = 0; i < parts.size(); ++i) {
        const NGFSEntry parent = resolve(meta::join_path(parts, i));
        const auto blk = exists(parent.target, parts[i]);
        if (!blk) mkdir(meta::join_path(parts, i + 1));
        else if (!entry_of(*blk, parent.target).is_dir())
            throw NGFSError("'" + meta::join_path(parts, i + 1) + "' exists and is not a directory");
    }
}

void NGFSVolume::set_comment(const std::string& path, const std::string& comment) {
    operation([&] {
        const NGFSEntry e = resolve(path);
        if (e.target == lay_.rootdir) throw NGFSError("the root directory has no comment");
        put_comment(e.target, comment);
    });
}

void NGFSVolume::make_softlink(const std::string& path, const std::string& target) {
    require_writable();
    if (target.empty() || target.size() >= bs_ || target.find('\0') != std::string::npos)
        throw NGFSError("invalid link target");
    operation([&] {
        const auto [dirblk, name] = split_parent(path);
        if (exists(dirblk, name)) throw NGFSError("already exists: " + path);
        const uint64_t blk = create(dirblk, name, T_SOFTLINK, 0, now());
        write_data(blk, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(target.data()),
                                                 target.size()));
    });
}

bool NGFSVolume::is_inside(uint64_t dirblk, uint64_t ancestor) {
    std::unordered_set<uint64_t> seen;
    while (dirblk && seen.insert(dirblk).second) {
        if (dirblk == ancestor) return true;
        dirblk = be64(*get(dirblk, {T_DIR}), 8);
    }
    return false;
}

void NGFSVolume::make_hardlink(const std::string& path, const std::string& target) {
    operation([&] {
        const NGFSEntry t = resolve(target);
        if (t.is_link()) throw NGFSError("cannot hard link a soft link");
        if (t.target == lay_.rootdir) throw NGFSError("cannot hard link the root directory");
        const auto [dirblk, name] = split_parent(path);
        if (exists(dirblk, name)) throw NGFSError("already exists: " + path);
        if (t.is_dir() && is_inside(dirblk, t.target)) throw NGFSError("a directory link inside its own target");
        const uint64_t blk = create(dirblk, name, t.is_dir() ? T_LINKDIR : T_LINKFILE, t.protect, now());
        const uint64_t old = be64(*obj(t.target), 0x148);
        put64(*mod(blk, NGFS_OBJECT_TYPES), 0x150, t.target);
        Block head = mod(t.target, NGFS_OBJECT_TYPES);
        put64(*head, 0x148, blk);
        put32(*head, 0x144, be32(*head, 0x144) + 1);
        if (old) {
            put64(*mod(old, NGFS_OBJECT_TYPES), 0x150, blk);
            put64(*mod(blk, NGFS_OBJECT_TYPES), 0x148, old);
        }
    });
}

void NGFSVolume::delete_path(const std::string& path, bool recursive) {
    operation([&] {
        const auto [dirblk, name] = split_parent(path);
        const auto blk = exists(dirblk, name);
        if (!blk) throw NGFSError("path not found: " + path);
        remove_object(dirblk, *blk, recursive, 0);
    });
}

void NGFSVolume::forget(uint64_t dirblk, uint64_t blk) {
    dir_names(dirblk);
    const std::string k = ngfs_name_key(name_of(*obj(blk)));
    remove(dirblk, blk);
    dir_names(dirblk).erase(k);
}

void NGFSVolume::remove_object(uint64_t dirblk, uint64_t blk, bool recursive, int depth) {
    Block raw = obj(blk);
    const uint16_t type = be16(*raw, 0x10);
    const uint64_t newest = be64(*raw, 0x148);
    if (blk == lay_.rootdir) throw NGFSError("cannot delete the root directory");
    if (type == T_LINKFILE || type == T_LINKDIR) {
        const uint64_t prev = be64(*raw, 0x150), older = newest;
        if (!prev) throw NGFSError("hard link " + num(blk) + " has no back pointer");
        const uint64_t target = target_of(blk).first;
        put64(*mod(prev, NGFS_OBJECT_TYPES), 0x148, older);
        if (older) put64(*mod(older, NGFS_OBJECT_TYPES), 0x150, prev);
        Block t = mod(target, NGFS_OBJECT_TYPES);
        put32(*t, 0x144, std::max<uint32_t>(1, be32(*t, 0x144)) - 1);
        forget(dirblk, blk);
        free_later(blk);
        return;
    }
    if (type == T_DIR) {
        auto kids = children(blk);
        if (!kids.empty() && !recursive) throw NGFSError("directory not empty: " + name_of(*raw));
        if (!newest) {
            if (depth > MAX_DEPTH) throw NGFSError("directory tree too deep");
            // each removal shrinks the directory; the bound stops damaged ones
            for (uint64_t guard = 0; !kids.empty(); ++guard) {
                if (guard > total_) throw NGFSError("directory cannot be emptied");
                remove_object(blk, kids.front(), true, depth + 1);
                kids = children(blk);
            }
        }
    }
    if (newest) {  // the object survives under the name of its newest link
        Block link = obj(newest);
        const uint64_t link_dir = be64(*link, 8);
        const std::string name = name_of(*link);
        const uint64_t older = be64(*link, 0x148);
        if (older) put64(*mod(older, NGFS_OBJECT_TYPES), 0x150, blk);
        put64(*mod(blk, NGFS_OBJECT_TYPES), 0x148, older);
        forget(link_dir, newest);
        free_later(newest);
        forget(dirblk, blk);
        set_name(blk, name);
        insert(link_dir, blk);
        dir_names(link_dir)[ngfs_name_key(name)] = blk;
        return;
    }
    const uint64_t comment = be64(*obj(blk), 0x20);
    forget(dirblk, blk);
    if (comment) free_later(comment);
    if (type == T_DIR) {
        for (const ChainBlock& c : dir_chain(blk))
            if (c.base == DIREXT_SLOTS) free_later(c.blk);
        names_.erase(blk);
    } else {
        release_extents(blk);
    }
    free_later(blk);
}

void NGFSVolume::rename(const std::string& old_path, const std::string& new_path) {
    operation([&] {
        const NGFSEntry e = resolve(old_path);
        if (e.blk == lay_.rootdir) throw NGFSError("cannot rename the root directory");
        const auto [new_dir, new_name] = split_parent(new_path);
        check_name(new_name);
        const auto clash = exists(new_dir, new_name);
        if (clash && *clash != e.blk) throw NGFSError("destination exists: " + new_path);
        if (e.type == T_DIR && is_inside(new_dir, e.blk)) throw NGFSError("cannot move a directory into itself");
        forget(e.parent, e.blk);
        set_name(e.blk, new_name);
        dir_names(new_dir);
        insert(new_dir, e.blk);
        dir_names(new_dir)[ngfs_name_key(new_name)] = e.blk;
    });
}

uint32_t NGFSVolume::repair(bool) { throw NGFSError("repair is not supported for NGFS volumes"); }

}  // namespace amidisk
