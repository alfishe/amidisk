// Write-back of a session into writable folder layers (phase C5,
// doc/layered-volumes-design.md §3.6).
//
// The session is compared with the base image -- both read by the same
// engine, so names, dates and bits compare exactly -- and every difference
// is attributed with the union of the layers:
//   created / modified       -> the file, folder or link in the writable layer
//                               (copy-up when it came from a lower layer)
//   protection/comment/date  -> .amimeta.json of the host folder (+ host date)
//   deleted                  -> on_delete: whiteout (default: the layer's own
//                               copy removed, a lower one listed in
//                               .amicompose-whiteout), delete (own copy
//                               only), trash (moved to .amicompose-trash),
//                               ignore
// A file is "modified" when its size or date differs (the file systems date
// every write), else only its bits or comment are.  Changes the layer cannot
// hold (no writable layer, outside its mount, supplied by a layer above it)
// are listed as skipped.

#include "compose/compose.h"
#include "compose/hostpath.h"
#include "compose/internal.h"
#include "compose/sidecar.h"

#include "blkdev/blkdev.h"
#include "cli_util.h"
#include "fs/volume.h"
#include "image.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#ifdef _WIN32
#include <sys/utime.h>
#else
#include <sys/time.h>
#endif

namespace amidisk::compose {

namespace stdfs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

std::string join(const std::string& a, const std::string& b) { return a.empty() ? b : a + "/" + b; }

std::string iso(int64_t t) {
    const std::time_t tt = std::time_t(t);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

void set_host_time(const stdfs::path& p, int64_t t, bool link) {
#ifdef _WIN32
    (void)link;
    struct _utimbuf u{t, t};
    _wutime(p.c_str(), &u);
#else
    struct timeval tv[2] = {{time_t(t), 0}, {time_t(t), 0}};
    if (link) ::lutimes(p.c_str(), tv);
    else ::utimes(p.c_str(), tv);
#endif
}

// A host name for an Amiga name: UTF-8, with the characters Windows does
// not allow replaced (the Amiga name then goes into the sidecar).
std::string host_name_for(const std::string& amiga) {
    std::string h = amiga_to_utf8(amiga);
    for (char& c : h)
        if (std::strchr("\\*?\"<>|", c) || (unsigned char)c < 0x20) c = '_';
    return h;
}

struct Diff {
    enum Kind { Create, Modify, Meta, Delete } kind;
    std::string path;                   // partition-relative Amiga path
    bool is_dir = false;
};

const char* kind_name(Diff::Kind k) {
    switch (k) {
    case Diff::Create: return "create";
    case Diff::Modify: return "modify";
    case Diff::Meta: return "meta";
    case Diff::Delete: return "delete";
    }
    return "?";
}

std::map<std::string, Entry> listing(Volume& v, const std::string& path, const NameRules& rules) {
    std::map<std::string, Entry> m;
    for (auto& e : v.list_dir(path)) {
        const std::string n = e.name_str();
        if (path.empty() && std::any_of(rules.reserved.begin(), rules.reserved.end(), [&](const std::string& r) {
                return rules.key(r) == rules.key(n);
            }))
            continue;
        m.emplace(rules.key(n), std::move(e));
    }
    return m;
}

void diff_dir(Volume& base, Volume& ses, const std::string& path, const NameRules& rules,
              std::vector<Diff>& out) {
    const auto b = listing(base, path, rules), s = listing(ses, path, rules);
    std::set<std::string> keys;
    for (const auto& [k, _] : b) keys.insert(k);
    for (const auto& [k, _] : s) keys.insert(k);
    for (const auto& k : keys) {
        auto bi = b.find(k), si = s.find(k);
        if (si == s.end()) {
            out.push_back({Diff::Delete, join(path, bi->second.name_str()), bi->second.is_dir()});
            continue;
        }
        const Entry& se = si->second;
        const std::string p = join(path, se.name_str());
        if (bi == b.end()) {
            out.push_back({Diff::Create, p, se.is_dir()});
            continue;
        }
        const Entry& be = bi->second;
        if (be.is_dir() != se.is_dir() || be.is_link() != se.is_link() || be.name != se.name) {
            out.push_back({Diff::Delete, join(path, be.name_str()), be.is_dir()});
            out.push_back({Diff::Create, p, se.is_dir()});
            continue;
        }
        const bool meta = be.protect != se.protect || be.comment != se.comment || be.mtime_unix != se.mtime_unix;
        if (se.is_dir()) {
            if (meta) out.push_back({Diff::Meta, p, true});
            diff_dir(base, ses, p, rules, out);
        } else if (se.is_link()) {
            if (read_softlink(base, p) != read_softlink(ses, p)) out.push_back({Diff::Modify, p, false});
            else if (meta) out.push_back({Diff::Meta, p, false});
        } else if (be.size != se.size || be.mtime_unix != se.mtime_unix) {
            out.push_back({Diff::Modify, p, false});
        } else if (meta) {
            out.push_back({Diff::Meta, p, false});
        }
    }
}

const Node* node_at(const Node& root, const std::string& path, const NameRules& rules) {
    const Node* cur = &root;
    for (const auto& c : split(path)) {
        if (!cur->is_dir) return nullptr;
        cur = cur->child(rules, c);
        if (!cur) return nullptr;
    }
    return cur;
}

// Applies the changes of one partition to its writable layer.
class Applier {
public:
    Applier(const PartitionSpec& part, const NameRules& rules, int w, Volume& ses, bool dry)
        : part_(part), rules_(rules), w_(w), l_(part.layers[size_t(w)]), ses_(ses), dry_(dry) {
        root_ = to_path(l_.folder);
        if (!l_.from.empty()) root_ /= to_path(l_.from);
        mount_ = split(l_.mount);
        // the lower layers as the writable one sees them: its whiteouts applied
        PartitionSpec low = part;
        low.layers.resize(size_t(w) + 1);
        LayerSpec& top = low.layers.back();
        for (auto& x : whiteout_file(root_)) top.whiteout.push_back(std::move(x));
        top.folder.clear();
        UnionReport r;
        lower_ = build_union(low, rules, r);
    }

    // The layer-relative components of a partition path; false outside the mount.
    bool rel_of(const std::string& path, std::vector<std::string>& rel) const {
        rel = split(path);
        if (rel.size() < mount_.size()) return false;
        for (size_t i = 0; i < mount_.size(); ++i)
            if (rules_.key(rel[i]) != rules_.key(mount_[i])) return false;
        rel.erase(rel.begin(), rel.begin() + long(mount_.size()));
        return true;
    }

    bool lower_has(const std::string& path) const { return node_at(*lower_, path, rules_) != nullptr; }

    std::string apply(const Diff& d) {
        std::vector<std::string> rel;
        if (!rel_of(d.path, rel)) throw Skip{"outside the mount of layer " + l_.name};
        if (rel.empty()) throw Skip{"the mount folder of layer " + l_.name + " (its bits and date come from below)"};
        if (d.kind == Diff::Delete) return remove(d, rel);
        const stdfs::path host = resolve(rel, true);
        if (d.kind == Diff::Meta) {
            std::error_code ec;
            if (!stdfs::exists(stdfs::symlink_status(host, ec))) {
                if (d.is_dir) {                         // copy-up of a folder for its bits/date
                    if (!dry_) stdfs::create_directories(host);
                    dir_dates_[d.path] = from_path(host);
                } else {
                    copy_out(d.path, host);
                }
                write_meta(d.path, host);
                return "copy-up";
            }
            write_meta(d.path, host);
            if (d.is_dir) {
                dir_dates_[d.path] = from_path(host);
            } else if (!dry_) {
                const auto e = entry(d.path);
                if (e) set_host_time(host, to_host(e->mtime_unix), e->is_link());
            }
            return "";
        }
        copy_out(d.path, host);
        return "";
    }

    // Everything deferred: sidecars, then folder dates deepest first.
    void finish() {
        if (dry_) return;
        for (auto& [dir, entries] : metas_) flush_meta(dir, entries);
        if (!whiteouts_.empty()) {
            std::ofstream o(root_ / kWhiteoutFile, std::ios::app);
            for (const auto& w : whiteouts_) o << amiga_to_utf8(w) << '\n';
        }
        std::vector<std::pair<std::string, std::string>> dirs(dir_dates_.begin(), dir_dates_.end());
        std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
            return std::count(a.first.begin(), a.first.end(), '/') > std::count(b.first.begin(), b.first.end(), '/');
        });
        for (const auto& [amiga, host] : dirs) {
            const auto e = entry(amiga);
            if (e) set_host_time(to_path(host), to_host(e->mtime_unix), false);
        }
    }

