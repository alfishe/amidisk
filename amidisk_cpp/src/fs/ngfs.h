#pragma once
// NGFS ('NGF\0', AmigaOS 4 NGFileSystem) engine: read / write / format / check.
// On-disk layout and update rules: doc/ngfs-format.md. Mirrors
// amidisk_python/src/amidisk/fs/ngfs.py, including the allocation order.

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

class NGFSError : public std::runtime_error {
public:
    explicit NGFSError(const std::string& msg) : std::runtime_error(msg) {}
};

// A directory entry. `blk` is the listed object; for hard links `target` is the
// object that holds the content.
struct NGFSEntry {
    std::string name;
    std::string comment;
    uint64_t blk = 0;
    uint16_t type = 0;
    uint64_t target = 0;
    uint16_t target_type = 0;
    uint64_t size = 0;
    uint32_t protect = 0;
    uint32_t uid = 0;
    uint32_t gid = 0;
    int64_t secs = 0;  // seconds since 1978-01-01
    uint64_t parent = 0;

    bool is_dir() const { return target_type == 0x0002; }
    bool is_file() const { return target_type == 0x0001; }
    bool is_link() const { return type == 0x0100; }  // soft links only
    bool is_hardlink() const { return type == 0x0101 || type == 0x0102; }
};

// Placement of bitmap, journal and root directory.
struct NGFSLayout {
    uint64_t first_alloc = 0;
    uint32_t longs = 0;
    uint32_t bpm = 0;
    uint32_t n = 0;
    uint32_t r = 0;
    uint64_t bitmap = 0;
    uint64_t journal = 0;
    uint64_t rootdir = 0;
};

uint32_t ngfs_block_size_for(uint64_t size_bytes, uint32_t sector = 512);
NGFSLayout ngfs_layout(uint64_t total, uint32_t bs, uint32_t root_no);
uint64_t ngfs_map_first(uint32_t index, const NGFSLayout& lay);
std::string ngfs_name_key(const std::string& name);

class NGFSVolume : public Volume {
public:
    explicit NGFSVolume(std::shared_ptr<BlockDevice> blkdev, uint32_t reserved = 2,
                        std::optional<DosEnvec> env = std::nullopt);

    void open() override;
    std::string get_label() const override { return label_; }
    uint32_t name_limit() const override { return 254; }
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

    // NGFS specific
    NGFSEntry resolve(const std::string& path);
    void walk(const std::string& path,
              std::function<void(const std::string&, const NGFSEntry&)> callback);
    void set_comment(const std::string& path, const std::string& comment);
    void make_softlink(const std::string& path, const std::string& target);
    void make_hardlink(const std::string& path, const std::string& target);
    std::string read_softlink(const std::string& path);
    uint64_t free_blocks();
    uint32_t block_size() const { return bs_; }
    bool pending_transaction() const { return !replay_.empty(); }
    // Tests: stamp everything with this time (seconds since 1978) instead of now.
    void set_fixed_time(int64_t amiga_secs) { fixed_time_ = amiga_secs; }

private:
    using Buf = meta::Buf;
    using Block = meta::Block;
    friend class NGFSChecker;

    struct Run { uint64_t start; uint64_t count; };
    struct ChainBlock { uint64_t blk; uint32_t base; Block raw; };
    struct ExtentBlock { uint64_t blk; Block raw; uint32_t base; uint32_t max; uint32_t used; };
    using Names = std::unordered_map<std::string, uint64_t>;

    std::shared_ptr<BlockDevice> blkdev_;
    uint32_t reserved_;
    std::optional<DosEnvec> env_;
    bool read_only_ = true;
    int64_t fixed_time_ = -1;

    uint32_t bs_ = 512;
    uint32_t spb_ = 1;
    uint64_t total_ = 0;
    uint64_t root_no_ = 2;
    std::string label_;
    uint64_t last_alloc_ = 0;
    NGFSLayout lay_;
    uint32_t journal_blocks_ = 0;
    std::map<std::string, std::string> params_;

    meta::Cache cache_;
    std::unordered_map<uint64_t, Names> names_;
    std::vector<Run> frees_;
    std::map<uint64_t, Buf> replay_;
    std::vector<std::pair<uint64_t, Buf>> heads_;
    std::unordered_map<uint32_t, uint64_t> map_free_;

    int64_t now() const;
    void reset_state();

    // blocks
    Buf read_raw(uint64_t blk, uint64_t count = 1);
    void write_raw(uint64_t blk, std::span<const uint8_t> data);
    Block load(uint64_t blk);
    Block get(uint64_t blk, std::initializer_list<uint16_t> types);
    Block mod(uint64_t blk, std::initializer_list<uint16_t> types);
    Buf blank(uint64_t blk, uint64_t parent, uint16_t type) const;
    Block fresh(uint64_t blk, uint64_t parent, uint16_t type);
    static void seal(Buf& raw);
    void write_sealed(uint64_t blk, Buf& raw);
    void commit();
    void require_writable() const;
    void operation(const std::function<void()>& body);
    void load_journal();
    void apply_journal();

    // bitmap
    struct Map { Block raw; uint64_t first; uint32_t nbits; uint32_t longs; };
    uint32_t map_index(uint64_t blk) const;
    Map map_at(uint32_t i);
    uint64_t map_free(uint32_t i);
    void mark(uint64_t start, uint64_t count, bool used);
    std::vector<Run> alloc(uint64_t count, uint64_t hint);
    uint64_t alloc_one(uint64_t hint) { return alloc(1, hint)[0].start; }
    void free_later(uint64_t start, uint64_t count = 1) { frees_.push_back({start, count}); }

    // objects and directories
    Block obj(uint64_t blk);
    static std::string name_of(const Buf& raw);
    std::string comment_of(const Buf& raw);
    std::pair<uint64_t, Block> target_of(uint64_t blk);
    NGFSEntry entry_of(uint64_t blk, uint64_t parent);
    NGFSEntry root_entry();
    std::vector<ChainBlock> dir_chain(uint64_t dirblk);
    std::vector<uint64_t> children(uint64_t dirblk);
    Names& dir_names(uint64_t dirblk);
    std::vector<NGFSEntry> entries(const NGFSEntry& dir);

    // file data
    std::vector<ExtentBlock> extent_blocks(uint64_t blk);
    std::vector<Run> extents(uint64_t blk);
    NGFSEntry file_entry(const std::string& path);
    void read_data(uint64_t blk, uint64_t size, const std::string& name,
                   const std::function<void(std::span<const uint8_t>)>& callback);
    void release_extents(uint64_t blk);
    void store_extents(uint64_t blk, const std::vector<Run>& runs);
    void write_data(uint64_t blk, std::span<const uint8_t> data);

    // updates
    void touch(uint64_t blk, bool parents = true);
    void insert(uint64_t dirblk, uint64_t child);
    void remove(uint64_t dirblk, uint64_t child);
    void set_name(uint64_t blk, const std::string& name);
    void put_comment(uint64_t blk, const std::string& comment);
    static void check_name(const std::string& name);
    std::pair<uint64_t, std::string> split_parent(const std::string& path);
    std::optional<uint64_t> exists(uint64_t dirblk, const std::string& name);
    uint64_t create(uint64_t dirblk, const std::string& name, uint16_t type, uint32_t protect,
                    int64_t stamp);
    bool is_inside(uint64_t dirblk, uint64_t ancestor);
    void forget(uint64_t dirblk, uint64_t blk);
    void remove_object(uint64_t dirblk, uint64_t blk, bool recursive, int depth);
};

}  // namespace amidisk
