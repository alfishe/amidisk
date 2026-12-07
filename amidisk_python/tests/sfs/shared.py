"""Tests SFS\\0 and SFS\\2 both run; see test_sfs0.py and test_sfs2.py."""

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from fsutil import MemDev, assert_clean, fragment_and_fill, random_ops
from amidisk.fs.ffs import FSError
from amidisk.fs.sfs import SFSVolume


def volume(dos_type, sectors=8192, spb=1, label="T", start=2016):
    dev = MemDev(sectors, start=start)
    vol = SFSVolume(dev, sec_per_blk=spb, dos_type=dos_type)
    vol.format(label)
    return dev, vol


class SFSTests:
    """Mixed into a TestCase that sets DOS_TYPE and the root block VERSION."""

    def volume(self, sectors=8192, spb=1):
        return volume(self.DOS_TYPE, sectors, spb)

    def test_root_block_describes_partition(self):
        dev, vol = self.volume()
        root = dev.read(0)
        self.assertEqual(struct.unpack_from(">I", root)[0], self.DOS_TYPE)
        self.assertEqual(struct.unpack_from(">H", root, 12)[0], self.VERSION)
        self.assertEqual(struct.unpack_from(">2Q", root, 32),
                         (2016 * 512, (2016 + 8192) * 512))
        assert_clean(self, vol)

    def test_all_block_sizes(self):
        for spb in (1, 2, 4, 8, 16, 32, 64):
            with self.subTest(spb=spb):
                dev, vol = self.volume(sectors=600 * spb, spb=spb)
                vol.mkdir("d")
                data = os.urandom(3 * 512 * spb + 5)
                vol.write_file("d/f", data, comment=b"note", protect=0x41)
                vol = SFSVolume(dev).open()
                entry = vol.resolve("D/F")
                self.assertEqual((entry.size, entry.protect), (len(data), 0x41))
                self.assertEqual(bytes(vol.read_file_bytes("d/f")), data)
                assert_clean(self, vol)

    def test_name_limits(self):
        _, vol = self.volume()
        vol.write_file("n" * 107, b"1")
        with self.assertRaises(FSError):
            vol.write_file("n" * 108, b"1")
        with self.assertRaises(FSError):
            vol.mkdir("a:b")
        assert_clean(self, vol)

    def test_random_operations(self):
        for spb in (1, 8):
            with self.subTest(spb=spb):
                dev, _ = self.volume(sectors=4000 * spb, spb=spb)
                random_ops(self, lambda: SFSVolume(dev).open(), 600, spb + self.DOS_TYPE)

    def test_many_files_grow_trees(self):
        dev, vol = self.volume(sectors=16000)
        vol.mkdir("d")
        with vol.bulk(500):
            for i in range(1500):
                vol.write_file("d/f%04d" % i, b"x" * (i % 700 + 1))
        assert_clean(self, vol)
        with vol.bulk(500):
            for i in range(1500):
                vol.delete("d/f%04d" % i)
        vol.delete("d")
        assert_clean(self, vol)

    def test_full_disk_and_fragmentation(self):
        _, vol = self.volume(sectors=3000)
        fragment_and_fill(self, vol)

    def test_softlink(self):
        _, vol = self.volume()
        vol.make_softlink("link", "T:some/where")
        entry = vol.resolve("link")
        self.assertTrue(entry.is_link())
        self.assertEqual(vol.read_softlink(entry), "T:some/where")
        assert_clean(self, vol)
        vol.delete("link")
        assert_clean(self, vol)
