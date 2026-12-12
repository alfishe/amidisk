#pragma once
// SFS\0 and AmigaOS 4 SFS\2 engine (read / write / format / check).
// On-disk layout and update rules: doc/sfs2-format.md. Mirrors
// amidisk_python/src/amidisk/fs/sfs.py, including the allocation order.

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "../blkdev/blkdev.h"
#include "../rdb/blocks.h"
#include "meta_cache.h"
#include "volume.h"

namespace amidisk {

class SFSError : public std::runtime_error {
public:
    explicit SFSError(const std::string& msg) : std::runtime_error(msg) {}
};

class SFSEntry {
public:
    std::string name;
    std::string comment;
    uint32_t objectnode = 0;
    uint64_t size = 0;
    uint32_t protect = 0;  // AmigaDOS value (disk stores the low bits inverted)
    uint32_t secs = 0;     // seconds since 1978-01-01
    uint8_t bits = 0;
    uint32_t data = 0;           // first extent, or soft link block
    uint32_t hashtable = 0;      // directories
    uint32_t firstdirblock = 0;  // directories
    uint16_t uid = 0;
    uint16_t gid = 0;
    uint32_t objc_block = 0;
    uint32_t objc_offset = 0;

    bool is_dir() const { return (bits & 0x80) != 0; }
    bool is_link() const { return (bits & 0x40) != 0; }
    bool is_hardlink() const { return (bits & 0x20) != 0; }
    bool is_file() const { return !is_dir() && !is_link(); }
    std::string type_str() const;
    std::string name_str() const { return name; }
};

class SFSVolume : public Volume {
public:
    explicit SFSVolume(std::shared_ptr<BlockDevice> blkdev, uint32_t dos_type = 0x53465300,
                       uint32_t sec_per_blk = 1, uint32_t reserved = 2,
                       std::optional<DosEnvec> env = std::nullopt);

    void open() override;
    std::string get_label() const override { return label_; }
    std::string dos_type_str() const override;
    bool is_read_only() const override { return read_only_; }
    VolumeInfo get_info() const override;
    std::shared_ptr<BlockDevice>& blkdev_ref() override { return blkdev_; }
    std::vector<Entry> list_dir(const std::string& path) override;
    void read_file(const std::string& path,
                   std::function<void(std::span<const uint8_t>)> callback) override;
    CheckReport check(bool deep = false) override;

    void format(const std::string& name, uint32_t dos_type = 0) override;
    void write_file(const std::string& path, std::span<const uint8_t> data,
                    const WriteParams& params = {}) override;
    void mkdir(const std::string& path) override;
    void mkdir_with(const std::string& path, const WriteParams& params) override;
    bool set_date(const std::string& path, int64_t mtime_unix) override;
    void makedirs(const std::string& path) override;
    void delete_path(const std::string& path, bool recursive = false) override;
    void rename(const std::string& old_path, const std::string& new_path) override;
    uint32_t repair(bool apply = true) override;

    // SFS specific
    void make_softlink(const std::string& path, const std::string& target);
    std::string read_softlink(const std::string& path);
    void walk(const std::string& path,
              std::function<void(const std::string&, const SFSEntry&)> callback);
    std::vector<SFSEntry> dir_entries(const SFSEntry& entry);
    SFSEntry resolve(const std::string& path);
    SFSEntry root_entry();
    bool pending_transaction() const { return !replay_.empty(); }
    // Tests: stamp everything with this time (seconds since 1978) instead of now.
    void set_fixed_time(int64_t amiga_secs) { fixed_time_ = amiga_secs; }

private:
    using Buf = meta::Buf;
    using Block = meta::Block;
    friend class SFSChecker;

    struct Variant {
        bool v2 = false;
        uint32_t root_id = 0x53465300;
        uint16_t version = 3;
        uint32_t k = 1;
        uint32_t hdr = 25;
        uint32_t date_off = 20;
        uint32_t bits_off = 24;
        uint32_t leaf_size = 14;
        uint64_t max_extent = 0xFFFF;
        uint64_t max_file = 0xFFFFFFFDULL;
    };
    struct Record { SFSEntry entry; uint32_t length; };
    struct Run { uint32_t start; uint32_t count; };
    struct Step { uint32_t blk; uint32_t index; };
    struct Extent { uint32_t next; uint32_t prev; uint32_t blocks; };
    struct Node { uint32_t data; uint32_t next; uint16_t hash; };
    using Names = std::unordered_map<std::string, uint32_t>;

    std::shared_ptr<BlockDevice> blkdev_;
    uint32_t dos_type_;
    std::optional<DosEnvec> env_;
    uint32_t format_spb_;
    uint32_t reserved_start_;
    uint32_t reserved_end_;
    bool read_only_ = true;
    int64_t fixed_time_ = -1;

