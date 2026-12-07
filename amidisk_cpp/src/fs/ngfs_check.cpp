// NGFS consistency check (section 8 of doc/ngfs-format.md). Mirrors
// amidisk_python/src/amidisk/fs/ngfs_check.py.

#include <algorithm>
#include <map>
#include <set>

#include "ngfs.h"

namespace amidisk {

using meta::be16;
using meta::be32;
using meta::be64;

class NGFSChecker {
public:
    explicit NGFSChecker(NGFSVolume& vol) : v(vol) {}

    CheckReport run(bool deep) {
        try {
            roots();
            tree();
            space();
            if (deep) {
                for (const auto& [blk, o] : objects) {
                    if (o.type != 0x0001) continue;
                    try {
                        v.read_data(blk, be64(*v.obj(blk), 0x160), o.path, [](std::span<const uint8_t>) {});
                    } catch (const std::exception& ex) {
                        error(o.path + ": " + ex.what());
                    }
                }
            }
        } catch (const std::exception& ex) {
            error(std::string("check aborted: ") + ex.what());
        }
        try {
            report.used_blocks = uint32_t(v.total_ - std::min(v.total_, v.free_blocks()));
        } catch (const std::exception& ex) {
            error(ex.what());
        }
        report.ok = report.errors.empty();
        return report;
    }

private:
    struct Object { std::string path; uint16_t type; };
    struct Use { uint64_t start, end; std::string what; };
    static constexpr size_t kMaxErrors = 200;

    NGFSVolume& v;
    CheckReport report;
    std::vector<Use> used;
    std::map<uint64_t, Object> objects;

    void error(const std::string& msg) {
        if (report.errors.size() < kMaxErrors) report.errors.push_back(msg);
    }
    static std::string num(uint64_t n) { return std::to_string(n); }
    void claim(uint64_t blk, uint64_t count, const std::string& what) {
        used.push_back({blk, blk + count, what});
    }

    void roots() {
        std::vector<meta::Buf> copies;
        for (uint64_t blk : {v.root_no_, v.total_ - 1}) {
            const auto raw = v.read_raw(blk);
            if (be64(raw, 0) != blk || be16(raw, 0x10) != 0x000B || meta::long_sum(raw.data(), raw.size()))
                error("root block " + num(blk) + " is damaged");
            else
                copies.emplace_back(raw.begin() + 0x20, raw.end());
        }
        if (copies.size() == 2 && copies[0] != copies[1]) error("the two root blocks differ");
        try {
            const NGFSLayout want = ngfs_layout(v.total_, v.bs_, uint32_t(v.root_no_));
            if (want.n != v.lay_.n || want.r != v.lay_.r || want.bitmap != v.lay_.bitmap ||
                want.rootdir != v.lay_.rootdir || want.journal != v.lay_.journal)
                report.warnings.push_back("bitmap/journal placement differs from a handler format of this size");
        } catch (const NGFSError&) {
        }
        if (v.env_) {
            const std::pair<const char*, uint32_t> fields[] = {{"LowCyl", v.env_->low_cyl},
                                                               {"HighCyl", v.env_->high_cyl},
                                                               {"Reserved", v.env_->reserved},
                                                               {"PreAlloc", v.env_->pre_alloc}};
            for (const auto& [key, value] : fields)
                if (v.params_[key] != num(value))
                    error("block 0 says " + std::string(key) + " = " + v.params_[key] + ", the partition has " +
                          num(value) + ": the handler will not mount this volume");
        }
        if (v.pending_transaction())
            report.warnings.push_back("pending journal transaction (applied before the next write)");
    }

    void tree() {
        std::vector<std::pair<std::string, uint64_t>> stack{{"", v.lay_.rootdir}};
        claim(v.lay_.rootdir, 1, "/");
        objects[v.lay_.rootdir] = {"", 0x0002};
        while (!stack.empty()) {
            const auto [path, dirblk] = std::move(stack.back());
            stack.pop_back();
            std::vector<uint64_t> children;
            try {
                uint64_t prev = 0;
                for (const auto& c : v.dir_chain(dirblk)) {
                    const bool head = c.base == 0x178;
                    const uint32_t counters = head ? 0x15C : 0x30;
                    const uint32_t slots = (v.bs_ - c.base) / 8;
                    uint32_t free = 0;
                    for (uint32_t off = c.base; off + 8 <= v.bs_; off += 8) {
                        const uint64_t child = be64(*c.raw, off);
                        if (child) children.push_back(child);
                        else ++free;
                    }
                    if (be16(*c.raw, counters) != slots || be16(*c.raw, counters + 2) != free)
                        error(path + "/: block " + num(c.blk) + " slot counters " + num(be16(*c.raw, counters)) +
                              "/" + num(be16(*c.raw, counters + 2)) + ", really " + num(slots) + "/" + num(free));
                    if (!head) {
                        claim(c.blk, 1, path + "/ extension");
                        if (be64(*c.raw, 0x20) != prev)
                            error(path + "/: extension " + num(c.blk) + " previous link is wrong");
                    }
                    prev = c.blk;
                }
            } catch (const std::exception& ex) {
                error(path + "/: " + ex.what());
            }
            std::set<std::string> names;
            for (uint64_t blk : children) {
                try {
                    const auto raw = v.obj(blk);
                    const std::string name = NGFSVolume::name_of(*raw);
                    const std::string p = path.empty() ? name : path + "/" + name;
                    if (objects.count(blk)) {
                        error(p + ": header " + num(blk) + " is listed twice");
                        continue;
                    }
                    const uint16_t type = be16(*raw, 0x10);
                    objects[blk] = {p, type};
                    claim(blk, 1, p);
                    if (!names.insert(ngfs_name_key(name)).second) error(p + ": duplicate name");
                    if (be64(*raw, 8) != dirblk)
                        error(p + ": parent " + num(be64(*raw, 8)) + ", listed in " + num(dirblk));
                    if (const uint64_t comment = be64(*raw, 0x20)) {
                        claim(comment, 1, p + " comment");
                        if (be64(*v.get(comment, {0x000F}), 8) != blk)
                            error(p + ": comment block belongs to another object");
                    }
                    if (type == 0x0002) {
                        ++report.dirs;
                        stack.emplace_back(p, blk);
                    } else if (type == 0x0001 || type == 0x0100) {
                        if (type == 0x0001) ++report.files;
                        file(blk, be64(*raw, 0x160), p);
                    }
                } catch (const std::exception& ex) {
                    error(path + "/: entry " + num(blk) + ": " + ex.what());
                }
            }
        }
        links();
    }

