#include "compose/compose.h"
#include "compose/internal.h"
#include "compose/hostpath.h"
#include "compose/sidecar.h"

#include "cli_util.h"
#include "commands.h"
#include "fs/volume.h"
#include "image.h"
#include "fs/ngfs.h"
#include "fs/sfs.h"
#include "blkdev/blkdev.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>

namespace amidisk::compose {

namespace stdfs = std::filesystem;

// ---- names -----------------------------------------------------------------

NameRules NameRules::for_dos_type(uint32_t dos_type) {
    NameRules r;
    const uint32_t prefix = dos_type & 0xFFFFFF00u, v = dos_type & 0xFF;
    if (prefix == 0x444F5300u) {                    // DOS\n
        r.international = v >= 2;                   // DOS\0/\1: ASCII only
        r.max_len = v >= 6 ? 107 : 30;              // DOS\6/\7: long names
    } else if (prefix == 0x4E474600u) {             // NGF\n
        r.max_len = 254;
        r.reserved = {".restored"};                 // [code: amidisk fs/ngfs.cpp format]
    } else {                                        // PFS\n, PDS\n, AFS\n, SFS\n
        r.max_len = 107;
        r.reserved = {".recycled"};                 // [code: fs/sfs.cpp, PFS3's deldir]
    }
    return r;
}

// The FFS hash's toupper: ASCII, and Latin-1 0xE0-0xFE (not 0xF7) in
// international mode [code: amidisk fs/ffs.cpp, the AmigaOS dos.library rule].
std::string NameRules::key(const std::string& name) const {
    std::string k = name;
    for (auto& ch : k) {
        const uint8_t c = uint8_t(ch);
        if (c >= 'a' && c <= 'z') ch = char(c - 32);
        else if (international && c >= 0xE0 && c <= 0xFE && c != 0xF7) ch = char(c - 32);
    }
    return k;
}

Node* Node::child(const NameRules& rules, const std::string& n) const {
    auto it = children.find(rules.key(n));
    return it == children.end() ? nullptr : it->second.get();
}

std::vector<const Node*> ordered_children(const Node& dir) {
    std::vector<const Node*> v;
    for (const auto& [k, c] : dir.children) v.push_back(c.get());
    std::sort(v.begin(), v.end(), [](const Node* a, const Node* b) { return a->name < b->name; });
    return v;
}

// ---- links -----------------------------------------------------------------

bool make_softlink(Volume& vol, const std::string& path, const std::string& target) {
    if (auto* n = dynamic_cast<NGFSVolume*>(&vol)) {
        n->make_softlink(path, target);
        return true;
    }
    if (auto* f = dynamic_cast<SFSVolume*>(&vol)) {
        f->make_softlink(path, target);
        return true;
    }
    return false;
}

std::optional<std::string> read_softlink(Volume& vol, const std::string& path) {
    try {
        if (auto* n = dynamic_cast<NGFSVolume*>(&vol)) return n->read_softlink(path);
        if (auto* f = dynamic_cast<SFSVolume*>(&vol)) return f->read_softlink(path);
    } catch (const std::exception&) {
        // a hard link, or no link at all
    }
    return std::nullopt;
}

std::optional<std::string> amiga_link_target(const std::string& host) {
    if (host.empty() || host[0] == '/' || (host.size() > 1 && host[1] == ':')) return std::nullopt;
    std::string t, rest = host;
    for (;;) {
        if (rest.rfind("../", 0) == 0) {
            t += '/';
            rest.erase(0, 3);
        } else if (rest.rfind("./", 0) == 0) {
            rest.erase(0, 2);
        } else if (rest == "..") {
            t += '/';
            rest.clear();
        } else {
            break;
        }
    }
    return t + utf8_to_amiga(rest);
}

// ---- glob ------------------------------------------------------------------

namespace {

bool glob_rec(const std::string& p, size_t pi, const std::string& s, size_t si) {
    while (pi < p.size()) {
        if (p.compare(pi, 2, "**") == 0) {
            pi += 2;
            if (pi < p.size() && p[pi] == '/') ++pi;      // "**/" also matches zero dirs
            for (size_t k = si; k <= s.size(); ++k)
                if (glob_rec(p, pi, s, k)) return true;
            return false;
        }
        if (p[pi] == '*') {
            ++pi;
            for (size_t k = si; k <= s.size(); ++k) {
                if (glob_rec(p, pi, s, k)) return true;
                if (k < s.size() && s[k] == '/') break;
            }
            return false;
        }
        if (si >= s.size()) return false;
        if (p[pi] == '?') {
            if (s[si] == '/') return false;
        } else if (p[pi] != s[si]) {
            return false;
        }
        ++pi;
        ++si;
    }
    return si == s.size();
}

}  // namespace

bool glob_match(const std::string& pattern, const std::string& path, const NameRules& rules) {
    return glob_rec(rules.key(utf8_to_amiga(pattern)), 0, rules.key(path), 0);
}

// ---- folder scan + union ---------------------------------------------------

int64_t host_mtime(const stdfs::path& p) {
#ifdef _WIN32
    struct _stat64 st{};
    if (_wstat64(p.c_str(), &st) != 0) return 0;
    return int64_t(st.st_mtime);
#else
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return 0;
    return int64_t(st.st_mtime);
#endif
}

// An Amiga stamp is local wall-clock time, carried as if it were UTC
// [code: amidisk commands.cpp amiga_from_host_time / host_from_amiga_time].
int64_t amiga_from_host(int64_t t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
#ifdef _WIN32
    if (localtime_s(&tm, &tt) != 0) return t;
    return _mkgmtime(&tm);
#else
    if (!localtime_r(&tt, &tm)) return t;
    return timegm(&tm);
#endif
}

int64_t host_from_amiga(int64_t t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &tt) != 0) return t;
#else
    if (!gmtime_r(&tt, &tm)) return t;
