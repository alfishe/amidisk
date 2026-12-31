// Layered volumes, phase C1 (doc/layered-volumes-design.md): descriptor,
// name rules, union, image build round trip for every target, determinism.

#include "compose/compose.h"
#include "compose/hostpath.h"
#include "compose/internal.h"

#include "cli_util.h"
#include "fs/volume.h"
#include "image.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>

namespace stdfs = std::filesystem;
using namespace amidisk;
using namespace amidisk::compose;

namespace {

// A fresh folder under the build tree for each test.
stdfs::path scratch(const std::string& test) {
    stdfs::path p = to_path(AMIDISK_TEST_SCRATCH) / "compose" / test;
    stdfs::remove_all(p);
    stdfs::create_directories(p);
    return p;
}

void put(const stdfs::path& p, const std::string& text, int64_t mtime = 1700000000) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
    const auto t = stdfs::file_time_type::clock::now() +
                   std::chrono::seconds(mtime - std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count());
    stdfs::last_write_time(p, t);
}

std::string slurp(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

PartitionSpec part_with(std::vector<LayerSpec> layers, uint32_t dos_type = 0x444F5303) {
    PartitionSpec p;
    p.dos_type = dos_type;
    p.layers = std::move(layers);
    return p;
}

LayerSpec folder(const std::string& name, const stdfs::path& dir) {
    LayerSpec l;
    l.name = name;
    l.folder = from_path(dir);
    return l;
}

// Flatten a merged tree to "path" -> "F:<host file>" / "D"
void flat(const Node& n, const std::string& at, std::map<std::string, std::string>& out) {
    for (const Node* c : ordered_children(n)) {
        const std::string p = at.empty() ? c->name : at + "/" + c->name;
        out[p] = c->is_dir ? "D" : "F:" + from_path(to_path(c->host_path).filename()) +
                                       "@" + std::to_string(c->layer);
        if (c->is_dir) flat(*c, p, out);
    }
}

// Read a built volume back: path -> content ("D" for folders)
void read_back(Volume& v, const std::string& at, std::map<std::string, std::string>& out) {
    for (const auto& e : v.list_dir(at)) {
        const std::string p = at.empty() ? e.name_str() : at + "/" + e.name_str();
        if (e.is_dir()) {
            out[p] = "D";
            read_back(v, p, out);
        } else {
            std::string data;
            v.read_file(p, [&](std::span<const uint8_t> c) { data.append(c.begin(), c.end()); });
            out[p] = data.size() <= 16 ? data
                                       : "len " + std::to_string(data.size()) + " sum " +
                                             std::to_string(std::hash<std::string>{}(data));
        }
    }
}

std::string summary(const std::string& data) {
    return data.size() <= 16 ? data
                             : "len " + std::to_string(data.size()) + " sum " +
                                   std::to_string(std::hash<std::string>{}(data));
}

}  // namespace

// ---- descriptor -------------------------------------------------------------

TEST(ComposeDescriptor, ParsesAMinimalRdbDisk) {
    const DiskSpec d = parse_descriptor(R"({
        "disk": {"kind": "rdb", "size": "64M"},
        "fixed_time": "2026-12-11T00:00:00Z",
        "partitions": [{"name": "DH0", "label": "System", "dostype": "SFS\\2",
                        "bootable": true, "bootpri": 2, "size": "32M",
                        "layers": [{"name": "os", "source": {"folder": "os"}, "mount": "/C/"}]},
                       {"name": "DH1", "dostype": "pfs3"}]})",
                                        "/base");
    EXPECT_EQ(d.kind, DiskKind::Rdb);
    EXPECT_EQ(d.size, 64u << 20);
    ASSERT_TRUE(d.fixed_time);
    EXPECT_EQ(*d.fixed_time, 1796947200);
    ASSERT_EQ(d.partitions.size(), 2u);
    EXPECT_EQ(d.partitions[0].dos_type, 0x53465302u);
    EXPECT_TRUE(d.partitions[0].bootable);
    EXPECT_EQ(d.partitions[0].boot_pri, 2);
    EXPECT_EQ(d.partitions[0].size, 32u << 20);
    EXPECT_EQ(d.partitions[0].layers[0].mount, "C");
    EXPECT_EQ(to_path(d.partitions[0].layers[0].folder), to_path("/base/os"));
    EXPECT_EQ(d.partitions[1].dos_type, parse_dostype("pfs3"));
    EXPECT_EQ(d.partitions[1].size, 0u);
}

TEST(ComposeDescriptor, RejectsUnknownKeysAndBadValues) {
    EXPECT_THROW(parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{"colour":1}]})", "/"),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{"dostype":"XYZ"}]})", "/"),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{"block_size":700}]})", "/"),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"disk":{"kind":"adf"},"partitions":[{},{}]})", "/"),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{"name":"DH0"},{"name":"dh0"}]})",
                                  "/"),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"partitions":[{}]})", "/"), ComposeError);   // no size
    const DiskSpec adf = parse_descriptor(R"({"disk":{"kind":"adf"},"partitions":[{}]})", "/");
    EXPECT_EQ(adf.size, 901120u);
    EXPECT_EQ(adf.partitions[0].dos_type, 0x444F5300u);
}

// ---- names, globs -----------------------------------------------------------

TEST(ComposeNames, FoldingAndLimitsFollowTheDosType) {
    const auto ofs = NameRules::for_dos_type(0x444F5300);
    const auto intl = NameRules::for_dos_type(0x444F5303);
    const std::string e_acute = "\xE9", E_acute = "\xC9";      // Latin-1
    EXPECT_EQ(ofs.key("abc"), "ABC");
    EXPECT_EQ(ofs.key(e_acute), e_acute);                      // DOS\0: ASCII only
    EXPECT_EQ(intl.key(e_acute), E_acute);
    EXPECT_EQ(intl.key("\xF7"), "\xF7");                        // division sign stays
    EXPECT_EQ(ofs.max_len, 30u);
    EXPECT_EQ(NameRules::for_dos_type(0x444F5307).max_len, 107u);
    EXPECT_EQ(NameRules::for_dos_type(0x53465302).max_len, 107u);
    EXPECT_EQ(NameRules::for_dos_type(0x4E474600).max_len, 254u);
}

TEST(ComposeNames, Globs) {
    const auto r = NameRules::for_dos_type(0x444F5303);
    EXPECT_TRUE(glob_match("*.info", "Disk.info", r));
    EXPECT_FALSE(glob_match("*.info", "C/Disk.info", r));
    EXPECT_TRUE(glob_match("**/*.info", "C/Disk.info", r));
    EXPECT_TRUE(glob_match("**/*.info", "Disk.info", r));
    EXPECT_TRUE(glob_match("c/l?st", "C/List", r));            // case-insensitive
    EXPECT_FALSE(glob_match("C/*", "C/a/b", r));
    EXPECT_TRUE(glob_match("C/**", "C/a/b", r));
}

// ---- union ------------------------------------------------------------------

TEST(ComposeUnion, UpperLayersShadowAndFoldersMerge) {
    const auto t = scratch("shadow");
    put(t / "a/C/Dir", "dir-a");
    put(t / "a/C/List", "list-a");
    put(t / "a/S/Startup-Sequence", "ss-a");
    put(t / "b/c/list", "list-b");                     // same name, other case
    put(t / "b/Devs/x.device", "dev-b");
    const auto rules = NameRules::for_dos_type(0x444F5303);
    UnionReport rep;
    auto root = build_union(part_with({folder("a", t / "a"), folder("b", t / "b")}), rules, rep);
    std::map<std::string, std::string> m;
    flat(*root, "", m);
    EXPECT_EQ(m["C"], "D");
    EXPECT_EQ(m["C/Dir"], "F:Dir@0");
    EXPECT_EQ(m["C/list"], "F:list@1");                // the upper name and file
    EXPECT_EQ(m.count("C/List"), 0u);
    EXPECT_EQ(m["Devs/x.device"], "F:x.device@1");
    EXPECT_EQ(m["S/Startup-Sequence"], "F:Startup-Sequence@0");
    EXPECT_EQ(rep.files, 4u);
    EXPECT_EQ(rep.dirs, 3u);
    ASSERT_FALSE(rep.lines.empty());
    EXPECT_NE(rep.lines[0].find("shadow"), std::string::npos);
}