    struct Skip {
        std::string why;
    };

private:
    int64_t to_host(int64_t t) const { return part_.utc ? t : host_from_amiga(t); }
    int64_t from_host(int64_t t) const { return part_.utc ? t : amiga_from_host(t); }

    std::optional<Entry> entry(const std::string& path) {
        const auto parts = split(path);
        if (parts.empty()) return std::nullopt;
        std::string parent;
        for (size_t i = 0; i + 1 < parts.size(); ++i) parent = join(parent, parts[i]);
        for (auto& e : ses_.list_dir(parent))
            if (rules_.key(e.name_str()) == rules_.key(parts.back())) return e;
        return std::nullopt;
    }

    const std::map<std::string, Meta>& folder_meta(const stdfs::path& dir) {
        const std::string k = from_path(dir);
        auto it = meta_cache_.find(k);
        if (it == meta_cache_.end()) it = meta_cache_.emplace(k, load_folder_meta(dir)).first;
        return it->second;
    }

    // The host path of a layer-relative Amiga path, matching existing host
    // names by the file system's rules; missing parents are created.
    stdfs::path resolve(const std::vector<std::string>& rel, bool create_parents) {
        stdfs::path cur = root_;
        std::string amiga = l_.mount;
        for (size_t i = 0; i < rel.size(); ++i) {
            amiga = join(amiga, rel[i]);
            std::string found;
            std::error_code ec;
            if (stdfs::is_directory(cur, ec)) {
                const auto& metas = folder_meta(cur);
                for (const auto& e : stdfs::directory_iterator(cur, ec)) {
                    const std::string h = from_path(e.path().filename());
                    if (service_file(h)) continue;
                    auto m = metas.find(h);
                    const std::string a = m != metas.end() && m->second.amiga_name ? *m->second.amiga_name
                                                                                   : utf8_to_amiga(h);
                    if (rules_.key(a) == rules_.key(rel[i])) {
                        found = h;
                        break;
                    }
                }
            }
            cur /= to_path(found.empty() ? host_name_for(rel[i]) : found);
            if (i + 1 < rel.size()) {
                if (!stdfs::is_directory(cur, ec) && create_parents && !dry_) {
                    stdfs::create_directories(cur);
                    write_meta(amiga, cur);             // a copied-up folder takes its bits and date
                }
                dir_dates_[amiga] = from_path(cur);
            }
        }
        return cur;
    }