#endif
    tm.tm_isdst = -1;
    return std::mktime(&tm);
}

// Host files that never belong to an Amiga volume: metadata sidecars and
// the host's own litter.
bool service_file(const std::string& n) {
    if (n == "_UAEFSDB.___" || n == ".amimeta.json" || n == ".DS_Store" || n == "Thumbs.db" ||
        n == "desktop.ini" || n == kWhiteoutFile || n == kTrashFolder)
        return true;
    if (n.size() > 5 && n.compare(n.size() - 5, 5, ".uaem") == 0) return true;
    if (n.rfind("._", 0) == 0) return true;               // AppleDouble
    return false;
}

std::vector<std::string> split(const std::string& path) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : path) {
        if (c == '/') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::vector<std::string> whiteout_file(const stdfs::path& dir) {
    std::vector<std::string> out;
    std::ifstream in(dir / kWhiteoutFile);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::string p = utf8_to_amiga(line);
        while (!p.empty() && p.front() == '/') p.erase(p.begin());
        while (!p.empty() && p.back() == '/') p.pop_back();
        if (!p.empty()) out.push_back(p);
    }
    return out;
}

namespace {

struct Ctx {
    const PartitionSpec& part;
    const NameRules& rules;
    UnionReport& report;
    int layer;
    std::string lname(int i) const { return part.layers[size_t(i)].name; }
    int64_t host_time(int64_t t) const { return part.utc ? t : amiga_from_host(t); }
    // archive layers come through amidisk's import, which made them local
    int64_t staged_time(int64_t t) const {
        return part.utc && !part.layers[size_t(layer)].archive.empty() ? host_from_amiga(t) : t;
    }
    void note(const std::string& s) { report.lines.push_back(s); }
};

Node* ensure_dir(Node& root, const std::vector<std::string>& parts, Ctx& ctx) {
    Node* cur = &root;
    for (const auto& n : parts) {
        Node* c = cur->child(ctx.rules, n);
        if (c && !c->is_dir) {
            ctx.note("replace " + ctx.part.name + ":" + amiga_to_utf8(n) + " (a file) with a directory (layer " +
                     ctx.lname(ctx.layer) + ")");
            cur->children.erase(ctx.rules.key(n));
            c = nullptr;
        }
        if (!c) {
            auto d = std::make_unique<Node>();
            d->name = n;
            d->is_dir = true;
            d->layer = ctx.layer;
            c = d.get();
            cur->children[ctx.rules.key(n)] = std::move(d);
        }
        cur = c;
    }
    return cur;
}

Node* find(Node& root, const std::vector<std::string>& parts, const NameRules& rules) {
    Node* cur = &root;
    for (const auto& n : parts) {
        if (!cur->is_dir) return nullptr;
        cur = cur->child(rules, n);
        if (!cur) return nullptr;
    }
    return cur;
}

bool included(const LayerSpec& l, const std::string& rel, bool is_dir, const NameRules& rules) {
    for (const auto& x : l.exclude)
        if (glob_match(x, rel, rules)) return false;
    if (is_dir || l.include.empty()) return true;
    for (const auto& x : l.include)
        if (glob_match(x, rel, rules)) return true;
    return false;
}

// Overlay host folder `dir` onto merged directory `into` (Amiga path `rel`).
void overlay(const stdfs::path& dir, Node& into, const std::string& rel, Ctx& ctx) {
    const LayerSpec& l = ctx.part.layers[size_t(ctx.layer)];
    std::error_code ec;
    std::vector<stdfs::directory_entry> entries;
    for (const auto& e : stdfs::directory_iterator(dir, ec)) entries.push_back(e);
    if (ec) throw ComposeError("cannot read " + from_path(dir) + ": " + ec.message());
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.path().filename() < b.path().filename(); });

    std::map<std::string, std::string> seen;           // key -> name, within this layer
    const std::map<std::string, Meta> metas = load_folder_meta(dir);
    for (const auto& e : entries) {
        const std::string host_name = from_path(e.path().filename());
        if (service_file(host_name)) continue;
        Meta meta;
        if (auto it = metas.find(host_name); it != metas.end()) meta = it->second;
        const std::string name = meta.amiga_name ? *meta.amiga_name : utf8_to_amiga(host_name);
        const std::string shown = ctx.part.name + ":" + (rel.empty() ? "" : amiga_to_utf8(rel) + "/") + host_name;
        bool bad = name.find(':') != std::string::npos || name.find('/') != std::string::npos;
        for (unsigned char c : name) bad |= c < 0x20;
        if (bad) {
            ctx.note("skip " + shown + ": not a valid Amiga name");
            continue;
        }
        if (name.size() > ctx.rules.max_len) {
            ctx.note("skip " + shown + ": longer than " + std::to_string(ctx.rules.max_len) +
                     " bytes");
            continue;
        }
        const std::string key = ctx.rules.key(name);
        if (rel.empty() && std::any_of(ctx.rules.reserved.begin(), ctx.rules.reserved.end(),
                                       [&](const std::string& r) { return ctx.rules.key(r) == key; })) {
            ctx.note("skip " + shown + ": the file system makes its own");
            continue;
        }
        if (auto it = seen.find(key); it != seen.end()) {
            const std::string msg = "conflict " + shown + ": same name as '" +
                                    amiga_to_utf8(it->second) + "' in layer " + l.name;
            if (l.conflict_error) throw ComposeError(msg);
            ctx.note(msg + " (kept the first)");
            continue;
        }
        seen[key] = name;

        if (e.is_symlink(ec)) {
            const auto target = amiga_link_target(from_path(stdfs::read_symlink(e.path(), ec)));
            if (target) {
                Node* old = into.child(ctx.rules, name);
                if (old) {
                    ctx.note(std::string(old->is_dir ? "replace " : "shadow ") + shown +
                             " (a link of layer " + l.name + ")");
                    into.children.erase(key);
                }
                auto n = std::make_unique<Node>();
                n->name = name;
                n->layer = ctx.layer;
                n->softlink = *target;
                n->mtime = meta.mtime ? *meta.mtime : ctx.host_time(host_mtime(e.path()));
                into.children[key] = std::move(n);
                continue;
            }
            ctx.note("follow " + shown + ": a link to an absolute host path is copied");
        }
        const bool is_dir = e.is_directory(ec);
        if (!is_dir && !e.is_regular_file(ec)) {
            ctx.note("skip " + shown + ": not a file or folder");
            continue;
        }
        const std::string child_rel = rel.empty() ? name : rel + "/" + name;
        if (!included(l, child_rel, is_dir, ctx.rules)) continue;

        Node* old = into.child(ctx.rules, name);
        if (is_dir) {
            if (old && !old->is_dir) {
                ctx.note("replace " + shown + " (a file of layer " + ctx.lname(old->layer) +
                         ") with a directory");
                into.children.erase(key);
                old = nullptr;
            }
            Node* d = old;
            const bool created = !d;
            if (!d) {
                auto n = std::make_unique<Node>();
                n->name = name;
                n->is_dir = true;
                d = n.get();
                into.children[key] = std::move(n);
            }
            d->layer = ctx.layer;
            d->host_path = from_path(e.path());
            d->mtime = meta.mtime ? *meta.mtime : ctx.host_time(host_mtime(e.path()));
            d->protect = meta.protect.value_or(0);
            d->comment = meta.comment.value_or("");
            overlay(e.path(), *d, child_rel, ctx);
            // a folder only walked for an include filter that took nothing from it
            if (created && !l.include.empty() && d->children.empty()) into.children.erase(key);
        } else {
            if (old) {
                ctx.note(std::string(old->is_dir ? "replace " : "shadow ") + shown + " (layer " +
                         l.name + " over " + ctx.lname(old->layer) + ")");
                into.children.erase(key);
            }
            auto n = std::make_unique<Node>();
            n->name = name;
            n->layer = ctx.layer;
            n->host_path = from_path(e.path());
            n->size = e.file_size(ec);
            n->mtime = meta.mtime ? *meta.mtime : ctx.host_time(host_mtime(e.path()));
            n->protect = meta.protect.value_or(0);
            n->comment = meta.comment.value_or("");
            n->softlink = meta.softlink.value_or("");
            into.children[key] = std::move(n);
        }
    }
}

