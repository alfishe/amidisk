// Layered volumes, phase C7: YAML descriptors (compose/yaml.h).
//
// The subset was checked outside the unit tests against yaml-cpp (YAML 1.2)
// and PyYAML (YAML 1.1) on 2.7 million mutated documents: every document this
// reader accepts reads the same in both.  These tests pin the rules.

#include "compose/amicompose.h"
#include "compose/compose.h"
#include "compose/hostpath.h"
#include "compose/yaml.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace stdfs = std::filesystem;
using namespace amidisk;
using namespace amidisk::compose;
using json = nlohmann::json;

namespace {

stdfs::path scratch(const std::string& test) {
    stdfs::path p = to_path(AMIDISK_TEST_SCRATCH) / "compose_yaml" / test;
    stdfs::remove_all(p);
    stdfs::create_directories(p);
    return p;
}

void put(const stdfs::path& p, const std::string& text) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
    stdfs::last_write_time(p, stdfs::file_time_type::clock::now());
}

std::string error_of(const std::string& yaml) {
    try {
        parse_yaml(yaml);
    } catch (const ComposeError& e) {
        return e.what();
    }
    return "";
}

const char* kDescriptorYaml = R"(# a composed OS disk
version: 1
disk:
  kind: rdb
  size: 4G
timezone: utc
fixed_time: 2024-01-01T00:00:00Z
writes: {session: delta, delta: sessions/os.delta}
partitions:
  - name: DH0
    label: Workbench
    dostype: NGF\0          # a backslash is plain text outside double quotes
    block_size: 1024
    bootable: true
    bootpri: -5
    size: 1G
    layers:
      - name: os
        source:
          folder: layers/os
      - source: {image: base.hdf, partition: DH0}
        include: [C, S, "Libs/*", 'Devs/#?']
        exclude:
        - "*.bak"
        mount: "Work:"
      - {source: {archive: games.lha}, mount: Games}
  - name: DH1
    label: Work
    dostype: "SFS\\2"
    layers: []
)";

const char* kDescriptorJson = R"({
  "version": 1,
  "disk": {"kind": "rdb", "size": "4G"},
  "timezone": "utc",
  "fixed_time": "2024-01-01T00:00:00Z",
  "writes": {"session": "delta", "delta": "sessions/os.delta"},
  "partitions": [
    {"name": "DH0", "label": "Workbench", "dostype": "NGF\\0", "block_size": 1024,
     "bootable": true, "bootpri": -5, "size": "1G",
     "layers": [
       {"name": "os", "source": {"folder": "layers/os"}},
       {"source": {"image": "base.hdf", "partition": "DH0"},
        "include": ["C", "S", "Libs/*", "Devs/#?"], "exclude": ["*.bak"], "mount": "Work:"},
       {"source": {"archive": "games.lha"}, "mount": "Games"}]},
    {"name": "DH1", "label": "Work", "dostype": "SFS\\2", "layers": []}]
})";

}  // namespace

TEST(ComposeYaml, ADescriptorReadsAsItsJson) {
    EXPECT_EQ(parse_yaml(kDescriptorYaml), json::parse(kDescriptorJson));
}

TEST(ComposeYaml, BlockAndFlowForms) {
    const char* doc = R"(---
top:
- a
- - x
  - w
-
  nested: 1
- # a comment, then the item
  late: 2
-   wide: 3
    more: 4
flow: {x: [a,
       b], z: , "j":1, 'k' : [ ]}
trailing: [a, b, ]
empty:
"quoted key": v
'it''s': w
...
)";
    const json want = json::parse(R"({
        "top": ["a", ["x", "w"], {"nested": 1}, {"late": 2}, {"wide": 3, "more": 4}],
        "flow": {"x": ["a", "b"], "z": null, "j": 1, "k": []},
        "trailing": ["a", "b"], "empty": null, "quoted key": "v", "it's": "w"})");
    EXPECT_EQ(parse_yaml(doc), want);
    // JSON is a YAML flow document
    EXPECT_EQ(parse_yaml(kDescriptorJson), json::parse(kDescriptorJson));
}