    Variant v_;
    uint32_t bs_ = 512;
    uint32_t spb_ = 1;
    uint32_t total_ = 0;
    std::string label_;
    uint32_t datecreated_ = 0;
    bool case_sensitive_ = false;
    uint64_t firstbyte_ = 0;
    uint64_t lastbyte_ = 0;
    uint32_t bitmapbase_ = 0;
    uint32_t adminspacecontainer_ = 0;
    uint32_t rootobjectcontainer_ = 0;
    uint32_t extentbnoderoot_ = 0;
    uint32_t objectnoderoot_ = 0;
    uint32_t freeblocks_ = 0;
    uint32_t deletedblocks_ = 0;
    uint32_t deletedfiles_ = 0;

    meta::Cache cache_;
    std::unordered_map<uint32_t, Names> names_;
    std::vector<Run> frees_;
    std::map<uint32_t, Buf> replay_;
    uint32_t rover_ = 0;

    static Variant variant_for(uint32_t dos_type);
    uint32_t node_shift() const;
    int64_t now() const;
    void reset_state();

    // blocks
    Buf read_raw(uint32_t blk, uint32_t count = 1);
    void write_raw(uint32_t blk, std::span<const uint8_t> data);
    bool checksum_ok(const Buf& raw) const;
    void seal(Buf& raw) const;
    void validate(const Buf& raw, uint32_t blk, uint32_t id) const;
    Block get(uint32_t blk, uint32_t id);
    Block mod(uint32_t blk, uint32_t id);
    Block fresh(uint32_t blk, uint32_t id);
    void commit();
    void require_writable() const;
    void operation(const std::function<void()>& body);
    void write_rootinfo();
    void load_transaction();
    void apply_diff(Buf& buf, std::span<const uint8_t> diff) const;
    void apply_replay();

    // records and directories
    Buf build_record(const std::string& name, uint32_t node, uint32_t protect_disk,
                     uint32_t data, uint64_t size_or_dirblock, uint32_t secs, uint8_t bits,
                     const std::string& comment, uint16_t uid = 0, uint16_t gid = 0) const;
    std::vector<Record> records(uint32_t blk);
    std::vector<uint32_t> containers(uint32_t first);
    SFSEntry entry_of(uint32_t node);
    std::string key(const std::string& name) const;
    Names& dir_names(const SFSEntry& dir);
    std::optional<SFSEntry> lookup(const SFSEntry& dir, const std::string& name);
    uint16_t hash(const std::string& name) const;
    void hash_insert(const SFSEntry& dir, uint32_t node, const std::string& name);
    void hash_remove(const SFSEntry& dir, const SFSEntry& entry);
    void set_firstdirblock(uint32_t node, uint32_t value);
    void touch(uint32_t node);
    uint32_t container_end(uint32_t blk);
    uint32_t add_record(uint32_t dirnode, const std::string& name, const std::string& comment,
                        const Buf& record);
    void remove_record(uint32_t dirnode, const SFSEntry& entry);
    static void check_name(const std::string& name);
    std::pair<SFSEntry, std::string> split_parent(const std::string& path);
    uint32_t create(const SFSEntry& parent, const std::string& name, uint8_t bits,
                    uint32_t protect, const std::string& comment, uint32_t secs,
                    uint32_t data = 0, uint64_t size = 0);
    SFSEntry parent_of(const SFSEntry& entry);
    void remove_object(const SFSEntry& parent, SFSEntry entry, bool recursive, int depth);

    // object nodes
    struct NodePos { std::vector<Step> path; uint32_t blk; uint32_t off; };
    NodePos node_descend(uint32_t node);
    Node get_node(uint32_t node);
    void set_node(uint32_t node, const Node& value);
    uint32_t alloc_node(uint32_t data);
    void mark_node_full(const std::vector<Step>& path);
    void add_node_level();
    void free_node(uint32_t node);

    // bitmap and admin space
    uint32_t bitmap_count() const;
    void free_runs(uint32_t start, const uint64_t& enough,
                   const std::function<bool(uint32_t, uint32_t)>& visit);
    void mark(uint32_t start, uint32_t count, bool free);
    std::vector<Run> alloc_data(uint64_t count);
    std::vector<uint32_t> admin_containers();
    uint32_t alloc_admin();
    void free_admin(uint32_t blk);

    // extent B-tree
    struct BHead { Block raw; uint32_t count; bool leaf; uint32_t size; };
    struct BPos { std::vector<Step> path; uint32_t blk; int index; };
    BHead bhead(uint32_t blk);
    static uint32_t bpick(const Buf& raw, uint32_t count, uint32_t size, uint32_t key);
    BPos bdescend(uint32_t key);
    Extent extent(uint32_t key);
    void extent_insert(uint32_t key, uint32_t next, uint32_t prev, uint32_t blocks);
    void bput(uint32_t blk, uint32_t key, const Buf& entry);
    void bsplit(std::vector<Step> path, uint32_t blk);
    void bremove(uint32_t blk, uint32_t index);
    void extent_delete(uint32_t key);
    void brebalance(std::vector<Step> path, uint32_t blk);

    // file data
    std::vector<Run> chain(const SFSEntry& entry);
    void read_data(const SFSEntry& entry,
                   const std::function<void(std::span<const uint8_t>)>& callback);
    SFSEntry file_entry(const std::string& path);
};

}  // namespace amidisk
