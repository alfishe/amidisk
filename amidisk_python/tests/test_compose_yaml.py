"""YAML descriptors: the strict subset of compose/yaml.py. The cases are those
of the C++ tests (test_compose_yaml.cpp)."""

import json
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src"))

from amidisk.compose import ComposeError  # noqa: E402
from amidisk.compose.yaml import parse_yaml  # noqa: E402

DESCRIPTOR_YAML = r"""# a composed OS disk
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
"""

DESCRIPTOR_JSON = r"""{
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
}"""

FORMS = """---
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
"""

SCALARS = [
    ("~", None), ("null", None), ("NULL", None), ("", None), ("true", True), ("False", False),
    ("0", 0), ("-0", 0), ("+7", 7), ("-5", -5), ("0x1F", 31),
    ("9223372036854775807", 2**63 - 1), ("-9223372036854775808", -2**63),
    ("18446744073709551615", 2**64 - 1), ("1.5", 1.5), (".5", 0.5), ("1.", 1.0),
    ("4G", "4G"), ("a#b", "a#b"), ("a # c", "a"), ("a:b", "a:b"), (":x", ":x"),
    ("-1foo", "-1foo"), ("DH0:x", "DH0:x"), ("NGF\\0", "NGF\\0"), ("Devs/#?", "Devs/#?"),
    ("2024-01-01T00:00:00Z", "2024-01-01T00:00:00Z"), ("'0755'", "0755"), ('"yes"', "yes"),
    ("'a''b'", "a'b"), (r'"\t\x41\u00e9\" \\ \/"', "\tA\u00e9\" \\ /"),
]

REFUSED = [
    # read differently by YAML 1.1 parsers
    ("k: yes", "boolean in YAML 1.1"), ("k: Off", "boolean in YAML 1.1"),
    ("k: n", "boolean in YAML 1.1"), ("on: x", "boolean in YAML 1.1"),
    ("k: 0755", "octal in YAML 1.1"), ("k: 0o17", "number in YAML 1.1"),
    ("k: 1_000", "number in YAML 1.1"), ("k: 1:30", "number in YAML 1.1"),
    ("k: -0x1F", "number in YAML 1.1"), ("k: 1e3", "float in YAML 1.2"),
    ("k: -.5", "float in YAML 1.2"), ("k: .inf", "not a JSON number"),
    ("k: 99999999999999999999", "64 bits"), ("<<: x", "merge key"),
    ("~: x", "not a string"), ("1: x", "not a string"),
    ("k: [Devs/#?]", "'?' in a plain scalar"), ("k: [:x]", "unexpected ':'"),
    ("k: {a:[b]}", "a blank is needed after ':'"), ("k: [a\n  , b]", "cannot start with ','"),
    # outside the subset
    ("k: &a x", "anchors"), ("k: *a", "aliases"), ("k: !!str x", "tags"),
    ("k: |\n  text", "block scalars"), ("k: >\n  text", "block scalars"),
    ("? k\n: v", "complex keys"), ("%YAML 1.2\n---\nk: v", "directives"),
    ("a: 1\n---\nb: 2", "several documents"), ("--- {a: 1}", "content on the '---' line"),
    ("k: some\n  more", "bad indentation"), ("k: \"open\n  close\"", "must end on its line"),
    ("a: 1\na: 2", "duplicate key"), ("k: {a: 1, a: 2}", "duplicate key"),
    ("a:\n\tb: 1", "tab in indentation"), ("k:\tv", "tab after ':'"),
    ("k: a\tb", "a tab outside quotes"), ("k: DH0:", "quote a scalar"),
    ("k: - a", "block sequence cannot start"), ("k: a: b", "block mapping cannot start"),
    ("k: [a, b", "unterminated flow"), ("k: [a,\nb]", "indented more than its key"),
    ("k: [a b c\n  d]", "expected ',' or ']'"), ('k: "\\q"', "unknown escape"),
    ('k: "\\uD800"', "Unicode scalar"), ("", "an empty document"),
    ("# only a comment\n", "an empty document"), ("  a: 1\nb: 2", "unexpected content"),
]


class ComposeYaml(unittest.TestCase):
    def error(self, text):
        with self.assertRaises(ComposeError) as caught:
            parse_yaml(text)
        return str(caught.exception)

    def test_descriptor_reads_as_its_json(self):
        self.assertEqual(parse_yaml(DESCRIPTOR_YAML), json.loads(DESCRIPTOR_JSON))
        self.assertEqual(parse_yaml(DESCRIPTOR_JSON), json.loads(DESCRIPTOR_JSON))

    def test_block_and_flow_forms(self):
        self.assertEqual(parse_yaml(FORMS), {
            "top": ["a", ["x", "w"], {"nested": 1}, {"late": 2}, {"wide": 3, "more": 4}],
            "flow": {"x": ["a", "b"], "z": None, "j": 1, "k": []},
            "trailing": ["a", "b"], "empty": None, "quoted key": "v", "it's": "w"})

    def test_scalars_by_the_core_schema(self):
        for text, value in SCALARS:
            with self.subTest(text):
                got = parse_yaml("k: %s\n" % text)["k"]
                self.assertEqual((type(got), got), (type(value), value))

    def test_refusals(self):
        for text, why in REFUSED:
            with self.subTest(text):
                self.assertIn(why, self.error(text))

    def test_errors_carry_line_and_column(self):
        self.assertEqual(self.error("a: 1\nb:\n  c: yes\n"),
                         "yaml:3:6: 'yes' is a boolean in YAML 1.1 and a string in 1.2; quote it")
        self.assertEqual(self.error("a: [1,\n  [2] 3]\n"), "yaml:2:7: expected ',' or ']'")

    def test_crlf_and_byte_order_mark(self):
        self.assertEqual(parse_yaml("\ufeffa: 1\r\nb: [x, w]\r\n"), {"a": 1, "b": ["x", "w"]})


if __name__ == "__main__":
    unittest.main()
