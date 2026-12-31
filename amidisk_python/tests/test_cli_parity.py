"""The Python and C++ command line tools must be interchangeable.

Every scenario is run four times: all steps by Python, all by C++, and twice
alternating between the two on the same files. Exit codes, output, the
resulting volumes, host files and raw partition tables must be the same.

The C++ binary is taken from AMIDISK_CPP; without it the tests are skipped:

    AMIDISK_CPP=/path/to/amidisk python3 -m unittest tests.test_cli_parity
"""

import difflib
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
import zipfile
from datetime import datetime

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(TEST_DIR), "src")
REPO = os.path.dirname(os.path.dirname(TEST_DIR))
sys.path.insert(0, SRC)

from amidisk import open_image  # noqa: E402

CPP = os.environ.get("AMIDISK_CPP")
PLANS = {
    "python": lambda i: "py",
    "cpp": lambda i: "cpp",
    "py-cpp": lambda i: ("py", "cpp")[i % 2],
    "cpp-py": lambda i: ("cpp", "py")[i % 2],
}
THIS_YEAR = str(time.localtime().tm_year)
OLD = 1_000_000_000  # 2001-09-09, a fixed host mtime
ENV = dict(os.environ, PYTHONPATH=SRC, PYTHONIOENCODING="utf-8")
if os.name != "nt":  # the Windows runtime cannot read zone names
    ENV["TZ"] = "Asia/Kolkata"  # not UTC: Amiga stamps are local time