    void copy_out(const std::string& path, const stdfs::path& host) {
        const auto e = entry(path);
        if (!e) throw Skip{"gone from the session"};
        if (dry_) return;
        std::error_code ec;
        if (e->is_dir()) {
            if (stdfs::exists(stdfs::symlink_status(host, ec)) && !stdfs::is_directory(host, ec))
                stdfs::remove(host);
            stdfs::create_directories(host);
            write_meta(path, host);
            dir_dates_[path] = from_path(host);
            for (const auto& c : ses_.list_dir(path)) {
                const std::string cp = join(path, c.name_str());
                copy_out(cp, host / to_path(host_name_for(c.name_str())));
            }
            return;
        }
        if (stdfs::is_directory(stdfs::symlink_status(host, ec))) stdfs::remove_all(host);
        else stdfs::remove(host, ec);
        if (e->is_link()) {
            const auto t = read_softlink(ses_, path);
            if (!t) throw Skip{"a hard link"};
            std::string target;
            size_t i = 0;
            while (i < t->size() && (*t)[i] == '/') {
                target += "../";
                ++i;
            }
            target += amiga_to_utf8(t->substr(i));
            stdfs::create_symlink(to_path(target), host);
        } else {
            std::ofstream o(host, std::ios::binary | std::ios::trunc);
            ses_.read_file(path, [&](std::span<const uint8_t> b) {
                o.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
            });
            if (!o) throw ComposeError("cannot write " + from_path(host));
        }
        write_meta(path, host);
        set_host_time(host, to_host(e->mtime_unix), e->is_link());
    }