// Overlay directory `src` of an image volume onto merged directory `into`.
void overlay_image(Volume& vol, const std::string& src, Node& into, const std::string& rel,
                   Ctx& ctx) {
    const LayerSpec& l = ctx.part.layers[size_t(ctx.layer)];
    std::vector<Entry> entries = vol.list_dir(src);
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.name < b.name; });
    for (const Entry& e : entries) {
        const std::string name = e.name_str();
        const std::string src_path = src.empty() ? name : src + "/" + name;
        const std::string shown = ctx.part.name + ":" + amiga_to_utf8(rel.empty() ? name : rel + "/" + name);
        if (src.empty() && e.is_dir() && (name == ".recycled" || name == ".restored")) continue;
        std::optional<std::string> link;
        if (e.is_link()) {
            link = read_softlink(vol, src_path);
            if (!link) {
                ctx.note("skip " + shown + ": a hard link (layer " + l.name + ")");
                continue;
            }
        }
        if (name.size() > ctx.rules.max_len) {
            ctx.note("skip " + shown + ": longer than " + std::to_string(ctx.rules.max_len) + " bytes");
            continue;
        }
        const std::string key = ctx.rules.key(name);
        if (rel.empty() && std::any_of(ctx.rules.reserved.begin(), ctx.rules.reserved.end(),
                                       [&](const std::string& r) { return ctx.rules.key(r) == key; })) {
            ctx.note("skip " + shown + ": the file system makes its own");
            continue;
        }
        const std::string child_rel = rel.empty() ? name : rel + "/" + name;
        if (!included(l, child_rel, e.is_dir(), ctx.rules)) continue;
        Node* old = into.child(ctx.rules, name);
        if (link) {
            if (old) {
                ctx.note(std::string(old->is_dir ? "replace " : "shadow ") + shown +
                         " (a link of layer " + l.name + ")");
                into.children.erase(key);
            }
            auto n = std::make_unique<Node>();
            n->name = name;
            n->layer = ctx.layer;
            n->softlink = *link;
            n->mtime = ctx.staged_time(e.mtime_unix);
            into.children[key] = std::move(n);
            continue;
        }
        if (e.is_dir()) {
            if (old && !old->is_dir) {
                ctx.note("replace " + shown + " (a file of layer " + ctx.lname(old->layer) +
                         ") with a directory");
                into.children.erase(key);
                old = nullptr;
            }
            Node* d = old;
            const bool created = !d;
            if (!d) {
                auto n = std::make_unique<Node>();
                n->name = name;
                n->is_dir = true;
                d = n.get();
                into.children[key] = std::move(n);
            }
            d->layer = ctx.layer;
            d->src_path = src_path;
            d->mtime = ctx.staged_time(e.mtime_unix);
            d->protect = e.protect;
            d->comment = e.comment_str();
            overlay_image(vol, src_path, *d, child_rel, ctx);
            if (created && !l.include.empty() && d->children.empty()) into.children.erase(key);
        } else {
            if (old) {
                ctx.note(std::string(old->is_dir ? "replace " : "shadow ") + shown + " (layer " +
                         l.name + " over " + ctx.lname(old->layer) + ")");
                into.children.erase(key);
            }
            auto n = std::make_unique<Node>();
            n->name = name;
            n->layer = ctx.layer;
            n->src_path = src_path;
            n->size = e.size;
            n->mtime = ctx.staged_time(e.mtime_unix);
            n->protect = e.protect;
            n->comment = e.comment_str();
            into.children[key] = std::move(n);
        }
    }
}

