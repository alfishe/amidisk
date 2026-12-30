"""Image containers: qcow2, VHD, VDI, VMDK, VHDX, qcow, CHD, gzip and DMS.

qemu-img and chdman are the independent judges: they make the images that we
read, and they check and read the images that we write. Without them only the
tests with the images in data/test/containers run.
"""

import gzip
import hashlib
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(TEST_DIR))
sys.path.insert(0, os.path.join(os.path.dirname(TEST_DIR), "src"))

from amidisk import open_image  # noqa: E402
from amidisk.blkdev import BlockDeviceError, VHDBlkDev, open_blkdev  # noqa: E402
from amidisk.containers import dms, zstd  # noqa: E402

FIXTURES = os.path.join(REPO, "data", "test", "containers")
QEMU_IMG = shutil.which("qemu-img")
QEMU_IO = shutil.which("qemu-io")
CHDMAN = shutil.which("chdman")

SIZE = 6 << 20
needs_qemu = unittest.skipUnless(QEMU_IMG and QEMU_IO, "qemu-img and qemu-io not installed")


def run(*args, ok=(0,)):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode not in ok:
        raise AssertionError("%s: %s" % (" ".join(args), p.stdout.decode("utf-8", "replace")))
    return p.stdout.decode("utf-8", "replace")


def content(size=SIZE, seed=1):
    """Disk content with holes, text, noise and runs."""
    rnd = random.Random(seed)
    text = b"".join(b"line %d of a text that packs well\n" % i for i in range(9000))
    out = bytearray(size)
    for i in range(24):
        at = rnd.randrange(size) & ~511
        n = rnd.randrange(512, 180000)
        data = (rnd.getrandbits(8 * n).to_bytes(n, "little") if i % 3 == 0
                else text[:n] if i % 3 == 1 else bytes([i]) * n)
        out[at : at + n] = data[: size - at]
    return bytes(out[:size])


def write_file(path, data):
    with open(path, "wb") as fh:
        fh.write(data)


def read_file(path):
    with open(path, "rb") as fh:
        return fh.read()


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="amidisk-containers-")
        self.addCleanup(shutil.rmtree, self.dir)

    def path(self, name):
        return os.path.join(self.dir, name)

    def fixture(self, name):
        """Unpacks an image of data/test/containers."""
        out = self.path(name)
        if os.path.exists(os.path.join(FIXTURES, name)):
            shutil.copyfile(os.path.join(FIXTURES, name), out)
        else:
            write_file(out, gzip.decompress(read_file(os.path.join(FIXTURES, name + ".gz"))))
        return out

    def convert(self, image, fmt, *extra):
        out = self.path("converted.raw")
        run(QEMU_IMG, "convert", "-f", fmt, "-O", "raw", *extra, image, out)
        data = read_file(out)
        os.remove(out)
        return data

    def assert_reads(self, image, want):
        """The whole image and random pieces of it."""
        dev = open_blkdev(image)
        try:
            self.assertIsNotNone(dev.container)
            size = dev.num_blocks * 512
            self.assertEqual(dev.read(0, dev.num_blocks), want[:size])
            self.assertFalse(any(want[size:]))
            rnd = random.Random(7)
            for _ in range(60):
                lba = rnd.randrange(dev.num_blocks)
                n = rnd.randrange(1, min(700, dev.num_blocks - lba) + 1)
                self.assertTrue(dev.read(lba, n) == want[lba * 512 : (lba + n) * 512],
                                "blocks %d+%d" % (lba, n))
        finally:
            dev.close()

    def change(self, image, want, seed=3, count=60):
        """Random writes through amidisk; returns the expected content."""
        want = bytearray(want)
        rnd = random.Random(seed)
        dev = open_blkdev(image, read_only=False)
        try:
            blocks = dev.num_blocks
            for i in range(count):
                lba = rnd.randrange(blocks)
                n = rnd.randrange(1, min((8, 130, 900)[i % 3], blocks - lba) + 1)
                data = (bytes(n * 512) if i % 7 == 0
                        else rnd.getrandbits(8 * 512 * n).to_bytes(512 * n, "little"))
                dev.write(lba, data)
                want[lba * 512 : (lba + n) * 512] = data
                self.assertTrue(dev.read(lba, n) == data)
            dev.flush()
            self.assertTrue(dev.read(0, blocks) == bytes(want[: blocks * 512]))
        finally:
            dev.close()
        return bytes(want)


# ------------------------------------------------------------- qcow2

QCOW2_OPTIONS = {
    "v3": "compat=1.1",
    "v2": "compat=0.10",
    "512": "cluster_size=512",
    "4k": "cluster_size=4k",
    "2M": "cluster_size=2M",
    "extended": "extended_l2=on,cluster_size=128k",
    "extended-16k": "extended_l2=on,cluster_size=16k",
    "metadata": "preallocation=metadata",
    "full": "preallocation=full,cluster_size=16k",
    "lazy": "lazy_refcounts=on",
}
for _bits in (1, 2, 4, 8, 32, 64):
    QCOW2_OPTIONS["refcount-%d" % _bits] = "cluster_size=1k,refcount_bits=%d" % _bits


