// SFS consistency check (invariants of doc/sfs2-format.md section 16).
// Mirrors amidisk_python/src/amidisk/fs/sfs_check.py.

#include <algorithm>
#include <map>
#include <set>
#include <unordered_set>

#include "sfs.h"
#include "util.h"

namespace amidisk {

using meta::be16;
using meta::be32;

class SFSChecker {
public:
    explicit SFSChecker(SFSVolume& vol) : v(vol) {}

    CheckReport run(bool deep) {
        try {
            roots();
            tree();
            nodes();
            extents();
            space();
            if (deep) {
                for (auto& [node, o] : objects) {
                    if (!o.entry.is_file()) continue;
                    try {
                        v.read_data(o.entry, [](std::span<const uint8_t>) {});
                    } catch (const std::exception& ex) {
                        error(o.path + ": " + ex.what());
                    }
                }
            }
        } catch (const std::exception& ex) {
            error(std::string("check aborted: ") + ex.what());
        }
        report.used_blocks = v.total_ - std::min(v.total_, v.freeblocks_);
        report.ok = report.errors.empty();
        return report;
    }

private:
    struct Object {
        SFSEntry entry;
        uint32_t parent;
        std::string path;
    };
    struct Leaf { uint32_t next, prev, blocks; };
    struct Data { uint32_t start; uint64_t end; std::string path; };

    static constexpr size_t kMaxErrors = 200;
    static constexpr uint32_t kRoot = 1, kRecycled = 2;

    SFSVolume& v;
    CheckReport report;
    std::map<uint32_t, std::string> metadata;
    std::vector<Data> data;
    std::map<uint32_t, Object> objects;

    void error(const std::string& msg) {
        if (report.errors.size() < kMaxErrors) report.errors.push_back(msg);
    }
    static std::string num(uint64_t n) { return std::to_string(n); }
    void claim(uint32_t blk, const std::string& what) {
        auto it = metadata.find(blk);
        if (it != metadata.end()) error("block " + num(blk) + " used by both " + it->second + " and " + what);
        metadata[blk] = what;
    }

    void roots() {
        for (uint32_t blk : {0u, v.total_ - 1}) {
            try {
                const auto raw = v.read_raw(blk);
                v.validate(raw, blk, v.v_.root_id);
                const auto first = v.read_raw(0);
                if (!std::equal(raw.begin() + 12, raw.begin() + 116, first.begin() + 12))
                    error("the two root blocks differ");
            } catch (const std::exception& ex) {
                error("root block " + num(blk) + ": " + ex.what());
            }
        }
        const uint64_t start = v.blkdev_->start_byte();
        const uint64_t end = start + v.blkdev_->num_blocks() * v.blkdev_->sector_size();
        if (v.firstbyte_ != start || v.lastbyte_ != end)
            error("root block says the partition spans bytes " + num(v.firstbyte_) + "-" +
                  num(v.lastbyte_) + ", it is " + num(start) + "-" + num(end) +
                  ": the handler will not mount this volume");
        const uint32_t marker = v.rootobjectcontainer_ + 2;
        if (v.pending_transaction()) {
            report.warnings.push_back("unfinished transaction (replayed before the next write)");
        } else {
            try {
                v.validate(v.read_raw(marker), marker, 0x54524F4B);
                claim(marker, "TROK");
            } catch (const std::exception& ex) {
                error(std::string("transaction marker: ") + ex.what());
            }
        }
    }

