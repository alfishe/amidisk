"""NGFS: format layout, objects, hard links, journal, CLI."""

import contextlib
import io
import os
import random
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from fsutil import MemDev, assert_clean, fragment_and_fill, random_ops
from amidisk import open_image
from amidisk.cli import main
from amidisk.fs.ffs import FSError
from amidisk.fs.ngfs import (NGFSVolume, _p32, _p64, block_size_for, layout,
                             name_key)


def volume(sectors=8192, label="T"):
    dev = MemDev(sectors)
    NGFSVolume(dev).format(label)
    return dev, NGFSVolume(dev).open()


class TestNGFS(unittest.TestCase):
    def test_format(self):
        dev, vol = volume()
        self.assertEqual(vol.label, "T")
        self.assertEqual([e.name_str() for e in vol.list_dir("")], [".restored"])
        self.assertEqual(vol.bs, 512)
        head = dev.read(0)
        self.assertEqual(head[:4], b"NGF\0")
        self.assertIn(b"Variant = 4\n", head)
        self.assertEqual(sum(struct.unpack(">128I", head)) & 0xFFFFFFFF, 0)
        assert_clean(self, vol)

    def test_block_size_table(self):
        for size, bs in ((1 << 20, 512), (10 << 20, 512), (11 << 20, 1024),
                         (1 << 30, 1024), (2 << 30, 2048), (200 << 30, 4096)):
            self.assertEqual(block_size_for(size), bs, size)
        with self.assertRaises(FSError):
            block_size_for(1000000)

    def test_layout_covers_everything_once(self):
        for total, bs in ((2048, 512), (8192, 512), (100000, 1024), (1 << 20, 2048)):
            lay = layout(total, bs, 2)
            covered = (lay["n"] - 1) * lay["bpm"] + lay["r"]
            self.assertEqual(covered + lay["n"] + 33 + lay["first_alloc"] + 1, total)

    def test_block_sizes(self):
        for sectors in (4096, 40000, 220000):
            dev, vol = volume(sectors)
            data = os.urandom(10000)
            vol.write_file("f", data, comment=b"note")
            vol = NGFSVolume(dev).open()
            self.assertEqual(bytes(vol.read_file_bytes("F")), data)
            self.assertEqual(vol.resolve("f").comment, b"note")
            assert_clean(self, vol)

    def test_case_rules(self):
        self.assertEqual(name_key(b"abc"), name_key(b"ABC"))
        self.assertEqual(name_key("é".encode()), name_key("É".encode()))
        self.assertNotEqual(name_key(b"\xe9"), name_key(b"\xc9"))    # Latin-1

    def test_name_limits(self):
        _, vol = volume()
        vol.write_file("n" * 254, b"1")
        with self.assertRaises(FSError):
            vol.write_file("n" * 255, b"1")
        assert_clean(self, vol)

    def test_empty_file_has_a_block(self):
        _, vol = volume()
        vol.write_file("empty", b"")
        self.assertEqual(len(vol._extents(vol.resolve("empty").blk)), 1)
        assert_clean(self, vol)

    def test_directory_extensions(self):
        _, vol = volume(16000)
        vol.mkdir("d")
        names = ["f%04d" % i for i in range(500)]
        for name in names:
            vol.write_file("d/" + name, name.encode())
        self.assertEqual([e.name_str() for e in vol.list_dir("d")], names)
        assert_clean(self, vol)
        random.Random(3).shuffle(names)
        for name in names:
            vol.delete("d/" + name)
        self.assertEqual(len(list(vol._dir_chain(vol.resolve("d").blk))), 1)
        assert_clean(self, vol)

    def test_random_operations(self):
        for sectors in (4000, 60000):
            dev, _ = volume(sectors)
            random_ops(self, lambda: NGFSVolume(dev).open(), 600, sectors)

    def test_full_disk_and_extent_extensions(self):
        _, vol = volume(3000)
        fragment_and_fill(self, vol)

    def test_softlink(self):
        _, vol = volume()
        vol.make_softlink("link", "T:some/where")
        entry = vol.resolve("link")
        self.assertTrue(entry.is_link())
        self.assertEqual(vol.read_softlink(entry), "T:some/where")
        vol.delete("link")
        assert_clean(self, vol)

    def test_hard_links(self):
        _, vol = volume()
        vol.mkdir("d")
        vol.write_file("target", b"content", comment=b"c")
        vol.make_hardlink("one", "target")
        vol.make_hardlink("d/two", "one")
        self.assertEqual(bytes(vol.read_file_bytes("d/two")), b"content")
        assert_clean(self, vol)
        vol.delete("one")
        assert_clean(self, vol)
        vol.make_hardlink("three", "target")
        vol.delete("target")                      # survives as the newest link
        self.assertEqual([e.name_str() for e in vol.list_dir("")],
                         [".restored", "d", "three"])
        self.assertEqual(bytes(vol.read_file_bytes("d/two")), b"content")
        assert_clean(self, vol)
        vol.delete("three")
        vol.delete("d/two")
        self.assertEqual(vol.list_dir("d"), [])
        assert_clean(self, vol)

    def test_directory_hard_link(self):
        _, vol = volume()
        vol.mkdir("dir")
        vol.write_file("dir/in", b"1")
        vol.make_hardlink("alias", "dir")
        self.assertEqual(bytes(vol.read_file_bytes("alias/in")), b"1")
        with self.assertRaises(FSError):
            vol.make_hardlink("dir/self", "dir")
        vol.delete("dir", recursive=True)
        self.assertEqual(bytes(vol.read_file_bytes("alias/in")), b"1")
        assert_clean(self, vol)

    def test_journal_is_replayed(self):
        dev, vol = volume()
        before = bytes(dev.data)
        vol.write_file("journaled", b"J" * 100)
        after = bytes(dev.data)
        # leave one changed cluster only in the journal, as after a crash
        changed = [i for i in range(vol.total)
                   if before[i * 512:(i + 1) * 512] != after[i * 512:(i + 1) * 512]]
        home = changed[0] & ~31
        dev.data[home * 512:(home + 32) * 512] = before[home * 512:(home + 32) * 512]
        dev.data[vol.journal * 512:(vol.journal + 32) * 512] = \
            after[home * 512:(home + 32) * 512]
        head = vol._blank(vol.journal + 32, 0, 0)
        _p64(head, 0x28, home)
        _p32(head, 0x34, 32)
        vol._write_sealed(vol.journal + 32, head)
        crashed = bytes(dev.data)
        vol = NGFSVolume(dev).open()
        self.assertTrue(vol.pending_transaction)
        self.assertEqual(bytes(vol.read_file_bytes("journaled")), b"J" * 100)
        self.assertEqual(bytes(dev.data), crashed)        # reading changes nothing
        vol.mkdir("after")
        vol = NGFSVolume(dev).open()
        self.assertFalse(vol.pending_transaction)
        self.assertEqual(bytes(vol.read_file_bytes("journaled")), b"J" * 100)
        assert_clean(self, vol)

    def test_check_reports_damage(self):
        dev, vol = volume()
        vol.write_file("f", b"data")
        blk = vol.resolve("f").blk
        dev.data[blk * 512 + 0x42] ^= 1
        report = NGFSVolume(dev).open().check()
        self.assertFalse(report["ok"])

    def test_backup_root_is_used(self):
        dev, vol = volume()
        dev.data[2 * 512 + 100] ^= 0xFF
        vol = NGFSVolume(dev).open()
        self.assertEqual(vol.label, "T")
        self.assertFalse(vol.check()["ok"])