    // What the sidecar must say about a host entry so the next build reads
    // the session's entry back: bits and comment when set, the name when the
    // host name does not carry it, the date when the host date cannot (links,
    // times the local clock skips) -- or all of them when another sidecar
    // (.uaem, _UAEFSDB.___) speaks of the entry.
    void write_meta(const std::string& path, const stdfs::path& host) {
        const auto e = entry(path);
        if (!e) return;
        json m = json::object();
        const std::string hname = from_path(host.filename());
        const bool other = folder_meta(host.parent_path()).count(hname) > 0;
        if (utf8_to_amiga(hname) != e->name_str()) m["name"] = amiga_to_utf8(e->name_str());
        if (e->protect != 0 || other) m["protect"] = flags_from_protect(e->protect);
        if (!e->comment.empty() || other)
            m["comment"] = amiga_to_utf8(std::string(e->comment.begin(), e->comment.end()));
        if (e->is_link() || other || from_host(to_host(e->mtime_unix)) != e->mtime_unix)
            m["date"] = iso(e->mtime_unix);
        metas_[from_path(host.parent_path())][hname] = std::move(m);
    }

    void flush_meta(const std::string& dir, const std::map<std::string, json>& entries) {
        const stdfs::path f = to_path(dir) / ".amimeta.json";
        json j = json::object();
        std::error_code ec;
        if (stdfs::is_regular_file(f, ec)) {
            std::ifstream in(f);
            j = json::parse(in);
        }
        if (!j.contains("entries")) j["entries"] = json::object();
        for (const auto& [name, m] : entries) {
            if (m.is_null() || m.empty()) j["entries"].erase(name);
            else j["entries"][name] = m;
        }
        if (j["entries"].empty() && j.size() == 1) {
            stdfs::remove(f, ec);
            return;
        }
        std::ofstream(f) << j.dump(2) << '\n';
    }

    std::string remove(const Diff& d, const std::vector<std::string>& rel) {
        const stdfs::path host = resolve(rel, false);
        std::error_code ec;
        const bool own = stdfs::exists(stdfs::symlink_status(host, ec));
        const bool lower = lower_has(d.path);
        using OD = LayerSpec::OnDelete;
        if (l_.on_delete == OD::Ignore) throw Skip{"on_delete ignore"};
        std::string how;
        if (own) {
            if (l_.on_delete == OD::Trash) {
                stdfs::path t = root_ / kTrashFolder;
                for (const auto& c : rel) t /= to_path(host_name_for(c));
                how = "moved to " + std::string(kTrashFolder);
                if (!dry_) {
                    stdfs::create_directories(t.parent_path());
                    for (int i = 1; stdfs::exists(stdfs::symlink_status(t, ec)); ++i)
                        t.replace_filename(from_path(t.filename()) + "." + std::to_string(i));
                    stdfs::rename(host, t);
                }
            } else {
                how = "removed";
                if (!dry_) stdfs::remove_all(host);
            }
            metas_[from_path(host.parent_path())][from_path(host.filename())] = json();
        }
        if (lower) {
            if (l_.on_delete == OD::Delete) {
                how += std::string(how.empty() ? "" : ", ") + "a lower layer still has it";
            } else {
                whiteouts_.insert(d.path);
                how += std::string(how.empty() ? "" : ", ") + "whiteout";
            }
        }
        return how;
    }

