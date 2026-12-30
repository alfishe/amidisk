// qcow2 (versions 2 and 3): read and write. The counterpart of
// containers/qcow2.py, written from QEMU's format description
// docs/interop/qcow2.
//
// Order of writes: refcounts of new clusters, their data, the L2 entry that
// makes them visible, and only then the release of what they replace. A
// process that is killed while it writes can leave unused clusters behind
// (`qemu-img check -r leaks` reclaims them), never a reference to a free
// cluster.

#include <cstring>
#include <unordered_set>

#include "archives/inflate.h"
#include "archives/zstd.h"
#include "container.h"

namespace amidisk {
namespace {

constexpr uint64_t kOffsetMask = 0x00FFFFFFFFFFFE00;
constexpr uint64_t kCopied = uint64_t(1) << 63;
constexpr uint64_t kCompressed = uint64_t(1) << 62;
constexpr uint64_t kZero = 1;
constexpr uint64_t kDirty = 1, kCorrupt = 2, kDataFile = 4, kCompression = 8, kExtendedL2 = 16;
constexpr uint64_t kKnownIncompatible = 31;
constexpr uint64_t kAllSubclusters = 0xFFFFFFFF;
constexpr uint64_t kMaxL1Bytes = 32u << 20, kMaxReftableBytes = 8u << 20;

using Table = std::vector<uint64_t>;

Table to_table(std::span<const uint8_t> raw) {
    Table out(raw.size() / 8);
    for (size_t i = 0; i < out.size(); ++i) out[i] = be64(raw, i * 8);
    return out;
}

Bytes to_bytes(std::span<const uint64_t> table) {
    Bytes out(table.size() * 8);
    for (size_t i = 0; i < table.size(); ++i) put_be64(out, i * 8, table[i]);
    return out;
}

class Qcow2BlkDev : public ContainerBlkDev {
public:
    Qcow2BlkDev(const std::string& path, bool read_only, const BackingOpener& opener)
        : ContainerBlkDev(path, read_only) {
        file_ = std::make_unique<HostFile>(path, !read_only);
        parse_header();
        l1_ = to_table(file().read(l1_offset_, l1_size_ * 8));
        if (has_backing_) backing_ = opener(backing_name_, backing_format_);
        if (!read_only) prepare_writing();
    }

    std::string container() const override { return "qcow2"; }

    std::string describe() const override {
        std::string text = "qcow2 v" + std::to_string(version_) + ", " +
                           (cluster_ < 1024 ? std::to_string(cluster_) + " byte"
                                            : std::to_string(cluster_ / 1024) + " KB") +
                           " clusters, " + (zstd_ ? "zstd" : "zlib");
        if (extended_) text += ", extended L2";
        if (snapshots_)
            text += ", " + std::to_string(snapshots_) + (snapshots_ > 1 ? " snapshots" : " snapshot");
        if (has_backing_) text += ", backing file " + backing_name_;
        return text;
    }

protected:
    // --------------------------------------------------------- reading
    void pread(uint64_t off, std::span<uint8_t> out) const override {
        size_t run_pos = 0;             // pending neighbours in the file
        uint64_t run_len = 0, run_host = 0;
        auto finish = [&] {
            if (run_len) file().read(run_host, out.subspan(run_pos, run_len));
            run_len = 0;
        };
        for (size_t pos = 0; pos < out.size();) {
            const uint64_t cluster = (off + pos) >> bits_, inner = (off + pos) & (cluster_ - 1);
            uint64_t run = std::min<uint64_t>(out.size() - pos, cluster_ - inner);
            const uint64_t index = cluster % l2_entries_;
            const auto table = l2(cluster / l2_entries_);
            if (!table) {
                run = std::min<uint64_t>(out.size() - pos, (l2_entries_ - index) * cluster_ - inner);
                read_backing(off + pos, out.subspan(pos, run));
                pos += run;
                continue;
            }
            const uint64_t entry = (*table)[index * words_];
            if (entry & kCompressed) {
                const auto data = unpack(entry);
                std::memcpy(out.data() + pos, data->data() + inner, run);
                pos += run;
                continue;
            }
            const uint64_t host = cluster_offset(entry, "a data cluster");
            const uint64_t end = inner + run;
            for (uint64_t at = inner; at < end;) {
                uint64_t n = end - at;
                enum { InBacking, Zero, Data } where;
                if (!extended_) {
                    where = entry & kZero && version_ >= 3 ? Zero : host ? Data : InBacking;
                } else {
                    const uint64_t sub = at / sub_, bitmap = (*table)[index * 2 + 1];
                    n = std::min(end, (sub + 1) * sub_) - at;
                    const bool allocated = bitmap >> sub & 1, zero = bitmap >> (32 + sub) & 1;
                    if (allocated && (zero || !host)) throw bad("subcluster bitmap");
                    where = allocated ? Data : zero ? Zero : InBacking;
                }
                if (where == Data) {
                    if (run_len && run_host + run_len == host + at && run_pos + run_len == pos) {
                        run_len += n;
                    } else {
                        finish();
                        run_pos = pos;
                        run_len = n;
                        run_host = host + at;
                    }
                } else if (where == Zero) {
                    std::memset(out.data() + pos, 0, n);
                } else {
                    read_backing(off + pos, out.subspan(pos, n));
                }
                at += n;
                pos += n;
            }
        }
        finish();
    }