TEST(ComposeUnion, WhiteoutOpaqueMountFromIncludeExclude) {
    const auto t = scratch("rules");
    put(t / "os/C/Dir", "x");
    put(t / "os/C/Format", "x");
    put(t / "os/Devs/Old/a", "x");
    put(t / "os/Devs/Old/b", "x");
    put(t / "os/Prefs/x.info", "x");
    put(t / "os/Prefs/Locale", "x");
    put(t / "add/new/kernel", "k");
    put(t / "add/new/skip.bak", "k");
    put(t / "add/other/zzz", "z");

    LayerSpec wipe;
    wipe.name = "wipe";
    wipe.whiteout = {"C/Format", "Nope"};
    wipe.opaque = {"Devs/Old"};
    LayerSpec add = folder("add", t / "add");
    add.from = "new";
    add.mount = "Kickstart";
    add.exclude = {"**/*.bak"};
    LayerSpec os = folder("os", t / "os");
    os.exclude = {"**/*.info"};

    const auto rules = NameRules::for_dos_type(0x444F5303);
    UnionReport rep;
    auto root = build_union(part_with({os, wipe, add}), rules, rep);
    std::map<std::string, std::string> m;
    flat(*root, "", m);
    EXPECT_EQ(m.count("C/Format"), 0u);
    EXPECT_EQ(m.count("C/Dir"), 1u);
    EXPECT_EQ(m["Devs/Old"], "D");
    EXPECT_EQ(m.count("Devs/Old/a"), 0u);
    EXPECT_EQ(m.count("Prefs/x.info"), 0u);
    EXPECT_EQ(m.count("Prefs/Locale"), 1u);
    EXPECT_EQ(m["Kickstart/kernel"], "F:kernel@2");
    EXPECT_EQ(m.count("Kickstart/skip.bak"), 0u);
    EXPECT_EQ(m.count("other/zzz"), 0u);
    EXPECT_EQ(m.count("Kickstart/zzz"), 0u);
    bool saw_nothing = false;
    for (const auto& l : rep.lines) saw_nothing |= l.find("Nope: nothing below") != std::string::npos;
    EXPECT_TRUE(saw_nothing);
}

TEST(ComposeUnion, BadNamesServiceFilesAndCaseConflicts) {
    const auto t = scratch("names");
    put(t / "l/ok", "1");
    put(t / "l/.DS_Store", "junk");
    put(t / "l/ok.uaem", "----rwed 2020-01-01 00:00:00.00");
    put(t / "l/_UAEFSDB.___", "x");
    put(t / "l" / std::string(31, 'n'), "long");      // over FFS's 30
    const auto ffs = NameRules::for_dos_type(0x444F5303);
    UnionReport rep;
    auto root = build_union(part_with({folder("l", t / "l")}), ffs, rep);
    std::map<std::string, std::string> m;
    flat(*root, "", m);
    EXPECT_EQ(m.size(), 1u);
    EXPECT_EQ(m.count("ok"), 1u);
    // the same folder under long names keeps the long one
    UnionReport rep2;
    auto root2 = build_union(part_with({folder("l", t / "l")}, 0x444F5307),
                             NameRules::for_dos_type(0x444F5307), rep2);
    EXPECT_EQ(rep2.files, 2u);

#if !defined(__APPLE__) && !defined(_WIN32)
    // two names that differ in case only (case-sensitive hosts)
    put(t / "c/File", "1");
    put(t / "c/FILE", "2");
    UnionReport rep3;
    auto r3 = build_union(part_with({folder("c", t / "c")}), ffs, rep3);
    EXPECT_EQ(rep3.files, 1u);
    LayerSpec strict = folder("c", t / "c");
    strict.conflict_error = true;
    UnionReport rep4;
    EXPECT_THROW(build_union(part_with({strict}), ffs, rep4), ComposeError);
#endif
}

// ---- build round trip -------------------------------------------------------

namespace {

struct Target {
    const char* name;
    const char* kind;       // rdb / single / adf
    const char* dostype;
    const char* size;
};

std::ostream& operator<<(std::ostream& os, const Target& t) { return os << t.name; }

const Target kTargets[] = {
    {"OFS", "rdb", "DOS\\0", "16M"},   {"FFS", "rdb", "DOS\\1", "16M"},
    {"OFSIntl", "rdb", "DOS\\2", "16M"}, {"FFSIntl", "rdb", "DOS\\3", "16M"},
    {"OFSDC", "rdb", "DOS\\4", "16M"}, {"FFSDC", "rdb", "DOS\\5", "16M"},
    {"OFSLong", "rdb", "DOS\\6", "16M"}, {"FFSLong", "rdb", "DOS\\7", "16M"},
    {"PFS3", "rdb", "PFS\\3", "16M"},  {"SFS0", "rdb", "SFS\\0", "16M"},
    {"SFS2", "rdb", "SFS\\2", "16M"},  {"NGFS", "rdb", "NGF\\0", "64M"},
    {"Single", "single", "DOS\\3", "8M"}, {"AdfOFS", "adf", "DOS\\0", ""},
    {"AdfFFS", "adf", "DOS\\1", ""},
};

std::string descriptor(const Target& t, const stdfs::path& base) {
    std::string disk = std::string(R"("disk":{"kind":")") + t.kind + "\"";
    if (*t.size) disk += std::string(R"(,"size":")") + t.size + "\"";
    disk += "}";
    return std::string("{") + disk + R"(,"fixed_time":"2026-12-11T00:00:00Z","timezone":"utc","partitions":[{"name":"DH0","label":"Test","dostype":")" +
           std::string(t.dostype).replace(3, 1, "\\\\") + R"(","layers":[{"name":"a","source":{"folder":"a"}},{"name":"b","source":{"folder":"b"},"whiteout":["C/Gone"]}]}]})";
}

void make_inputs(const stdfs::path& base) {
    put(base / "a/C/Dir", std::string(3000, 'd'));
    put(base / "a/C/Gone", "gone");
    put(base / "a/S/Startup-Sequence", "C:Dir\n");
    put(base / "a/Empty/.keep-me-out.uaem", "");   // a service file: Empty stays empty
    put(base / "b/C/Dir", "upper dir");
    put(base / "b/Big", std::string(70000, 'B'));
    put(base / "b/deep/er/est/file", "x");
    put(base / "b/.restored/x", "copied from an NGFS volume");   // made by NGFS itself
    put(base / "b/.recycled/y", "copied from an SFS volume");    // made by SFS/PFS3 itself
}

class ComposeBuild : public ::testing::TestWithParam<Target> {};

}  // namespace

TEST_P(ComposeBuild, RoundTripThroughTheEngine) {
    const Target& t = GetParam();
    const auto base = scratch(std::string("build_") + t.name);
    make_inputs(base);
    const DiskSpec spec = parse_descriptor(descriptor(t, base), from_path(base));
    const auto img_path = from_path(base / "out.hdf");
    BuildResult r = build_image(spec, img_path);
    ASSERT_EQ(r.reports.size(), 1u);
    const std::string dt0 = t.dostype;
    EXPECT_EQ(r.reports[0].files,
              dt0.rfind("NGF", 0) == 0 || dt0.rfind("SFS", 0) == 0 || dt0.rfind("PFS", 0) == 0 ? 5u : 6u);

    auto img = DiskImage::open(img_path, true);
    VolumeRef* ref = img->get_volume(std::string(t.kind) == "rdb" ? "DH0" : "");
    ASSERT_NE(ref, nullptr);
    Volume* v = ref->mount();
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->get_label(), "Test");
    std::map<std::string, std::string> got;
    read_back(*v, "", got);
    // the file system's own folder replaces the source's copy; elsewhere the
    // copy is an ordinary folder
    const std::string dt = t.dostype;
    const bool ngfs = dt.rfind("NGF", 0) == 0, sfs_pfs = dt.rfind("SFS", 0) == 0 || dt.rfind("PFS", 0) == 0;
    if (ngfs) {
        EXPECT_EQ(got.count(".restored/x"), 0u);
    } else {
        EXPECT_EQ(got[".restored/x"], summary("copied from an NGFS volume"));
        got.erase(".restored/x");
    }
    if (sfs_pfs) {
        EXPECT_EQ(got.count(".recycled/y"), 0u);
    } else {
        EXPECT_EQ(got[".recycled/y"], summary("copied from an SFS volume"));
        got.erase(".recycled/y");
    }
    got.erase(".recycled");
    got.erase(".restored");
    const std::map<std::string, std::string> want = {
        {"Big", summary(std::string(70000, 'B'))}, {"C", "D"},  {"C/Dir", "upper dir"},
        {"Empty", "D"},                   {"S", "D"},           {"S/Startup-Sequence", "C:Dir\n"},
        {"deep", "D"},                    {"deep/er", "D"},     {"deep/er/est", "D"},
        {"deep/er/est/file", "x"},
    };
    EXPECT_EQ(got, want);
    for (const auto& e : v->list_dir("S")) {
        EXPECT_EQ(e.protect, 0u);
        EXPECT_EQ(e.mtime_unix, 1700000000);
    }
    const CheckReport cr = v->check(true);
    EXPECT_TRUE(cr.errors.empty()) << (cr.errors.empty() ? "" : cr.errors[0]);
}