void count(const Node& n, UnionReport& r) {
    for (const auto& [k, c] : n.children) {
        if (c->is_dir) {
            ++r.dirs;
            count(*c, r);
        } else {
            ++r.files;
            r.bytes += c->size;
        }
    }
}

}  // namespace

struct Sources::Open {
    std::unique_ptr<DiskImage> image;
    Volume* volume = nullptr;
    std::string stage;                  // a scratch image to remove
    ~Open() {
        image.reset();
        std::error_code ec;
        if (!stage.empty()) stdfs::remove(to_path(stage), ec);
    }
};

Sources::Sources() = default;
Sources::~Sources() = default;

namespace {

// An archive unpacked into a scratch NGFS volume (254-byte names, dates kept)
// by the same code as `amidisk put`: tar, tar.gz, LHA, ZIP, 7z, RAR.
std::string stage_archive(const LayerSpec& l, int layer) {
    std::error_code ec;
    stdfs::create_directories(to_path(l.stage_dir), ec);
    const stdfs::path p = to_path(l.stage_dir) /
                          ("stage-" + std::to_string(layer) + "-" +
                           std::to_string(std::hash<std::string>{}(l.archive)) + ".hdf");
    {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f) throw ComposeError("cannot create " + from_path(p));
    }
    stdfs::resize_file(p, 4ull << 30);               // sparse
    auto vol = create_engine_for_dostype(open_blkdev(from_path(p), false), 0x4E474600u);
    vol->format("Stage", 0x4E474600u);
    vol->open();
    if (!cli::put_archive(*vol, l.archive, ""))
        throw ComposeError(l.archive + " is not an archive this build reads");
    return from_path(p);
}

}  // namespace