    const PartitionSpec& part_;
    const NameRules& rules_;
    int w_;
    const LayerSpec& l_;
    Volume& ses_;
    bool dry_;
    stdfs::path root_;
    std::vector<std::string> mount_;
    std::unique_ptr<Node> lower_;
    std::map<std::string, std::map<std::string, Meta>> meta_cache_;
    std::map<std::string, std::map<std::string, json>> metas_;   // host dir -> host name -> entry
    std::set<std::string> whiteouts_;
    std::map<std::string, std::string> dir_dates_;              // Amiga path -> host folder
};

Volume* mount_partition(DiskImage& img, const DiskSpec& spec, size_t i) {
    VolumeRef* r = nullptr;
    try {
        r = img.get_volume(spec.partitions[i].name);
    } catch (const std::exception&) {
        if (spec.partitions.size() != 1) throw;
    }
    if (!r && spec.partitions.size() == 1) r = img.get_volume("");   // single volume, ADF (DF0)
    if (!r) throw ComposeError("no partition " + spec.partitions[i].name + " in the session");
    Volume* v = r->mount();
    if (!v) throw ComposeError("cannot mount " + spec.partitions[i].name);
    return v;
}

}  // namespace

WritebackResult write_back(const DiskSpec& spec, const std::string& base_image,
                           const std::shared_ptr<BlockDevice>& session, const WritebackOptions& o) {
    if (to_path(base_image).stem() != to_path(content_key(spec)))
        throw ComposeError("the layers changed since the session's base was built (" +
                           from_path(to_path(base_image).filename()) + ", now " + content_key(spec) +
                           "): write-back would apply the changes to other files");
    WritebackResult res;
    auto base = DiskImage::open(base_image, true);
    DiskImage ses(session, "", false);
    for (size_t i = 0; i < spec.partitions.size(); ++i) {
        const PartitionSpec& p = spec.partitions[i];
        const NameRules rules = NameRules::for_dos_type(p.dos_type);
        Volume* bv = mount_partition(*base, spec, i);
        Volume* sv = mount_partition(ses, spec, i);
        std::vector<Diff> diffs;
        diff_dir(*bv, *sv, "", rules, diffs);
        int w = -1;
        for (size_t k = 0; k < p.layers.size(); ++k)
            if (p.layers[k].writable) w = int(k);
        UnionReport ur;
        const auto full = build_union(p, rules, ur);
        std::unique_ptr<Applier> ap;
        if (w >= 0 && !diffs.empty()) ap = std::make_unique<Applier>(p, rules, w, *sv, o.dry_run);
        for (const auto& d : diffs) {
            std::string line = std::string(kind_name(d.kind)) + " " + p.name + ":" + amiga_to_utf8(d.path) +
                               (d.is_dir ? "/" : "");
            try {
                if (w < 0) throw Applier::Skip{"no writable layer"};
                const Node* n = node_at(*full, d.path, rules);
                if (n && n->layer > w && !n->is_dir)
                    throw Applier::Skip{"layer " + p.layers[size_t(n->layer)].name + " above the writable one has it"};
                const std::string how = ap->apply(d);
                line += " -> " + p.layers[size_t(w)].name + (how.empty() ? "" : " (" + how + ")");
                ++res.applied;
            } catch (const Applier::Skip& s) {
                line = "skip " + line + ": " + s.why;
                ++res.skipped;
            }
            res.plan.push_back(line);
            if (o.log) o.log(line);
        }
        if (ap) ap->finish();
    }
    if (!o.journal.empty() && !o.dry_run && !res.plan.empty()) {
        std::ofstream j(to_path(o.journal), std::ios::app);
        j << "# write-back " << iso(std::time(nullptr)) << " base " << from_path(to_path(base_image).stem()) << '\n';
        for (const auto& l : res.plan) j << l << '\n';
    }
    return res;
}

}  // namespace amidisk::compose