    void tree() {
        claim(v.rootobjectcontainer_, "root container");
        const SFSEntry root = v.root_entry();
        if (root.objectnode != kRoot) error("root object has node " + num(root.objectnode));
        objects[kRoot] = {root, 0, ""};
        std::vector<std::pair<std::string, SFSEntry>> stack{{"", root}};
        while (!stack.empty()) {
            auto [path, dir] = std::move(stack.back());
            stack.pop_back();
            if (dir.hashtable) claim(dir.hashtable, path + "/ hash table");
            std::vector<SFSEntry> children;
            try {
                uint32_t prev = 0;
                std::unordered_set<uint32_t> seen;
                for (uint32_t blk = dir.firstdirblock; blk;) {
                    if (!seen.insert(blk).second) throw SFSError("container chain loops");
                    claim(blk, path + "/ container");
                    const auto raw = v.get(blk, 0x4F424A43);
                    const uint32_t parent = be32(*raw, 12), next = be32(*raw, 16), back = be32(*raw, 20);
                    if (parent != dir.objectnode)
                        error(path + "/: container " + num(blk) + " has parent " + num(parent));
                    if (back != prev)
                        error(path + "/: container " + num(blk) + " previous is " + num(back) +
                              ", expected " + num(prev));
                    size_t end = 24;
                    for (auto& r : v.records(blk)) {
                        end = r.entry.objc_offset + r.length;
                        children.push_back(std::move(r.entry));
                    }
                    if (end == 24) error(path + "/: container " + num(blk) + " is empty");
                    if (end < raw->size() &&
                        std::any_of(raw->begin() + end, raw->end(), [](uint8_t c) { return c != 0; }))
                        error(path + "/: container " + num(blk) + " has data after the last record");
                    prev = blk;
                    blk = next;
                }
            } catch (const std::exception& ex) {
                error(path + "/: " + ex.what());
            }
            std::set<std::string> names;
            for (const SFSEntry& e : children) {
                const std::string p = path.empty() ? e.name : path + "/" + e.name;
                if (!names.insert(v.key(e.name)).second) error(p + ": duplicate name");
                if (objects.count(e.objectnode)) {
                    error(p + ": objectnode " + num(e.objectnode) + " reused");
                    continue;
                }
                objects[e.objectnode] = {e, dir.objectnode, p};
                if (e.is_link()) {
                    if (e.data && !e.is_hardlink()) {
                        claim(e.data, p + " soft link");
                        try {
                            if (be32(*v.get(e.data, 0x534C4E4B), 12) != e.objectnode)
                                error(p + ": soft link block belongs to another object");
                        } catch (const std::exception& ex) {
                            error(p + ": " + ex.what());
                        }
                    }
                } else if (e.is_dir()) {
                    ++report.dirs;
                    stack.emplace_back(p, e);
                } else {
                    ++report.files;
                }
            }
        }
        std::map<uint32_t, std::set<uint32_t>> children_of;
        for (const auto& [node, o] : objects) children_of[o.parent].insert(node);
        for (const auto& [node, o] : objects)
            if (o.entry.is_dir() && !o.entry.is_link() && o.entry.hashtable)
                hashes(o, children_of[node]);
    }

    void hashes(const Object& dir, const std::set<uint32_t>& children) {
        std::set<uint32_t> chained;
        const uint32_t slots = (v.bs_ - 16) / 4;
        try {
            const auto raw = v.get(dir.entry.hashtable, 0x48544142);
            if (be32(*raw, 12) != dir.entry.objectnode)
                error(dir.path + "/: hash table belongs to node " + num(be32(*raw, 12)));
            for (uint32_t slot = 0; slot < slots; ++slot) {
                for (uint32_t node = be32(*raw, 16 + 4 * slot); node;) {
                    if (!chained.insert(node).second) {
                        error(dir.path + "/: hash chain loops at node " + num(node));
                        break;
                    }
                    if (!children.count(node)) {
                        error(dir.path + "/: hash chain holds foreign node " + num(node));
                        break;
                    }
                    const auto n = v.get_node(node);
                    if (n.hash % slots != slot) error(dir.path + "/: node " + num(node) + " in the wrong hash slot");
                    node = n.next;
                }
            }
        } catch (const std::exception& ex) {
            error(dir.path + "/: " + ex.what());
        }
        for (uint32_t node : children)
            if (!chained.count(node))
                error(objects[node].path + ": not reachable via the directory hashtable");
    }

    std::map<uint32_t, std::pair<uint32_t, uint16_t>> found;
    std::unordered_set<uint32_t> visited;

    bool visit_nodes(uint32_t blk, bool check_range, uint32_t first, uint32_t nodes, int depth) {
        if (depth > 8 || !visited.insert(blk).second) throw SFSError("node tree loops or is too deep");
        claim(blk, "node container");
        const auto raw = v.get(blk, 0x4E444320);
        const uint32_t have_first = be32(*raw, 12), have_nodes = be32(*raw, 16);
        if ((check_range && (have_first != first || have_nodes != nodes)) || (!check_range && have_first != 1))
            error("node container " + num(blk) + " covers " + num(have_first) + "/" + num(have_nodes));
        const uint32_t leafcap = (v.bs_ - 20) / 10, idxcap = (v.bs_ - 20) / 4;
        bool full = true;
        if (have_nodes == 1) {
            for (uint32_t i = 0; i < leafcap; ++i) {
                const uint32_t d = be32(*raw, 20 + 10 * i);
                if (d) found[have_first + i] = {d, be16(*raw, 28 + 10 * i)};
                else full = false;
            }
            return full;
        }
        const uint32_t child_nodes = have_nodes == leafcap ? 1 : have_nodes / idxcap;
        for (uint32_t slot = 0; slot < idxcap; ++slot) {
            const uint32_t ptr = be32(*raw, 20 + 4 * slot);
            if (!ptr) {
                full = false;
                continue;
            }
            const bool child_full = visit_nodes(ptr >> v.node_shift(), true,
                                                have_first + slot * have_nodes, child_nodes, depth + 1);
            if (((ptr & 1) != 0) != child_full)
                error("node container " + num(blk) + " slot " + num(slot) + ": 'full' bit is wrong");
            full = full && child_full;
        }
        return full;
    }