TEST_P(ComposeBuild, SameInputsGiveTheSameBytes) {
    const Target& t = GetParam();
    const auto base = scratch(std::string("det_") + t.name);
    make_inputs(base);
    const DiskSpec spec = parse_descriptor(descriptor(t, base), from_path(base));
    build_image(spec, from_path(base / "1.hdf"));
    build_image(spec, from_path(base / "2.hdf"));
    EXPECT_TRUE(slurp(base / "1.hdf") == slurp(base / "2.hdf"));
}

INSTANTIATE_TEST_SUITE_P(AllTargets, ComposeBuild, ::testing::ValuesIn(kTargets),
                         [](const auto& info) { return std::string(info.param.name); });

TEST(ComposeBuildRdb, SeveralPartitionsBootFlags) {
    const auto base = scratch("multi");
    put(base / "sys/S/Startup-Sequence", "x");
    put(base / "work/readme", "y");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"96M"},"fixed_time":0,
        "partitions":[{"name":"DH0","label":"Sys","dostype":"DOS\\3","bootable":true,"bootpri":5,
                       "size":"24M","layers":[{"source":{"folder":"sys"}}]},
                      {"name":"DH1","label":"Work","dostype":"SFS\\0",
                       "layers":[{"source":{"folder":"work"}}]}]})",
                                           from_path(base));
    build_image(spec, from_path(base / "m.hdf"));
    auto img = DiskImage::open(from_path(base / "m.hdf"), true);
    ASSERT_NE(img->rdisk(), nullptr);
    const auto& parts = img->rdisk()->partitions();
    ASSERT_EQ(parts.size(), 2u);
    EXPECT_EQ(parts[0]->drv_name(), "DH0");
    EXPECT_EQ(parts[0]->dos_env().dos_type, 0x444F5303u);
    EXPECT_EQ(parts[1]->dos_env().dos_type, 0x53465300u);
    std::map<std::string, std::string> a, b;
    read_back(*img->get_volume("DH0")->mount(), "", a);
    read_back(*img->get_volume("DH1")->mount(), "", b);
    EXPECT_EQ(a["S/Startup-Sequence"], "x");
    EXPECT_EQ(b["readme"], "y");
}

TEST(ComposeBuildRdb, RefusesToOverwrite) {
    const auto base = scratch("nooverwrite");
    put(base / "x", "y");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"kind":"adf"},"partitions":[{}]})",
                                           from_path(base));
    EXPECT_THROW(build_image(spec, from_path(base / "x")), ComposeError);
}

// ---- sidecars (phase C2) ----------------------------------------------------

#include "compose/sidecar.h"

namespace {

std::string uaefsdb_record(const std::string& aname, const std::string& nname, uint32_t mode,
                           const std::string& comment) {
    std::string r(600, '\0');
    r[0] = 1;
    r[1] = char(mode >> 24);
    r[2] = char(mode >> 16);
    r[3] = char(mode >> 8);
    r[4] = char(mode);
    r.replace(5, aname.size(), aname);
    r.replace(5 + 257, nname.size(), nname);
    r.replace(5 + 514, comment.size(), comment);
    return r;
}

}  // namespace

TEST(ComposeSidecar, UaemLines) {
    // FS-UAE's own example (docs/hard-drives.md): "----rwed 2013-02-12 21:20:52.02 hello"
    auto m = parse_uaem("----rwed 2013-02-12 21:20:52.02 hello\n");
    ASSERT_TRUE(m);
    EXPECT_EQ(*m->protect, 0u);
    EXPECT_EQ(*m->mtime, 1360704052);
    EXPECT_EQ(*m->comment, "hello");
    m = parse_uaem("hsparw-- 2000-01-01 00:00:00.00 \n");
    ASSERT_TRUE(m);
    EXPECT_EQ(*m->protect, 0xF0u | 0x3u);       // h s p a set; e d denied
    EXPECT_EQ(*m->comment, "");
    EXPECT_FALSE(parse_uaem("rwed"));
    EXPECT_FALSE(parse_uaem("xxxxxxxx 2000-01-01 00:00:00.00 x"));
    for (uint32_t p : {0u, 0x40u, 0x0Fu, 0xF5u}) EXPECT_EQ(*protect_from_flags(flags_from_protect(p)), p);
}

TEST(ComposeSidecar, UaefsdbRecords) {
    std::string db = uaefsdb_record("Grüße", "Gr__e", 0x41, "a comment") +
                     std::string(600, '\0') +                       // a deleted record
                     uaefsdb_record("x", "y", 0, "");
    // aname is Latin-1 on the Amiga side
    db.replace(5, 6, std::string("Gr\xFC\xDF" "e") + '\0');
    const auto m = parse_uaefsdb(db);
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(*m.at("Gr__e").amiga_name, "Gr\xFC\xDF" "e");
    EXPECT_EQ(*m.at("Gr__e").protect, 0x41u);
    EXPECT_EQ(*m.at("Gr__e").comment, "a comment");
    EXPECT_FALSE(m.at("y").comment);
}

TEST(ComposeSidecar, AmimetaAndPrecedence) {
    const auto t = scratch("sidecar_prec");
    put(t / "f", "x");
    put(t / "f.uaem", "-s--rwed 2020-01-02 03:04:05.00 from uaem\n");
    std::ofstream(t / ".amimeta.json") << R"({"entries": {"f": {"comment": "from amimeta"}}})";
    std::ofstream(t / "_UAEFSDB.___", std::ios::binary) << uaefsdb_record("F-amiga", "f", 0x80, "from fsdb");
    const auto metas = load_folder_meta(t);
    const Meta& m = metas.at("f");
    EXPECT_EQ(*m.comment, "from amimeta");              // amimeta wins
    EXPECT_EQ(*m.protect, 0x40u);                       // then uaem
    EXPECT_EQ(*m.mtime, 1577934245);
    EXPECT_EQ(*m.amiga_name, "F-amiga");                // only the fsdb names it
    EXPECT_THROW(parse_amimeta(R"({"entries": {"f": {"protect": "rwed"}}})", "x"), ComposeError);
    EXPECT_THROW(parse_amimeta(R"({"entries": {"f": {"colour": 1}}})", "x"), ComposeError);
}

class ComposeMeta : public ::testing::TestWithParam<Target> {};