    // --------------------------------------------------------- writing
    void pwrite(uint64_t off, std::span<const uint8_t> data) override {
        if (autoclear_) {
            // we do not maintain what these bits vouch for (dirty bitmaps)
            file().write(88, Bytes(8));
            autoclear_ = 0;
        }
        const uint64_t span = l2_entries_ * cluster_;
        for (size_t pos = 0; pos < data.size();) {
            const uint64_t start = (off + pos) % span;
            const uint64_t run = std::min<uint64_t>(data.size() - pos, span - start);
            write_span((off + pos) / span, start, data.subspan(pos, run));
            pos += run;
        }
    }

private:
    // --------------------------------------------------------- header
    void parse_header() {
        const Bytes head = file().read_padded(0, uint64_t(112));
        if (std::memcmp(head.data(), "QFI\xfb", 4) != 0 || file().size() < 72) throw bad("no header");
        version_ = read_be32(head, 4);
        if (version_ != 2 && version_ != 3)
            throw refuse("qcow2 version " + std::to_string(version_) + " is not supported");
        uint64_t incompatible = 0;
        uint32_t order = 4, header_len = 72, compression = 0;
        if (version_ == 3) {
            incompatible = be64(head, 72);
            autoclear_ = be64(head, 88);
            order = read_be32(head, 96);
            header_len = read_be32(head, 100);
            if (header_len < 104 || header_len % 8)
                throw bad("header length " + std::to_string(header_len));
            if (header_len > 104) compression = head[104];
        }
        if (const uint64_t unknown = incompatible & ~kKnownIncompatible) {
            std::string list;
            for (int i = 0; i < 64; ++i)
                if (unknown >> i & 1) list += (list.empty() ? "" : ", ") + std::to_string(i);
            throw refuse("the qcow2 image uses unknown features (incompatible bits " + list + ")");
        }
        if (read_be32(head, 32)) throw refuse("encrypted qcow2 images are not supported");
        if (incompatible & kDataFile)
            throw refuse("qcow2 images with an external data file are not supported");
        if (((incompatible & kCompression) != 0) != (compression != 0)) throw bad("compression type");
        if (compression > 1)
            throw refuse("qcow2 compression type " + std::to_string(compression) +
                         " is not supported");
        zstd_ = compression == 1;
        if (!read_only_ && incompatible & (kDirty | kCorrupt))
            throw refuse(std::string("the qcow2 image is marked ") +
                         (incompatible & kCorrupt ? "corrupt" : "dirty") +
                         ", it can only be read (repair it with 'qemu-img check -r all')");
        bits_ = read_be32(head, 20);
        if (bits_ < 9 || bits_ > 21) throw bad("cluster size 2^" + std::to_string(bits_));
        if (order > 6) throw bad("refcount width");
        cluster_ = uint64_t(1) << bits_;
        extended_ = incompatible & kExtendedL2;
        if (extended_ && bits_ < 14) throw bad("cluster size for extended L2 entries");
        words_ = extended_ ? 2 : 1;
        l2_entries_ = cluster_ / (8 * words_);
        sub_ = cluster_ / 32;
        refcount_bits_ = 1u << order;
        size_ = be64(head, 24);
        if (size_ >> 63) throw bad("virtual size");
        l1_size_ = read_be32(head, 36);
        l1_offset_ = be64(head, 40);
        rt_offset_ = be64(head, 48);
        rt_clusters_ = read_be32(head, 56);
        snapshots_ = read_be32(head, 60);
        if (l1_size_ < div_up(size_, cluster_ * l2_entries_) || l1_size_ * 8 > kMaxL1Bytes ||
            l1_offset_ % cluster_)
            throw bad("L1 table");
        if (rt_offset_ % cluster_ || rt_clusters_ == 0 || rt_clusters_ << bits_ > kMaxReftableBytes)
            throw bad("refcount table");
        parse_backing(be64(head, 8), read_be32(head, 16), header_len);
    }