    void nodes() {
        try {
            visit_nodes(v.objectnoderoot_, false, 0, 0, 0);
        } catch (const std::exception& ex) {
            error(std::string("node tree: ") + ex.what());
            return;
        }
        for (const auto& [node, o] : objects) {
            auto it = found.find(node);
            if (it == found.end()) {
                error(o.path + ": objectnode " + num(node) + " unresolvable");
                continue;
            }
            if (it->second.first != o.entry.objc_block)
                error(o.path + ": node " + num(node) + " points to block " + num(it->second.first) +
                      ", object lives in " + num(o.entry.objc_block));
            if (node != kRoot && o.parent != kRecycled && it->second.second != v.hash(o.entry.name))
                error(o.path + ": node hash16 " + num(it->second.second) + " is wrong");
        }
        for (const auto& [node, value] : found)
            if (!objects.count(node) && value.first != 0xFFFFFFFF)
                error("object node " + num(node) + " is allocated but has no object");
    }

    std::map<uint32_t, Leaf> leaves;

    void visit_extents(uint32_t blk, uint64_t low, uint64_t high, int depth) {
        if (depth > 16 || !visited.insert(blk).second) throw SFSError("extent tree loops or is too deep");
        claim(blk, "extent tree");
        const auto h = v.bhead(blk);
        const uint32_t maximum = (v.bs_ - 16) / h.size;
        if (depth && !(maximum / 2 <= h.count && h.count <= maximum))
            error("extent node " + num(blk) + " holds " + num(h.count) + " of " + num(maximum) + " entries");
        std::vector<uint32_t> keys(h.count);
        for (uint32_t i = 0; i < h.count; ++i) keys[i] = be32(*h.raw, 16 + size_t(i) * h.size);
        for (uint32_t i = 1; i < h.count; ++i)
            if (keys[i] <= keys[i - 1]) {
                error("extent node " + num(blk) + " is not sorted");
                break;
            }
        for (uint32_t i = 0; i < h.count; ++i) {
            if ((i && keys[i] < low) || keys[i] >= high)
                error("extent node " + num(blk) + ": key " + num(keys[i]) + " outside its separators");
            const size_t off = 16 + size_t(i) * h.size;
            if (h.leaf)
                leaves[keys[i]] = {be32(*h.raw, off + 4), be32(*h.raw, off + 8),
                                   v.v_.v2 ? be32(*h.raw, off + 12) : be16(*h.raw, off + 12)};
            else
                visit_extents(be32(*h.raw, off + 4), i ? keys[i] : low,
                              i + 1 < h.count ? keys[i + 1] : high, depth + 1);
        }
    }

    void extents() {
        visited.clear();
        try {
            visit_extents(v.extentbnoderoot_, 0, ~0ULL, 0);
        } catch (const std::exception& ex) {
            error(std::string("extent tree: ") + ex.what());
        }
        std::unordered_set<uint32_t> used;
        for (const auto& [node, o] : objects) {
            if (!o.entry.is_file()) continue;
            uint32_t key = o.entry.data, prev = 0x80000000u | node;
            uint64_t total = 0;
            while (key) {
                auto it = leaves.find(key);
                if (it == leaves.end() || used.count(key)) {
                    error(o.path + ": extent " + num(key) + (used.count(key) ? " shared" : " not found"));
                    break;
                }
                used.insert(key);
                const Leaf& x = it->second;
                if (x.prev != prev)
                    error(o.path + ": extent " + num(key) + " previous is " + num(x.prev) + ", expected " + num(prev));
                if (!x.blocks || uint64_t(key) + x.blocks > v.total_) {
                    error(o.path + ": extent out of volume");
                    break;
                }
                data.push_back({key, uint64_t(key) + x.blocks, o.path});
                total += x.blocks;
                prev = key;
                key = x.next;
            }
            const uint64_t want = (o.entry.size + v.bs_ - 1) / v.bs_;
            if (total != want)
                error(o.path + ": extents hold " + num(total) + " blocks, size " + num(o.entry.size) +
                      " needs " + num(want));
        }
        for (const auto& [key, x] : leaves)
            if (!used.count(key)) error("extent " + num(key) + " belongs to no file");
    }