TEST_P(ComposeMeta, MetadataSurvivesTheBuild) {
    const Target& t = GetParam();
    const auto base = scratch(std::string("meta_") + t.name);
    put(base / "a/S/Startup-Sequence", "C:Dir\n");
    put(base / "a/S/Startup-Sequence.uaem", "-s--rwed 2020-01-02 03:04:05.00 boot script\n");
    put(base / "a/plain", "p");
    put(base / "a/odd_name", "o");                     // named by the fsdb below
    std::ofstream(base / "a/.amimeta.json")
        << R"({"entries": {"plain": {"protect": "----rw-d", "comment": "no exec",)"
           R"( "date": "2021-05-06T07:08:09Z"}}})";
    std::ofstream(base / "a/_UAEFSDB.___", std::ios::binary)
        << uaefsdb_record("Odd*Name", "odd_name", 0, "");
    put(base / "a/Docs/x", "x");
    put(base / "a/Docs.uaem", "----rwe- 2018-07-08 09:10:11.00 my docs\n");   // a folder's sidecar
    stdfs::create_directories(base / "b");            // the shared descriptor's upper layer
    const DiskSpec spec = parse_descriptor(descriptor(t, base), from_path(base));
    build_image(spec, from_path(base / "m.hdf"));
    auto img = DiskImage::open(from_path(base / "m.hdf"), true);
    Volume* v = img->get_volume(std::string(t.kind) == "rdb" ? "DH0" : "")->mount();
    std::map<std::string, Entry> e;
    for (const auto& x : v->list_dir("")) e[x.name_str()] = x;
    for (const auto& x : v->list_dir("S")) e["S/" + x.name_str()] = x;
    ASSERT_TRUE(e.count("S/Startup-Sequence"));
    EXPECT_EQ(e["S/Startup-Sequence"].protect, 0x40u);
    EXPECT_EQ(e["S/Startup-Sequence"].comment_str(), "boot script");
    EXPECT_EQ(e["S/Startup-Sequence"].mtime_unix, 1577934245);
    ASSERT_TRUE(e.count("plain"));
    EXPECT_EQ(e["plain"].protect, 0x02u);              // e denied
    EXPECT_EQ(e["plain"].comment_str(), "no exec");
    EXPECT_EQ(e["plain"].mtime_unix, 1620284889);
    EXPECT_TRUE(e.count("Odd*Name"));
    ASSERT_TRUE(e.count("Docs"));
    EXPECT_EQ(e["Docs"].protect, 0x01u);                // d denied
    EXPECT_EQ(e["Docs"].comment_str(), "my docs");
    EXPECT_EQ(e["Docs"].mtime_unix, 1531041011);
    EXPECT_FALSE(e.count("odd_name"));
}

INSTANTIATE_TEST_SUITE_P(AllTargets, ComposeMeta, ::testing::ValuesIn(kTargets),
                         [](const auto& info) { return std::string(info.param.name); });

// ---- image layers (phase C2, step 2) ----------------------------------------

class ComposeImageLayer : public ::testing::TestWithParam<const char*> {};

TEST_P(ComposeImageLayer, APartitionOfAnotherImageIsALayer) {
    const std::string dostype = GetParam();
    const auto base = scratch("imglayer_" + dostype.substr(0, 3) + dostype.substr(4));
    // the source: PFS3 on an RDB disk, with metadata from sidecars
    put(base / "src/Tools/Tool", "tool");
    put(base / "src/Tools/Tool.uaem", "-s--rwed 2019-03-04 05:06:07.00 a tool\n");
    put(base / "src/Tools/Old", "old");
    put(base / "src/Docs/readme", "doc");
    build_image(parse_descriptor(R"({"disk":{"size":"16M"},"partitions":[{"name":"SRC",
        "label":"Src","dostype":"pfs3","layers":[{"source":{"folder":"src"}}]}]})",
                                 from_path(base)),
                from_path(base / "src.hdf"));
    put(base / "over/Tools/Old", "new");
    const std::string d = std::string(R"({"disk":{"size":"64M"},"partitions":[{"name":"DH0",
        "label":"Dst","dostype":")") + dostype + R"(","layers":[
        {"name":"img","source":{"image":"src.hdf","partition":"SRC"},"from":"Tools",
         "mount":"C","exclude":["**/nothing"]},
        {"name":"img2","source":{"image":"src.hdf"},"include":["Docs/**"]},
        {"name":"over","source":{"folder":"over/Tools"},"mount":"C"}]}]})";
    UnionReport rep;
    const DiskSpec spec = parse_descriptor(d, from_path(base));
    build_image(spec, from_path(base / "dst.hdf"));
    auto img = DiskImage::open(from_path(base / "dst.hdf"), true);
    Volume* v = img->get_volume("DH0")->mount();
    std::map<std::string, std::string> got;
    read_back(*v, "", got);
    got.erase(".recycled");
    got.erase(".restored");
    const std::map<std::string, std::string> want = {
        {"C", "D"}, {"C/Old", "new"}, {"C/Tool", "tool"}, {"Docs", "D"}, {"Docs/readme", "doc"}};
    EXPECT_EQ(got, want);
    for (const auto& e : v->list_dir("C")) {
        if (e.name_str() != "Tool") continue;
        EXPECT_EQ(e.protect, 0x40u);
        EXPECT_EQ(e.comment_str(), "a tool");
        EXPECT_EQ(e.mtime_unix, 1551675967);
    }
}

INSTANTIATE_TEST_SUITE_P(Targets, ComposeImageLayer,
                         ::testing::Values("DOS\\\\3", "DOS\\\\7", "SFS\\\\2", "NGF\\\\0", "pfs3"),
                         [](const auto& info) {
                             std::string n = info.param;
                             std::string out;
                             for (char c : n) if (std::isalnum(static_cast<unsigned char>(c))) out += c;
                             return out;
                         });

TEST(ComposeImageLayer, ABadImageIsAnError) {
    const auto base = scratch("imglayer_bad");
    put(base / "junk.hdf", std::string(4096, 'x'));
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{
        "layers":[{"source":{"image":"junk.hdf"}}]}]})", from_path(base));
    UnionReport rep;
    EXPECT_THROW(build_union(spec.partitions[0], NameRules::for_dos_type(0x444F5303), rep),
                 ComposeError);
    EXPECT_THROW(parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{
        "layers":[{"source":{"folder":"a","image":"b"}}]}]})", "/"), ComposeError);
}

TEST(ComposeUnion, IncludeMakesNoEmptyFolders) {
    const auto t = scratch("include_empty");
    put(t / "l/keep/a", "a");
    put(t / "l/drop/b", "b");
    put(t / "l/deep/drop/c", "c");
    put(t / "base/drop/old", "o");                     // a folder below stays as it is
    LayerSpec l = folder("l", t / "l");
    l.include = {"keep/**"};
    UnionReport rep;
    auto root = build_union(part_with({folder("base", t / "base"), l}),
                            NameRules::for_dos_type(0x444F5303), rep);
    std::map<std::string, std::string> m;
    flat(*root, "", m);
    EXPECT_EQ(m.count("keep/a"), 1u);
    EXPECT_EQ(m.count("deep"), 0u);
    EXPECT_EQ(m.count("drop/old"), 1u);
    EXPECT_EQ(m.count("drop/b"), 0u);
}

// ---- archive layers (phase C2, step 3) --------------------------------------

namespace {

// A minimal ustar archive: (name, content, is_dir), all with `mtime`.
std::string make_tar(const std::vector<std::tuple<std::string, std::string, bool>>& items,
                     int64_t mtime) {
    std::string out;
    auto octal = [](uint64_t v, size_t width) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%0*llo", int(width - 1), static_cast<unsigned long long>(v));
        return std::string(buf, width - 1) + '\0';
    };
    for (const auto& [name, data, dir] : items) {
        std::string h(512, '\0');
        h.replace(0, name.size(), name);
        h.replace(100, 8, octal(dir ? 0755 : 0644, 8));
        h.replace(108, 8, octal(0, 8));
        h.replace(116, 8, octal(0, 8));
        h.replace(124, 12, octal(dir ? 0 : data.size(), 12));
        h.replace(136, 12, octal(uint64_t(mtime), 12));
        h[156] = dir ? '5' : '0';
        h.replace(257, 6, std::string("ustar\0", 6));
        h.replace(263, 2, "00");
        h.replace(148, 8, std::string(8, ' '));
        unsigned sum = 0;
        for (unsigned char c : h) sum += c;
        h.replace(148, 8, octal(sum, 7) + ' ');
        out += h;
        if (!dir) {
            out += data;
            out += std::string((512 - data.size() % 512) % 512, '\0');
        }
    }
    out += std::string(1024, '\0');
    return out;
}

}  // namespace