TEST(ComposeYaml, ScalarsByTheCoreSchema) {
    const std::vector<std::pair<std::string, json>> cases = {
        {"~", nullptr}, {"null", nullptr}, {"NULL", nullptr}, {"", nullptr},
        {"true", true}, {"False", false},
        {"0", 0}, {"-0", 0}, {"+7", 7}, {"-5", -5}, {"0x1F", 31},
        {"9223372036854775807", INT64_MAX}, {"-9223372036854775808", INT64_MIN},
        {"18446744073709551615", UINT64_MAX},
        {"1.5", 1.5}, {".5", 0.5}, {"1.", 1.0},
        {"4G", "4G"}, {"a#b", "a#b"}, {"a # c", "a"}, {"a:b", "a:b"}, {":x", ":x"},
        {"-1foo", "-1foo"}, {"DH0:x", "DH0:x"}, {"NGF\\0", "NGF\\0"}, {"Devs/#?", "Devs/#?"},
        {"2024-01-01T00:00:00Z", "2024-01-01T00:00:00Z"},
        {"'0755'", "0755"}, {"\"yes\"", "yes"}, {"'a''b'", "a'b"},
        {R"("\t\x41\u00e9\" \\ \/")", "\tA\xC3\xA9\" \\ /"},
    };
    for (const auto& [text, value] : cases) {
        SCOPED_TRACE(text);
        EXPECT_EQ(parse_yaml("k: " + text + "\n")["k"], value);
    }
}

TEST(ComposeYaml, RefusesWhatParsersReadDifferently) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"k: yes", "boolean in YAML 1.1"},
        {"k: Off", "boolean in YAML 1.1"},
        {"k: n", "boolean in YAML 1.1"},
        {"on: x", "boolean in YAML 1.1"},
        {"k: 0755", "octal in YAML 1.1"},
        {"k: 0o17", "number in YAML 1.1"},
        {"k: 1_000", "number in YAML 1.1"},
        {"k: 1:30", "number in YAML 1.1"},
        {"k: -0x1F", "number in YAML 1.1"},
        {"k: 1e3", "float in YAML 1.2"},
        {"k: -.5", "float in YAML 1.2"},
        {"k: .inf", "not a JSON number"},
        {"k: 99999999999999999999", "64 bits"},
        {"<<: x", "merge key"},
        {"~: x", "not a string"},
        {"1: x", "not a string"},
        {"k: [Devs/#?]", "'?' in a plain scalar"},
        {"k: [:x]", "unexpected ':'"},
        {"k: {a:[b]}", "a blank is needed after ':'"},
        {"k: [a\n  , b]", "cannot start with ','"},
    };
    for (const auto& [text, why] : cases) {
        SCOPED_TRACE(text);
        EXPECT_NE(error_of(text).find(why), std::string::npos) << error_of(text);
    }
}

TEST(ComposeYaml, RefusesWhatIsOutsideTheSubset) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"k: &a x", "anchors"},
        {"k: *a", "aliases"},
        {"k: !!str x", "tags"},
        {"k: |\n  text", "block scalars"},
        {"k: >\n  text", "block scalars"},
        {"? k\n: v", "complex keys"},
        {"%YAML 1.2\n---\nk: v", "directives"},
        {"a: 1\n---\nb: 2", "several documents"},
        {"--- {a: 1}", "content on the '---' line"},
        {"k: some\n  more", "bad indentation"},
        {"k: \"open\n  close\"", "must end on its line"},
        {"a: 1\na: 2", "duplicate key"},
        {"k: {a: 1, a: 2}", "duplicate key"},
        {"a:\n\tb: 1", "tab in indentation"},
        {"k:\tv", "tab after ':'"},
        {"k: a\tb", "a tab outside quotes"},
        {"k: DH0:", "quote a scalar"},
        {"k: - a", "block sequence cannot start"},
        {"k: a: b", "block mapping cannot start"},
        {"k: [a, b", "unterminated flow"},
        {"k: [a,\nb]", "indented more than its key"},
        {"k: [a b c\n  d]", "expected ',' or ']'"},
        {"k: \"\\q\"", "unknown escape"},
        {"k: \"\\uD800\"", "Unicode scalar"},
        {"", "an empty document"},
        {"# only a comment\n", "an empty document"},
        {"  a: 1\nb: 2", "unexpected content"},
    };
    for (const auto& [text, why] : cases) {
        SCOPED_TRACE(text);
        EXPECT_NE(error_of(text).find(why), std::string::npos) << error_of(text);
    }
}