    void parse_backing(uint64_t offset, uint64_t length, uint64_t header_len) {
        has_backing_ = offset != 0;
        if (!has_backing_) return;
        if (length > 1023 || offset > cluster_ || length > cluster_ - offset)
            throw bad("name of the backing file");
        const Bytes name = file().read(offset, length);
        backing_name_.assign(name.begin(), name.end());
        for (uint64_t pos = header_len; pos + 8 <= offset;) {
            const Bytes head = file().read(pos, uint64_t(8));
            const uint32_t kind = read_be32(head, 0);
            const uint64_t size = read_be32(head, 4);
            pos += 8;
            if (kind == 0) break;
            if (size > offset - pos) throw bad("header extension");
            if (kind == 0xE2792ACA) {
                const Bytes text = file().read(pos, size);
                backing_format_.assign(text.begin(), text.end());
            }
            pos += (size + 7) & ~uint64_t(7);
        }
    }

    // --------------------------------------------------------- mapping
    uint64_t cluster_offset(uint64_t entry, const char* what) const {
        const uint64_t off = entry & kOffsetMask;
        if (off & (cluster_ - 1)) throw bad(std::string(what) + " is not aligned");
        return off;
    }

    std::shared_ptr<Table> load_table(uint64_t off) const {
        if (auto table = tables_.get(off)) return table;
        return tables_.put(off, std::make_shared<Table>(to_table(file().read(off, cluster_))), cluster_);
    }

    std::shared_ptr<Table> l2(uint64_t l1_index) const {
        const uint64_t off = cluster_offset(l1_.at(l1_index), "an L2 table");
        return off ? load_table(off) : nullptr;
    }

    // (offset, length) of the compressed data
    std::pair<uint64_t, uint64_t> packed_place(uint64_t entry) const {
        const uint32_t shift = 62 - (bits_ - 8);
        const uint64_t off = entry & ((uint64_t(1) << shift) - 1);
        const uint64_t sectors = (entry >> shift & ((1u << (bits_ - 8)) - 1)) + 1;
        return {off, sectors * 512 - (off & 511)};
    }