TEST(ComposeArchiveLayer, ATarIsALayer) {
    const auto base = scratch("archive_tar");
    std::ofstream(base / "games.tar", std::ios::binary)
        << make_tar({{"Quake/", "", true},
                     {"Quake/glquake", "binary", false},
                     {"Quake/id1/pak0.pak", std::string(5000, 'P'), false},
                     {"readme", "hello", false}},
                    1600000000);
    put(base / "over/Games/readme", "mine");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"32M"},"timezone":"utc","partitions":[{"dostype":"SFS\\2",
        "layers":[{"name":"games","source":{"archive":"games.tar"},"mount":"Games"},
                  {"name":"over","source":{"folder":"over"}}]}]})",
                                           from_path(base));
    // stdout belongs to the caller: `compose image` prints a path there for scripts
    ::testing::internal::CaptureStdout();
    build_image(spec, from_path(base / "a.hdf"));
    std::cout.flush();
    std::fflush(stdout);
    EXPECT_EQ(::testing::internal::GetCapturedStdout(), "");
    auto img = DiskImage::open(from_path(base / "a.hdf"), true);
    Volume* v = img->get_volume("DH0")->mount();
    std::map<std::string, std::string> got;
    read_back(*v, "", got);
    got.erase(".recycled");
    const std::map<std::string, std::string> want = {
        {"Games", "D"},          {"Games/Quake", "D"},     {"Games/Quake/glquake", "binary"},
        {"Games/Quake/id1", "D"}, {"Games/Quake/id1/pak0.pak", summary(std::string(5000, 'P'))},
        {"Games/readme", "mine"}};
    EXPECT_EQ(got, want);
    for (const auto& e : v->list_dir("Games/Quake"))
        if (e.name_str() == "glquake") EXPECT_EQ(e.mtime_unix, 1600000000);
    // the scratch volume is gone after the build
    std::error_code ec;
    size_t left = 0;
    for (const auto& f : stdfs::directory_iterator(base / ".amicompose-cache", ec)) left += f.is_regular_file();
    EXPECT_EQ(left, 0u);
}

TEST(ComposeArchiveLayer, NotAnArchiveIsAnError) {
    const auto base = scratch("archive_bad");
    put(base / "plain.txt", "just text");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{
        "layers":[{"source":{"archive":"plain.txt"}}]}]})", from_path(base));
    EXPECT_THROW(build_image(spec, from_path(base / "x.hdf")), ComposeError);
}

TEST(ComposeTime, LocalWallClockByDefaultAsAmidiskPut) {
    const auto base = scratch("time_local");
    put(base / "l/f", "x", 1700000000);
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"8M"},"partitions":[{
        "layers":[{"source":{"folder":"l"}}]}]})", from_path(base));
    build_image(spec, from_path(base / "t.hdf"));
    auto img = DiskImage::open(from_path(base / "t.hdf"), true);
    Volume* v = img->get_volume("DH0")->mount();
    const std::time_t tt = 1700000000;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
    const int64_t want = _mkgmtime(&tm);
#else
    localtime_r(&tt, &tm);
    const int64_t want = timegm(&tm);
#endif
    ASSERT_EQ(v->list_dir("").size(), 1u);
    EXPECT_EQ(v->list_dir("")[0].mtime_unix, want);
    EXPECT_THROW(parse_descriptor(R"({"timezone":"mars","disk":{"size":"8M"},"partitions":[{}]})", "/"),
                 ComposeError);
}

// ---- soft links (phase C2, step 4) -------------------------------------------

TEST(ComposeLinks, HostTargetsInAmigaDosForm) {
    EXPECT_EQ(*amiga_link_target("x"), "x");
    EXPECT_EQ(*amiga_link_target("../x"), "/x");
    EXPECT_EQ(*amiga_link_target("../../lib/y"), "//lib/y");
    EXPECT_EQ(*amiga_link_target("./z"), "z");
    EXPECT_FALSE(amiga_link_target("/etc/passwd"));
}

#ifndef _WIN32
class ComposeLinkTarget : public ::testing::TestWithParam<const char*> {};

TEST_P(ComposeLinkTarget, HostSymlinksBecomeSoftLinks) {
    const std::string dt = GetParam();
    const auto base = scratch(std::string("links_") + (dt[0] == 'N' ? "ngfs" : dt[0] == 'S' ? "sfs" : "ffs"));
    put(base / "l/C/Real", "real");
    stdfs::create_symlink("Real", base / "l/C/Alias");
    stdfs::create_directories(base / "l/S");
    stdfs::create_symlink("../C/Real", base / "l/S/Up");
    const DiskSpec spec = parse_descriptor(std::string(R"({"disk":{"size":"64M"},"timezone":"utc",
        "partitions":[{"dostype":")") + dt + R"(","layers":[{"source":{"folder":"l"}}]}]})",
                                           from_path(base));
    const BuildResult r = build_image(spec, from_path(base / "k.hdf"));
    auto img = DiskImage::open(from_path(base / "k.hdf"), true);
    Volume* v = img->get_volume("DH0")->mount();
    if (dt[0] == 'D') {
        size_t skipped = 0;
        for (const auto& l : r.reports[0].lines) skipped += l.find("a soft link") != std::string::npos;
        EXPECT_EQ(skipped, 2u);
        return;
    }
    EXPECT_EQ(read_softlink(*v, "C/Alias").value_or("?"), "Real");
    EXPECT_EQ(read_softlink(*v, "S/Up").value_or("?"), "/C/Real");
    // and an image layer carries them on into another volume
    const DiskSpec spec2 = parse_descriptor(R"({"disk":{"size":"64M"},"partitions":[{"dostype":"SFS\\2",
        "layers":[{"source":{"image":"k.hdf"}}]}]})", from_path(base));
    build_image(spec2, from_path(base / "k2.hdf"));
    auto img2 = DiskImage::open(from_path(base / "k2.hdf"), true);
    Volume* v2 = img2->get_volume("DH0")->mount();
    EXPECT_EQ(read_softlink(*v2, "C/Alias").value_or("?"), "Real");
    EXPECT_EQ(read_softlink(*v2, "S/Up").value_or("?"), "/C/Real");
}

INSTANTIATE_TEST_SUITE_P(Targets, ComposeLinkTarget,
                         ::testing::Values("NGF\\\\0", "SFS\\\\2", "DOS\\\\3"),
                         [](const auto& info) { return std::string(info.param).substr(0, 3); });
#endif

// ---- boot blocks and RDB file system drivers (phase C2, step 6) ---------------

#include "rdb/rdisk.h"

TEST(ComposeBoot, AdfWithTheStandardBootBlock) {
    const auto base = scratch("boot_adf");
    put(base / "l/S/Startup-Sequence", "echo hi\n");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"kind":"adf"},"partitions":[{"dostype":"DOS\\1",
        "label":"Boot","bootblock":"2x3x","layers":[{"source":{"folder":"l"}}]}]})", from_path(base));
    build_image(spec, from_path(base / "b.adf"));
    const std::string img = slurp(base / "b.adf");
    ASSERT_GE(img.size(), 1024u);
    EXPECT_EQ(img.substr(0, 4), std::string("DOS\x01", 4));
    uint64_t acc = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        acc += uint32_t(uint8_t(img[i])) << 24 | uint32_t(uint8_t(img[i + 1])) << 16 |
               uint32_t(uint8_t(img[i + 2])) << 8 | uint8_t(img[i + 3]);
        if (acc > 0xFFFFFFFFull) acc = (acc & 0xFFFFFFFFull) + 1;
    }
    EXPECT_EQ(uint32_t(acc), 0xFFFFFFFFu);                         // a valid boot block sum
    const std::string code = slurp(to_path(AMIDISK_TEST_DATA) / "bootblocks/std_boot_2x3x.bin");
    EXPECT_EQ(img.substr(12, code.size()), code);
    auto di = DiskImage::open(from_path(base / "b.adf"), true);
    std::map<std::string, std::string> got;
    read_back(*di->get_volume("")->mount(), "", got);
    EXPECT_EQ(got["S/Startup-Sequence"], "echo hi\n");
}

