#pragma once

// Layered volumes: Amiga disks composed from host folders
// (doc/layered-volumes-design.md).  Phase C1: descriptor, folder layers,
// union, image build for every file system amidisk writes.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace amidisk {
class Volume;
class DiskImage;
class BlockDevice;
class OverlayBlockDevice;
}  // namespace amidisk

namespace amidisk::compose {

class ComposeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// ---- descriptor ------------------------------------------------------------

struct LayerSpec {
    std::string name;
    std::string folder;                 // host folder (absolute after parsing)
    std::string image;                  // or: an image file (HDF/ADF/VHD) ...
    std::string partition;              // ... and its partition (drive name, label, index; "" = first)
    std::string archive;                // or: an archive (tar, tar.gz, LHA, ZIP, 7z, RAR),
    std::string stage_dir;              //     unpacked into a scratch volume here
    std::string mount;                  // Amiga sub-path the layer lands in ("" = root)
    std::string from;                   // sub-path of the source taken ("" = all)
    std::vector<std::string> include;   // globs on Amiga paths relative to the partition root
    std::vector<std::string> exclude;
    std::vector<std::string> whiteout;  // paths removed from lower layers
    std::vector<std::string> opaque;    // directories whose lower content is hidden
    bool conflict_error = false;        // "conflict": "error" (default "shadow")
    // phase C5: the guest's changes are written back into this folder layer
    bool writable = false;
    enum class OnDelete { Whiteout, Delete, Trash, Ignore };
    OnDelete on_delete = OnDelete::Whiteout;
};

struct PartitionSpec {
    std::string name = "DH0";           // drive name (RDB) / volume name
    std::string label = "Empty";
    uint32_t dos_type = 0x444F5303;     // DOS\3
    uint32_t block_size = 512;
    bool bootable = false;
    int32_t boot_pri = 0;
    uint64_t size = 0;                  // bytes; 0 = the rest of the disk
    std::string bootblock;              // "1x", "2x3x" or a file (DOS\n volumes only)
    struct Driver {
        std::string path;               // hunk executable embedded into the RDB (FSHD/LSEG)
        uint32_t dos_type = 0;          // 0 = the partition's
        std::optional<std::pair<uint16_t, uint16_t>> version;
    };
    std::optional<Driver> fs_driver;
    bool utc = false;                   // host times taken as Amiga time ("timezone": "utc");
                                        // default: local wall clock, as amidisk put/extract
    std::vector<LayerSpec> layers;
};

enum class DiskKind { Rdb, Single, Adf };

struct DiskSpec {
    DiskKind kind = DiskKind::Rdb;
    uint64_t size = 0;                  // bytes (ADF: from adf_hd)
    bool adf_hd = false;
    uint32_t heads = 0;                 // 0 = amidisk's default
    uint32_t sectors = 63;
    std::optional<int64_t> fixed_time;  // Unix seconds; every date the build writes
    std::vector<PartitionSpec> partitions;
    std::string base_dir;               // the descriptor's folder
    std::string descriptor_path;        // the descriptor file ("" when parsed from text)

    // What happens to the guest's writes after a session (phase C4).
    enum class Session { Discard, Delta, Flat, WriteBack };
    struct Writes {
        Session session = Session::Discard;
        std::string delta;              // default: <descriptor>.delta
        std::string flat;               // default: <descriptor>.flat.hdf
    } writes;
};

// Parse a descriptor (JSON text, or YAML text when `yaml`: the subset in
// compose/yaml.h); paths are resolved against base_dir.
DiskSpec parse_descriptor(const std::string& text, const std::string& base_dir, bool yaml = false);
// *.yaml / *.yml files are YAML, everything else JSON.
DiskSpec load_descriptor(const std::string& path);
bool is_yaml_descriptor(const std::string& path);

// ---- names -----------------------------------------------------------------

// How the target file system compares and limits names.
struct NameRules {
    bool international = true;          // Latin-1 case folding (DOS\2+, PFS3, SFS, NGFS)
    uint32_t max_len = 30;
    // Root entries the file system makes itself when it is formatted (NGFS
    // ".restored", SFS and PFS3 ".recycled"): a source's copy is skipped.
    std::vector<std::string> reserved;

    static NameRules for_dos_type(uint32_t dos_type);
    std::string key(const std::string& amiga_name) const;   // equivalence key
};

// ---- merged tree -----------------------------------------------------------

struct Node {
    std::string name;                   // Amiga name (Latin-1 bytes)
    bool is_dir = false;
    std::string host_path;              // file content (UTF-8 host path); dirs: the last source
    uint64_t size = 0;
    int64_t mtime = 0;                  // Unix seconds
    uint32_t protect = 0;
    std::string comment;
    std::string softlink;               // a soft link to this target (Latin-1) when set
    int layer = -1;                     // index of the layer that supplied it
    std::string src_path;               // image layers: the Amiga path in the source volume
    std::map<std::string, std::unique_ptr<Node>> children;   // by NameRules::key

