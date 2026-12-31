"""`amidisk compose`: descriptors, union, build, cache, sessions, write-back.
The cases are those of the C++ tests (test_compose.cpp); what both tools make
of the same descriptor is compared in test_cli_parity.py."""

import calendar
import contextlib
import io
import json
import os
import shutil
import struct
import sys
import tarfile
import tempfile
import time
import unittest

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(TEST_DIR), "src"))
DATA = os.path.join(os.path.dirname(os.path.dirname(TEST_DIR)), "data")

from amidisk import open_image  # noqa: E402
from amidisk.cli import main  # noqa: E402
from amidisk.compose import (  # noqa: E402
    ComposedSession, ComposeError, build_cached, build_image, content_key, load_descriptor,
    open_composed, parse_descriptor)
from amidisk.compose.common import (  # noqa: E402
    TRASH_FOLDER, WHITEOUT_FILE, NameRules, glob_match, link_target, read_softlink, to_datetime,
    unix_time)
from amidisk.compose.sidecar import (  # noqa: E402
    flags_from_protect, load_folder_meta, parse_amimeta, parse_uaefsdb, parse_uaem,
    protect_from_flags)
from amidisk.compose.union import build_union  # noqa: E402
from amidisk.image import DiskImage, ImageError  # noqa: E402

TARGETS = {     # name: (disk kind, dostype, size)
    "ofs": ("rdb", "DOS\\0", "16M"), "ffs": ("rdb", "DOS\\1", "16M"),
    "ofs_intl": ("rdb", "DOS\\2", "16M"), "ffs_intl": ("rdb", "DOS\\3", "16M"),
    "ofs_dc": ("rdb", "DOS\\4", "16M"), "ffs_dc": ("rdb", "DOS\\5", "16M"),
    "ofs_long": ("rdb", "DOS\\6", "16M"), "ffs_long": ("rdb", "DOS\\7", "16M"),
    "pfs3": ("rdb", "PFS\\3", "16M"), "sfs0": ("rdb", "SFS\\0", "16M"),
    "sfs2": ("rdb", "SFS\\2", "16M"), "ngfs": ("rdb", "NGF\\0", "64M"),
    "single": ("single", "DOS\\3", "8M"), "adf_ofs": ("adf", "DOS\\0", None),
    "adf_ffs": ("adf-hd", "DOS\\1", None),
}
OWN = (b".recycled", b".restored")      # made by the file systems themselves


def for_all_targets(cls):
    """check_X(target) becomes a test method per target."""
    for name in [n for n in dir(cls) if n.startswith("check_")]:
        for target in TARGETS:
            def run(self, name=name, target=target):
                getattr(self, name)(target)
            setattr(cls, "test_%s_%s" % (name[6:], target), run)
    return cls


def fsdb_record(aname, nname, mode, comment=b""):
    return (b"\1" + struct.pack(">I", mode) + aname.ljust(257, b"\0") + nname.ljust(257, b"\0")
            + comment.ljust(81, b"\0"))


def volume(image):
    try:
        return image.get_volume("DH0").mount()
    except ImageError:
        return image.get_volume("").mount()


def tree(vol, path=b""):
    """path -> (kind, bits, comment, date, data) of everything on a volume."""
    out = {}
    for e in vol.list_dir(path):
        name = bytes(e.name)
        if not path and name in OWN:
            continue
        p = path + b"/" + name if path else name
        data = None
        if e.is_link():
            data = read_softlink(vol, p)
        elif not e.is_dir():
            data = b"".join(vol.read_file(p))
            assert len(data) == e.size
        out[p] = ("L" if e.is_link() else "D" if e.is_dir() else "F", e.protect,
                  bytes(e.comment), unix_time(e), data)
        if e.is_dir():
            out.update(tree(vol, p))
    return out


def tree_of(path):
    with open_image(path) as img:
        return tree(volume(img))