class TestNGFSCli(unittest.TestCase):
    def run_cli(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = main(list(args))
        self.assertIn(rc, (0, None), out.getvalue())
        return out.getvalue()

    def test_partition_lifecycle(self):
        for dos_type in ("ngfs", "sfs2", "sfs0"):
            with self.subTest(dos_type), tempfile.TemporaryDirectory() as tmp:
                disk = os.path.join(tmp, "d.hdf")
                src = os.path.join(tmp, "src")
                out = os.path.join(tmp, "out")
                os.makedirs(os.path.join(src, "sub"))
                with open(os.path.join(src, "sub", "file"), "wb") as fh:
                    fh.write(b"payload" * 999)
                self.run_cli("create", disk, "--size", "20M")
                self.run_cli("rdb-init", disk)
                self.run_cli("part-add", disk, "DH0", "--dostype", dos_type,
                             "--format", "Vol", "--no-auto-fs")
                self.run_cli("put", "-r", disk + ":DH0/", src)
                self.run_cli("mkdir", disk + ":DH0/new")
                self.assertIn("Vol", self.run_cli("info", disk))
                self.assertIn("OK", self.run_cli("check", "--deep", disk))
                self.run_cli("extract", "-r", disk + ":DH0/", out)
                found = [os.path.join(r, f) for r, _, fs in os.walk(out) for f in fs]
                self.assertEqual([os.path.basename(f) for f in found], ["file"])
                with open(found[0], "rb") as fh:
                    self.assertEqual(fh.read(), b"payload" * 999)
                with open_image(disk) as img:
                    self.assertTrue(img.get_volume("DH0").mount().check()["ok"])


if __name__ == "__main__":
    unittest.main()