    std::shared_ptr<Bytes> unpack(uint64_t entry) const {
        if (auto data = unpacked_.get(entry)) return data;
        const auto [off, length] = packed_place(entry);
        if (off >= file().size()) throw bad("compressed cluster behind the end of the file");
        const Bytes packed = file().read_padded(off, length);
        auto data = std::make_shared<Bytes>();
        try {
            if (zstd_) {
                *data = unzstd(packed, cluster_);
            } else {
                data->reserve(cluster_);
                inflate_raw(packed, [&](std::span<const uint8_t> part) {
                    data->insert(data->end(), part.begin(), part.end());
                }, cluster_);
            }
        } catch (const std::exception& ex) {
            throw bad(std::string("compressed cluster: ") + ex.what());
        }
        if (data->size() != cluster_) throw bad("compressed cluster is too short");
        return unpacked_.put(entry, data, cluster_);
    }

    // --------------------------------------------------------- refcounts
    BlockDeviceError wrong_refcounts() const {
        return refuse("wrong refcounts, nothing was written "
                      "(repair the image with 'qemu-img check -r all')");
    }

    void prepare_writing() {
        if (rt_offset_ < cluster_) throw bad("refcount table");
        reftable_ = to_table(file().read(rt_offset_, rt_clusters_ * cluster_));
        per_block_ = cluster_ * 8 / refcount_bits_;
        // places that no data cluster may claim: a damaged image must not
        // lead to overwritten metadata
        metadata_.insert(0);
        auto range = [&](uint64_t start, uint64_t size) {
            for (uint64_t c = start >> bits_; c < div_up(start + size, cluster_); ++c)
                metadata_.insert(c);
        };
        range(l1_offset_, l1_size_ * 8);
        range(rt_offset_, rt_clusters_ * cluster_);
        for (const uint64_t entry : l1_)
            if (entry & kOffsetMask) metadata_.insert(cluster_offset(entry, "an L2 table") >> bits_);
        for (const uint64_t entry : reftable_)
            if (entry & kOffsetMask)
                metadata_.insert(cluster_offset(entry, "a refcount block") >> bits_);
        if (refcount(0) == 0)
            throw refuse("wrong refcounts, the image can only be read "
                         "(repair it with 'qemu-img check -r all')");
    }

    uint64_t refblock_offset(uint64_t index) const {
        return index < reftable_.size() ? cluster_offset(reftable_[index], "a refcount block") : 0;
    }
    std::shared_ptr<Bytes> refblock(uint64_t index) {
        const uint64_t off = refblock_offset(index);
        if (!off) return nullptr;
        if (auto block = blocks_.get(off)) return block;
        return blocks_.put(off, std::make_shared<Bytes>(file().read(off, cluster_)), cluster_);
    }

    uint64_t get_count(const Bytes& block, uint64_t i) const {
        if (refcount_bits_ < 8)
            return block[i * refcount_bits_ / 8] >> (i * refcount_bits_ % 8) &
                   ((1u << refcount_bits_) - 1);
        const size_t n = refcount_bits_ / 8;
        uint64_t v = 0;
        for (size_t k = 0; k < n; ++k) v = v << 8 | block[i * n + k];
        return v;
    }
    void set_count(Bytes& block, uint64_t i, uint64_t value) const {
        if (refcount_bits_ < 8) {
            const uint32_t shift = uint32_t(i * refcount_bits_ % 8);
            const uint32_t mask = ((1u << refcount_bits_) - 1) << shift;
            uint8_t& byte = block[i * refcount_bits_ / 8];
            byte = uint8_t((byte & ~mask) | uint32_t(value) << shift);
            return;
        }
        const size_t n = refcount_bits_ / 8;
        for (size_t k = n; k--; value >>= 8) block[i * n + k] = uint8_t(value);
    }

    uint64_t refcount(uint64_t cluster) {
        const auto block = refblock(cluster / per_block_);
        return block ? get_count(*block, cluster % per_block_) : 0;
    }

    // Sets neighbours in one refcount block.
    void set_refcounts(uint64_t first, uint64_t count, uint64_t value) {
        const auto block = refblock(first / per_block_);
        const uint64_t off = refblock_offset(first / per_block_), i = first % per_block_;
        for (uint64_t k = i; k < i + count; ++k) set_count(*block, k, value);
        const uint64_t lo = i * refcount_bits_ / 8, hi = div_up((i + count) * refcount_bits_, 8);
        file().write(off + lo, std::span<const uint8_t>(*block).subspan(lo, hi - lo));
    }