TEST(ComposeYaml, ErrorsCarryLineAndColumn) {
    EXPECT_EQ(error_of("a: 1\nb:\n  c: yes\n"),
              "yaml:3:6: 'yes' is a boolean in YAML 1.1 and a string in 1.2; quote it");
    EXPECT_EQ(error_of("a: [1,\n  [2] 3]\n"), "yaml:2:7: expected ',' or ']'");
}

TEST(ComposeYaml, SizesInBytes) {
    const DiskSpec d = parse_descriptor("disk: {size: 16777216}\npartitions:\n- size: 8388608\n", "/", true);
    EXPECT_EQ(d.size, 16u << 20);
    EXPECT_EQ(d.partitions[0].size, 8u << 20);
    EXPECT_THROW(parse_descriptor("disk: {size: -1}\npartitions:\n- label: x\n", "/", true), ComposeError);
    EXPECT_THROW(parse_descriptor("disk: {size: \"4:G\"}\npartitions:\n- label: x\n", "/", true), ComposeError);
}

TEST(ComposeYaml, CrLfAndByteOrderMark) {
    EXPECT_EQ(parse_yaml("\xEF\xBB\xBF" "a: 1\r\nb: [x, w]\r\n"), json::parse(R"({"a":1,"b":["x","w"]})"));
}

TEST(ComposeYaml, DescriptorsByExtensionWithTheSameKey) {
    const auto base = scratch("same_key");
    put(base / "l/a", "aaaa");
    const std::string json_text = R"({"disk":{"size":"16M"},"fixed_time":0,"timezone":"utc",
        "partitions":[{"label":"Yaml","dostype":"DOS\\3","layers":[{"source":{"folder":"l"}}]}]})";
    const std::string yaml_text =
        "disk: {size: 16M}\n"
        "fixed_time: 0\n"
        "timezone: utc\n"
        "partitions:\n"
        "- label: Yaml\n"
        "  dostype: DOS\\3\n"
        "  layers:\n"
        "  - source: {folder: l}\n";
    put(base / "d.amicompose.json", json_text);
    put(base / "d.amicompose.yaml", yaml_text);
    put(base / "e.amicompose.YML", yaml_text);
    EXPECT_TRUE(is_yaml_descriptor("x.amicompose.yaml"));
    EXPECT_TRUE(is_yaml_descriptor("x.YML"));
    EXPECT_FALSE(is_yaml_descriptor("x.amicompose.json"));
    const DiskSpec dj = load_descriptor(from_path(base / "d.amicompose.json"));
    const DiskSpec dy = load_descriptor(from_path(base / "d.amicompose.yaml"));
    const DiskSpec de = load_descriptor(from_path(base / "e.amicompose.YML"));
    EXPECT_EQ(content_key(dy), content_key(dj));
    EXPECT_EQ(content_key(de), content_key(dj));
    EXPECT_EQ(dy.descriptor_path, from_path(base / "d.amicompose.yaml"));

    // YAML text under a .json name is a JSON error, not silently YAML
    put(base / "bad.amicompose.json", yaml_text);
    EXPECT_THROW(load_descriptor(from_path(base / "bad.amicompose.json")), ComposeError);
    // a YAML document that is not a mapping
    put(base / "list.amicompose.yaml", "- a\n- b\n");
    EXPECT_THROW(load_descriptor(from_path(base / "list.amicompose.yaml")), ComposeError);

    // the C interface opens a YAML descriptor and builds the same base image
    char path_y[1024] = {0};
    char path_j[1024] = {0};
    char err[512] = {0};
    ASSERT_EQ(amicompose_image(from_path(base / "d.amicompose.yaml").c_str(), nullptr, path_y, sizeof path_y,
                               err, sizeof err), 0)
        << err;
    ASSERT_EQ(amicompose_image(from_path(base / "d.amicompose.json").c_str(), nullptr, path_j, sizeof path_j,
                               err, sizeof err), 0)
        << err;
    EXPECT_STREQ(path_y, path_j);
}