def make_fixtures(root):
    def write(rel, data, mtime=OLD):
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as fh:
            fh.write(data)
        os.utime(path, (mtime, mtime))

    write("hello.txt", b"hello amiga\n")
    write("big.bin", bytes(range(256)) * 700)
    write("empty", b"")
    write("tree/one.txt", b"1" * 100, OLD + 100)
    write("tree/sub/two.txt", b"2" * 2000, OLD + 200)
    write("tree/sub/deeper/caf\u00e9.txt", b"latin-1 name", OLD + 300)
    write("tree/a very long file name that does not fit thirty bytes.data", b"long")
    write("boot.bin", b"\x4e\x75" * 40)
    with tarfile.open(os.path.join(root, "stuff.tar"), "w",
                      format=tarfile.PAX_FORMAT) as tar:
        for name, data in (("t/first", b"first"), ("t/sub/second", b"2nd" * 500),
                           ("t/" + "n" * 120 + ".txt", b"pax long name")):
            member = tarfile.TarInfo(name)
            member.size = len(data)
            member.mtime = OLD + 400
            tar.addfile(member, io.BytesIO(data))
    with zipfile.ZipFile(os.path.join(root, "stuff.zip"), "w") as z:
        for name, data in (("z/first", b"first"), ("z/sub/second", b"2nd" * 500)):
            z.writestr(zipfile.ZipInfo(name, (2001, 9, 9, 7, 16, 40)), data)
    write("zeros", bytes(4096))  # looks like an empty tar, is data
    with zipfile.ZipFile(os.path.join(root, "packed.zip"), "w", zipfile.ZIP_DEFLATED) as z:
        text = b"".join(b"line %d of a compressible file\n" % i for i in range(5000))
        noise = bytes((i * 7919 + i // 251) % 256 for i in range(70000))
        for name, data in (("d/text", text), ("d/noise", noise), ("d/caf\u00e9 name", b"x"),
                           ("d/%s.txt" % ("long" * 12), b"y"), ("empty", b"")):
            z.writestr(zipfile.ZipInfo(name, (1999, 12, 31, 23, 59, 58)), data,
                       zipfile.ZIP_DEFLATED)
    with tarfile.open(os.path.join(root, "packed.tar.gz"), "w:gz") as tar:
        for name, data in (("g/one", b"one" * 30000), ("g/two", noise)):
            member = tarfile.TarInfo(name)
            member.size, member.mtime = len(data), OLD
            tar.addfile(member, io.BytesIO(data))
    write("notes.gz", gzip.compress(b"just a compressed file", mtime=0))
    os.utime(os.path.join(root, "notes.gz"), (OLD, OLD))
    shutil.copy2(os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "pfs3aio.lha"),
                 os.path.join(root, "driver.lha"))
    if shutil.which("7z"):
        subprocess.run(["7z", "a", "seven.7z", "tree"], cwd=root, check=True,
                       stdout=subprocess.DEVNULL)
    drivers = os.path.join(root, "drivers")
    shutil.copytree(os.path.join(REPO, "data", "drivers"), drivers)


def normalize(text):
    lines = []
    for line in text.replace("\r\n", "\n").replace("\x1b[2K", "\r").split("\n"):
        line = line.split("\r")[-1].rstrip()
        # progress bars, transfer statistics and timings differ by nature
        if re.search(r"\[[#=\-> .]{10,}\]|MB/s|KB/s|Throughput|[0-9.]+ ?s(ec(onds)?)?\b\.?$|elapsed|"
                     r"^\s*(Time|Speed|Duration|Average)", line):
            continue
        line = re.sub(THIS_YEAR + r"-\d\d-\d\d[ T]\d\d:\d\d:\d\d", "NOW", line)
        line = re.sub(r'"block": \d+', '"block": 0', line)
        if line.lstrip().startswith(("Bootblock:", "bootblock:")):
            # SFS/NGFS superblocks live there and carry their creation time
            line = re.sub(r"0x[0-9A-F]{8}", "0xSUM", line)
        if line:
            lines.append(line)
    text = "\n".join(lines)
    if text.startswith(("{", "[\n")):  # JSON: compare values, not spelling
        try:
            data = json.loads(text)
            for entry in data if isinstance(data, list) else []:
                # where the SFS engine found the object: internal detail
                entry.pop("objc_block", None)
                entry.pop("objc_offset", None)
            return json.dumps(data, sort_keys=True, indent=1)
        except ValueError:
            pass
    return text


def stamp(text):
    return "NOW" if text.startswith(THIS_YEAR) else text


def snapshot_image(path):
    """What a user can see of an image, read with the Python library."""
    out = []
    with open_image(path) as img:
        if img.rdisk:
            out.append(("partitions", [
                (p.drv_name, p.get_dos_type_str(), p.dos_env.low_cyl,
                 p.dos_env.high_cyl, p.is_bootable())
                for p in img.rdisk.get_partitions()]))
        for ref in img.volumes:
            try:
                vol = ref.mount()
            except Exception:
                out.append((ref.name, "unmountable"))
                continue
            out.append((ref.name, vol.label, vol.get_info()["free_bytes"]))
            for prefix, e in vol.walk(""):
                info = e.get_info()
                digest = None
                if e.is_file():
                    digest = hashlib.sha1(b"".join(vol.read_file(e))).hexdigest()
                out.append((ref.name, prefix, info["name"], info["size"],
                            info["protect"], info["comment"],
                            stamp(info["mtime"]), digest))
    return sorted(out, key=repr)


def snapshot_host(root):
    out = {}
    for base, dirs, files in os.walk(root):
        for name in files:
            path = os.path.join(base, name)
            rel = os.path.relpath(path, root)
            # images are compared by content; the RDB backup holds raw
            # volume blocks with their creation times
            if rel.startswith(("drivers", "many", "pieces", "large", "toobig",
                               "packed.", "seven.7z", "containers")) or name.endswith((".hdf", ".adf")) or name == "old.bin":
                continue
            with open(path, "rb") as fh:
                digest = hashlib.sha1(fh.read()).hexdigest()
            mtime = int(os.path.getmtime(path))
            out[rel] = (digest, mtime if mtime < time.time() - 86400 else "NOW")
    return out


def rdb_area(path):
    with open(path, "rb") as fh:
        head = fh.read(256 * 512)
    # only the partition table is expected to match byte for byte: without
    # one these blocks already belong to a filesystem
    return head if head[:4] == b"RDSK" or not head.strip(b"\0") else b""


@unittest.skipUnless(CPP, "set AMIDISK_CPP to the C++ binary")
class CliParity(unittest.TestCase):
    maxDiff = None

    def run_plan(self, plan, steps, root):
        make_fixtures(root)
        env = dict(ENV, AMIDISK_DRIVERS=os.path.join(root, "drivers"))
        results = []
        for i, step in enumerate(steps):
            if callable(step):
                step(root)
                continue
            who = PLANS[plan](i)
            cmd = ([sys.executable, "-m", "amidisk"] if who == "py"
                   else [os.path.abspath(CPP)]) + step
            proc = subprocess.run(cmd, cwd=root, env=env, capture_output=True,
                                  timeout=120)
            self.assertNotIn(b"Traceback", proc.stderr,
                             "%s %s\n%s" % (who, step, proc.stderr.decode()))
            results.append((step, who, proc.returncode,
                            # file contents are compared byte for byte
                            proc.stdout.decode("latin-1") if step[0] == "cat"
                            else normalize(proc.stdout.decode("utf-8", "replace")),
                            proc.stderr.decode("utf-8", "replace")))
        return results

    def compare(self, steps, images, compare_output=True, rdb=True):
        with tempfile.TemporaryDirectory() as tmp:
            runs, states = {}, {}
            for plan in PLANS:
                root = os.path.join(tmp, plan)
                os.makedirs(root)
                runs[plan] = self.run_plan(plan, steps, root)
                states[plan] = (
                    {n: snapshot_image(os.path.join(root, n)) for n in images},
                    snapshot_host(root),
                    {n: rdb_area(os.path.join(root, n)) for n in images
                     if rdb and n.endswith(".hdf")},
                )
            problems = []
            for plan in list(PLANS)[1:]:
                for ref, got in zip(runs["python"], runs[plan]):
                    step, who, rc, out, err = got
                    if rc != ref[2]:
                        problems.append("%s [%s by %s] exit %d, python %d\n%s%s" % (
                            " ".join(step), plan, who, rc, ref[2], err, ref[4]))
                    elif compare_output and out != ref[3] and "--help" not in step:
                        diff = difflib.unified_diff(ref[3].split("\n"), out.split("\n"),
                                                    "python", who, lineterm="", n=1)
                        problems.append("%s [%s by %s] output:\n%s" % (
                            " ".join(step), plan, who, "\n".join(diff)))
                    if len(problems) > 6:
                        break
            if problems:
                self.fail("\n\n".join(problems[:6]))
            for plan in list(PLANS)[1:]:
                for name in images:
                    self.assertEqual(states[plan][0][name], states["python"][0][name],
                                     "%s: volumes of %s differ" % (plan, name))
                self.assertEqual(states[plan][1], states["python"][1],
                                 "%s: host files differ" % plan)
                for name, data in states[plan][2].items():
                    self.assertTrue(data == states["python"][2][name],
                                    "%s: RDB bytes of %s differ" % (plan, name))
            return runs["python"]


def volume_steps(dostype):
    d = "disk.hdf:DH0"
    return [s.split("|") for s in [
        "create|disk.hdf|--size|8M",
        "rdb-init|disk.hdf",
        "part-add|disk.hdf|DH0|--size|3M|--dostype|%s|--bootable|--no-auto-fs|--format|Work" % dostype,
        "part-add|disk.hdf|DH1|--format|Data",
        "info|disk.hdf",
        "info|disk.hdf:DH0",
        "mkdir|%s/dir" % d,
        "mkdir|-p|%s/a/b/c" % d,
        "mkdir|%s/dir" % d,
        "put|%s|hello.txt|top.txt" % d,
        "put|hello.txt|%s/dir/" % d,
        "put|empty|%s/empty" % d,
        "put|big.bin|%s/dir/big.bin|--protect=----r-e-|--comment|note \u00e9" % d,
        "put|-r|tree|%s/tree" % d,
        "put|stuff.tar|%s/tar" % d,
        "put|--bulk|-r|tree|%s/bulk" % d,
        "cp|hello.txt|%s/cp.txt" % d,
        "cp|%s/dir/big.bin|disk.hdf:DH1/big.copy|--checksum" % d,
        "cp|-r|%s/tree|disk.hdf:DH1/tree2" % d,
        "cp|%s/tree|disk.hdf:DH1/nope" % d,
        "cp|-r|%s/tree|%s/tree/inside" % (d, d),
        "cp|%s/hello.txt|%s/x" % (d, d),
        "cp|%s/dir/hello.txt|out_hello" % d,
        "ls|%s" % d,
        "ls|%s/dir" % d,
        "ls|%s/tree/sub/deeper" % d,
        "ls|--json|%s/dir" % d,
        "ls|%s/top.txt" % d,
        "cat|%s/dir/hello.txt" % d,
        "mv|%s/cp.txt|%s/dir/moved.txt" % (d, d),
        "mv|%s/dir/moved.txt|renamed.txt" % d,
        "rm|%s/renamed.txt" % d,
        "rm|-f|%s/nothing" % d,
        "rm|%s/nothing" % d,
        "rm|%s/a" % d,
        "rm|-r|%s/a" % d,
        "extract|-r|%s|out" % d,
        "extract|%s/dir/big.bin|out_big" % d,
        "extract|%s/dir|refused" % d,
        "sync|tree|disk.hdf:DH1/synced",
        "sync|tree|disk.hdf:DH1/synced",
        "sync|-n|--delete|tree|%s/dir" % d,
        "sync|--delete|disk.hdf:DH1/synced|hostsync",
        "sync|--checksum|tree|disk.hdf:DH1/synced",
        "sync|-u|tree|disk.hdf:DH1/synced",
        "bench|%s|--limit-files|3" % d,
        "check|disk.hdf",
        "check|--deep|disk.hdf|DH0",
        "repair|disk.hdf",
        "bootblock|disk.hdf:DH0|boot.bin",
        "info|disk.hdf:DH0",
        "ls|%s/nope" % d,
        "cat|disk.hdf:NOPE/x",
        "ls|missing.hdf",
    ]]


class Volumes(CliParity):
    def check_filesystem(self, dostype):
        self.compare(volume_steps(dostype), ["disk.hdf"])


for _name in ("ofs", "ffs", "ofs-intl", "ffs-intl", "ffs-dc", "ffs-intl-lnfs",
              "sfs", "sfs2", "ngfs", "pfs3"):
    setattr(Volumes, "test_" + _name.replace("-", "_"),
            lambda self, n=_name: self.check_filesystem(n))


def make_stress(root):
    """Hundreds of names (directory blocks, hash chains and caches overflow),
    a file big enough for extension blocks, and pieces to fragment space."""
    def write(rel, data):
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as fh:
            fh.write(data)
        os.utime(path, (OLD, OLD))

    for i in range(260):
        write("many/file-%03d-%s" % (i, "x" * (i % 17)), bytes([i % 251]) * (i * 7 % 1500))
    for i in range(12):
        write("pieces/p%02d" % i, bytes([i]) * 40000)
    write("large", bytes(range(251)) * 6000)
    write("toobig", bytes(9 * 1024 * 1024))


def stress_steps(dostype):
    d = "disk.hdf:DH0"
    steps = [s.split("|") for s in [
        "create|disk.hdf|--size|8M",
        "rdb-init|disk.hdf",
        "part-add|disk.hdf|DH0|--dostype|%s|--no-auto-fs|--format|Stress" % dostype,
    ]]
    steps.append(make_stress)
    lines = [
        "put|-r|many|%s/many" % d,
        "put|-r|pieces|%s/pieces" % d,
        "check|disk.hdf",
    ]
    lines += ["rm|%s/pieces/p%02d" % (d, i) for i in range(0, 12, 2)]
    lines += [
        "put|large|%s/large" % d,           # lands in the holes
        "put|toobig|%s/toobig" % d,         # does not fit
        "check|disk.hdf",
        "put|large|%s/pieces/p01" % d,      # replace a file
        "mkdir|-p|%s/x/y" % d,
        "mv|%s/many|%s/x/y/moved" % (d, d),
        "mv|%s/x|%s/x/y/loop" % (d, d),     # into itself
        "mv|%s/x/y/moved/file-007-xxxxxxx|%s/pieces/renamed" % (d, d),
        "mv|%s/pieces/p03|%s/pieces/P03" % (d, d),  # change of case
        "mv|%s/pieces/p05|%s/pieces/p07" % (d, d),  # destination exists
        "put|hello.txt|%s/x/y/moved/new.txt" % d,
        "rm|%s/x/y" % d,
        "extract|-r|%s|out" % d,
        "ls|%s/x/y/moved" % d,
        "ls|%s/pieces" % d,
        "check|--deep|disk.hdf",
        "rm|-r|%s/x" % d,
        "put|-r|many|%s/again" % d,
        "check|disk.hdf",
        "info|disk.hdf",
    ]
    return steps + [s.split("|") for s in lines]


class Stress(CliParity):
    def check_filesystem(self, dostype):
        self.compare(stress_steps(dostype), ["disk.hdf"])


for _name in ("ofs", "ffs-intl", "ffs-dc", "ffs-intl-lnfs", "sfs", "sfs2",
              "ngfs", "pfs3"):
    setattr(Stress, "test_" + _name.replace("-", "_"),
            lambda self, n=_name: self.check_filesystem(n))


def wipe_rdb(root):
    with open(os.path.join(root, "disk.hdf"), "r+b") as fh:
        fh.write(bytes(64 * 512))


class Disks(CliParity):
    def test_archives(self):
        self.compare([s.split("|") for s in [
            "create|plain.hdf|--size|2M|--format|Plain",
            "put|stuff.zip|plain.hdf:Plain/zip",
            "put|zeros|plain.hdf:Plain/zeros",
            "cp|stuff.zip|plain.hdf:Plain/zip2",
            "put|packed.zip|plain.hdf:Plain/packed",
            "put|packed.tar.gz|plain.hdf:Plain/gz",
            "put|notes.gz|plain.hdf:Plain/notes.gz",
            "ls|plain.hdf:Plain/packed/d",
            "ls|plain.hdf:Plain/gz/g",
            "ls|plain.hdf:Plain/zip/z",
            "ls|plain.hdf:Plain",
            "extract|-r|plain.hdf:Plain|out",
            "check|plain.hdf",
        ]], ["plain.hdf"])

    def test_names_outside_latin1(self):
        for fs in ("ffs", "sfs", "ngfs", "pfs3"):
            with self.subTest(fs):
                self.compare([s.split("|") for s in [
                    "create|disk.hdf|--size|8M|--force",
                    "rdb-init|disk.hdf|--force",
                    "part-add|disk.hdf|DH0|--dostype|%s|--no-auto-fs|--format|Names" % fs,
                    "put|hello.txt|disk.hdf:DH0/\u65e5\u672c.txt",
                    "mkdir|disk.hdf:DH0/\u0436",
                    "put|hello.txt|disk.hdf:DH0/\u0436/cafe\u0301",
                    "ls|disk.hdf:DH0",
                    "ls|disk.hdf:DH0/\u0436",
                    "mv|disk.hdf:DH0/\u65e5\u672c.txt|disk.hdf:DH0/\u03b1",
                    "check|disk.hdf",
                ]], ["disk.hdf"])

    def test_alternative_spellings(self):
        d = "disk.hdf"
        self.compare([s.split("|") for s in [
            "create|disk.hdf|--size|8M",
            "rdb-init|disk.hdf",
            "part-add|disk.hdf|DH0|-s|3M|-t|pfs3|--bs|4096|--no-auto-fs",
            "format|disk.hdf:DH0|Wrong",                # PFS3 needs 512-byte blocks
            "format|disk.hdf|Test|-v|DH0|-t|ffs-intl",
            "fs-add|disk.hdf|drivers/pfs3aio|-t|pfs3|--version|19|--revision|2",
            "mkdir|-p|disk.hdf|-v|DH0:dir",
            "mkdir|disk.hdf:DH0/dir/sub",
            "put|hello.txt|disk.hdf:DH0/dir/f|--protect|----rwed|--comment|-dash",
            "ls|disk.hdf|DH0:dir",
            "ls|-l|disk.hdf|DH0/dir",
            "ls|disk.hdf|-v|DH0",
            "cat|disk.hdf:DH0/dir/f|-v|DH0",
            "info|disk.hdf|-v|DH0",
            "mv|disk.hdf|dir/f|dir/g|-v|DH0",
            "check|disk.hdf|-v|DH0",
            "repair|disk.hdf|--volume|DH0",
            "rm|-r|disk.hdf:DH0/dir",
            "rdb-scan|disk.hdf|--rdb-area|64",
            "fs-extract|disk.hdf|got.bin|-t|pfs3",
            "fs-extract|disk.hdf|none.bin|--dostype|sfs",
        ]], [d])

    def test_non_ascii_host_names(self):
        image = "d\u00efsk-\u0436.hdf"
        self.compare([s.split("|") for s in [
            "create|%s|--size|1M|--format|U" % image,
            "put|hello.txt|%s:U/f" % image,
            "ls|%s:U" % image,
            "extract|%s:U/f|\u0436.out" % image,
            "repair|%s" % image,
        ]], [image])

    def external(self, archive, tools, expect=()):
        if not any(shutil.which(t) for t in tools):
            self.skipTest("no tool for %s" % archive)
        steps = [s.split("|") for s in [
            "create|plain.hdf|--size|2M|--format|Plain",
            "put|%s|plain.hdf:Plain/in" % archive,
            "ls|plain.hdf:Plain/in",
            "extract|-r|plain.hdf:Plain|out",
            "check|plain.hdf",
        ] + ["cat|plain.hdf:Plain/in/" + path for path in expect]]
        # both tools agreeing is not enough: the files must be where they belong
        for step, _, rc, _, err in self.compare(steps, ["plain.hdf"]):
            self.assertEqual(rc, 0, "%s: %s" % (" ".join(step), err))

    def test_version(self):
        self.compare([["--version"]], [])

    def test_lha(self):
        self.external("driver.lha", ["lha", "7z", "7za"])

    def test_7z(self):
        self.external("seven.7z", ["7z"],
                      ["tree/sub/two.txt", "tree/sub/deeper/caf\u00e9.txt"])

    def test_create_variants(self):
        self.compare([s.split("|") for s in [
            "create|floppy.adf|--adf|--format|Floppy",
            "create|floppy.adf",
            "create|floppy.adf|--force|--adf|--format|Again|--dostype|ffs",
            "create|tiny.hdf|--size|100K",
            "create|plain.hdf|--size|2M|--format|Plain",
            "create|disk.hdf|--size|16M|--layout|DH0:4M:sfs2:System:boot,DH1:4M:ngfs:Work,DH2:*:ffs:Rest",
            "create|def.hdf|--size|4M|--layout|default",
            "info|floppy.adf",
            "info|plain.hdf",
            "info|disk.hdf",
            "check|disk.hdf",
            "put|hello.txt|floppy.adf:hello",
            "put|hello.txt|disk.hdf:DH2",
            "ls|floppy.adf",
            "ls|disk.hdf:DH2",
            "format|disk.hdf|Fresh|--volume|DH2",
            "format|disk.hdf:DH1|Fresh2|--dostype|sfs",
            "format|disk.hdf|X|--volume|DH0|--dostype|bogus",
            "info|disk.hdf",
        ]], ["floppy.adf", "plain.hdf", "disk.hdf", "def.hdf"])

    def test_partitions_and_drivers(self):
        self.compare([s.split("|") for s in [
            "create|disk.hdf|--size|16M",
            "part-add|disk.hdf|DH0",
            "rdb-init|disk.hdf|--sectors|32|--heads|4|--rdb-cyls|4",
            "rdb-init|disk.hdf",
            "rdb-init|disk.hdf|--force|--rdb-cyls|8",
            "part-add|disk.hdf|DH0|--size|4M|--bs|1024|--pri|5|--bootable|--dostype|ffs-intl|--format|Boot",
            "part-add|disk.hdf|DH1|--size|4M|--dostype|sfs|--format|Smart",
            "part-add|disk.hdf|DH2|--size|2M|--dostype|pfs3",
            "part-add|disk.hdf|DH3|--bs|100",
            "part-add|disk.hdf|DH3|--dostype|bogus",
            "fs-add|disk.hdf|drivers/FastFileSystem-40.1|--dostype|ffs-intl|--version|40.1",
            "fs-add|disk.hdf|boot.bin|--dostype|ngfs",
            "info|disk.hdf",
            "fs-extract|disk.hdf",
            "fs-extract|disk.hdf|--num|0|--out|driver.bin",
            "fs-extract|disk.hdf|--num|9",
            "part-del|disk.hdf|DH2",
            "part-del|disk.hdf|NOPE",
            "part-del|disk.hdf|DH2|--write",
            "info|disk.hdf",
        ]], ["disk.hdf"])

    def test_rescue(self):
        self.compare([
            "create|disk.hdf|--size|8M".split("|"),
            "rdb-init|disk.hdf".split("|"),
            "part-add|disk.hdf|DH0|--size|3M|--format|One".split("|"),
            "part-add|disk.hdf|DH1|--dostype|sfs|--no-auto-fs|--format|Two".split("|"),
            "put|big.bin|disk.hdf:DH0/big".split("|"),
            "put|hello.txt|disk.hdf:DH1/hello".split("|"),
            wipe_rdb,
            "rdb-scan|disk.hdf".split("|"),
            "rdb-rebuild|disk.hdf".split("|"),
            "rdb-rebuild|disk.hdf|--write|--backup|old.bin".split("|"),
            "check|disk.hdf".split("|"),
            "info|disk.hdf".split("|"),
        ], ["disk.hdf"])

    def test_help_lists_the_same_commands(self):
        def commands(cmd):
            text = subprocess.run(cmd + ["help"], env=ENV, capture_output=True,
                                  check=True).stdout.decode()
            return set(re.findall(r"^ {2,4}([a-z][a-z-]+)(?: {2,}|$)", text, re.M))

        self.assertEqual(commands([os.path.abspath(CPP)]),
                         commands([sys.executable, "-m", "amidisk"]))


class ContainerImages(CliParity):
    """The images of data/test/containers with both tools."""

    WRITABLE = ("zlib.qcow2", "zstd.qcow2", "overlay.qcow2", "dynamic.vhd", "dynamic.vdi",
                "sparse.vmdk")
    READ_ONLY = ("stream.vmdk", "dynamic.vhdx", "v1.qcow", "disk.chd")

    @staticmethod
    def unpack(root):
        source = os.path.join(REPO, "data", "test", "containers")
        target = os.path.join(root, "containers")
        os.makedirs(target)
        for name in os.listdir(source):
            with gzip.open(os.path.join(source, name)) as fh:
                data = fh.read()
            with open(os.path.join(target, name[:-3]), "wb") as fh:
                fh.write(data)
        with open(os.path.join(REPO, "data", "test", "ffs-intl-amidisk.adf"), "rb") as fh:
            data = fh.read()
        with open(os.path.join(target, "floppy.adz"), "wb") as fh:
            fh.write(gzip.compress(data, mtime=0))
        with open(os.path.join(target, "zlib.qcow2"), "rb") as fh:
            data = fh.read()
        with open(os.path.join(target, "cut.qcow2"), "wb") as fh:
            fh.write(data[: len(data) // 2])
        with open(os.path.join(target, "unknown.qcow2"), "wb") as fh:
            fh.write(data[:4] + b"\0\0\0\x09" + data[8:])
        with open(os.path.join(target, "dynamic.vhdx"), "rb") as fh:
            data = bytearray(fh.read())
        for at in (64 << 10, 128 << 10):    # a log identifier, with a valid checksum
            data[at + 48 : at + 64] = b"L" * 16
            data[at + 4 : at + 8] = bytes(4)
            crc = 0xFFFFFFFF
            for byte in data[at : at + 4096]:
                crc ^= byte
                for _ in range(8):
                    crc = crc >> 1 ^ (0x82F63B78 if crc & 1 else 0)
            data[at + 4 : at + 8] = (crc ^ 0xFFFFFFFF).to_bytes(4, "little")
        with open(os.path.join(target, "log.vhdx"), "wb") as fh:
            fh.write(data)
        with open(os.path.join(target, "other.img"), "wb") as fh:
            fh.write(b"QED\0" + bytes(4092))

    def check_all(self, steps, images):
        results = self.compare([self.unpack] + [s.split("|") for s in steps], images, rdb=False)
        return results

    def test_write(self):
        for name in self.WRITABLE:
            with self.subTest(name):
                image = "containers/" + name
                d = image + ":DH0"
                results = self.check_all([
                    "info|" + image, "info|" + d, "ls|" + d,
                    "cat|%s/docs/hello.txt" % d,
                    "put|big.bin|%s/docs/big" % d,
                    "put|-r|--bulk|tree|%s/tree" % d,
                    "extract|%s/docs/big|back" % d,
                    "rm|%s/noise" % d,
                    "mv|%s/docs/big|%s/big2" % (d, d),
                    "check|--deep|" + image,
                    "format|%s:DH1|New|--dostype|sfs" % image,
                    "cp|-r|%s/docs|%s:DH1/docs" % (d, image),
                    "part-del|%s|DH1" % image,
                    "repair|%s|DH0" % image,
                    "part-del|%s|DH1|--write" % image,
                    "info|" + image,
                ], [image, "containers/disk.hdf"])
                failed = [r for r in results if r[2]]
                self.assertEqual(failed, [])
                self.assertIn("format: ", results[0][3])

    def test_read_only(self):
        for name in self.READ_ONLY + ("all-modes.dms", "floppy.adz"):
            with self.subTest(name):
                image = "containers/" + name
                floppy = name.endswith((".dms", ".adz"))
                d = image + (":DF0" if floppy else ":DH0")
                results = self.check_all([
                    "info|" + image, "info|" + d, "ls|" + d, "check|" + image,
                    "extract|-r|%s|out" % d, "put|hello.txt|%s/x" % d,
                    "format|%s|X" % d, "rdb-init|--force|" + image,
                ], [image])
                self.assertEqual([r[2] for r in results], [0, 0, 0, 0, 0, 1, 1, 1])

    def test_errors_are_the_same(self):
        for name, command in (("cut.qcow2", "mkdir"), ("unknown.qcow2", "mkdir"),
                              ("other.img", "mkdir"), ("disk.chd", "mkdir"),
                              ("log.vhdx", "ls"), ("cut.qcow2", "ls")):
            with self.subTest(name, command=command), tempfile.TemporaryDirectory() as root:
                self.unpack(root)
                texts = []
                for tool in ([sys.executable, "-m", "amidisk"], [os.path.abspath(CPP)]):
                    p = subprocess.run(tool + [command, "containers/%s:DH0/docs" % name], cwd=root,
                                       env=ENV, capture_output=True, timeout=60)
                    self.assertEqual(p.returncode, 1)
                    texts.append(p.stderr.decode().replace("\r\n", "\n"))
                self.assertTrue(texts[0].startswith("error: containers/" + name))
                self.assertEqual(*texts)


@unittest.skipUnless(CPP, "set AMIDISK_CPP to the C++ binary")
class Compose(unittest.TestCase):
    """`compose` by either tool, and by both in turns on one folder. The
    folder has the same path each time: it is part of the content key."""

    maxDiff = None
    TOOLS = {"cpp": [os.path.abspath(CPP or "")], "py": [sys.executable, "-m", "amidisk"]}

    def inputs(self, root, dostype, kind, size):
        def write(rel, data, mtime=OLD):
            path = os.path.join(root, *rel.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as fh:
                fh.write(data)
            os.utime(path, (mtime, mtime))

        write("os/C/Dir", b"d" * 3000)
        write("os/C/Gone", b"gone")
        write("os/S/Startup-Sequence", b"C:Dir\n")
        write("os/S/Startup-Sequence.uaem", b"-s--rwed 2020-01-02 03:04:05.00 boot script\n")
        write("os/Libs/big.library", bytes(range(256)) * 700, OLD + 5)
        write("os/Libs.uaem", b"----rwe- 2018-07-08 09:10:11.00 libraries\n")
        write("user/c/dir", b"upper")
        write("user/caf\u00e9/x", b"latin-1 name")
        write("user/" + "n" * 40, b"long")
        write("user/.amimeta.json", b'{"entries": {"c": {"comment": "own commands"}}}')
        for i in range(80):
            write("user/many/file %d" % i, b"%d" % i)
        if os.name != "nt":
            os.symlink("../C/Dir", os.path.join(root, "os", "S", "link"))
        with tarfile.open(os.path.join(root, "add.tar"), "w") as tar:
            for name in ("t/first", "t/sub/second"):
                member = tarfile.TarInfo(name)
                member.size, member.mtime = len(name), OLD + 400
                tar.addfile(member, io.BytesIO(name.encode()))
        os.utime(os.path.join(root, "add.tar"), (OLD, OLD))
        for base, _, _ in os.walk(root, topdown=False):
            os.utime(base, (OLD, OLD))
        disk = {"kind": kind, "size": size} if size else {"kind": kind}
        with open(os.path.join(root, "d.amicompose.json"), "w") as fh:
            json.dump({"disk": disk, "fixed_time": OLD, "writes": {"session": "delta"}, "partitions": [
                {"name": "DH0", "label": "Parity", "dostype": dostype, "layers": [
                    {"source": {"folder": "os"}, "exclude": ["**/*.bak"]},
                    {"source": {"archive": "add.tar"}, "mount": "Add/On"},
                    {"source": {"folder": "user"}, "whiteout": ["C/Gone", "None"],
                     "writable": True}]}]}, fh)

    def session(self, root):
        """The guest's changes as a raw image and as the descriptor's delta."""
        from amidisk.compose import ComposedSession, load_descriptor
        from amidisk.image import DiskImage, ImageError

        with ComposedSession(load_descriptor(os.path.join(root, "d.amicompose.json"))) as s:
            img = DiskImage("", writable=True, blkdev=s.device)
            try:
                vol = img.get_volume("DH0").mount()
            except ImageError:
                vol = img.get_volume("").mount()
            when = datetime(2010, 1, 2, 3, 4, 6)
            vol.write_file("C/New", b"new", protect=0x42, comment=b"a comment", mtime=when)
            vol.write_file("Libs/big.library", b"smaller", mtime=when)
            vol.mkdir("Drawer")
            vol.write_file("Drawer/caf\u00e9*x", b"x", mtime=when)
            vol.delete("many/file 7")
            vol.delete("S/Startup-Sequence")
            for path in ("C", "Libs", "Drawer", "many", "S"):
                vol.set_date(path, when)
            s.finish()
            s.flatten(os.path.join(root, "session.hdf"))

    def run_all(self, order, *target):
        root = os.path.join(self.base, "disk")
        if os.path.exists(root):
            shutil.rmtree(root)
        os.makedirs(root)
        self.inputs(root, *target)
        results, trees, turn = [], [], 0
        for step in (["build", "out.hdf"], ["plan"], ["ls"], ["session"], ["image", "-q"], ["image"],
                     self.session, ["flatten", "flat.hdf"], ["writeback", "-n"],
                     ["writeback", "--image", "session.hdf"], ["image", "-q"], ["writeback", "-n"]):
            if callable(step):
                step(root)
                continue
            who = order[turn % len(order)]
            turn += 1
            proc = subprocess.run(
                self.TOOLS[who] + ["compose", step[0], "d.amicompose.json"] + step[1:], cwd=root,
                env=ENV, capture_output=True, timeout=120)
            self.assertNotIn(b"Traceback", proc.stderr, proc.stderr.decode())
            out = normalize(proc.stdout.decode("utf-8", "replace"))
            results.append((step, proc.returncode, "\n".join(
                line for line in out.split("\n")   # the archive import's own messages
                if not line.startswith(("Transferred:", "Total size:", "verifying")))))
        cache = [os.path.join(".amicompose-cache", n)
                 for n in sorted(os.listdir(os.path.join(root, ".amicompose-cache")))]
        for name in ["out.hdf", "flat.hdf"] + cache:
            trees.append((name, snapshot_image(os.path.join(root, name))))
            check = subprocess.run(self.TOOLS["cpp"] + ["check", name], cwd=root, env=ENV,
                                   capture_output=True)
            self.assertEqual(check.returncode, 0, check.stdout)
        with open(os.path.join(root, "out.hdf"), "rb") as fh:
            image = hashlib.sha1(fh.read()).hexdigest()
        host = {k: v for k, v in snapshot_host(root).items() if not k.endswith((".log", ".delta"))}
        return results, trees, host, image

    def check(self, dostype, kind="rdb", size="16M", same_bytes=False):
        self.base = tempfile.mkdtemp(prefix="amicompose-parity-")
        self.addCleanup(shutil.rmtree, self.base)
        runs = [self.run_all(order, dostype, kind, size)
                for order in (["cpp"], ["py"], ["cpp", "py"], ["py", "cpp"])]
        for run in runs[1:]:
            self.assertEqual(run[0], runs[0][0])
            self.assertEqual(run[1], runs[0][1])
            self.assertEqual(run[2], runs[0][2])
            if same_bytes:          # the allocators of FFS and PFS3 differ
                self.assertEqual(run[3], runs[0][3])


for _name, _target in (("ffs", ("DOS\\3",)), ("ofs_dc", ("DOS\\4",)), ("ffs_long", ("DOS\\7",)),
                       ("pfs3", ("PFS\\3",)), ("adf", ("DOS\\1", "adf-hd", None)),
                       ("sfs0", ("SFS\\0", "rdb", "16M", True)), ("sfs2", ("SFS\\2", "rdb", "16M", True)),
                       ("ngfs", ("NGF\\0", "rdb", "64M", True))):
    setattr(Compose, "test_" + _name, lambda self, t=_target: self.check(*t))


if __name__ == "__main__":
    unittest.main()