    // Clusters without a refcount block count as free. If they hold data, the
    // refcounts are wrong.
    void check_unused(uint64_t first, uint64_t count) const {
        if (!is_zero(file().read_padded(first << bits_, count << bits_))) throw wrong_refcounts();
    }

    void link_refblock(uint64_t index, uint64_t cluster, std::shared_ptr<Bytes> block) {
        reftable_[index] = cluster << bits_;
        blocks_.put(cluster << bits_, std::move(block), cluster_);
        metadata_.insert(cluster);
    }

    // A block for a range without one: nothing there is in use yet, so the
    // block takes the first cluster of its own range.
    void new_refblock(uint64_t index) {
        if (index >= reftable_.size()) grow_reftable(index);
        if (reftable_[index] & kOffsetMask) return;
        const uint64_t cluster = index * per_block_;
        check_unused(cluster, 1);
        auto block = std::make_shared<Bytes>(cluster_);
        set_count(*block, 0, 1);
        file().write(cluster << bits_, *block);
        link_refblock(index, cluster, block);
        file().write(rt_offset_ + index * 8, be64_bytes(reftable_[index]));
    }

    // Moves the table to the first clusters that the old one cannot describe,
    // together with the blocks that describe this place.
    void grow_reftable(uint64_t index) {
        const uint64_t old_first = rt_offset_ >> bits_, old_clusters = rt_clusters_;
        const uint64_t first_block = reftable_.size(), start = first_block * per_block_;
        const uint64_t per_cluster = cluster_ / 8;
        uint64_t blocks = 1, clusters = 0;
        for (;;) {
            clusters = div_up(std::max(index + 1, first_block + blocks) * 3 / 2, per_cluster);
            const uint64_t need = div_up(blocks + clusters, per_block_);
            if (need <= blocks) break;
            blocks = need;
        }
        if (clusters * cluster_ > kMaxReftableBytes)
            throw refuse("the refcount table cannot grow any further");
        check_unused(start, blocks + clusters);
        reftable_.resize(clusters * per_cluster);
        for (uint64_t b = 0; b < blocks; ++b) {
            auto block = std::make_shared<Bytes>(cluster_);
            const uint64_t used = std::min(per_block_, blocks + clusters - b * per_block_);
            for (uint64_t i = 0; i < used; ++i) set_count(*block, i, 1);
            file().write((start + b) << bits_, *block);
            link_refblock(first_block + b, start + b, block);
        }
        rt_offset_ = (start + blocks) << bits_;
        rt_clusters_ = clusters;
        file().write(rt_offset_, to_bytes(reftable_));
        for (uint64_t c = 0; c < clusters; ++c) metadata_.insert(start + blocks + c);
        file().flush();
        Bytes head(12);
        put_be64(head, 0, rt_offset_);
        write_be32(head, 8, uint32_t(clusters));
        file().write(48, head);
        for (uint64_t c = old_first; c < old_first + old_clusters; ++c) {
            metadata_.erase(c);
            release(c);
        }
    }

    // Up to `wanted` free neighbours in one refcount block, reserved.
    std::pair<uint64_t, uint64_t> find_free(uint64_t wanted) {
        for (uint64_t cluster = free_hint_;;) {
            const uint64_t index = cluster / per_block_;
            uint64_t i = cluster % per_block_;
            const auto block = refblock(index);
            if (!block) {
                new_refblock(index);
                continue;
            }
            while (i < per_block_ && get_count(*block, i)) ++i;
            if (i >= per_block_) {
                cluster = (index + 1) * per_block_;
                continue;
            }
            uint64_t n = 1;
            while (n < wanted && i + n < per_block_ && !get_count(*block, i + n)) ++n;
            const uint64_t first = index * per_block_ + i;
            for (uint64_t c = first; c < first + n; ++c)
                if (metadata_.count(c)) throw wrong_refcounts();
            set_refcounts(first, n, 1);
            free_hint_ = first + n;
            return {first, n};
        }
    }