@needs_qemu
class Qcow2Test(Case):
    def make(self, name, data, options="", *extra):
        raw = self.path("source.raw")
        write_file(raw, data)
        out = self.path(name)
        if options:
            extra += ("-o", options)
        run(QEMU_IMG, "convert", "-f", "raw", "-O", "qcow2", *extra, raw, out)
        return out

    def check(self, image, want):
        run(QEMU_IMG, "check", image)
        self.assertTrue(self.convert(image, "qcow2") == want, "qemu-img reads something else")

    def test_read_and_write_variants(self):
        data = content()
        for name, options in QCOW2_OPTIONS.items():
            for packed in (False, True):
                if packed and "preallocation" in options:
                    continue
                with self.subTest(name, compressed=packed):
                    image = self.make("a.qcow2", data, options, *["-c"] * packed)
                    self.assert_reads(image, data)
                    want = self.change(image, data)
                    self.check(image, want)
                    self.assert_reads(image, want)

    def test_zstd(self):
        data = content()
        for options in ("compression_type=zstd", "compression_type=zstd,cluster_size=4k",
                        "compression_type=zstd,cluster_size=2M",
                        "compression_type=zstd,cluster_size=64k,extended_l2=on"):
            with self.subTest(options):
                image = self.make("a.qcow2", data, options, "-c")
                self.assert_reads(image, data)
                self.check(image, self.change(image, data))

    def test_size_that_is_no_multiple_of_the_cluster(self):
        data = content((5 << 20) + 1536)
        for options in ("cluster_size=64k", "cluster_size=2M", "cluster_size=2k"):
            for packed in (False, True):
                with self.subTest(options, compressed=packed):
                    image = self.make("a.qcow2", data, options, *["-c"] * packed)
                    self.assert_reads(image, data)
                    self.check(image, self.change(image, data))

    def test_empty_image(self):
        image = self.path("a.qcow2")
        for options in ("cluster_size=512", "cluster_size=64k", "compat=0.10",
                        "extended_l2=on"):
            with self.subTest(options):
                run(QEMU_IMG, "create", "-f", "qcow2", "-o", options, image, "40M")
                self.check(image, self.change(image, bytes(40 << 20)))

    def test_zeros_need_no_space(self):
        image = self.path("a.qcow2")
        run(QEMU_IMG, "create", "-f", "qcow2", image, "40M")
        before = os.path.getsize(image)
        with open_image(image, writable=True) as img:
            img.blkdev.write(0, bytes(8 << 20))
        self.assertEqual(os.path.getsize(image), before)

    def test_zero_clusters(self):
        for options in ("compat=1.1", "extended_l2=on", "cluster_size=4k"):
            with self.subTest(options):
                data = bytearray(content())
                base = self.path("base.raw")
                write_file(base, data)
                image = self.path("a.qcow2")
                run(QEMU_IMG, "create", "-f", "qcow2", "-o", options, "-b", base, "-F", "raw",
                    image)
                run(QEMU_IO, "-c", "write -z 1M 1M", "-c", "write -z -u 3M 200k",
                    "-c", "write -P 7 4M 10k", "-c", "write -z 4100k 2k",
                    "-c", "discard 5M 128k", image)
                want = self.convert(image, "qcow2")
                self.assertNotEqual(want, bytes(data))
                self.assert_reads(image, want)
                self.check(image, self.change(image, want))

    def test_refcount_table_grows(self):
        # 512-byte clusters: one table cluster covers 8 MB of the file
        image = self.path("a.qcow2")
        for bits in (16, 64, 1):
            with self.subTest(refcount_bits=bits):
                run(QEMU_IMG, "create", "-f", "qcow2",
                    "-o", "cluster_size=512,refcount_bits=%d" % bits, image, "24M")
                want = content(24 << 20, seed=9)
                rnd = random.Random(1)
                want = rnd.getrandbits(8 * (20 << 20)).to_bytes(20 << 20, "little") + want[20 << 20:]
                before = read_file(image)[48:60]
                dev = open_blkdev(image, read_only=False)
                order = list(range(0, len(want), 1 << 20))
                rnd.shuffle(order)
                for at in order:
                    dev.write(at // 512, want[at : at + (1 << 20)])
                dev.close()
                if bits != 1:
                    self.assertNotEqual(read_file(image)[48:60], before)
                self.check(image, want)
                self.assert_reads(image, want)

    def test_backing_chain(self):
        data = content()
        os.mkdir(self.path("sub"))
        for bottom, options in (("raw", ()), ("qcow2", ("-c",))):
            with self.subTest(bottom=bottom):
                base = self.path("base.img")
                write_file(self.path("source.raw"), data)
                run(QEMU_IMG, "convert", "-f", "raw", "-O", bottom, *options,
                    self.path("source.raw"), base)
                middle, top = self.path("sub/middle.qcow2"), self.path("sub/top.qcow2")
                # relative names, and an image larger than its base
                run(QEMU_IMG, "create", "-f", "qcow2", "-b", "../base.img", "-F", bottom, middle)
                run(QEMU_IO, "-c", "write -P 3 100k 300k", "-c", "write -P 4 2M 1M", middle)
                run(QEMU_IMG, "create", "-f", "qcow2", "-o", "cluster_size=4k",
                    "-b", "middle.qcow2", "-F", "qcow2", top, "9M")
                want = self.convert(top, "qcow2")
                self.assertEqual(len(want), 9 << 20)
                self.assert_reads(top, want)
                before = [read_file(p) for p in (base, middle)]
                want = self.change(top, want)
                self.check(top, want)
                self.assertEqual([read_file(p) for p in (base, middle)], before)

    def test_backing_is_opened_read_only(self):
        base = self.path("base.qcow2")
        run(QEMU_IMG, "create", "-f", "qcow2", base, "4M")
        top = self.path("top.qcow2")
        run(QEMU_IMG, "create", "-f", "qcow2", "-b", base, "-F", "qcow2", top)
        os.chmod(base, 0o444)
        dev = open_blkdev(top, read_only=False)
        self.assertTrue(dev.backing.read_only)
        self.assertFalse(dev.backing.file.writable)
        dev.write(0, b"x" * 512)
        dev.close()
        os.chmod(base, 0o644)

    def test_raw_base_that_looks_like_an_image(self):
        # a format given in the header is binding: a guest could write a
        # qcow2 header into its raw disk
        inner = self.path("base.raw")
        run(QEMU_IMG, "create", "-f", "qcow2", inner, "4M")
        want = read_file(inner)
        want += bytes(-len(want) % 512)
        top = self.path("top.qcow2")
        run(QEMU_IMG, "create", "-f", "qcow2", "-b", inner, "-F", "raw", top)
        self.assert_reads(top, want)

    def test_bad_backing(self):
        a, b = self.path("a.qcow2"), self.path("b.qcow2")
        run(QEMU_IMG, "create", "-f", "qcow2", a, "4M")
        run(QEMU_IMG, "create", "-f", "qcow2", "-b", a, "-F", "qcow2", b)
        run(QEMU_IMG, "rebase", "-u", "-f", "qcow2", "-b", b, "-F", "qcow2", a)
        with self.assertRaisesRegex(BlockDeviceError, "loop"):
            open_blkdev(b)
        run(QEMU_IMG, "rebase", "-u", "-f", "qcow2", "-b", "gone.raw", "-F", "raw", a)
        with self.assertRaisesRegex(BlockDeviceError, "missing"):
            open_blkdev(b)
        for name in ("nbd://host/x", 'json:{"driver":"null-co"}'):
            run(QEMU_IMG, "rebase", "-u", "-f", "qcow2", "-b", name, "-F", "raw", a)
            with self.assertRaisesRegex(BlockDeviceError, "not a plain file"):
                open_blkdev(a)

    def test_snapshots_stay(self):
        for options in ("cluster_size=64k", "cluster_size=1k", "extended_l2=on"):
            for packed in (False, True):
                with self.subTest(options, compressed=packed):
                    first = content()
                    image = self.make("a.qcow2", first, options, *["-c"] * packed)
                    run(QEMU_IMG, "snapshot", "-c", "one", image)
                    second = self.change(image, first, seed=4, count=20)
                    run(QEMU_IMG, "check", image)
                    run(QEMU_IMG, "snapshot", "-c", "two", image)
                    third = self.change(image, second, seed=5, count=20)
                    self.check(image, third)
                    self.assertTrue(self.convert(image, "qcow2", "-l", "one") == first)
                    self.assertTrue(self.convert(image, "qcow2", "-l", "two") == second)
                    # going back must work on the image that we changed
                    run(QEMU_IMG, "snapshot", "-a", "one", image)
                    self.assert_reads(image, first)
                    run(QEMU_IMG, "snapshot", "-d", "two", image)
                    self.check(image, self.change(image, first, seed=6, count=20))

    def test_bitmaps_become_invalid(self):
        image = self.make("a.qcow2", content())
        run(QEMU_IMG, "bitmap", "--add", image, "b0")
        self.assertEqual(read_file(image)[95], 1)
        want = self.change(image, content(), count=5)
        self.assertEqual(read_file(image)[95], 0)
        # qemu-img counts the clusters of the outdated bitmap as leaked (3)
        run(QEMU_IMG, "check", image, ok=(0, 3))
        self.assertTrue(self.convert(image, "qcow2") == want)

    def patch(self, image, at, data):
        with open(image, "r+b") as fh:
            fh.seek(at)
            fh.write(data)

    def test_refused(self):
        image = self.path("a.qcow2")

        def fresh(options="compat=1.1"):
            for name in ("a.qcow2", "a.data"):
                if os.path.exists(self.path(name)):
                    os.remove(self.path(name))
            run(QEMU_IMG, "create", "-f", "qcow2", "-o", options, image, "4M")

        fresh("data_file=%s" % self.path("a.data"))
        with self.assertRaisesRegex(BlockDeviceError, "external data file"):
            open_blkdev(image)
        fresh()
        self.patch(image, 32, struct.pack(">I", 1))
        with self.assertRaisesRegex(BlockDeviceError, "encrypted"):
            open_blkdev(image)
        fresh()
        self.patch(image, 72, struct.pack(">Q", 1 << 40))
        with self.assertRaisesRegex(BlockDeviceError, "unknown features .*40"):
            open_blkdev(image)
        fresh()
        self.patch(image, 4, struct.pack(">I", 4))
        with self.assertRaisesRegex(BlockDeviceError, "version 4"):
            open_blkdev(image)
        for bit, word in ((1, "dirty"), (2, "corrupt")):
            fresh()
            self.patch(image, 72, struct.pack(">Q", bit))
            open_blkdev(image).close()          # reading is allowed
            before = read_file(image)
            with self.assertRaisesRegex(BlockDeviceError, word):
                open_blkdev(image, read_only=False)
            self.assertEqual(read_file(image), before)

    def test_wrong_refcounts_do_not_destroy_metadata(self):
        image = self.make("a.qcow2", content())
        reftable = struct.unpack(">Q", read_file(image)[48:56])[0]
        block = struct.unpack(">Q", read_file(image)[reftable : reftable + 8])[0]
        self.patch(image, block + 2, bytes(200))    # everything but the header looks free
        dev = open_blkdev(image, read_only=False)
        self.addCleanup(dev.close)
        with self.assertRaisesRegex(BlockDeviceError, "refcount"):
            for lba in range(0, dev.num_blocks, 128):
                dev.write(lba, b"y" * 512)

    def test_killed_while_writing(self):
        """After any number of file writes the image is consistent, with at
        most unused clusters, and the snapshot is whole."""
        from amidisk.containers.base import HostFile
        first = content()
        rnd = random.Random(8)
        for options, extra in (("cluster_size=512", ()), ("cluster_size=4k", ("-c",)),
                               ("extended_l2=on,cluster_size=16k", ("-c",))):
            image = self.make("a.qcow2", first, options, *extra)
            run(QEMU_IMG, "snapshot", "-c", "one", image)
            before = read_file(image)
            log = []
            real = HostFile.write

            def write(host, off, data):
                log.append((off, bytes(data)))
                real(host, off, data)

            HostFile.write = write
            try:
                self.change(image, first, count=12)
            finally:
                HostFile.write = real
            for i in range(24):
                n = rnd.randrange(len(log))
                with self.subTest(options, writes=n):
                    state = bytearray(before)
                    for off, data in log[:n]:
                        state += bytes(max(0, off + len(data) - len(state)))
                        state[off : off + len(data)] = data
                    write_file(image, state)
                    run(QEMU_IMG, "check", image, ok=(0, 3))        # 3: only leaks
                    self.assertTrue(self.convert(image, "qcow2", "-l", "one") == first)
                    now = self.convert(image, "qcow2")
                    if i < 4:
                        dev = open_blkdev(image)
                        self.assertTrue(dev.read(0, dev.num_blocks) == now)
                        dev.close()

    def test_filesystem_on_an_overlay(self):
        base, top = self.path("base.hdf"), self.path("top.qcow2")
        env = dict(os.environ, PYTHONPATH=os.path.join(os.path.dirname(TEST_DIR), "src"))

        def tool(*args):
            p = subprocess.run([sys.executable, "-m", "amidisk", *args], env=env,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            self.assertEqual(p.returncode, 0, p.stdout.decode())
            return p.stdout.decode()

        tool("create", base, "--size", "40M", "--layout",
             "DH0:10M:ffs-intl:System:boot,DH1:10M:sfs2:Work,DH2:*:ngfs:Data")
        digest = hashlib.sha256(read_file(base)).digest()
        run(QEMU_IMG, "create", "-f", "qcow2", "-b", base, "-F", "raw", top)
        blob = random.Random(2).getrandbits(8 * 3000000).to_bytes(3000000, "little")
        write_file(self.path("blob"), blob)
        for vol in ("DH0", "DH1", "DH2"):
            tool("put", self.path("blob"), "%s:%s/blob" % (top, vol))
        self.assertIn("kind:   qcow2+rdb", tool("info", top))
        self.assertIn("backing file " + base, tool("info", top))
        tool("check", top)
        run(QEMU_IMG, "check", top)
        flat = self.path("flat.hdf")
        run(QEMU_IMG, "convert", "-O", "raw", top, flat)
        for vol in ("DH0", "DH1", "DH2"):
            tool("extract", "%s:%s/blob" % (flat, vol), self.path("back"))
            self.assertEqual(read_file(self.path("back")), blob)
        self.assertEqual(hashlib.sha256(read_file(base)).digest(), digest)


# ------------------------------------------------------------- the other formats

@needs_qemu
class OtherFormatsTest(Case):
    def make(self, name, data, fmt, options="", *extra):
        raw = self.path("source.raw")
        write_file(raw, data)
        out = self.path(name)
        if options:
            extra += ("-o", options)
        # qemu-img 11.1 writes a good compressed qcow image and exits with 1
        run(QEMU_IMG, "convert", "-f", "raw", "-O", fmt, *extra, raw, out,
            ok=(0, 1) if fmt == "qcow" else (0,))
        return out

    def test_vhd(self):
        data = content()
        for options in ("subformat=dynamic", "subformat=fixed", "subformat=dynamic,force_size=on"):
            with self.subTest(options):
                image = self.make("a.vhd", data, "vpc", options)
                full = data + bytes(1 << 20)        # rounded up to whole cylinders
                self.assert_reads(image, full)
                size = os.path.getsize(image)
                want = self.change(image, full)
                if "fixed" in options:
                    self.assertEqual(os.path.getsize(image), size)
                got = self.convert(image, "vpc")
                self.assertTrue(got == want[: len(got)])
                self.assert_reads(image, want)

    def test_vhd_dynamic_grows_from_empty(self):
        image = self.path("a.vhd")
        run(QEMU_IMG, "create", "-f", "vpc", "-o", "force_size=on", image, "20M")
        want = self.change(image, bytes(20 << 20), count=20)
        self.assertEqual(self.convert(image, "vpc"), want)
        # the footer moved to the new end and equals its copy at the start
        raw = read_file(image)
        self.assertEqual(raw[:512], raw[-512:])

    def test_vdi(self):
        data = content((5 << 20) + 1024)
        for options in ("", "static=on"):
            with self.subTest(options):
                image = self.make("a.vdi", data, "vdi", options)
                self.assert_reads(image, data)
                want = self.change(image, data)
                run(QEMU_IMG, "check", "-f", "vdi", image)
                self.assertTrue(self.convert(image, "vdi") == want)
                self.assert_reads(image, want)
        run(QEMU_IMG, "create", "-f", "vdi", image, "20M")
        want = self.change(image, bytes(20 << 20), count=20)
        run(QEMU_IMG, "check", "-f", "vdi", image)
        self.assertEqual(self.convert(image, "vdi"), want)

    def test_vmdk(self):
        data = content()
        for options in ("subformat=monolithicSparse", "subformat=monolithicFlat",
                        "subformat=twoGbMaxExtentSparse", "subformat=twoGbMaxExtentFlat",
                        "subformat=monolithicSparse,zeroed_grain=on"):
            with self.subTest(options):
                for name in os.listdir(self.dir):
                    os.remove(self.path(name))
                image = self.make("a.vmdk", data, "vmdk", options)
                self.assert_reads(image, data)
                want = self.change(image, data)
                run(QEMU_IMG, "check", "-f", "vmdk", image, ok=(0, 63))
                self.assertTrue(self.convert(image, "vmdk") == want)
                self.assert_reads(image, want)

    def test_vmdk_zero_grains(self):
        image = self.path("a.vmdk")
        run(QEMU_IMG, "create", "-f", "vmdk", "-o", "zeroed_grain=on", image, "8M")
        run(QEMU_IO, "-f", "vmdk", "-c", "write -P 9 0 3M", "-c", "write -z 1M 1M", image)
        want = self.convert(image, "vmdk")
        self.assert_reads(image, want)
        want = self.change(image, want, count=20)
        self.assertEqual(self.convert(image, "vmdk"), want)

    def test_vmdk_stream_optimized(self):
        data = content()
        image = self.make("a.vmdk", data, "vmdk", "subformat=streamOptimized")
        self.assert_reads(image, data)
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)

    @unittest.skipUnless(os.name == "posix", "needs sparse files")
    def test_vmdk_split_at_2_gb(self):
        image = self.path("a.vmdk")
        for kind in ("twoGbMaxExtentSparse", "twoGbMaxExtentFlat"):
            with self.subTest(kind):
                for name in os.listdir(self.dir):
                    os.remove(self.path(name))
                run(QEMU_IMG, "create", "-f", "vmdk", "-o", "subformat=" + kind, image, "5G")
                edge = (2 << 30) // 512
                parts = read_file(image).count(b"RW ")
                self.assertGreaterEqual(parts, 3)
                dev = open_blkdev(image, read_only=False)
                dev.write(edge - 200, b"\x5a" * 512 * 400)
                dev.write(dev.num_blocks - 1, b"\xa5" * 512)
                dev.close()
                out = run(QEMU_IO, "-f", "vmdk", "-r",
                          "-c", "read -P 0x5a %d %d" % ((edge - 200) * 512, 400 * 512),
                          "-c", "read -P 0 %d 512" % ((edge - 201) * 512),
                          "-c", "read -P 0xa5 %d 512" % ((5 << 30) - 512), image)
                self.assertNotIn("failed", out)

    def test_vmdk_parent(self):
        data = content()
        base = self.make("base.vmdk", data, "vmdk")
        top = self.path("top.vmdk")
        run(QEMU_IMG, "create", "-f", "vmdk", "-b", base, "-F", "vmdk", top)
        run(QEMU_IO, "-f", "vmdk", "-c", "write -P 8 1M 700k", top)
        self.assert_reads(top, self.convert(top, "vmdk"))
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(top, read_only=False)
        # a write to the base gives it a new content id: the overlay is void
        self.change(base, data, count=1)
        with self.assertRaisesRegex(BlockDeviceError, "changed after"):
            open_blkdev(top)
        self.assertNotIn("error", run(QEMU_IMG, "info", base))

    def test_vmdk_extent_elsewhere_is_read_only(self):
        data = content()
        image = self.make("a.vmdk", data, "vmdk", "subformat=monolithicFlat")
        os.mkdir(self.path("other"))
        shutil.move(self.path("a-flat.vmdk"), self.path("other/a-flat.vmdk"))
        text = read_file(image).replace(b'"a-flat.vmdk"', b'"other/a-flat.vmdk"')
        write_file(image, text)
        self.assert_reads(image, data)
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)

    def test_vhdx(self):
        data = content()
        for options in ("subformat=dynamic", "subformat=fixed", "block_size=1M",
                        "block_size=2M,block_state_zero=off"):
            with self.subTest(options):
                image = self.make("a.vhdx", data, "vhdx", options)
                self.assert_reads(image, data)
                with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
                    open_blkdev(image, read_only=False)

    def test_vhdx_with_a_log_is_refused(self):
        from amidisk.containers import readonly
        image = self.path("a.vhdx")
        run(QEMU_IMG, "create", "-f", "vhdx", image, "4M")
        raw = bytearray(read_file(image))
        table = readonly._crc32c_table()
        for at in (64 << 10, 128 << 10):
            head = bytearray(raw[at : at + 4096])
            head[4:8] = bytes(4)
            head[48:64] = b"L" * 16
            crc = 0xFFFFFFFF
            for byte in head:
                crc = crc >> 8 ^ table[(crc ^ byte) & 255]
            struct.pack_into("<I", head, 4, crc ^ 0xFFFFFFFF)
            raw[at : at + 4096] = head
        write_file(image, raw)
        with self.assertRaisesRegex(BlockDeviceError, "log to replay"):
            open_blkdev(image)

    def test_qcow1(self):
        data = content()
        for packed in (False, True):
            with self.subTest(compressed=packed):
                image = self.make("a.qcow", data, "qcow", "", *["-c"] * packed)
                self.assert_reads(image, data)
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)
        base = self.path("base.raw")
        write_file(base, data)
        run(QEMU_IMG, "create", "-f", "qcow", "-b", base, "-F", "raw", image)
        run(QEMU_IO, "-f", "qcow", "-c", "write -P 8 1M 700k", image)
        self.assert_reads(image, self.convert(image, "qcow"))

    def test_unsupported_formats_are_refused(self):
        image = self.path("a.img")
        for fmt in ("qed", "parallels", "luks"):
            with self.subTest(fmt):
                extra = ()
                if fmt == "luks":
                    extra = ("--object", "secret,id=s,data=x", "-o",
                             "key-secret=s,iter-time=10")
                p = subprocess.run([QEMU_IMG, "create", "-q", "-f", fmt, *extra, image, "4M"],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                if p.returncode:
                    self.skipTest("qemu-img without " + fmt)
                for read_only in (True, False):
                    with self.assertRaisesRegex(BlockDeviceError, "unsupported image format"):
                        open_blkdev(image, read_only=read_only)

    def test_damaged_images(self):
        """Truncated and altered images: an error or data, never a crash or an
        endless loop, for reading and writing."""
        data = content(3 << 20)
        rnd = random.Random(11)
        made = [
            ("qcow2", "cluster_size=4k", ()), ("qcow2", "", ("-c",)),
            ("qcow2", "compression_type=zstd", ("-c",)),
            ("qcow2", "extended_l2=on,cluster_size=16k", ()), ("vpc", "", ()), ("vdi", "", ()),
            ("vmdk", "", ()), ("vmdk", "subformat=streamOptimized", ()), ("vhdx", "", ()),
            ("qcow", "", ("-c",)),
        ]
        start = time.time()
        for fmt, options, extra in made:
            good = read_file(self.make("good.img", data, fmt, options, *extra))
            limit = len(good)
            for i in range(24):
                bad = bytearray(good)
                if i % 4 == 0:
                    del bad[rnd.randrange(limit):]
                else:       # mostly the metadata at the start
                    span = (512, 4096, 1 << 18)[i % 3]
                    for _ in range(rnd.randrange(1, 12)):
                        bad[rnd.randrange(min(span, limit))] = rnd.choice((0, 255, rnd.randrange(256)))
                image = self.path("bad.img")
                write_file(image, bad)
                for read_only in (True, False):
                    with self.subTest(fmt, options=options, i=i, read_only=read_only):
                        try:
                            dev = open_blkdev(image, read_only=read_only)
                        except BlockDeviceError:
                            continue
                        try:
                            blocks = min(dev.num_blocks, 1 << 14)
                            for lba in range(0, blocks - 64, 64 * 7):
                                try:
                                    dev.read(lba, 64)
                                    if not read_only:
                                        dev.write(lba, b"w" * 1024)
                                except BlockDeviceError:
                                    pass
                        finally:
                            dev.close()
        self.assertLess(time.time() - start, 120)


class DifferencingVHDTest(Case):
    """qemu-img does not know differencing VHDs: made here after the format
    description."""

    UNIT = 1 << 16
    BLOCKS = 32

    def footer(self, kind, uuid, header_at):
        f = bytearray(512)
        f[:8] = b"conectix"
        struct.pack_into(">IIQ", f, 8, 2, 0x10000, header_at)
        struct.pack_into(">QQ", f, 0x28, self.UNIT * self.BLOCKS, self.UNIT * self.BLOCKS)
        struct.pack_into(">I", f, 0x3C, kind)
        f[0x44:0x54] = uuid
        struct.pack_into(">I", f, 0x40, ~sum(f) & 0xFFFFFFFF)
        return bytes(f)

    def dynamic(self, kind, uuid, blocks, parent=b"", name="", relative=None):
        """blocks: {index: (bitmap, data)}"""
        head = bytearray(1024)
        head[:8] = b"cxsparse"
        struct.pack_into(">QQIII", head, 8, (1 << 64) - 1, 2048, 0x10000, self.BLOCKS, self.UNIT)
        head[40:56] = parent.ljust(16, b"\0")
        raw = name.encode("utf-16-be")
        head[64 : 64 + len(raw)] = raw
        locator = b""
        if relative is not None:
            locator = relative.encode("utf-16-le")
            struct.pack_into(">4sIIIQ", head, 576, b"W2ru", 512, len(locator), 0, 1536)
        footer = self.footer(kind, uuid, 512)
        out = bytearray(footer + head + locator.ljust(512, b"\0"))
        table = [0xFFFFFFFF] * 128
        body = bytearray()
        for index, (bitmap, data) in blocks.items():
            table[index] = (2560 + len(body)) // 512
            body += bitmap.ljust(512, b"\0") + data
        out += struct.pack(">128I", *table) + body + footer
        return bytes(out)

    def test_read(self):
        rnd = random.Random(1)
        base = {i: (b"\xff" * 16, rnd.getrandbits(8 * self.UNIT).to_bytes(self.UNIT, "little"))
                for i in (0, 2, 3)}
        want = bytearray(self.UNIT * self.BLOCKS)
        for i, (_, data) in base.items():
            want[i * self.UNIT : (i + 1) * self.UNIT] = data
        top = {}
        for i in (1, 2, 5):
            data = rnd.getrandbits(8 * self.UNIT).to_bytes(self.UNIT, "little")
            bitmap = bytearray(16)
            for s in range(128):
                if rnd.random() < 0.4:
                    bitmap[s // 8] |= 0x80 >> s % 8
                    at = i * self.UNIT + s * 512
                    want[at : at + 512] = data[s * 512 : s * 512 + 512]
            top[i] = (bytes(bitmap), data)
        write_file(self.path("base.vhd"), self.dynamic(3, b"A" * 16, base))
        image = self.path("top.vhd")
        for name, relative in (("base.vhd", None), ("C:\\gone\\x.vhd", ".\\base.vhd")):
            with self.subTest(name):
                write_file(image, self.dynamic(4, b"B" * 16, top, b"A" * 16, name, relative))
                self.assert_reads(image, bytes(want))
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)
        write_file(image, self.dynamic(4, b"B" * 16, top, b"C" * 16, "base.vhd"))
        with self.assertRaisesRegex(BlockDeviceError, "is not the parent"):
            open_blkdev(image)
        write_file(image, self.dynamic(4, b"B" * 16, top, b"A" * 16, "gone.vhd"))
        with self.assertRaisesRegex(BlockDeviceError, "not found"):
            open_blkdev(image)

    def test_sector_bitmap_is_kept(self):
        image = self.path("a.vhd")
        write_file(image, self.dynamic(3, b"A" * 16, {0: (b"\x80", bytes(self.UNIT))}))
        dev = VHDBlkDev(image, read_only=False)
        dev.write(9, b"x" * 1024)
        dev.close()
        self.assertEqual(read_file(image)[2560 : 2560 + 3], b"\x80\x60\x00")


@unittest.skipUnless(CHDMAN, "chdman not installed")
class ChdTest(Case):
    def test_codecs(self):
        # FLAC takes the hunks only if they look like sound
        wave = b"".join(struct.pack("<hh", (i * 37) % 4001 - 2000, (i * 37) % 4001 - 1990)
                        for i in range(1 << 17))
        data = content(4 << 20) + wave + content(1 << 20, seed=5) + bytes(512 * 1024)
        write_file(self.path("a.raw"), data)
        image = self.path("a.chd")
        for codecs in ("none", "zlib", "zstd", "lzma", "huff", "flac", "lzma,zlib,huff,flac"):
            with self.subTest(codecs):
                run(CHDMAN, "createhd", "-f", "-i", self.path("a.raw"), "-o", image, "-c", codecs,
                    "-chs", "%d,8,64" % (len(data) // (8 * 64 * 512)))
                self.assert_reads(image, data)
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)
        good = read_file(image)
        rnd = random.Random(1)
        for i in range(40):
            bad = bytearray(good)
            for _ in range(4):      # all but the signature
                bad[8 + rnd.randrange((200, len(bad) - 8)[i % 2])] = rnd.randrange(256)
            if i % 5 == 0:
                del bad[rnd.randrange(len(bad)):]
            write_file(image, bad)
            try:
                dev = open_blkdev(image)
            except BlockDeviceError:
                continue
            try:
                for lba in range(0, min(dev.num_blocks, len(data) // 512) - 64, 640):
                    try:
                        self.assertTrue(dev.read(lba, 64) == data[lba * 512 : lba * 512 + 32768])
                    except BlockDeviceError:
                        pass
            finally:
                dev.close()


# ------------------------------------------------------------- without other programs

class CompressedFloppyTest(Case):
    def test_adz(self):
        adf = os.path.join(REPO, "data", "test", "ffs-intl-amidisk.adf")
        want = read_file(adf)
        image = self.path("a.adz")
        # two members and zero padding, as some tools write them
        write_file(image, gzip.compress(want[:500000]) + gzip.compress(want[500000:]) + bytes(100))
        self.assert_reads(image, want)
        with open_image(image) as img, open_image(adf) as plain:
            self.assertEqual(img.kind, "adf")
            self.assertEqual([e.name for e in img.get_volume("").mount().list_dir("")],
                             [e.name for e in plain.get_volume("").mount().list_dir("")])
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)
        packed = read_file(image)
        for bad in (packed[:1000], packed[:-110], packed[:700] + b"\xff\xff" + packed[702:]):
            write_file(image, bad)
            with self.assertRaises(BlockDeviceError):
                open_blkdev(image)

    def test_hdz_larger_than_memory_limit(self):
        from amidisk.containers.readonly import GzipBlkDev
        want = content()
        image = self.path("a.hdz")
        write_file(image, gzip.compress(want, 1))
        old = GzipBlkDev.RAM_BYTES
        GzipBlkDev.RAM_BYTES = 1 << 20
        try:
            self.assert_reads(image, want)
        finally:
            GzipBlkDev.RAM_BYTES = old

    def test_dms(self):
        image = self.fixture("all-modes.dms")
        want = read_file(os.path.join(REPO, "data", "test", "ffs-intl-amidisk.adf"))
        raw = read_file(image)
        modes, pos = set(), 56
        while pos < len(raw):
            modes.add(raw[pos + 13])
            pos += 20 + struct.unpack_from(">H", raw, pos + 6)[0]
        self.assertEqual(modes, set(range(7)))
        self.assert_reads(image, want)
        with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
            open_blkdev(image, read_only=False)
        rnd = random.Random(3)
        for i in range(30):
            bad = bytearray(raw)
            bad[rnd.randrange(len(bad))] ^= 1 << rnd.randrange(8)
            if i % 3 == 0:
                del bad[rnd.randrange(100, len(bad)):]
            write_file(image, bad)
            with self.assertRaises(BlockDeviceError):
                open_blkdev(image)

    def test_dms_encrypted(self):
        raw = bytearray(read_file(self.fixture("all-modes.dms")))
        raw[11] |= 2
        struct.pack_into(">H", raw, 54, dms.crc16(raw[4:54]))
        write_file(self.path("a.dms"), raw)
        with self.assertRaisesRegex(BlockDeviceError, "encrypted"):
            open_blkdev(self.path("a.dms"))


class FixtureTest(Case):
    """Small images of one disk in every format, for systems without qemu-img."""

    IMAGES = ("zlib.qcow2", "zstd.qcow2", "overlay.qcow2", "dynamic.vhd", "dynamic.vdi",
              "sparse.vmdk", "stream.vmdk", "dynamic.vhdx", "v1.qcow", "disk.chd")

    def test_same_content(self):
        want = read_file(self.fixture("disk.hdf"))
        for name in self.IMAGES:
            with self.subTest(name):
                image = self.fixture(name)
                self.assert_reads(image, want)
                with open_image(image) as img:
                    self.assertEqual(img.kind, img.blkdev.container + "+rdb")
                    vol = img.get_volume("DH0").mount()
                    self.assertTrue(vol.check(deep=True)["ok"])
                    self.assertEqual(vol.read_file_bytes("docs/hello.txt"), b"hello container\n")

    def test_write(self):
        want = read_file(self.fixture("disk.hdf"))
        blob = bytes(range(256)) * 900
        for name in self.IMAGES:
            with self.subTest(name):
                image = self.fixture(name)
                if name in ("stream.vmdk", "dynamic.vhdx", "v1.qcow", "disk.chd"):
                    before = read_file(image)
                    with self.assertRaisesRegex(BlockDeviceError, "can only be read"):
                        open_image(image, writable=True)
                    self.assertEqual(read_file(image), before)
                    continue
                with open_image(image, writable=True) as img:
                    img.get_volume("DH0").mount().write_file("new", blob)
                with open_image(image) as img:
                    vol = img.get_volume("DH0").mount()
                    self.assertEqual(vol.read_file_bytes("new"), blob)
                    self.assertTrue(vol.check(deep=True)["ok"])
        self.assertEqual(read_file(self.path("disk.hdf")), want)    # the base of the overlay

    def test_own_zstd_decoder(self):
        """The decoder that Python versions before 3.14 use."""
        image = self.fixture("zstd.qcow2")
        keep = zstd.decompress
        zstd.decompress = zstd.decompress_own
        try:
            self.assert_reads(image, read_file(self.fixture("disk.hdf")))
        finally:
            zstd.decompress = keep

    def test_signatures_are_never_raw(self):
        for head in (b"QFI\xfb", b"QED\0", b"KDMV", b"COWD", b"# Disk DescriptorFile\n",
                     b"vhdxfile", b"MComprHD", b"DMS!", b"\x1f\x8b\x08", b"WithoutFreeSpace",
                     b"PK\x03\x04", b"UAE-1ADF", b"conectix", b"LUKS\xba\xbe",
                     bytes(64) + b"\x7f\x10\xda\xbe"):
            for size in (len(head), 512, 1 << 20):
                with self.subTest(head=head, size=size):
                    write_file(self.path("x"), head.ljust(size, b"\0"))
                    for read_only in (True, False):
                        with self.assertRaises(BlockDeviceError):
                            open_blkdev(self.path("x"), read_only=read_only)
        write_file(self.path("x"), bytes(1 << 20))
        dev = open_blkdev(self.path("x"))
        self.assertIsNone(dev.container)
        dev.close()


class ZstdTest(unittest.TestCase):
    def test_checksum_function(self):
        # published test values of xxHash
        self.assertEqual(zstd.xxh64(b""), 0xEF46DB3751D8E999)
        self.assertEqual(zstd.xxh64(b"abc"), 0x44BC2CF5AD770999)

    @unittest.skipUnless(shutil.which("zstd"), "zstd not installed")
    def test_own_decoder(self):
        rnd = random.Random(3)
        data = content(1 << 20)
        samples = [b"x", b"ab" * 5, data, data[:3000] * 3, bytes(300000),
                   bytes(rnd.choice(b"abcdefgh") for _ in range(100000)),
                   bytes(int(rnd.expovariate(.05)) & 255 for _ in range(100000))]
        for i, want in enumerate(samples):
            for level in ("-1", "-3", "-9", "-19", "--fast=5"):
                for extra in (("--check",), ("--no-check", "--no-content-size")):
                    with self.subTest(sample=i, level=level, extra=extra):
                        packed = subprocess.run(
                            ["zstd", "-q", level, *extra, "-c"], input=want,
                            stdout=subprocess.PIPE, check=True).stdout
                        self.assertTrue(zstd.decompress_own(packed + b"rest", len(want)) == want)
                        self.assertTrue(zstd.decompress(packed + b"rest", len(want)) == want)
        for i in range(300):
            bad = bytearray(packed)
            for _ in range(3):
                bad[rnd.randrange(len(bad))] = rnd.randrange(256)
            for decoder in (zstd.decompress_own, zstd.decompress):
                try:
                    decoder(bytes(bad[: rnd.randrange(1, len(bad) + 1)]), len(want))
                except zstd.ZstdError:
                    pass


if __name__ == "__main__":
    unittest.main()