TEST(ComposeBoot, PFS3DriverEmbeddedInTheRdb) {
    const auto base = scratch("boot_fshd");
    put(base / "l/x", "x");
    const std::string drv = from_path(to_path(AMIDISK_TEST_DATA) / "drivers/pfs3aio");
    const DiskSpec spec = parse_descriptor(std::string(R"({"disk":{"size":"32M"},"partitions":[{
        "dostype":"pfs3","bootable":true,"fs_driver":{"path":")") + drv + R"("},
        "layers":[{"source":{"folder":"l"}}]}]})", from_path(base));
    build_image(spec, from_path(base / "f.hdf"));
    auto di = DiskImage::open(from_path(base / "f.hdf"), true);
    ASSERT_NE(di->rdisk(), nullptr);
    ASSERT_EQ(di->rdisk()->filesystems().size(), 1u);
    EXPECT_EQ(di->rdisk()->filesystems()[0]->get_dos_type_str().substr(0, 5), "PFS\\3");
}

TEST(ComposeBoot, NoBootBlockOnOtherFileSystems) {
    const auto base = scratch("boot_sfs");
    stdfs::create_directories(base / "l");
    const DiskSpec spec = parse_descriptor(R"({"disk":{"size":"16M"},"partitions":[{"dostype":"SFS\\0",
        "bootblock":"2x3x","layers":[{"source":{"folder":"l"}}]}]})", from_path(base));
    EXPECT_THROW(build_image(spec, from_path(base / "s.hdf")), ComposeError);
    const DiskSpec single = parse_descriptor(R"({"disk":{"kind":"single","size":"8M"},"partitions":[{
        "fs_driver":"x"}]})", from_path(base));
    EXPECT_THROW(build_image(single, from_path(base / "s2.hdf")), ComposeError);
}

// ---- cache, runtime, C interface (phase C3) ----------------------------------

#include "blkdev/blkdev.h"
#include "compose/amicompose.h"

namespace {

const char* kCacheDescriptor = R"({"disk":{"size":"16M"},"fixed_time":0,"timezone":"utc",
    "partitions":[{"label":"Cache","dostype":"DOS\\3","layers":[{"source":{"folder":"l"}}]}]})";

void write_descriptor(const stdfs::path& base, const std::string& text) {
    std::ofstream(base / "d.amicompose.json") << text;
}

}  // namespace

TEST(ComposeCache, TheKeyFollowsEveryInput) {
    const auto base = scratch("cache_key");
    put(base / "l/a", "aaaa", 1600000000);
    put(base / "l/b.uaem", "----rwed 2020-01-01 00:00:00.00 one\n");
    put(base / "l/b", "b", 1600000000);
    write_descriptor(base, kCacheDescriptor);
    const auto key = [&] { return content_key(load_descriptor(from_path(base / "d.amicompose.json"))); };
    const std::string k0 = key();
    EXPECT_EQ(k0.size(), 32u);
    EXPECT_EQ(key(), k0);
    put(base / "l/b.uaem", "----rwed 2020-01-01 00:00:00.00 two\n");   // same size, other text
    const std::string k1 = key();
    EXPECT_NE(k1, k0);
    put(base / "l/a", "aaab", 1600000000);                              // same size and date
    EXPECT_EQ(key(), k1) << "contents are not hashed: size and date stand for them";
    put(base / "l/a", "aaaa", 1600000001);
    EXPECT_NE(key(), k1);
    const std::string k2 = key();
    put(base / "l/new", "n", 1600000000);
    EXPECT_NE(key(), k2);
    const std::string k3 = key();
    std::string d = kCacheDescriptor;
    d.replace(d.find("Cache"), 5, "Other");
    write_descriptor(base, d);
    EXPECT_NE(key(), k3);
}

TEST(ComposeCache, BuildsOnceThenReuses) {
    const auto base = scratch("cache_reuse");
    put(base / "l/a", "aaaa", 1600000000);
    write_descriptor(base, kCacheDescriptor);
    const DiskSpec spec = load_descriptor(from_path(base / "d.amicompose.json"));
    bool built = false;
    const std::string p1 = build_cached(spec, "", {}, &built);
    EXPECT_TRUE(built);
    EXPECT_EQ(to_path(p1).parent_path(), base / ".amicompose-cache");
    const auto t1 = stdfs::last_write_time(to_path(p1));
    const std::string p2 = build_cached(spec, "", {}, &built);
    EXPECT_FALSE(built);
    EXPECT_EQ(p2, p1);
    EXPECT_EQ(stdfs::last_write_time(to_path(p2)), t1);
    put(base / "l/a", "aaaaa", 1600000000);
    const std::string p3 = build_cached(load_descriptor(from_path(base / "d.amicompose.json")), "", {}, &built);
    EXPECT_TRUE(built);
    EXPECT_NE(p3, p1);
    size_t tmps = 0;
    for (const auto& f : stdfs::directory_iterator(base / ".amicompose-cache"))
        tmps += from_path(f.path().filename()).find(".tmp-") != std::string::npos;
    EXPECT_EQ(tmps, 0u);
}

TEST(ComposeRuntime, WritesStayInTheSession) {
    const auto base = scratch("runtime");
    put(base / "l/a", "aaaa", 1600000000);
    write_descriptor(base, kCacheDescriptor);
    const DiskSpec spec = load_descriptor(from_path(base / "d.amicompose.json"));
    const std::string image = build_cached(spec);
    const std::string before = slurp(to_path(image));
    auto dev = open_composed(spec);
    ASSERT_EQ(dev->size_bytes(), before.size());
    std::vector<uint8_t> s(512);
    dev->read(512 * 3, s);
    EXPECT_TRUE(std::equal(s.begin(), s.end(), before.begin() + 512 * 3));
    std::vector<uint8_t> w(1024, 0xA5);
    dev->write(512 * 10, w);
    std::vector<uint8_t> r(1024);
    dev->read(512 * 10, r);
    EXPECT_EQ(r, w);
    dev->flush();
    EXPECT_TRUE(slurp(to_path(image)) == before);       // the base never changes
}

TEST(ComposeCApi, ImageOpenReadWrite) {
    const auto base = scratch("capi");
    put(base / "l/a", "aaaa", 1600000000);
    write_descriptor(base, kCacheDescriptor);
    const std::string desc = from_path(base / "d.amicompose.json");
    char path[1024], err[256];
    ASSERT_EQ(amicompose_image(desc.c_str(), nullptr, path, sizeof path, err, sizeof err), 0) << err;
    EXPECT_TRUE(stdfs::is_regular_file(to_path(path)));
    amicompose_disk* d = amicompose_open(desc.c_str(), "", err, sizeof err);
    ASSERT_NE(d, nullptr) << err;
    EXPECT_EQ(amicompose_size(d), 16u << 20);
    std::vector<uint8_t> b(512, 0x5A), r(512);
    EXPECT_EQ(amicompose_write(d, 512 * 7, b.data(), b.size()), 0);
    EXPECT_EQ(amicompose_read(d, 512 * 7, r.data(), r.size()), 0);
    EXPECT_EQ(r, b);
    EXPECT_EQ(amicompose_read(d, 100, r.data(), 512), -1);
    EXPECT_NE(std::string(amicompose_last_error(d)), "");
    EXPECT_EQ(amicompose_flush(d), 0);
    amicompose_close(d);
    EXPECT_EQ(amicompose_open((desc + ".missing").c_str(), nullptr, err, sizeof err), nullptr);
    EXPECT_NE(std::string(err), "");
}

TEST(ComposeCache, TheKeyDoesNotDependOnTheWorkingFolder) {
    const auto base = scratch("cache_cwd");
    put(base / "l/sub/a", "aaaa", 1600000000);
    write_descriptor(base, kCacheDescriptor);
    const auto here = stdfs::current_path();
    stdfs::current_path(base);
    const std::string k1 = content_key(load_descriptor("d.amicompose.json"));
    stdfs::current_path(base.parent_path());
    const std::string k2 = content_key(load_descriptor(from_path(base.filename() / "d.amicompose.json")));
    stdfs::current_path(here);
    EXPECT_EQ(k1, k2);
}

// ---- sessions: discard, delta, flat (phase C4) --------------------------------

namespace {

const char* kSessionDescriptor = R"({"disk":{"size":"16M"},"fixed_time":0,"timezone":"utc",
    "writes":{"session":"delta"},
    "partitions":[{"name":"DH0","label":"Ses","dostype":"SFS\\0","layers":[{"source":{"folder":"l"}}]}]})";