class ComposeCase(unittest.TestCase):
    def setUp(self):
        self.base = tempfile.mkdtemp(prefix="amicompose-")
        self.addCleanup(shutil.rmtree, self.base)

    def path(self, *parts):
        return os.path.join(self.base, *parts)

    def put(self, name, data, mtime=1700000000):
        path = self.path(*name.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as fh:
            fh.write(data)
        os.utime(path, (mtime, mtime))
        return path

    def get(self, *parts):
        with open(self.path(*parts), "rb") as fh:
            return fh.read()

    def spec(self, partitions, disk=None, **top):
        """A spec with one partition per item; a list of layers is DOS\\3."""
        partitions = [{"layers": p} if isinstance(p, list) else p for p in partitions]
        return parse_descriptor(json.dumps(dict(
            {"disk": disk or {"size": "16M"}, "partitions": partitions}, **top)), self.base)

    def target(self, name, layers, **top):
        kind, dostype, size = TARGETS[name]
        disk = {"kind": kind, "size": size} if size else {"kind": kind}
        return dict({"disk": disk, "timezone": "utc", "partitions": [
            {"name": "DH0", "label": "Test", "dostype": dostype, "layers": layers}]}, **top)

    def write_descriptor(self, value):
        path = self.path("d.amicompose.json")
        with open(path, "w") as fh:
            json.dump(value, fh)
        return path

    def build(self, spec, name="out.hdf"):
        result = build_image(spec, self.path(name))
        return result, self.path(name)

    def union(self, layers, dostype="DOS\\3"):
        root, report = build_union(self.spec([{"dostype": dostype, "layers": layers}]).partitions[0])
        out = {}

        def walk(node, path):
            for c in node.ordered():
                p = path + c.name.decode("latin-1")
                out[p] = "D" if c.is_dir else "%s@%d" % (os.path.basename(c.host_path), c.layer)
                walk(c, p + "/")
        walk(root, "")
        return out, report


def folder(name, **more):
    return dict({"name": name, "source": {"folder": name}}, **more)


class Descriptor(ComposeCase):
    def test_minimal_rdb_disk(self):
        d = parse_descriptor(r"""{
            "disk": {"kind": "rdb", "size": "64M"}, "fixed_time": "2026-12-11T00:00:00Z",
            "partitions": [{"name": "DH0", "label": "System", "dostype": "SFS\\2",
                            "bootable": true, "bootpri": 2, "size": "32M",
                            "layers": [{"name": "os", "source": {"folder": "os"}, "mount": "/C/"}]},
                           {"name": "DH1", "dostype": "pfs3"}]}""", self.base)
        self.assertEqual((d.kind, d.size, d.fixed_time), ("rdb", 64 << 20, 1796947200))
        a, b = d.partitions
        self.assertEqual((a.dos_type, a.bootable, a.boot_pri, a.size), (0x53465302, True, 2, 32 << 20))
        self.assertEqual((a.layers[0].mount, a.layers[0].folder), (b"C", self.path("os")))
        self.assertEqual((b.dos_type, b.size, b.label), (0x50465303, 0, b"Empty"))

    def test_bad_descriptors(self):
        good = {"disk": {"size": "8M"}}
        for part in ({"colour": 1}, {"dostype": "XYZ"}, {"block_size": 700}, {"block_size": "1K"},
                     {"bootable": 1}, {"label": 5}, {"size": "-1M"}, {"fs_driver": {}}, 7,
                     {"layers": [{"source": {"folder": "a", "image": "b"}}]},
                     {"layers": [{"source": {"folder": "a", "partition": "b"}}]},
                     {"layers": [{"source": {"image": "a"}, "writable": True}]},
                     {"layers": [{"source": {"folder": "a"}, "writable": True, "include": "x"}]},
                     {"layers": [{"conflict": "maybe"}]}, {"layers": [{"on_delete": "burn"}]}):
            with self.subTest(part), self.assertRaises(ComposeError):
                parse_descriptor(json.dumps(dict(good, partitions=[part])), "/")
        for change in ({"disk": {"kind": "adf"}, "partitions": [{}, {}]}, {"disk": {}},
                       {"partitions": [{"name": "DH0"}, {"name": "dh0"}]}, {"partitions": []},
                       {"timezone": "mars"}, {"version": 2}, {"fixed_time": "today"},
                       {"writes": {"session": "x"}}, {"extra": 1}):
            with self.subTest(change), self.assertRaises(ComposeError):
                parse_descriptor(json.dumps(dict(good, **dict({"partitions": [{}]}, **change))), "/")
        with self.assertRaises(ComposeError):
            parse_descriptor("{", "/")

    def test_adf(self):
        d = parse_descriptor('{"disk":{"kind":"adf"},"partitions":[{}]}', "/")
        self.assertEqual((d.size, d.partitions[0].dos_type), (901120, 0x444F5300))

    def test_json_and_yaml_have_one_key(self):
        self.put("l/a", b"aaaa")
        self.put("d.amicompose.json", rb'{"disk":{"size":"16M"},"fixed_time":0,"timezone":"utc",'
                 rb'"partitions":[{"label":"Yaml","dostype":"DOS\\3","layers":[{"source":{"folder":"l"}}]}]}')
        text = (b"disk: {size: 16M}\nfixed_time: 0\ntimezone: utc\npartitions:\n- label: Yaml\n"
                b"  dostype: DOS\\3\n  layers:\n  - source: {folder: l}\n")
        self.put("e.amicompose.YML", text)
        a, b = (load_descriptor(self.path(n)) for n in ("d.amicompose.json", "e.amicompose.YML"))
        self.assertEqual(content_key(a), content_key(b))
        self.assertEqual(b.descriptor_path, self.path("e.amicompose.YML"))
        for name, data in (("bad.json", text), ("list.yaml", b"- a\n"), ("bytes.json", b"\xff")):
            self.put(name, data)
            with self.subTest(name), self.assertRaises(ComposeError):
                load_descriptor(self.path(name))


class Names(unittest.TestCase):
    def test_folding_and_limits(self):
        ofs, intl = NameRules(0x444F5300), NameRules(0x444F5303)
        self.assertEqual((ofs.key(b"abc\xe9"), intl.key(b"abc\xe9\xf7")), (b"ABC\xe9", b"ABC\xc9\xf7"))
        self.assertEqual([NameRules(t).max_len for t in (0x444F5300, 0x444F5307, 0x53465302, 0x4E474600)],
                         [30, 107, 107, 254])

    def test_globs(self):
        r = NameRules(0x444F5303)
        for pattern, path, want in (
                ("*.info", b"Disk.info", True), ("*.info", b"C/Disk.info", False),
                ("**/*.info", b"C/Disk.info", True), ("**/*.info", b"Disk.info", True),
                ("c/l?st", b"C/List", True), ("C/*", b"C/a/b", False), ("C/**", b"C/a/b", True),
                ("a.c", b"abc", False)):
            with self.subTest(pattern=pattern, path=path):
                self.assertEqual(glob_match(pattern, path, r), want)

    def test_link_targets(self):
        for host, amiga in (("x", b"x"), ("../x", b"/x"), ("../../lib/y", b"//lib/y"),
                            ("./z", b"z"), ("..", b"/"), ("/etc/passwd", None)):
            self.assertEqual(link_target(host), amiga)


class Union(ComposeCase):
    def test_upper_layers_shadow_and_folders_merge(self):
        for name in ("a/C/Dir", "a/C/List", "a/S/Startup-Sequence", "b/c/list", "b/Devs/x.device"):
            self.put(name, b"x")
        m, report = self.union([folder("a"), folder("b")])
        self.assertEqual(m, {"C": "D", "C/Dir": "Dir@0", "C/list": "list@1", "Devs": "D",
                             "Devs/x.device": "x.device@1", "S": "D",
                             "S/Startup-Sequence": "Startup-Sequence@0"})
        self.assertEqual((report.files, report.dirs), (4, 3))
        self.assertEqual(report.lines, ["shadow DH0:c/list (layer b over a)"])

    def test_whiteout_opaque_mount_from_filters(self):
        for name in ("os/C/Dir", "os/C/Format", "os/Devs/Old/a", "os/Prefs/x.info", "os/Prefs/Locale",
                     "add/new/kernel", "add/new/skip.bak", "add/other/zzz"):
            self.put(name, b"x")
        m, report = self.union([
            folder("os", exclude=["**/*.info"]),
            {"name": "wipe", "whiteout": ["C/Format", "Nope"], "opaque": "Devs/Old"},
            folder("add", **{"from": "new", "mount": "Kickstart", "exclude": ["**/*.bak"]})])
        self.assertEqual(m, {"C": "D", "C/Dir": "Dir@0", "Devs": "D", "Devs/Old": "D",
                             "Kickstart": "D", "Kickstart/kernel": "kernel@2",
                             "Prefs": "D", "Prefs/Locale": "Locale@0"})
        self.assertIn("whiteout DH0:Nope: nothing below (layer wipe)", report.lines)

    def test_bad_names_and_service_files(self):
        self.put("l/ok", b"1")
        self.put("l/.DS_Store", b"junk")
        self.put("l/ok.uaem", b"----rwed 2020-01-01 00:00:00.00")
        self.put("l/" + "n" * 31, b"long")          # over FFS's 30
        self.assertEqual(self.union([folder("l")])[0], {"ok": "ok@0"})
        self.assertEqual(self.union([folder("l")], "DOS\\7")[1].files, 2)

    def test_two_names_of_one_layer_that_are_one_on_the_amiga(self):
        self.put("l/f1", b"1")
        self.put("l/f2", b"2")
        self.put("l/.amimeta.json", b'{"entries": {"f2": {"name": "F1"}}}')
        self.assertEqual(self.union([folder("l")])[0], {"f1": "f1@0"})
        with self.assertRaises(ComposeError):
            self.union([folder("l", conflict="error")])

    def test_include_makes_no_empty_folders(self):
        for name in ("l/keep/a", "l/drop/b", "l/deep/drop/c", "base/drop/old"):
            self.put(name, b"x")
        m, _ = self.union([folder("base"), folder("l", include=["keep/**"])])
        self.assertEqual(sorted(m), ["drop", "drop/old", "keep", "keep/a"])

    def test_missing_folder(self):
        with self.assertRaises(ComposeError):
            self.union([folder("nowhere")])


class Sidecars(ComposeCase):
    def test_uaem_lines(self):
        m = parse_uaem(b"----rwed 2013-02-12 21:20:52.02 hello\n")
        self.assertEqual((m.protect, m.mtime, m.comment), (0, 1360704052, b"hello"))
        m = parse_uaem(b"hsparw-- 2000-01-01 00:00:00.00 \n")
        self.assertEqual((m.protect, m.comment), (0xF3, b""))
        self.assertIsNone(parse_uaem(b"rwed"))
        self.assertIsNone(parse_uaem(b"xxxxxxxx 2000-01-01 00:00:00.00 x"))
        for p in (0, 0x40, 0x0F, 0xF5):
            self.assertEqual(protect_from_flags(flags_from_protect(p)), p)

    def test_uaefsdb_records(self):
        m = parse_uaefsdb(fsdb_record(b"Gr\xfc\xdfe", b"Gr__e", 0x41, b"a comment") + bytes(600)
                          + fsdb_record(b"x", b"y", 0))
        self.assertEqual(sorted(m), ["Gr__e", "y"])
        self.assertEqual((m["Gr__e"].amiga_name, m["Gr__e"].protect, m["Gr__e"].comment),
                         (b"Gr\xfc\xdfe", 0x41, b"a comment"))
        self.assertIsNone(m["y"].comment)

    def test_precedence(self):
        self.put("f", b"x")
        self.put("f.uaem", b"-s--rwed 2020-01-02 03:04:05.00 from uaem\n")
        self.put(".amimeta.json", b'{"entries": {"f": {"comment": "from amimeta"}}}')
        self.put("_UAEFSDB.___", fsdb_record(b"F-amiga", b"f", 0x80, b"from fsdb"))
        m = load_folder_meta(self.base)["f"]
        self.assertEqual((m.comment, m.protect, m.mtime, m.amiga_name),
                         (b"from amimeta", 0x40, 1577934245, b"F-amiga"))
        for bad in ('{"protect": "rwed"}', '{"colour": 1}', '{"date": "x"}', "1"):
            with self.assertRaises(ComposeError):
                parse_amimeta('{"entries": {"f": %s}}' % bad, "x")


@for_all_targets
class Build(ComposeCase):
    def check_round_trip(self, target):
        self.put("a/C/Dir", b"d" * 3000)
        self.put("a/C/Gone", b"gone")
        self.put("a/S/Startup-Sequence", b"C:Dir\n")
        self.put("a/S/Startup-Sequence.uaem", b"-s--rwed 2020-01-02 03:04:05.00 boot script\n")
        self.put("a/Empty/.keep.uaem", b"")
        self.put("a/Docs/x", b"x")
        self.put("a/Docs.uaem", b"----rwe- 2018-07-08 09:10:11.00 my docs\n")
        self.put("a/odd_name", b"o")
        self.put("a/_UAEFSDB.___", fsdb_record(b"Odd*Name", b"odd_name", 0))
        self.put("b/C/Dir", b"upper dir")
        self.put("b/Big", bytes(range(256)) * 300)
        self.put("b/plain", b"p")
        self.put("b/.amimeta.json", b'{"entries": {"plain": {"protect": "----rw-d", '
                 b'"comment": "no exec", "date": "2021-05-06T07:08:09Z"}}}')
        self.put("b/deep/er/est/file", b"x")
        self.put("b/.restored/x", b"of an NGFS volume")
        self.put("b/.recycled/y", b"of an SFS volume")
        for i in range(60):                         # more than one directory block
            self.put("b/many/file number %d" % i, b"%d" % i)
        for f in ("a/C", "a/S", "a/Empty", "b/C", "b/deep/er/est", "b/deep/er", "b/deep", "b/many"):
            os.utime(self.path(*f.split("/")), (1600000000, 1600000000))
        d = self.target(target, [folder("a"), folder("b", whiteout=["C/Gone"])], fixed_time=1800000000)
        spec = parse_descriptor(json.dumps(d), self.base)
        _, path = self.build(spec)
        day = 1600000000

        def file(data, t=1700000000, protect=0, comment=b""):
            return "F", protect, comment, t, data
        want = {b"C": ("D", 0, b"", day, None), b"C/Dir": file(b"upper dir"),
                b"S": ("D", 0, b"", day, None),
                b"S/Startup-Sequence": file(b"C:Dir\n", 1577934245, 0x40, b"boot script"),
                b"Empty": ("D", 0, b"", day, None), b"Docs": ("D", 1, b"my docs", 1531041011, None),
                b"Docs/x": file(b"x"), b"Odd*Name": file(b"o"), b"Big": file(bytes(range(256)) * 300),
                b"plain": file(b"p", 1620284889, 2, b"no exec"), b"deep": ("D", 0, b"", day, None),
                b"deep/er": ("D", 0, b"", day, None), b"deep/er/est": ("D", 0, b"", day, None),
                b"deep/er/est/file": file(b"x"), b"many": ("D", 0, b"", day, None)}
        for i in range(60):
            want[b"many/file number %d" % i] = file(b"%d" % i)
        with open_image(path) as img:
            vol = volume(img)
            self.assertEqual(vol.label, "Test")
            self.assertEqual(tree(vol), want)
            report = vol.check(deep=True)
            self.assertEqual((report["errors"], report["warnings"]), ([], []))
            # the file system's own folder replaces the source's copy
            for own, name in ((b".restored", b"x"), (b".recycled", b"y")):
                if not NameRules(spec.partitions[0].dos_type).is_reserved(own):
                    self.assertEqual([bytes(e.name) for e in vol.list_dir(own)], [name])
        self.build(spec, "again.hdf")
        self.assertTrue(self.get("again.hdf") == self.get("out.hdf"), "two builds differ")


class BuildDisks(ComposeCase):
    def test_several_partitions(self):
        self.put("sys/S/Startup-Sequence", b"x")
        self.put("work/readme", b"y")
        _, path = self.build(self.spec([
            {"name": "DH0", "label": "Sys", "bootable": True, "bootpri": 5, "size": "24M",
             "block_size": 1024, "layers": [folder("sys")]},
            {"name": "DH1", "label": "Work", "dostype": "SFS\\0", "layers": [folder("work")]}],
            {"size": "96M"}))
        with open_image(path) as img:
            a, b = img.rdisk.get_partitions()
            self.assertEqual((a.drv_name, a.dos_env.dos_type, a.is_bootable(), a.dos_env.boot_pri,
                              a.get_block_size()), ("DH0", 0x444F5303, True, 5, 1024))
            self.assertEqual((b.drv_name, b.dos_env.dos_type), ("DH1", 0x53465300))
            self.assertIn(b"S/Startup-Sequence", tree(img.get_volume("DH0").mount()))
            self.assertIn(b"readme", tree(img.get_volume("DH1").mount()))

    def test_too_large_partition_and_existing_image(self):
        self.put("x", b"y")
        adf = self.spec([[]], {"kind": "adf"})
        with self.assertRaises(ComposeError):
            build_image(adf, self.path("x"))
        build_image(adf, self.path("x"), force=True)
        with self.assertRaises(ComposeError):
            self.build(self.spec([{"size": "20M"}]))

    def test_standard_boot_block(self):
        self.put("l/S/Startup-Sequence", b"echo hi\n")
        _, path = self.build(self.spec([{"dostype": "DOS\\1", "label": "Boot", "bootblock": "2x3x",
                                         "layers": [folder("l")]}], {"kind": "adf"}))
        data = self.get("out.hdf")
        total = 0
        for word in struct.unpack(">256I", data[:1024]):
            total += word
            total = (total & 0xFFFFFFFF) + 1 if total > 0xFFFFFFFF else total
        self.assertEqual((data[:4], total), (b"DOS\1", 0xFFFFFFFF))
        with open(os.path.join(DATA, "bootblocks", "std_boot_2x3x.bin"), "rb") as fh:
            code = fh.read()
        self.assertEqual(data[12:12 + len(code)], code)
        self.assertIn(b"S/Startup-Sequence", tree_of(path))

    def test_driver_in_the_rdb(self):
        self.put("l/x", b"x")
        driver = os.path.join(DATA, "drivers", "pfs3aio")
        _, path = self.build(self.spec([{"dostype": "pfs3", "fs_driver": {"path": driver, "version": "19.2"},
                                         "layers": [folder("l")]}], {"size": "32M"}))
        with open_image(path) as img:
            (fs,) = img.rdisk.get_filesystems()
            self.assertEqual((fs.fshd_blk.dos_type, fs.get_version_string()), (0x50465303, "19.2"))

    def test_boot_block_and_driver_where_they_do_not_belong(self):
        for part, disk in (({"dostype": "SFS\\0", "bootblock": "2x3x"}, None),
                           ({"fs_driver": "x"}, {"kind": "single", "size": "8M"}),
                           ({"fs_driver": "missing"}, None)):
            with self.subTest(part), self.assertRaises(ComposeError):
                build_image(self.spec([part], disk), self.path("no.hdf"), force=True)

    def test_local_time_by_default(self):
        self.put("l/f", b"x")
        _, path = self.build(self.spec([[folder("l")]]))
        self.assertEqual(tree_of(path)[b"f"][3], calendar.timegm(time.localtime(1700000000)))

    def test_backslash_belongs_to_the_name(self):
        self.put("l/blue_box", b"x")
        self.put("l/.amimeta.json", rb'{"entries": {"blue_box": {"name": "blue\\box"}}}')
        for dostype in ("DOS\\3", "PFS\\3", "SFS\\0", "NGF\\0"):
            with self.subTest(dostype):
                _, path = self.build(self.spec([{"dostype": dostype, "layers": [folder("l")]}],
                                               {"size": "64M"}), dostype[:3] + ".hdf")
                self.assertEqual(list(tree_of(path)), [b"blue\\box"])


class SourceLayers(ComposeCase):
    def test_a_partition_of_another_image(self):
        self.put("src/Tools/Tool", b"tool")
        self.put("src/Tools/Tool.uaem", b"-s--rwed 2019-03-04 05:06:07.00 a tool\n")
        self.put("src/Tools/Old", b"old")
        self.put("src/Docs/readme", b"doc")
        self.put("over/Tools/Old", b"new")
        self.build(self.spec([{"name": "SRC", "dostype": "pfs3", "layers": [folder("src")]}]), "src.hdf")
        for dostype in ("DOS\\3", "DOS\\7", "SFS\\2", "NGF\\0", "pfs3"):
            with self.subTest(dostype):
                _, path = self.build(self.spec([{"dostype": dostype, "layers": [
                    {"source": {"image": "src.hdf", "partition": "SRC"}, "from": "Tools", "mount": "C"},
                    {"source": {"image": "src.hdf"}, "include": ["Docs/**"]},
                    {"source": {"folder": "over/Tools"}, "mount": "C"}]}], {"size": "64M"}),
                    dostype[:3] + dostype[-1] + ".hdf")
                t = tree_of(path)
                self.assertEqual({k: v[4] for k, v in t.items()}, {
                    b"C": None, b"C/Old": b"new", b"C/Tool": b"tool", b"Docs": None, b"Docs/readme": b"doc"})
                self.assertEqual(t[b"C/Tool"][1:4], (0x40, b"a tool", 1551675967))

    def test_bad_sources(self):
        self.put("junk.hdf", b"x" * 4096)
        self.put("plain.txt", b"just text")
        for source in ({"image": "junk.hdf"}, {"image": "none.hdf"}, {"archive": "plain.txt"},
                       {"archive": "none.lha"}):
            with self.subTest(source), self.assertRaises(ComposeError):
                build_union(self.spec([[{"source": source}]]).partitions[0])
        self.assertEqual(os.listdir(self.path(".amicompose-cache")) if
                         os.path.exists(self.path(".amicompose-cache")) else [], [])

    def test_a_tar(self):
        with tarfile.open(self.path("games.tar"), "w") as tar:
            for name, data in (("Quake/glquake", b"binary"), ("Quake/id1/pak0.pak", b"P" * 5000),
                               ("readme", b"hello")):
                info = tarfile.TarInfo(name)
                info.size, info.mtime = len(data), 1600000000
                tar.addfile(info, io.BytesIO(data))
        self.put("over/Games/readme", b"mine")
        spec = self.spec([{"dostype": "SFS\\2", "layers": [
            {"source": {"archive": "games.tar"}, "mount": "Games"}, folder("over")]}], timezone="utc")
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            _, path = self.build(spec)
        self.assertEqual(out.getvalue(), "")        # stdout belongs to `compose image`
        t = tree_of(path)
        self.assertEqual({k: v[4] for k, v in t.items()}, {
            b"Games": None, b"Games/Quake": None, b"Games/Quake/glquake": b"binary",
            b"Games/Quake/id1": None, b"Games/Quake/id1/pak0.pak": b"P" * 5000, b"Games/readme": b"mine"})
        self.assertEqual(t[b"Games/Quake/glquake"][3], 1600000000)
        self.assertEqual(os.listdir(self.path(".amicompose-cache")), [])    # the scratch volume is gone

    @unittest.skipIf(os.name == "nt", "symlinks need privileges on Windows")
    def test_soft_links(self):
        self.put("l/C/Real", b"real")
        os.makedirs(self.path("l", "S"))
        os.symlink("Real", self.path("l", "C", "Alias"))
        os.symlink("../C/Real", self.path("l", "S", "Up"))
        os.symlink(self.path("l", "C", "Real"), self.path("l", "Copy"))     # absolute: copied
        for dostype in ("NGF\\0", "SFS\\2", "DOS\\3"):
            with self.subTest(dostype):
                result, path = self.build(self.spec([{"dostype": dostype, "layers": [folder("l")]}],
                                                    {"size": "64M"}), dostype[:3] + ".hdf")
                t = tree_of(path)
                self.assertEqual(t[b"Copy"][4], b"real")
                if dostype[0] == "D":
                    self.assertEqual(sum("a soft link" in x for x in result.reports[0].lines), 2)
                    continue
                want = [("L", b"Real"), ("L", b"/C/Real")]
                self.assertEqual([(t[p][0], t[p][4]) for p in (b"C/Alias", b"S/Up")], want)
                _, path = self.build(self.spec([{"dostype": "SFS\\2", "layers": [
                    {"source": {"image": dostype[:3] + ".hdf"}}]}], {"size": "64M"}), "2" + dostype[:3])
                t = tree_of(path)
                self.assertEqual([(t[p][0], t[p][4]) for p in (b"C/Alias", b"S/Up")], want)


class Cache(ComposeCase):
    def setUp(self):
        super().setUp()
        self.put("l/a", b"aaaa", 1600000000)
        self.value = {"disk": {"size": "16M"}, "fixed_time": 0, "timezone": "utc",
                      "partitions": [{"label": "Cache", "layers": [folder("l")]}]}
        self.file = self.write_descriptor(self.value)

    def test_the_key_follows_every_input(self):
        def key():
            return content_key(load_descriptor(self.file))

        self.put("l/b.uaem", b"----rwed 2020-01-01 00:00:00.00 one\n")
        keys = [key()]
        self.assertEqual(key(), keys[0])
        self.put("l/b.uaem", b"----rwed 2020-01-01 00:00:00.00 two\n")      # same size, other text
        keys.append(key())
        self.put("l/a", b"aaab", 1600000000)        # same size and date: contents are not hashed
        self.assertEqual(key(), keys[-1])
        self.put("l/a", b"aaaa", 1600000001)
        keys.append(key())
        self.put("l/new", b"n")
        keys.append(key())
        self.value["partitions"][0]["label"] = "Other"
        self.write_descriptor(self.value)
        keys.append(key())
        self.assertEqual(len(set(keys)), len(keys))

    def test_the_key_does_not_depend_on_the_working_folder(self):
        here, want = os.getcwd(), content_key(load_descriptor(self.file))
        try:
            os.chdir(self.base)
            self.assertEqual(content_key(load_descriptor("d.amicompose.json")), want)
        finally:
            os.chdir(here)

    def test_builds_once_then_reuses(self):
        a, built = build_cached(load_descriptor(self.file))
        self.assertTrue(built)
        self.assertEqual(os.path.dirname(a), self.path(".amicompose-cache"))
        self.assertEqual(build_cached(load_descriptor(self.file)), (a, False))
        self.put("l/a", b"aaaaa", 1600000000)
        b, built = build_cached(load_descriptor(self.file))
        self.assertTrue(built and a != b)
        self.assertEqual(len(os.listdir(self.path(".amicompose-cache"))), 2)
        self.value["partitions"][0]["size"] = "99M"     # a failed build leaves nothing
        self.write_descriptor(self.value)
        with self.assertRaises(ComposeError):
            build_cached(load_descriptor(self.file))
        self.assertEqual(len(os.listdir(self.path(".amicompose-cache"))), 2)

    def test_writes_stay_in_the_overlay(self):
        spec = load_descriptor(self.file)
        path, _ = build_cached(spec)
        with open(path, "rb") as fh:
            before = fh.read()
        dev = open_composed(spec)
        dev.write(10, b"\xa5" * 1024)
        self.assertEqual(dev.read(10, 2), b"\xa5" * 1024)
        self.assertEqual(dev.read(3), before[512 * 3:512 * 4])
        dev.base.close()
        with open(path, "rb") as fh:
            self.assertTrue(fh.read() == before)


class Sessions(ComposeCase):
    def setUp(self):
        super().setUp()
        self.put("l/a", b"aaaa", 1600000000)

    def descriptor(self, policy):
        return self.write_descriptor({
            "disk": {"size": "16M"}, "fixed_time": 0, "timezone": "utc", "writes": {"session": policy},
            "partitions": [{"name": "DH0", "dostype": "SFS\\0", "layers": [folder("l")]}]})

    def test_a_delta_comes_back_on_the_same_base_only(self):
        file = self.descriptor("delta")
        for n, name in enumerate((b"guest", b"second", b"third")):
            with ComposedSession(load_descriptor(file)) as s:
                self.assertEqual(bool(s.restored_blocks), n > 0)
                vol = volume(DiskImage("", writable=True, blkdev=s.device))
                self.assertEqual(sorted(tree(vol)), sorted([b"a", b"guest", b"second"][:n + 1]))
                vol.write_file(name, b"of the guest")
                self.assertEqual(s.finish(), file + ".delta")
        self.assertEqual(sorted(tree_of(build_cached(load_descriptor(file))[0])), [b"a"])
        self.put("l/b", b"new")
        with self.assertRaises(ComposeError):
            ComposedSession(load_descriptor(file))

    def test_damaged_deltas(self):
        file = self.descriptor("delta")
        key = content_key(load_descriptor(file)).encode()
        for data in (b"", b"junk" * 20, b"AMICDLT1" + key, b"AMICDLT1" + key + struct.pack(">IQ", 1024, 0),
                     b"AMICDLT1" + key + struct.pack(">IQ", 512, 2) + bytes(520)):
            self.put("d.amicompose.json.delta", data)
            with self.subTest(data[:60]), self.assertRaises(ComposeError):
                ComposedSession(load_descriptor(file))

    def test_flatten_and_discard(self):
        file = self.descriptor("flat")
        with ComposedSession(load_descriptor(file)) as s:
            volume(DiskImage("", writable=True, blkdev=s.device)).write_file(b"guest", b"flat")
            self.assertEqual(s.finish(), file + ".flat.hdf")
            with self.assertRaises(ComposeError):
                s.flatten(s.base_image)
        with open_image(file + ".flat.hdf") as img:
            self.assertEqual({k: v[4] for k, v in tree(volume(img)).items()}, {b"a": b"aaaa", b"guest": b"flat"})
            self.assertEqual(volume(img).check(deep=True)["errors"], [])
        with ComposedSession(load_descriptor(self.descriptor("discard"))) as s:
            volume(DiskImage("", writable=True, blkdev=s.device)).write_file(b"guest", b"gone")
            self.assertEqual(s.finish(), "")
        self.assertFalse(os.path.exists(file + ".delta"))


class WriteBackCase(ComposeCase):
    def setUp(self):
        super().setUp()
        for n, (name, data) in enumerate((
                ("base/a", b"lower a"), ("base/dir/b", b"lower b"), ("base/dir/c", b"lower c"),
                ("base/both", b"lower both"), ("base/keep", b"untouched"), ("user/u", b"own u"),
                ("user/u2", b"own u2"), ("user/both", b"own both"))):
            self.put(name, data, 1700000000 + 100 * n)

    def descriptor(self, target, on_delete="whiteout", **top):
        return self.write_descriptor(self.target(
            target, [folder("base"), folder("user", writable=True, on_delete=on_delete)], **top))

    @contextlib.contextmanager
    def guest(self, file):
        with ComposedSession(load_descriptor(file)) as s:
            yield s, volume(DiskImage("", writable=True, blkdev=s.device))


@for_all_targets
class WriteBack(WriteBackCase):
    def check_rebuild_equals_the_session(self, target):
        file = self.descriptor(target)
        with self.guest(file) as (s, vol):
            vol.write_file(b"new", b"fresh")
            vol.write_file(b"dir/new2", b"n2")
            vol.write_file(b"a", b"changed a")          # lower: copy-up
            vol.write_file(b"u", b"changed u")          # own
            vol.write_file(b"big", bytes((i * 7 + i // 300) % 256 for i in range(100000)))
            vol.write_file(b"caf\xe9*x\\y", b"a name for the sidecar")
            vol.delete(b"dir/c")                        # lower: whiteout
            vol.delete(b"u2")                           # own only: removed
            vol.delete(b"both")                         # both: removed and whiteout
            vol.mkdir(b"nd")
            vol.write_file(b"nd/f", b"in nd")
            date = to_datetime(tree(vol)[b"dir/b"][3])  # bits and comment only
            vol.delete(b"dir/b")
            vol.write_file(b"dir/b", b"lower b", protect=2, comment=b"a comment", mtime=date)
            want = tree(vol)
            result = s.write_back()
            self.assertEqual(result.skipped, 0, result.plan)
            self.assertGreater(result.applied, 8)
        self.assertEqual(self.get("base", "a"), b"lower a")     # read-only layers never change
        self.assertTrue(os.path.exists(self.path("base", "dir", "c")))
        self.assertFalse(os.path.exists(self.path("user", "u2")))
        self.assertEqual(self.get("user", "a"), b"changed a")
        self.assertTrue(os.path.exists(file + ".writeback.log"))
        self.assertEqual(tree_of(build_cached(load_descriptor(file))[0]), want)
        with self.guest(file) as (s, vol):              # nothing changed: nothing to write
            self.assertEqual(s.write_back().plan, [])


class WriteBackRules(WriteBackCase):
    def test_local_time(self):
        file = self.descriptor("ffs_intl", timezone="local")
        with self.guest(file) as (s, vol):
            vol.write_file(b"dir/new", b"x")
            want = tree(vol)
            s.write_back()
        self.assertEqual(tree_of(build_cached(load_descriptor(file))[0]), want)

    @unittest.skipIf(os.name == "nt", "symlinks need privileges on Windows")
    def test_soft_links_and_kind_changes(self):
        file = self.descriptor("sfs2")
        with self.guest(file) as (s, vol):
            vol.make_softlink(b"dir/link", b"/keep")
            vol.delete(b"u")
            vol.mkdir(b"u")
            vol.write_file(b"u/in", b"x")
            vol.delete(b"dir/b")
            vol.write_file(b"dir/B", b"other case")
            want = tree(vol)
            s.write_back()
        self.assertEqual(os.readlink(self.path("user", "dir", "link")), "../keep")
        self.assertEqual(tree_of(build_cached(load_descriptor(file))[0]), want)

    def delete_both(self, mode):
        """(write-back result, tree of the next build)"""
        file = self.descriptor("sfs2", mode)
        with self.guest(file) as (s, vol):
            vol.delete(b"both")                         # own and lower
            vol.delete(b"dir/c")                        # lower only
            result = s.write_back()
        self.assertEqual(os.path.exists(self.path("user", WHITEOUT_FILE)), mode == "trash")
        return result, tree_of(build_cached(load_descriptor(file))[0])

    def test_on_delete_delete(self):
        _, t = self.delete_both("delete")
        self.assertFalse(os.path.exists(self.path("user", "both")))
        self.assertEqual(t[b"both"][4], b"lower both")  # comes back
        self.assertIn(b"dir/c", t)

    def test_on_delete_trash(self):
        _, t = self.delete_both("trash")                # own copy kept aside, lower ones hidden
        self.assertEqual(self.get("user", TRASH_FOLDER, "both"), b"own both")
        self.assertFalse({b"both", b"dir/c"} & t.keys())

    def test_on_delete_ignore(self):
        result, t = self.delete_both("ignore")
        self.assertEqual(result.skipped, 2)
        self.assertEqual(t[b"both"][4], b"own both")

    def test_what_the_layer_cannot_hold_is_skipped(self):
        self.put("top/t", b"top")
        file = self.write_descriptor(self.target("sfs0", [
            folder("base"), folder("user", mount="dir", writable=True), folder("top")]))
        with self.guest(file) as (s, vol):
            vol.write_file(b"t", b"guest")              # from the layer above
            vol.write_file(b"a", b"guest")              # outside the mount "dir"
            vol.write_file(b"dir/x", b"ok")
            dry = s.write_back(dry_run=True)
            self.assertFalse(os.path.exists(self.path("user", "x")))
            result = s.write_back()
        self.assertEqual(result.plan, dry.plan)
        self.assertEqual(self.get("user", "x"), b"ok")
        skips = [x for x in result.plan if x.startswith("skip")]
        self.assertEqual(len(skips), 3)
        for line, why in zip(skips, ("DH0:a: outside the mount", "DH0:dir/: the mount folder",
                                     "DH0:t: layer top above")):
            self.assertIn(why, line)

    def test_changed_layers_refuse(self):
        with self.guest(self.descriptor("sfs0")) as (s, _):
            self.put("base/later", b"changed on the host")
            with self.assertRaises(ComposeError):
                s.write_back()


class Commands(WriteBackCase):
    def run_cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = main(["compose", *args])
        return code, out.getvalue(), err.getvalue()

    def test_a_session_through_the_command_line(self):
        file = self.descriptor("ffs_intl", writes={"session": "delta"})
        self.assertEqual(self.run_cli("session", file), (0, "delta %s.delta\n" % file, ""))
        self.assertIn("DH0: 7 files, 1 folders", self.run_cli("plan", file)[1])
        self.assertIn("          8  both  [user]\n", self.run_cli("ls", file, "-p", "dh0")[1])
        code, path, err = self.run_cli("image", file)
        self.assertEqual((code, err.split()[-2]), (0, "built"))
        self.assertEqual(self.run_cli("image", "-q", file), (0, path, ""))
        self.assertEqual(self.run_cli("writeback", file)[0], 1)         # no session yet
        with self.guest(file) as (s, vol):
            vol.write_file(b"new", b"fresh")
            s.finish()
        self.assertEqual(self.run_cli("flatten", file, self.path("flat.hdf"))[0], 0)
        self.assertEqual(tree_of(self.path("flat.hdf"))[b"new"][4], b"fresh")
        code, out, _ = self.run_cli("writeback", "-n", file)
        self.assertEqual((code, out), (0, "create DH0:new -> user\nwould apply 1, skipped 0\n"))
        self.assertEqual(self.run_cli("writeback", file)[0], 0)
        self.assertEqual(self.get("user", "new"), b"fresh")
        self.assertTrue(os.path.exists(file + ".delta.written-back"))
        # the same from a raw image, on the base it was made on: now stale
        key = os.path.basename(path.strip())[:-4]
        code, _, err = self.run_cli("writeback", file, "--image", self.path("flat.hdf"), "--key", key)
        self.assertEqual(code, 1)
        self.assertIn("the layers changed", err)

    def test_errors(self):
        self.assertEqual(self.run_cli("plan", self.path("none.json"))[::2],
                         (1, "error: cannot read %s\n" % self.path("none.json")))
        self.assertEqual(self.run_cli("ls", self.descriptor("ffs"), "-p", "DH7")[0], 1)


if __name__ == "__main__":
    unittest.main()