    void space() {
        const uint32_t total = v.total_;
        std::vector<uint32_t> areas;
        std::set<uint32_t> admin_used;
        try {
            uint32_t prev = 0;
            for (uint32_t cblk : v.admin_containers()) {
                const auto raw = v.get(cblk, 0x41444D43);
                claim(cblk, "admin container");
                if (be32(*raw, 16) != prev) error("admin container " + num(cblk) + ": previous link is wrong");
                prev = cblk;
                for (uint32_t i = 0; i < (v.bs_ - 24) / 8; ++i) {
                    const uint32_t sp = be32(*raw, 24 + 8 * i), bits = be32(*raw, 28 + 8 * i);
                    if (!sp) continue;
                    areas.push_back(sp);
                    for (uint32_t b = 0; b < 32; ++b)
                        if (bits & (0x80000000u >> b)) admin_used.insert(sp + b);
                }
            }
        } catch (const std::exception& ex) {
            error(std::string("admin space: ") + ex.what());
            return;
        }
        for (const auto& [blk, what] : metadata)
            if (!admin_used.count(blk)) error("block " + num(blk) + " (" + what + ") is not marked in admin space");
        size_t orphan_admin = 0;
        for (uint32_t blk : admin_used)
            if (!metadata.count(blk) && orphan_admin++ < 20)
                error("admin block " + num(blk) + " is marked used but has no owner");

        std::vector<bool> want_free(total, true);
        auto use = [&](uint64_t a, uint64_t b, const std::string& what) {
            bool clash = b > total || a > b;
            const uint64_t stop = std::min<uint64_t>(b, total);
            for (uint64_t i = a; i < stop; ++i) {
                if (!want_free[i]) clash = true;
                want_free[i] = false;
            }
            if (clash) error("blocks " + num(a) + "-" + num(b - 1) + " (" + what + ") are used twice or out of range");
        };
        const uint32_t nb = v.bitmap_count();
        use(0, v.adminspacecontainer_, "reserved start");
        use(v.bitmapbase_, uint64_t(v.bitmapbase_) + nb, "bitmap");
        for (uint32_t sp : areas) use(sp, uint64_t(sp) + 32, "admin area");
        for (const Data& d : data) use(d.start, d.end, d.path);
        const uint32_t reserved_end = std::max<uint32_t>(1, v.reserved_end_);
        use(total - std::min(total, reserved_end), total, "reserved end");

        const uint64_t bits_per = uint64_t(v.bs_ - 12) * 8;
        uint64_t leaked = 0, lost = 0, free_count = 0, beyond = 0;
        try {
            for (uint32_t i = 0; i < nb; ++i) {
                const auto raw = v.get(v.bitmapbase_ + i, 0x42544D50);
                for (uint64_t bit = 0; bit < bits_per; ++bit) {
                    const bool free = ((*raw)[12 + bit / 8] & (0x80 >> (bit % 8))) != 0;
                    const uint64_t blk = i * bits_per + bit;
                    free_count += free;
                    if (blk >= total) {
                        beyond += free;
                    } else if (free != want_free[blk]) {
                        if (free) ++lost;
                        else ++leaked;
                    }
                }
            }
        } catch (const std::exception& ex) {
            error(std::string("bitmap: ") + ex.what());
            return;
        }
        if (beyond) error("bitmap marks blocks beyond the volume as free");
        if (lost) error(num(lost) + " blocks in use are marked free in the bitmap");
        if (leaked) report.warnings.push_back(num(leaked) + " blocks are marked used but belong to nothing");
        if (v.freeblocks_ != free_count)
            error("free block count is " + num(v.freeblocks_) + ", the bitmap has " + num(free_count) + " free");
        uint64_t files = 0, blocks = 0;
        for (const auto& [node, o] : objects)
            if (o.parent == kRecycled) {
                ++files;
                blocks += (o.entry.size + v.bs_ - 1) / v.bs_;
            }
        if (v.deletedfiles_ != files || v.deletedblocks_ != blocks)
            error(".recycled counters are " + num(v.deletedfiles_) + " files/" + num(v.deletedblocks_) +
                  " blocks, content is " + num(files) + "/" + num(blocks));
    }
};

CheckReport SFSVolume::check(bool deep) {
    if (!total_) throw SFSError("SFS volume is not open");
    return SFSChecker(*this).run(deep);
}

}  // namespace amidisk