// Write a file through the engine onto a session's device, as a guest would.
void guest_write(const std::shared_ptr<BlockDevice>& dev, const std::string& path,
                 const std::string& text) {
    DiskImage img(dev, "", true);
    Volume* v = img.get_volume("DH0")->mount();
    v->write_file(path, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

std::map<std::string, std::string> tree_of(const std::shared_ptr<BlockDevice>& dev) {
    DiskImage img(dev, "", false);
    std::map<std::string, std::string> m;
    read_back(*img.get_volume("DH0")->mount(), "", m);
    m.erase(".recycled");
    return m;
}

}  // namespace

TEST(ComposeSession, DeltaComesBackOnTheSameBaseOnly) {
    const auto base = scratch("session_delta");
    put(base / "l/a", "aaaa", 1600000000);
    write_descriptor(base, kSessionDescriptor);
    const std::string desc = from_path(base / "d.amicompose.json");
    std::string image;
    {
        ComposedSession s(load_descriptor(desc));
        EXPECT_EQ(s.restored_blocks(), 0u);
        image = s.base_image();
        guest_write(s.device(), "guest", "written by the guest");
        EXPECT_GT(s.dirty_blocks(), 0u);
        EXPECT_EQ(s.finish(), desc + ".delta");
    }
    const std::string base_bytes = slurp(to_path(image));
    {
        ComposedSession s(load_descriptor(desc));
        EXPECT_GT(s.restored_blocks(), 0u);
        auto t = tree_of(s.device());
        EXPECT_EQ(t["guest"], summary("written by the guest"));
        EXPECT_EQ(t["a"], "aaaa");
        guest_write(s.device(), "second", "and again");
        s.finish();
    }
    {
        ComposedSession s(load_descriptor(desc));
        auto t = tree_of(s.device());
        EXPECT_EQ(t["guest"], summary("written by the guest"));
        EXPECT_EQ(t["second"], "and again");
    }
    EXPECT_TRUE(slurp(to_path(image)) == base_bytes);          // the base never changes
    // other inputs, another base: the delta does not fit it
    put(base / "l/b", "new", 1600000000);
    EXPECT_THROW(ComposedSession(load_descriptor(desc)), ComposeError);
}

TEST(ComposeSession, FlattenMakesAStandaloneImage) {
    const auto base = scratch("session_flat");
    put(base / "l/a", "aaaa", 1600000000);
    std::string d = kSessionDescriptor;
    d.replace(d.find("\"delta\"}"), 8, "\"flat\"}");
    write_descriptor(base, d);
    const std::string desc = from_path(base / "d.amicompose.json");
    ComposedSession s(load_descriptor(desc));
    guest_write(s.device(), "guest", "flattened");
    EXPECT_EQ(s.finish(), desc + ".flat.hdf");
    auto img = DiskImage::open(desc + ".flat.hdf", true);
    std::map<std::string, std::string> t;
    read_back(*img->get_volume("DH0")->mount(), "", t);
    EXPECT_EQ(t["guest"], "flattened");
    EXPECT_EQ(t["a"], "aaaa");
    const CheckReport cr = img->get_volume("DH0")->mount()->check(true);
    EXPECT_TRUE(cr.errors.empty());
}

TEST(ComposeSession, DiscardLeavesNothing) {
    const auto base = scratch("session_discard");
    put(base / "l/a", "aaaa", 1600000000);
    std::string d = kSessionDescriptor;
    d.replace(d.find(R"("writes":{"session":"delta"},)"), std::string(R"("writes":{"session":"delta"},)").size(), "");
    write_descriptor(base, d);
    const std::string desc = from_path(base / "d.amicompose.json");
    ComposedSession s(load_descriptor(desc));
    guest_write(s.device(), "guest", "gone");
    EXPECT_EQ(s.finish(), "");
    EXPECT_FALSE(stdfs::exists(to_path(desc + ".delta")));
    EXPECT_EQ(tree_of(ComposedSession(load_descriptor(desc)).device()).count("guest"), 0u);
}

TEST(ComposeCApi, FinishAndSave) {
    const auto base = scratch("capi_session");
    put(base / "l/a", "aaaa", 1600000000);
    write_descriptor(base, kSessionDescriptor);
    const std::string desc = from_path(base / "d.amicompose.json");
    char err[256], path[1024];
    amicompose_disk* d = amicompose_open(desc.c_str(), nullptr, err, sizeof err);
    ASSERT_NE(d, nullptr) << err;
    std::vector<uint8_t> b(512, 0x77);
    ASSERT_EQ(amicompose_write(d, 512 * 2000, b.data(), b.size()), 0);
    ASSERT_EQ(amicompose_save(d, "flat", (desc + ".copy.hdf").c_str()), 0) << amicompose_last_error(d);
    ASSERT_EQ(amicompose_finish(d, path, sizeof path), 0) << amicompose_last_error(d);
    EXPECT_EQ(std::string(path), desc + ".delta");
    EXPECT_EQ(amicompose_save(d, "zip", "x"), -1);
    amicompose_close(d);
    const std::string flat = slurp(to_path(desc + ".copy.hdf"));
    EXPECT_EQ(uint8_t(flat[512 * 2000]), 0x77);
    d = amicompose_open(desc.c_str(), nullptr, err, sizeof err);
    std::vector<uint8_t> r(512);
    ASSERT_EQ(amicompose_read(d, 512 * 2000, r.data(), r.size()), 0);
    EXPECT_EQ(r, b);                                            // the delta came back
    amicompose_close(d);
}

// ---- write-back (phase C5) ----------------------------------------------------

namespace {

Volume* first_volume(DiskImage& img) {
    VolumeRef* r = nullptr;
    try {
        r = img.get_volume("DH0");
    } catch (const std::exception&) {
        r = img.get_volume("");
    }
    return r ? r->mount() : nullptr;
}

// Everything the next build has to reproduce: kind, bits, comment, date, data.
void full_tree(Volume& v, const std::string& at, std::map<std::string, std::string>& out) {
    for (const auto& e : v.list_dir(at)) {
        const std::string n = e.name_str();
        if (at.empty() && (n == ".recycled" || n == ".restored")) continue;
        const std::string p = at.empty() ? n : at + "/" + n;
        std::string d = std::string(e.is_dir() ? "D" : e.is_link() ? "L" : "F") + " p" +
                        std::to_string(e.protect) + " c'" + e.comment_str() + "' t" +
                        std::to_string(e.mtime_unix);
        if (e.is_dir()) {
            full_tree(v, p, out);
        } else if (e.is_link()) {
            d += " -> " + read_softlink(v, p).value_or("?");
        } else {
            std::string data;
            v.read_file(p, [&](std::span<const uint8_t> c) { data.append(c.begin(), c.end()); });
            d += " " + summary(data);
        }
        out[p] = d;
    }
}

std::map<std::string, std::string> full_tree_of(const std::string& image) {
    auto img = DiskImage::open(image, true);
    std::map<std::string, std::string> m;
    full_tree(*first_volume(*img), "", m);
    return m;
}

std::string wb_descriptor(const Target& t, const std::string& timezone, const std::string& on_delete) {
    std::string disk = std::string(R"("disk":{"kind":")") + t.kind + "\"";
    if (*t.size) disk += std::string(R"(,"size":")") + t.size + "\"";
    disk += "}";
    return std::string("{") + disk + R"(,"timezone":")" + timezone +
           R"(","partitions":[{"name":"DH0","label":"Test","dostype":")" +
           std::string(t.dostype).replace(3, 1, "\\\\") +
           R"(","layers":[{"name":"base","source":{"folder":"base"}},{"name":"user","source":{"folder":"user"},"writable":true,"on_delete":")" +
           on_delete + R"("}]}]})";
}

void wb_sources(const stdfs::path& base) {
    put(base / "base/a", "lower a", 1700000000);
    put(base / "base/dir/b", "lower b", 1700000100);
    put(base / "base/dir/c", "lower c", 1700000200);
    put(base / "base/both", "lower both", 1700000300);
    put(base / "base/keep", "untouched", 1700000400);
    put(base / "user/u", "own u", 1700000500);
    put(base / "user/u2", "own u2", 1700000600);
    put(base / "user/both", "own both", 1700000700);
}