    // One reference less.
    void release(uint64_t cluster) {
        const uint64_t n = refcount(cluster);
        if (n == 0) throw bad("cluster " + std::to_string(cluster) + " is in use but has no refcount");
        set_refcounts(cluster, 1, n - 1);
        if (n == 1) {
            free_hint_ = std::min(free_hint_, cluster);
            tables_.pop(cluster << bits_);
        }
    }

    // --------------------------------------------------------- clusters
    struct L2Ref {
        std::shared_ptr<Table> table;
        uint64_t offset;
    };

    L2Ref new_table(uint64_t l1_index, std::shared_ptr<Table> content, uint64_t old) {
        const uint64_t first = find_free(1).first, off = first << bits_;
        metadata_.insert(first);
        file().write(off, to_bytes(*content));
        tables_.put(off, content, cluster_);
        l1_[l1_index] = off | kCopied;
        file().write(l1_offset_ + l1_index * 8, be64_bytes(off | kCopied));
        if (old) release(old >> bits_);
        return {content, off};
    }

    L2Ref l2_for_writing(uint64_t l1_index) {
        const uint64_t old = cluster_offset(l1_.at(l1_index), "an L2 table");
        if (!old) return new_table(l1_index, std::make_shared<Table>(cluster_ / 8), 0);
        const auto table = load_table(old);
        const uint64_t count = refcount(old >> bits_);
        if (count == 0) throw bad("an L2 table has no refcount");
        if (count > 1)  // shared with a snapshot
            return new_table(l1_index, std::make_shared<Table>(*table), old);
        return {table, old};
    }

    uint64_t check_data_cluster(uint64_t host) const {
        if (metadata_.count(host >> bits_) || host >= file().size())
            throw bad("a data cluster lies in the metadata or behind the end of the file");
        return host >> bits_;
    }

    // Host offset if this part can be overwritten where it is, or 0.
    uint64_t in_place(const Table& table, uint64_t index, uint64_t inner, uint64_t run) {
        const uint64_t entry = table[index * words_];
        if (entry & kCompressed || !(entry & kOffsetMask) || (entry & kZero && !extended_)) return 0;
        const uint64_t host = cluster_offset(entry, "a data cluster");
        if (extended_) {
            const uint64_t first = inner / sub_, last = (inner + run - 1) / sub_;
            const uint64_t mask = ((uint64_t(1) << (last - first + 1)) - 1) << first;
            if ((table[index * 2 + 1] & mask) != mask) return 0;
        }
        const uint64_t count = refcount(check_data_cluster(host));
        if (count == 0) throw bad("a data cluster has no refcount");
        return count == 1 ? host + inner : 0;
    }

    // True if the whole cluster is known to read as zeros.
    bool reads_zero(const Table& table, uint64_t index) const {
        const uint64_t entry = table[index * words_];
        if (entry & kCompressed) return false;
        if (extended_) {
            const uint64_t bitmap = table[index * 2 + 1];
            return !(bitmap & kAllSubclusters) && (!backing_ || bitmap >> 32 == kAllSubclusters);
        }
        if (entry & kZero && version_ >= 3) return true;
        return !(entry & kOffsetMask) && !backing_;
    }

    struct Piece {
        uint64_t index, inner;
        size_t pos;
        uint64_t length;
    };

