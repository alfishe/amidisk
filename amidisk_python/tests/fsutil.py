"""Helpers shared by the SFS and NGFS tests."""

import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src"))

from amidisk.blkdev import BlockDevice
from amidisk.fs.ffs import FSError


class MemDev(BlockDevice):
    """512-byte sector device in memory; `start` is its sector on the disk."""

    def __init__(self, num_blocks, start=0):
        self.block_bytes = 512
        self.num_blocks = num_blocks
        self.start = start
        self.read_only = False
        self.data = bytearray(512 * num_blocks)

    def read(self, lba, count=1):
        self._check_range(lba, count)
        return bytes(self.data[lba * 512:(lba + count) * 512])

    def write(self, lba, data):
        data = bytes(data)
        assert len(data) % 512 == 0
        self._check_range(lba, len(data) // 512)
        self.data[lba * 512:lba * 512 + len(data)] = data


def assert_clean(test, vol, deep=True):
    report = vol.check(deep=deep)
    test.assertEqual(report["errors"], [])
    test.assertEqual(report["warnings"], [])
    return report


def random_ops(test, make, ops, seed, max_size=40000, every=100):
    """Random create/overwrite/delete/rename against a model. `make()`
    reopens the volume; consistency is checked along the way."""
    rnd = random.Random(seed)
    vol = make()
    files, dirs = {}, {""}

    def exists(path):
        low = path.lower()
        return any(low == p.lower() for p in list(files) + list(dirs))

    def new_name(parent):
        name = "".join(rnd.choice("abcXYZ012_.") for _ in range(rnd.choice([1, 5, 20, 90])))
        name += str(rnd.randrange(1000))
        return parent + "/" + name if parent else name

    for step in range(ops):
        r = rnd.random()
        parent = rnd.choice(sorted(dirs))
        try:
            if r < 0.5:
                path = new_name(parent) if not files or rnd.random() < 0.85 \
                    else rnd.choice(sorted(files))
                if path not in files and exists(path):
                    continue
                size = rnd.choice([0, 1, 511, 512, 513, rnd.randrange(max_size)])
                data = rnd.randbytes(size)
                vol.write_file(path, data, comment=b"c" * rnd.choice([0, 0, 40]))
                files[path] = data
            elif r < 0.6:
                path = new_name(parent)
                if not exists(path) and path.count("/") < 4:
                    vol.mkdir(path)
                    dirs.add(path)
            elif r < 0.82 and files:
                path = rnd.choice(sorted(files))
                vol.delete(path)
                del files[path]
            elif r < 0.86 and len(dirs) > 1:
                path = rnd.choice(sorted(dirs - {""}))
                vol.delete(path, recursive=True)
                dirs = {d for d in dirs if d != path and not d.startswith(path + "/")}
                files = {k: v for k, v in files.items() if not k.startswith(path + "/")}
            elif files:
                path = rnd.choice(sorted(files))
                dest = new_name(parent)
                if not exists(dest):
                    vol.rename(path, dest)
                    files[dest] = files.pop(path)
        except FSError as ex:
            if "disk full" not in str(ex):
                raise
        if step % every == every - 1:
            vol = make()
            assert_clean(test, vol, deep=False)
    vol = make()
    assert_clean(test, vol)
    for path, data in files.items():
        test.assertEqual(bytes(vol.read_file_bytes(path)), data, path)
        test.assertEqual(b"".join(vol.read_file(path)), data, path)


def fragment_and_fill(test, vol):
    """Disk-full handling and a file spread over very many extents."""
    bs = vol.get_info()["block_size"]
    count = 0
    with test.assertRaisesRegex(FSError, "disk full"):
        with vol.bulk(100):
            while True:
                vol.write_file("s%05d" % count, b"a" * bs)
                count += 1
    assert_clean(test, vol)
    with vol.bulk(100):
        for i in range(0, count, 2):
            vol.delete("s%05d" % i)
    free = vol.get_info()["free_blocks"]
    data = random.Random(1).randbytes((free * 3 // 4) * bs - 7)
    vol.write_file("huge", data)
    assert_clean(test, vol)
    test.assertEqual(bytes(vol.read_file_bytes("huge")), data)
    vol.delete("huge")
    test.assertEqual(vol.get_info()["free_blocks"], free)
    # a stream that ends early must leave no trace
    with test.assertRaises(FSError):
        vol.write_file("short", iter([b"x" * 100]), size=100000)
    test.assertEqual(vol.get_info()["free_blocks"], free)
    assert_clean(test, vol)