std::span<const uint8_t> bytes(const std::string& s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

}  // namespace

class ComposeWriteBack : public ::testing::TestWithParam<Target> {};

// The acceptance test of the design (§7): a session, written back, then
// built again, gives the session's tree -- names, kinds, bits, comments,
// dates and data.
TEST_P(ComposeWriteBack, RebuildEqualsTheSession) {
    const Target& t = GetParam();
    const auto base = scratch(std::string("writeback_") + t.name);
    wb_sources(base);
    write_descriptor(base, wb_descriptor(t, "utc", "whiteout"));
    const std::string desc = from_path(base / "d.amicompose.json");
    std::map<std::string, std::string> session_tree;
    std::string big(100000, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = char(i * 7 + i / 300);
    {
        ComposedSession s(load_descriptor(desc));
        DiskImage img(s.device(), "", true);
        Volume* v = first_volume(img);
        ASSERT_NE(v, nullptr);
        v->write_file("new", bytes("fresh"));
        v->write_file("dir/new2", bytes("n2"));
        v->write_file("a", bytes("changed a"));             // lower: copy-up
        v->write_file("u", bytes("changed u"));             // own
        v->write_file("big", bytes(big));
        v->delete_path("dir/c");                            // lower: whiteout
        v->delete_path("u2");                               // own only: removed
        v->delete_path("both");                             // both: removed + whiteout
        v->mkdir("nd");
        v->write_file("nd/f", bytes("in nd"));
        int64_t bdate = 0;
        for (const auto& e : v->list_dir("dir"))
            if (e.name_str() == "b") bdate = e.mtime_unix;
        WriteParams wp;                                     // bits and comment only
        wp.protect = 0x02;
        wp.comment = "a comment";
        wp.mtime = bdate;
        v->delete_path("dir/b");
        v->write_file("dir/b", bytes("lower b"), wp);
        full_tree(*v, "", session_tree);
        const WritebackResult r = s.write_back();
        EXPECT_EQ(r.skipped, 0u);
        for (const auto& l : r.plan) EXPECT_EQ(l.rfind("skip", 0), std::string::npos) << l;
        EXPECT_GT(r.applied, 8u);
    }
    EXPECT_EQ(slurp(base / "base/a"), "lower a");           // read-only layers never change
    EXPECT_TRUE(stdfs::exists(base / "base/dir/c"));
    EXPECT_FALSE(stdfs::exists(base / "user/u2"));
    EXPECT_EQ(slurp(base / "user/a"), "changed a");
    EXPECT_TRUE(stdfs::exists(to_path(desc + ".writeback.log")));
    const DiskSpec again = load_descriptor(desc);
    const std::string image = build_cached(again);
    EXPECT_EQ(full_tree_of(image), session_tree);
    // nothing changed: nothing to write back
    ComposedSession s2(again);
    EXPECT_TRUE(s2.write_back().plan.empty());
}

INSTANTIATE_TEST_SUITE_P(AllTargets, ComposeWriteBack, ::testing::ValuesIn(kTargets),
                         [](const auto& info) { return std::string(info.param.name); });

TEST(ComposeWriteBackRules, LocalTimeRoundTrip) {
    const Target t{"FFS", "rdb", "DOS\\3", "16M"};
    const auto base = scratch("writeback_local");
    wb_sources(base);
    write_descriptor(base, wb_descriptor(t, "local", "whiteout"));
    const std::string desc = from_path(base / "d.amicompose.json");
    std::map<std::string, std::string> session_tree;
    {
        ComposedSession s(load_descriptor(desc));
        DiskImage img(s.device(), "", true);
        Volume* v = first_volume(img);
        v->write_file("dir/new", bytes("x"));
        full_tree(*v, "", session_tree);
        s.write_back();
    }
    EXPECT_EQ(full_tree_of(build_cached(load_descriptor(desc))), session_tree);
}

TEST(ComposeWriteBackRules, OnDeleteModes) {
    const Target t{"SFS2", "rdb", "SFS\\2", "16M"};
    for (const std::string mode : {"delete", "trash", "ignore"}) {
        const auto base = scratch("writeback_ondelete_" + mode);
        wb_sources(base);
        write_descriptor(base, wb_descriptor(t, "utc", mode));
        const std::string desc = from_path(base / "d.amicompose.json");
        WritebackResult r;
        {
            ComposedSession s(load_descriptor(desc));
            DiskImage img(s.device(), "", true);
            Volume* v = first_volume(img);
            v->delete_path("both");                         // own + lower
            v->delete_path("dir/c");                        // lower only
            r = s.write_back();
        }
        const auto tree = full_tree_of(build_cached(load_descriptor(desc)));
        EXPECT_EQ(stdfs::exists(base / "user" / kWhiteoutFile), mode == "trash") << mode;
        if (mode == "trash") {                              // own copy kept aside, lower ones hidden
            EXPECT_EQ(slurp(base / "user" / kTrashFolder / "both"), "own both");
            EXPECT_EQ(tree.count("both"), 0u);
            EXPECT_EQ(tree.count("dir/c"), 0u);
            EXPECT_EQ(tree.count("dir/b"), 1u);
        } else if (mode == "ignore") {
            EXPECT_EQ(r.skipped, 2u);
            EXPECT_TRUE(stdfs::exists(base / "user/both"));
            EXPECT_EQ(tree.count("both"), 1u);
        } else {
            EXPECT_FALSE(stdfs::exists(base / "user/both")) << mode;
            EXPECT_EQ(tree.count("both"), 1u) << mode << ": the lower copy comes back";
            EXPECT_EQ(tree.count("dir/c"), 1u) << mode;
            EXPECT_NE(tree.at("both").find("lower both"), std::string::npos);
        }
    }
}

TEST(ComposeWriteBackRules, WhatTheLayerCannotHoldIsSkipped) {
    const auto base = scratch("writeback_skip");
    wb_sources(base);
    put(base / "top/t", "top", 1700000000);
    write_descriptor(base, R"({"disk":{"size":"16M"},"timezone":"utc","partitions":[{"name":"DH0","label":"T","dostype":"SFS\\0","layers":[
        {"name":"base","source":{"folder":"base"}},
        {"name":"user","source":{"folder":"user"},"mount":"dir","writable":true},
        {"name":"top","source":{"folder":"top"}}]}]})");
    const std::string desc = from_path(base / "d.amicompose.json");
    ComposedSession s(load_descriptor(desc));
    {
        DiskImage img(s.device(), "", true);
        Volume* v = first_volume(img);
        v->write_file("t", bytes("guest"));                 // from the layer above
        v->write_file("a", bytes("guest"));                 // outside the mount "dir"
        v->write_file("dir/x", bytes("ok"));
    }
    WritebackOptions o;
    o.dry_run = true;
    const auto dry = s.write_back(o);
    EXPECT_FALSE(stdfs::exists(base / "user/x"));           // a dry run writes nothing
    const auto r = s.write_back();
    EXPECT_EQ(r.plan, dry.plan);
    EXPECT_EQ(slurp(base / "user/x"), "ok");
    std::vector<std::string> skips;
    for (const auto& l : r.plan)
        if (l.rfind("skip", 0) == 0) skips.push_back(l);
    ASSERT_EQ(skips.size(), 3u) << ::testing::PrintToString(r.plan);
    EXPECT_NE(skips[0].find("DH0:a: outside the mount"), std::string::npos) << skips[0];
    EXPECT_NE(skips[1].find("DH0:dir/: the mount folder"), std::string::npos) << skips[1];
    EXPECT_NE(skips[2].find("DH0:t: layer top above"), std::string::npos) << skips[2];
}

TEST(ComposeWriteBackRules, ChangedLayersRefuse) {
    const auto base = scratch("writeback_stale");
    wb_sources(base);
    write_descriptor(base, wb_descriptor(Target{"SFS0", "rdb", "SFS\\0", "16M"}, "utc", "whiteout"));
    const std::string desc = from_path(base / "d.amicompose.json");
    ComposedSession s(load_descriptor(desc));
    put(base / "base/later", "changed on the host", 1700000000);
    EXPECT_THROW(s.write_back(), ComposeError);
}
