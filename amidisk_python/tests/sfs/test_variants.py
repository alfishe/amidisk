"""SFS\\0 and SFS\\2: block sizes, limits, structure growth, recovery."""

import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from fsutil import MemDev, assert_clean, fragment_and_fill, random_ops
from amidisk.fs.ffs import FSError
from amidisk.fs.sfs import SFSVolume

SFS0, SFS2 = 0x53465300, 0x53465302


def volume(dos_type=SFS2, sectors=8192, spb=1, label="T", start=2016):
    dev = MemDev(sectors, start=start)
    vol = SFSVolume(dev, sec_per_blk=spb, dos_type=dos_type)
    vol.format(label)
    return dev, vol


class TestSFSVariants(unittest.TestCase):
    def test_root_block_describes_partition(self):
        for dos_type, version in ((SFS0, 3), (SFS2, 4)):
            dev, vol = volume(dos_type)
            root = dev.read(0)
            self.assertEqual(struct.unpack_from(">I", root)[0], dos_type)
            self.assertEqual(struct.unpack_from(">H", root, 12)[0], version)
            self.assertEqual(struct.unpack_from(">2Q", root, 32),
                             (2016 * 512, (2016 + 8192) * 512))
            assert_clean(self, vol)

    def test_all_block_sizes(self):
        for dos_type in (SFS0, SFS2):
            for spb in (1, 2, 4, 8, 16, 32, 64):
                with self.subTest(dos_type=hex(dos_type), spb=spb):
                    dev, vol = volume(dos_type, sectors=600 * spb, spb=spb)
                    vol.mkdir("d")
                    data = os.urandom(3 * 512 * spb + 5)
                    vol.write_file("d/f", data, comment=b"note", protect=0x41)
                    vol = SFSVolume(dev).open()
                    entry = vol.resolve("D/F")
                    self.assertEqual((entry.size, entry.protect), (len(data), 0x41))
                    self.assertEqual(bytes(vol.read_file_bytes("d/f")), data)
                    assert_clean(self, vol)

    def test_name_limits(self):
        _, vol = volume()
        vol.write_file("n" * 107, b"1")
        with self.assertRaises(FSError):
            vol.write_file("n" * 108, b"1")
        with self.assertRaises(FSError):
            vol.mkdir("a:b")
        assert_clean(self, vol)

    def test_random_operations(self):
        for dos_type in (SFS0, SFS2):
            for spb in (1, 8):
                with self.subTest(dos_type=hex(dos_type), spb=spb):
                    dev, _ = volume(dos_type, sectors=4000 * spb, spb=spb)
                    random_ops(self, lambda: SFSVolume(dev).open(), 600, spb + dos_type)

    def test_many_files_grow_trees(self):
        for dos_type in (SFS0, SFS2):
            dev, vol = volume(dos_type, sectors=16000)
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
        for dos_type in (SFS0, SFS2):
            _, vol = volume(dos_type, sectors=3000)
            fragment_and_fill(self, vol)

    def test_softlink(self):
        _, vol = volume()
        vol.make_softlink("link", "T:some/where")
        entry = vol.resolve("link")
        self.assertTrue(entry.is_link())
        self.assertEqual(vol.read_softlink(entry), "T:some/where")
        assert_clean(self, vol)
        vol.delete("link")
        assert_clean(self, vol)


if __name__ == "__main__":
    unittest.main()