Volume& Sources::volume(int layer, const LayerSpec& l) {
    if (auto it = open_.find(layer); it != open_.end()) return *it->second->volume;
    auto o = std::make_unique<Open>();
    try {
        std::string path = l.image;
        if (!l.archive.empty()) {
            o->stage = stage_archive(l, layer);
            path = o->stage;
        }
        o->image = DiskImage::open(path, true);
        VolumeRef* ref = o->image->get_volume(l.partition);
        if (!ref) throw ComposeError("no partition '" + l.partition + "'");
        o->volume = ref->mount();
        if (!o->volume) throw ComposeError("cannot mount " + ref->name());
    } catch (const ComposeError& e) {
        throw ComposeError("layer " + l.name + ": " + l.image + l.archive + ": " + e.what());
    } catch (const std::exception& e) {
        throw ComposeError("layer " + l.name + ": " + l.image + l.archive + ": " + e.what());
    }
    Volume& v = *o->volume;
    open_[layer] = std::move(o);
    return v;
}

Volume* Sources::opened(int layer) const {
    auto it = open_.find(layer);
    return it == open_.end() ? nullptr : it->second->volume;
}

std::unique_ptr<Node> build_union(const PartitionSpec& part, const NameRules& rules,
                                  UnionReport& report, Sources* sources) {
    Sources local;
    if (!sources) sources = &local;
    auto root = std::make_unique<Node>();
    root->is_dir = true;
    for (size_t i = 0; i < part.layers.size(); ++i) {
        const LayerSpec& l = part.layers[i];
        Ctx ctx{part, rules, report, int(i)};
        std::vector<std::string> whiteouts = l.whiteout;
        if (!l.folder.empty()) {
            stdfs::path src = to_path(l.folder);
            if (!l.from.empty()) src /= to_path(l.from);
            for (auto& w : whiteout_file(src)) whiteouts.push_back(std::move(w));
        }
        for (const auto& w : whiteouts) {
            auto parts = split(w);
            if (parts.empty()) continue;
            const std::string last = parts.back();
            parts.pop_back();
            Node* dir = find(*root, parts, rules);
            if (dir && dir->is_dir && dir->children.erase(rules.key(last)))
                ctx.note("whiteout " + part.name + ":" + amiga_to_utf8(w) + " (layer " + l.name + ")");
            else
                ctx.note("whiteout " + part.name + ":" + amiga_to_utf8(w) + ": nothing below (layer " +
                         l.name + ")");
        }
        for (const auto& o : l.opaque) {
            Node* d = find(*root, split(o), rules);
            if (d && d->is_dir && !d->children.empty()) {
                d->children.clear();
                ctx.note("opaque " + part.name + ":" + amiga_to_utf8(o) + " (layer " + l.name + ")");
            }
        }
        if (!l.image.empty() || !l.archive.empty()) {
            Volume& vol = sources->volume(int(i), l);
            std::string from = utf8_to_amiga(l.from);
            while (!from.empty() && from.back() == '/') from.pop_back();
            Node* at = ensure_dir(*root, split(l.mount), ctx);
            overlay_image(vol, from, *at, l.mount, ctx);
            continue;
        }
        if (l.folder.empty()) continue;
        stdfs::path src = to_path(l.folder);
        if (!l.from.empty()) src /= to_path(l.from);
        std::error_code ec;
        if (!stdfs::is_directory(src, ec))
            throw ComposeError("layer " + l.name + ": " + from_path(src) + " is not a folder");
        Node* at = ensure_dir(*root, split(l.mount), ctx);
        overlay(src, *at, l.mount, ctx);
    }
    count(*root, report);
    return root;
}

}  // namespace amidisk::compose