    // A write below one L2 table; `start` is relative to its range.
    void write_span(uint64_t l1_index, uint64_t start, std::span<const uint8_t> data) {
        if (!backing_ && !(l1_.at(l1_index) & kOffsetMask) && is_zero(data))
            return;     // reads as zeros already
        const L2Ref ref = l2_for_writing(l1_index);
        std::vector<Piece> fresh;
        size_t run_pos = 0;
        uint64_t run_len = 0, run_host = 0;
        for (size_t pos = 0; pos < data.size();) {
            const uint64_t index = (start + pos) >> bits_, inner = (start + pos) & (cluster_ - 1);
            const uint64_t length = std::min<uint64_t>(data.size() - pos, cluster_ - inner);
            const uint64_t host = in_place(*ref.table, index, inner, length);
            if (!host) {
                if (!reads_zero(*ref.table, index) || !is_zero(data.subspan(pos, length)))
                    fresh.push_back({index, inner, pos, length});
            } else if (run_len && run_host + run_len == host && run_pos + run_len == pos) {
                run_len += length;
            } else {
                if (run_len) file().write(run_host, data.subspan(run_pos, run_len));
                run_pos = pos;
                run_len = length;
                run_host = host;
            }
            pos += length;
        }
        if (run_len) file().write(run_host, data.subspan(run_pos, run_len));
        for (size_t at = 0; at < fresh.size();) {
            const auto [first, count] = find_free(fresh.size() - at);
            write_new(l1_index, ref, data, std::span<const Piece>(fresh).subspan(at, count), first);
            at += count;
        }
    }

    // Gives the clusters in `items` new places from `first` on.
    void write_new(uint64_t l1_index, const L2Ref& ref, std::span<const uint8_t> data,
                   std::span<const Piece> items, uint64_t first) {
        Bytes buf(items.size() * cluster_);
        for (size_t k = 0; k < items.size(); ++k) {
            const Piece& p = items[k];
            const auto place = std::span<uint8_t>(buf).subspan(k * cluster_, cluster_);
            if (p.length < cluster_) {
                const uint64_t off = (l1_index * l2_entries_ + p.index) << bits_;
                // the last cluster can be partial
                pread(off, place.first(std::min(cluster_, size_ - off)));
            }
            std::memcpy(place.data() + p.inner, data.data() + p.pos, p.length);
        }
        file().write(first << bits_, buf);
        Table& table = *ref.table;
        std::vector<uint64_t> old;
        for (size_t k = 0; k < items.size(); ++k) {
            uint64_t& entry = table[items[k].index * words_];
            old.push_back(entry);
            entry = (first + k) << bits_ | kCopied;
            if (extended_) table[items[k].index * 2 + 1] = kAllSubclusters;
        }
        const uint64_t lo = items.front().index * words_, hi = (items.back().index + 1) * words_;
        file().write(ref.offset + lo * 8,
                     to_bytes(std::span<const uint64_t>(table).subspan(lo, hi - lo)));
        for (const uint64_t entry : old) release_entry(entry);
    }

    void release_entry(uint64_t entry) {
        if (entry & kCompressed) {
            const auto [off, length] = packed_place(entry);
            unpacked_.pop(entry);
            for (uint64_t c = off >> bits_; c <= (off + length - 1) >> bits_; ++c) release(c);
        } else if (entry & kOffsetMask) {
            release(check_data_cluster(entry & kOffsetMask));
        }
    }

    uint32_t version_ = 0, bits_ = 0, refcount_bits_ = 16, snapshots_ = 0;
    uint64_t autoclear_ = 0, cluster_ = 0, words_ = 1, l2_entries_ = 0, sub_ = 0;
    bool zstd_ = false, extended_ = false, has_backing_ = false;
    std::string backing_format_;
    uint64_t l1_size_ = 0, l1_offset_ = 0, rt_offset_ = 0, rt_clusters_ = 0;
    Table l1_, reftable_;
    uint64_t per_block_ = 0, free_hint_ = 0;
    std::unordered_set<uint64_t> metadata_;
    mutable LruCache<Table> tables_;
    mutable LruCache<Bytes> unpacked_;
    LruCache<Bytes> blocks_;
};

}  // namespace

std::shared_ptr<ContainerBlkDev> open_qcow2(const std::string& path, bool read_only,
                                            const BackingOpener& opener) {
    return std::make_shared<Qcow2BlkDev>(path, read_only, opener);
}

}  // namespace amidisk