    Node* child(const NameRules& rules, const std::string& name) const;
};

struct UnionReport {
    std::vector<std::string> lines;     // "shadow DH0:path (layer a over b)" etc.
    uint32_t files = 0, dirs = 0;
    uint64_t bytes = 0;
};

// Image layers' open volumes, kept from the union to the build.
class Sources {
public:
    Sources();
    ~Sources();
    Volume& volume(int layer, const LayerSpec& l);   // opens on first use
    Volume* opened(int layer) const;

private:
    struct Open;
    std::map<int, std::unique_ptr<Open>> open_;
};

// Merge a partition's layers (bottom first).  Throws ComposeError on an
// error-policy conflict or an unreadable source.
std::unique_ptr<Node> build_union(const PartitionSpec& part, const NameRules& rules,
                                  UnionReport& report, Sources* sources = nullptr);

// Soft links through the engines that store them (NGFS, SFS); false when
// the target file system has none in amidisk.
bool make_softlink(Volume& vol, const std::string& path, const std::string& target);
std::optional<std::string> read_softlink(Volume& vol, const std::string& path);

// A host symlink's target in AmigaDOS form: "../" -> "/", "./" dropped;
// nullopt for an absolute target (no Amiga meaning).
std::optional<std::string> amiga_link_target(const std::string& host_target);

// Children in build order: byte-wise by Amiga name.
std::vector<const Node*> ordered_children(const Node& dir);

// ---- build -----------------------------------------------------------------

struct BuildOptions {
    bool force = false;                 // overwrite an existing image
    bool check = true;                  // run the engine's check() afterwards
    std::function<void(const std::string&)> log;
};

struct BuildResult {
    std::vector<UnionReport> reports;   // per partition
    uint64_t image_size = 0;
};

BuildResult build_image(const DiskSpec& spec, const std::string& image_path,
                        const BuildOptions& options = {});

// ---- cache and runtime (phase C3) ------------------------------------------

// Bumped when a change of this module or the engines makes old builds stale.
inline constexpr const char* kComposeFormat = "amicompose-1";

// md5 of the normalised descriptor and of a scan of every input (folder
// trees: paths, sizes, dates, sidecar contents; images, archives, boot
// blocks, drivers: size and date).  Equal keys: equal images.
std::string content_key(const DiskSpec& spec);

// The base image for `spec` in cache_dir ("" = <descriptor folder>/.amicompose-cache),
// built when no image with its key is there.  Returns the image path.
std::string build_cached(const DiskSpec& spec, const std::string& cache_dir = "",
                         const BuildOptions& options = {}, bool* built = nullptr);

// The composed disk at run time: the cached base image, read-only, with the
// guest's writes in a session layer (RAM, then a spill file); the base is
// never written.
std::shared_ptr<amidisk::BlockDevice> open_composed(const DiskSpec& spec,
                                                    const std::string& cache_dir = "");

// A session over a composed disk (phase C4): the cached base read-only,
// the guest's writes in an overlay.  With writes.session "delta" an earlier
// delta file is loaded at open -- only onto the base it was made for.
// ---- write-back (phase C5) --------------------------------------------------

struct WritebackOptions {
    bool dry_run = false;               // plan only
    std::string journal;                // append the plan here ("" = none)
    std::function<void(const std::string&)> log;
};

struct WritebackResult {
    std::vector<std::string> plan;      // one line per operation, "skip ..." for those not applied
    uint32_t applied = 0, skipped = 0;
};

// Write the guest's changes back into the writable folder layers: diff the
// session (any device holding base + the guest's writes) against the base
// image, attribute each change to its layer and apply it as file operations
// in the partition's topmost writable layer (§3.6).  The base must be the
// image of the current inputs (content_key equal): otherwise ComposeError.
WritebackResult write_back(const DiskSpec& spec, const std::string& base_image,
                           const std::shared_ptr<amidisk::BlockDevice>& session,
                           const WritebackOptions& options = {});

class ComposedSession {
public:
    ComposedSession(const DiskSpec& spec, const std::string& cache_dir = "");
    ~ComposedSession();

    std::shared_ptr<amidisk::BlockDevice> device() const;
    const std::string& key() const { return key_; }
    const std::string& base_image() const { return base_; }
    uint64_t restored_blocks() const { return restored_; }   // sectors from a delta
    uint64_t dirty_blocks() const;

    // The session's sectors (all of them, a loaded delta included).
    void save_delta(const std::string& path) const;
    // base + session as a new image
    void flatten(const std::string& path) const;
    // The guest's changes into the writable layers (the key must still hold).
    WritebackResult write_back(const WritebackOptions& options = {}) const;
    // What writes.session says: discard, save the delta, flatten or write back.
    // Returns the file written ("" for discard).
    std::string finish();

    std::string delta_path() const;
    std::string flat_path() const;

private:
    DiskSpec spec_;
    std::string key_, base_;
    std::shared_ptr<amidisk::OverlayBlockDevice> overlay_;
    uint64_t restored_ = 0;
};

// Glob on Amiga paths: '*' and '?' within a name, '**' across '/';
// case folded as the rules say.
bool glob_match(const std::string& pattern, const std::string& path, const NameRules& rules);

}  // namespace amidisk::compose