    void file(uint64_t blk, uint64_t size, const std::string& path) {
        for (const auto& x : v.extent_blocks(blk)) {
            if (x.max != (v.bs_ - x.base) / 12 || x.used > x.max)
                error(path + ": extent table of block " + num(x.blk) + " is " + num(x.used) + "/" + num(x.max));
            if (x.base != 0x188) {
                claim(x.blk, 1, path + " extents");
                if (!x.used) error(path + ": empty extent extension " + num(x.blk));
            }
        }
        const auto runs = v.extents(blk);
        uint64_t total = 0;
        for (const auto& r : runs) {
            claim(r.start, r.count, path);
            total += r.count;
        }
        if (total * v.bs_ < size)
            error("short file: " + path + ": size " + num(size) + ", extents end " + num(size - total * v.bs_) +
                  " bytes short");
        if (runs.empty())
            report.warnings.push_back(path + ": no extent at all (the handler cannot write to such a file)");
    }

    void links() {
        for (const auto& [blk, o] : objects) {
            try {
                const auto raw = v.obj(blk);
                const uint64_t older = be64(*raw, 0x148), back = be64(*raw, 0x150);
                if (o.type == 0x0101 || o.type == 0x0102) {
                    const auto [target, t] = v.target_of(blk);
                    const uint16_t want = o.type == 0x0101 ? 0x0001 : 0x0002;
                    if (!objects.count(target) || be16(*t, 0x10) != want)
                        error(o.path + ": hard link does not lead to a listed " +
                              (want == 0x0001 ? "file" : "directory"));
                    if (be64(*v.obj(back), 0x148) != blk) error(o.path + ": hard link chain is not mutual");
                } else if (back) {
                    error(o.path + ": has a link back pointer but is not a link");
                }
                if (older && (!objects.count(older) || be64(*v.obj(older), 0x150) != blk))
                    error(o.path + ": hard link chain pointer " + num(older) + " is broken");
            } catch (const std::exception& ex) {
                error(o.path + ": " + ex.what());
            }
        }
    }

    void space() {
        std::vector<NGFSVolume::Map> maps;
        for (uint32_t i = 0; i < v.lay_.n; ++i) {
            const auto m = v.map_at(i);
            const uint32_t want_bits = i == v.lay_.n - 1 ? v.lay_.r : v.lay_.bpm;
            const uint64_t want_first = ngfs_map_first(i, v.lay_);
            if (m.first != want_first || m.nbits != want_bits || m.longs != (uint64_t(want_bits) + 31) / 32)
                error("bitmap " + num(i) + " covers " + num(m.first) + "+" + num(m.nbits) + ", expected " +
                      num(want_first) + "+" + num(want_bits));
            for (uint32_t bit = m.nbits; bit < 32 * v.lay_.longs; ++bit)
                if (!((*m.raw)[0x38 + bit / 8] & (0x80 >> (bit % 8)))) {
                    error("bitmap " + num(i) + ": bits beyond its range are not set");
                    break;
                }
            maps.push_back(m);
        }
        std::sort(used.begin(), used.end(), [](const Use& a, const Use& b) {
            return a.start != b.start ? a.start < b.start : a.end < b.end;
        });
        std::vector<bool> live(v.total_, false);
        uint64_t covered = 0;
        size_t overlaps = 0;
        for (const Use& u : used) {
            if (u.start < covered && overlaps++ < 20)
                error("blocks " + num(u.start) + "-" + num(std::min(u.end, covered) - 1) + " used twice (" + u.what + ")");
            for (uint64_t i = std::max(u.start, covered); i < std::min<uint64_t>(u.end, v.total_); ++i) live[i] = true;
            covered = std::max(covered, u.end);
        }
        uint64_t orphans = 0, lost = 0;
        for (const auto& m : maps)
            for (uint32_t bit = 0; bit < m.nbits; ++bit) {
                const bool have = ((*m.raw)[0x38 + bit / 8] & (0x80 >> (bit % 8))) != 0;
                const bool want = live[m.first + bit];
                if (have != want) {
                    if (want) ++lost;
                    else ++orphans;
                }
            }
        if (lost) error(num(lost) + " blocks in use are free in the bitmap");
        if (orphans)
            report.warnings.push_back(num(orphans) + " blocks are allocated in the bitmap but unreachable");
    }
};

CheckReport NGFSVolume::check(bool deep) {
    if (!total_) throw NGFSError("NGFS volume is not open");
    return NGFSChecker(*this).run(deep);
}

}  // namespace amidisk
