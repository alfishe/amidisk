# amidisk — Amiga disk image toolkit

Reliable read/write access to Amiga hard-disk images (HDF), the disk images of
emulators and virtual machines (qcow2, VHD, VDI, VMDK and more) and floppy
ADFs on modern systems: full RDB partition handling, native OFS/FFS
read/write for all classic dostypes, native PFS3, SFS and NGFS read/write,
filesystem check/repair, and an RDB rescue tool for disks whose partition
table was overwritten.

The project ships **two implementations** of the same toolkit:

| Implementation | Language | Role |
|---|---|---|
| **`amidisk_python`** | Python >= 3.9, zero dependencies | Reference implementation -- feature-complete, used as the spec |
| **`amidisk_cpp`** | C++20 | High-performance port -- same commands and on-disk results |

Both share the same architecture and on-disk format knowledge, described in
[`doc/amiga-disk-tool-architecture.md`](doc/amiga-disk-tool-architecture.md).

## Support matrix

| Layer | Read | Write | Notes |
|---|---|---|---|
| HDF / raw images | Y | Y | sparse-friendly |
| ADF (DD/HD floppies) | Y | Y | |
| qcow2 v2, v3 (QEMU) | Y | Y | zlib and zstd compression, backing files, internal snapshots, extended L2 entries |
| VHD fixed, dynamic | Y | Y | as used by WinUAE |
| VHD differencing | Y | - | checked with self-made images only |
| VDI dynamic, fixed (VirtualBox) | Y | Y | |
| VMDK sparse, flat, split at 2 GB (VMware) | Y | Y | images with a parent are read-only |
| VMDK stream-optimized | Y | - | |
| VHDX dynamic, fixed (Hyper-V) | Y | - | |
| qcow v1 | Y | - | |
| CHD v5 hard disks (MAME) | Y | - | codecs zlib, zstd, lzma, huff, flac |
| `.adz`, `.hdz` (gzip) | Y | - | unpacked when opened, above 64 MB into a temporary file |
| `.dms` | Y | - | all packing modes; not encrypted ones |
| RDB partition table | Y | Y | init / add / delete / rescue; FSHD+LSEG driver extraction |
| MBR-wrapped RDB (PiStorm/Emu68) | Y | - | auto-detected |
| OFS/FFS DOS\0-\3 | Y | Y | incl. international mode, any block size 512-32K |
| FFS DOS\4/\5 (dircache) | Y | Y | dircache chains maintained and verified |
| FFS DOS\6/\7 (long filenames) | Y | Y | LNFS: 107-char names, overflow comment blocks |
| PFS3 (PFS\3, PDS\3, AFS\1) | Y | Y | native read/write/format, ported from pfs3aio; writing needs 512-byte blocks |
| SFS (SFS\0) | Y | Y | native read/write/format/check, AmigaOS 3 and 4 layout |
| SFS (SFS\2, AmigaOS 4) | Y | Y | native read/write/format/check; [format notes](doc/sfs2-format.md) |
| NGFS (NGF\0, AmigaOS 4) | Y | Y | native read/write/format/check, hard and soft links; [format notes](doc/ngfs-format.md) |

**Containers** are recognized by their signature, not by the file name, and
need no conversion: `amidisk ls disk.qcow2:DH0/S` reads only the clusters it
needs. A container that amidisk knows but cannot open (encrypted, with an
external data file, damaged, or one of the other known formats such as QED or
Parallels) is refused with a message and never taken for a raw disk. See
[Disk images of emulators](doc/user_guide.md#disk-images-of-emulators) for
what to observe when writing.

All engines support **streaming**: `read_file()` yields chunks and
`write_file(path, source, size=...)` accepts bytes, file-likes, or chunk
iterators, so image-to-image copies (`cp`) never buffer whole files or touch
temp files.

**Bulk mode** (`put -r --bulk`, `cp --bulk`) batches metadata commits during
mass imports: bitmap flushes and volume-date updates happen every 1024
operations instead of every file, and on FFS the volume is marked *not
validated* (the AmigaOS convention) for the duration. Default behavior is
unchanged. The trade: if the process dies mid-bulk, up to one batch of
allocations exists only in memory -- `check` detects the state and
`repair --write` reconstructs it on FFS; on PFS3 use pfsDoctor or re-import.

**Archive extraction**: `put` and `cp` unpack archives directly into the
Amiga volume, keeping file dates; see the table under [CLI](#cli) for what
each implementation reads itself.

Validated against: volumes written by AmigaOS 3.2.3 itself (the sample
images), amitools/xdftool (differential, both directions), hst-imager's
independent C# PFS3 implementation (reads our writes and formats
bit-perfect, and writes onto our volumes), and real pfs3aio /
SmartFilesystem handler-written fixtures in `data/test/` -- including
strict handler-visibility checks for SFS (objectnode registration,
hashtable chains, hash16 values verified against the real handler's
output). PFS3/SFS mutation batteries assert zero space leak and that
untouched files stay bit-identical. Caveat: SFS has no second local
implementation to differential-test against (hst-imager lacks SFS), so
the final oracle for SFS writes remains a mount under the real handler.

SFS\2 and NGFS were written from the AmigaOS 4 handlers (SmartFilesystem
1.293, NGFileSystem 54.34). Volumes formatted and filled by amidisk were
mounted, read and modified by those handlers under emulation, and the
Python and C++ engines produce byte-identical images for the same
operations. Not verified on real hardware. Known handler behavior:
NGFileSystem 54.34, after a remount, zeroes the old bytes of a partly used
last block when a file is appended to (observed under emulation, also on
volumes the handler formatted itself).

## How this differs from amitools (xdftool / rdbtool)

[amitools](https://github.com/cnvogelg/amitools) is the reference for RDB
block structures — amidisk's RDB layer is a port of amitools' rdblib. The two
overlap on OFS/FFS and PFS3, which both can read, write and format. The table
lists the differences, as of amitools 0.10.1:

| Capability | amitools | amidisk |
|---|---|---|
| **SFS\0, SFS\2, NGFS** | not supported | native read/write/format |
| **RDB rescue** | not available | lost-partition scan + simulated rebuild + commit |
| **Dry run for risky operations** | writes go to the image | `part-del`, `rdb-rebuild` and `repair` simulate in a copy-on-write overlay; `--write` applies them (`rdb-rebuild` saves a backup and reads the blocks back) |
| **MBR-wrapped RDB** (PiStorm / Emu68) | not detected | auto-detected |
| **Emulator disk images** (qcow2, VHD, VDI, VMDK, ...) | not supported | see the support matrix |
| **Import from archives** | not available | `.tar`/`.tar.gz`/`.zip`/`.lha`/`.7z`/`.rar` straight into a volume |
| **Incremental sync** | not available | rsync-style `sync` |
| **Implementations** | Python | interchangeable Python and C++20 tools: same commands, options, output and exit codes |

amitools has features amidisk does not: a fuller **fsck** (amidisk's `repair`
rebuilds the FFS bitmap only), creating **hard and soft links**, **repack**,
**defrag** and `pack`/`unpack` between images and host directories, and the
wider Amiga development toolchain (**vamos**, **hunktool**, **typetool** and
more). The two projects are complementary.

## Python vs C++ performance

Both implementations share the same on-disk format knowledge and
algorithms (run-coalesced I/O, bulk metadata commits, zero-copy writes).
The Python engine is the reference and has received the deepest
optimization work (documented in
[`doc/filesystem-performance.md`](doc/filesystem-performance.md)).
The C++ engine targets the same algorithms with native overhead.

**CLI-level comparison** (Mac Studio M1, internal NVMe SSD, 500 MB HDF,
FFS DOS\3, 201 files — median of 3):

| Operation | Python CLI | C++ CLI | C++ advantage (times) |
|---|---|---|---|
| **Startup (interpreter / process init)** | ~300 ms | ~5 ms | 60× |
| **Write 50 MB file** (`put`) | 610 ms (86 MB/s) | 250 ms (210 MB/s) | 2.4× |
| **Read 50 MB file** (`extract`) | 400 ms (125 MB/s) | 130 ms (385 MB/s) | 3.1× |
| **Copy 200 small files** (`cp -r --bulk`) | 384 ms (520 f/s) | 78 ms (2 560 files/s) | 4.9× |
| **List directory** (`ls`, 200 entries) | 15 ms | 4 ms | 3.8× |
| **Consistency check** (`check`, 201 files) | 396 ms | 15 ms | 26× |

**Key takeaways:**

- **Single-file edits and inspection are effectively instant in both** —
  the difference only matters at scale (bulk imports, full-disk checks).
- **The C++ advantage grows with metadata density.** Large-file
  throughput is 2–3× (both are I/O-bound on the device); small-file
  creation is ~5× (CPU-bound allocation + directory updates); `check`
  is 26× (native `memcmp` page-compare vs Python byte-by-byte).
- **Startup time is the hidden multiplier for scripting.** A loop of
  200 individual `put` calls launches 200 processes: ~60 s in Python,
  ~16 s in C++. Use `cp -r` (single process, streaming) to avoid this.
- **Python catches up at the high end.** The optimized Python engine
  reaches 80–100% of the device ceiling for large reads on extent-based
  formats (PFS3, SFS) — see the performance doc for the full analysis.

**Real-world bulk import** — streaming a 6 GB tar (238 544 files) into an
8 GB FFS 4 K-block partition on Mac Studio M1 / NVMe
(`cp archive.tar IMAGE:DH0/ --bulk`):

| | Python CLI | C++ CLI |
|---|---|---|
| **Wall time** | 22.9 s | 15.9 s |
| **Throughput** | 262 MB/s | 370 MB/s |
| **Files/s** | 10 402 | 14 965 |
| **C++ advantage** | — | **1.4×** |

Both images verified structurally identical: 238 544 files, 7.4 GB used,
check OK. At this scale the engines converge — the workload is
I/O-bound on the device, not CPU-bound on the interpreter.

**When to use which:**

| Scenario | Recommended |
|---|---|
| Batch processing, CI pipelines, 10 000+ file imports | **C++** (5–26× faster) |
| Scripting / prototyping / library embedding | **Python** (zero deps, pip install) |
| Recovery & rescue (`rdb-scan`, `rdb-rebuild`) | **Either** (same algorithms, same results) |
| Reading existing images (inspection, extraction) | **Either** (both saturate I/O on large files) |
| `.tar.bz2` / `.tar.xz` imports | **Python** |

## Releases

Prebuilt `amidisk` binaries for Linux (x86_64, arm64; statically linked),
macOS 11+ (arm64, x86_64) and Windows (x64, arm64), plus the Python wheel and
source package, are attached to each
[release](https://github.com/alfishe/amidisk/releases). The archives contain
only the tool: for commands that embed file system drivers, point
`AMIDISK_DRIVERS` at a directory with a `manifest.json` like `data/drivers`.

On macOS a downloaded binary is not notarized; remove the quarantine mark with
`xattr -d com.apple.quarantine amidisk`.

To publish a release, set the version in `amidisk_cpp/CMakeLists.txt`,
`amidisk_python/pyproject.toml` and `amidisk/__init__.py`, then push the tag
`v<version>`. The `release` workflow builds, tests and publishes it.

## Building

### Python

```sh
pip install -e ./amidisk_python
# or run without installing:
PYTHONPATH=amidisk_python/src python3 -m amidisk
```

### C++

```sh
cd amidisk_cpp
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
# binary at amidisk_cpp/build/bin/amidisk
```

Dependencies (CLI11 v2.4.1, nlohmann/json v3.11.3, GoogleTest) are fetched
automatically by CMake `FetchContent` -- no manual installation required.

**Docker** (reproducible Linux build):

```sh
cd amidisk_cpp
docker build -f docker/Dockerfile -t amidisk-linux .
docker run --rm amidisk-linux              # runs the test suite
docker run --rm amidisk-linux ./build/bin/amidisk --help
```

## CLI

Both implementations provide the same commands, options, output and exit
codes, so they can be mixed freely on the same image. A location inside an
image is written `IMAGE:VOLUME/Path/To/File`; the volume is a drive name
(`DH0`), a label (`Workbench`) or a partition index. `IMAGE` alone works for
images with a single volume.

```sh
# inspect
amidisk info IMAGE[:VOL] [--deep] [--json]
amidisk ls IMAGE:VOL[/dir] [--json]
amidisk cat IMAGE:VOL/file
amidisk check IMAGE [VOL] [--deep]
amidisk bench IMAGE:VOL [--limit-files N] [--limit-bytes N] [--filter TEXT]

# files
amidisk extract IMAGE:VOL/path [DEST] [-r]                 # keeps modification times
amidisk put SRC IMAGE:VOL/path [-r] [--bulk] [--comment C] [--protect BITS]
amidisk put IMAGE SRC VOL/path                             # same, other argument order
amidisk cp SRC DST [-r] [--bulk] [--checksum]              # host->image, image->host, image->image
amidisk sync SRC DST [--delete] [-n] [-u] [--checksum] [--bulk]   # rsync-style
amidisk mkdir IMAGE:VOL/path [-p]
amidisk rm IMAGE:VOL/path [-r] [-f]
amidisk mv IMAGE:VOL/old IMAGE:VOL/new

# disks from layers of host folders, images and archives (doc/layered-volumes-design.md)
amidisk compose plan|ls|session DISK.amicompose.json       # or .yaml
amidisk compose build DISK.amicompose.json IMAGE [--force] [--no-check]
amidisk compose image DISK.amicompose.json [--cache DIR] [-q]      # cached image, its path on stdout
amidisk compose flatten DISK.amicompose.json IMAGE [--delta FILE]
amidisk compose writeback DISK.amicompose.json [--image RAW --key KEY] [-n]

# images, partitions, drivers
amidisk create IMAGE --size 500M [--format LABEL] [--dostype DT] [--force]
amidisk create IMAGE.adf --adf [--format LABEL] [--dostype DT]
amidisk create IMAGE --size 4G --layout "DH0:500M:ffs-intl:System:boot,DH1:*:sfs2:Work"
amidisk format IMAGE:VOL LABEL [--dostype DT]
amidisk rdb-init IMAGE [--heads N] [--sectors N] [--rdb-cyls N] [--force]
amidisk part-add IMAGE DH0 [--size 100M] [--dostype DT] [--bs 4096] [--bootable] [--pri N]
                           [--format LABEL] [--no-auto-fs]
amidisk part-del IMAGE DH0 [--write]
amidisk fs-add IMAGE DRIVER --dostype pfs3 [--version M.R]  # embed a bootable m68k driver
amidisk fs-extract IMAGE [OUT] [--dostype DT] [--num N]
amidisk bootblock IMAGE:VOL BOOTCODE.bin

# recovery (dry run unless --write)
amidisk repair IMAGE [VOL] [--deep] [--write]               # FFS bitmap rebuild
amidisk rdb-scan IMAGE [--rdb-area SECTORS] [--progress]
amidisk rdb-rebuild IMAGE [--deep] [--write] [--backup FILE]

amidisk help [COMMAND|all]
```

`DT` is `ofs`, `ffs`, `ofs-intl`, `ffs-intl` (default), `ofs-dc`, `ffs-dc`,
`ofs-intl-lnfs`, `ffs-intl-lnfs`, `pfs3`, `pds3`, `sfs`, `sfs2`, `ngfs`, or a
hexadecimal DOS type such as `0x444F5303`. PFS3 needs `--bs 512` (the default).

Names are stored in the Amiga character set (Latin-1); characters outside it
become `?`.

**Archives.** `put` and `cp` unpack an archive straight into the volume:

| Source | Python | C++ |
|---|---|---|
| `.tar`, `.tar.gz`, `.zip` | built in | built in |
| `.tar.bz2`, `.tar.xz` | built in | decompress first |
| `.lha` | `lha` or `7z` | `lha` or `7z` |
| `.7z` | `7z` | `7z` |
| `.rar` | `7z` or `unrar` | `7z` or `unrar` |

### Recovery tools -- simulate first, write second

All dangerous operations run against an in-RAM copy-on-write overlay,
verify the outcome there, show you the evidence, and only touch the
image with `--write` (committing the verified blocks with a backup of
the old RDB area and a read-back compare):

```sh
amidisk rdb-scan IMAGE               # find lost partitions (orphaned PART
                                     # blocks, FFS/PFS3/SFS/NGFS root anchors)
amidisk rdb-rebuild IMAGE [--deep]   # simulate the rebuilt RDB, mount every
                                     # recovered volume, run checks, list root
                                     # catalogs and fill/free sizes
amidisk rdb-rebuild IMAGE --write    # same + commit (backup + verify)
```

Example dry-run output of a rescue on a disk whose first 16 sectors were
zeroed:

```
before: image kind 'blank', 0 mountable volume(s)
evidence found:
  ffs   @sector 126          104.9 MB  DOS\3   'System'  (size estimated)
  ffs   @sector 204939       209.6 MB  DOS\3   'Work'    (size estimated)
simulated result (1.5 KB of changes, nothing written yet):
  DH0:  'System'  DOS\3  1018.5 KB used /  99.0 MB free of 100.0 MB -- check OK
      root (1 entries): T/
  DH1:  'Work'    DOS\3  1004.0 KB used / 198.9 MB free of 199.9 MB -- check OK
      root (1 entries): T/
dry run complete: all volumes verified in simulation. Use --write to apply.
```

PFS3/SFS/NGFS repair is intentionally not native -- use the original tools
(pfsDoctor, SFSsalv); `check` still validates their structures here.

All destructive commands (`repair`, `rdb-rebuild`, `part-del`) default to
a **dry run** and require `--write` to commit — uniformly across both
implementations.

## Library

### Python

```python
from amidisk import open_image

with open_image("data/WB.vhd") as img:          # writable=True to write
    vol = img.get_volume("Workbench").mount()          # by name/label/index
    print(vol.get_info())                              # label, free, dostype...
    for e in vol.list_dir("S"):
        print(e.name_str(), e.size, e.protect_str(), e.mtime())
    data = vol.read_file_bytes("S/startup-sequence")

with open_image("work.hdf", writable=True) as img:
    vol = img.get_volume("DH0").mount()
    vol.makedirs("Data/Incoming")
    vol.write_file("Data/Incoming/x.bin", data, comment=b"imported")
    vol.rename("Data/Incoming/x.bin", "Data/x.bin")
    vol.delete("Data/Incoming")
    report = vol.check(deep=True)                      # structure + bitmap
```

Lower layers are importable on their own: `amidisk.blkdev`
(`open_blkdev`, `ImageFileBlkDev`, `PartBlockDevice`, `OverlayBlockDevice`),
`amidisk.containers` (qcow2, VHD, VDI, VMDK, ...), `amidisk.rdb` (`RDisk`, block classes -- a port of amitools' rdblib --
and `rescue`), `amidisk.fs.ffs` / `fs.pfs3` / `fs.sfs` / `fs.ngfs`.

### C++

```cpp
#include "image.h"
#include "fs/volume.h"

auto img = amidisk::DiskImage::open("work.hdf", /*read_only=*/false);
auto* vref = img->get_volume("DH0");
auto* vol  = vref->mount();              // returns amidisk::Volume*

auto info = vol->get_info();             // label, free/used, dostype...
for (const auto& e : vol->list_dir("S"))
    std::cout << e.name_str() << "  " << e.size << "\n";

vol->makedirs("Data/Incoming");
std::vector<uint8_t> data = /* ... */;
amidisk::WriteParams wp;
wp.comment = "imported";
vol->write_file("Data/Incoming/x.bin", data, wp);
vol->rename("Data/Incoming/x.bin", "Data/x.bin");
vol->delete_path("Data/Incoming", /*recursive=*/true);

auto report = vol->check(/*deep=*/true);
```

The C++ library (`libamidisk`) is a static library with the same layered
architecture as Python: `BlockDevice` trait (`ImageFileBlkDev`,
`ContainerBlkDev`, `PartBlockDevice`, `OverlayBlockDevice`, `BulkWriteCache`),
`RDisk` / `rescue`, and `FFSVolume` / `PFS3Volume` / `SFSVolume` / `NGFSVolume` engines
all behind a common `Volume` interface.

## Project layout

```
amidisk/
|-- amidisk_python/                Python reference implementation
|   |-- pyproject.toml             package metadata + 'amidisk' entrypoint
|   |-- src/amidisk/
|   |   |-- blkdev.py              L0/L1: raw images + COW overlay
|   |   |-- containers/            qcow2, VHD, VDI, VMDK, VHDX, qcow, CHD, gzip, DMS
|   |   |-- rdb/                   RDSK/PART/FSHD/LSEG + rescue
|   |   |-- fs/ffs.py              native OFS/FFS (read/write/format/check/repair)
|   |   |-- fs/pfs3.py             native PFS3 (pfs3aio structures)
|   |   |-- fs/sfs.py              native SFS\0 and SFS\2
|   |   |-- fs/ngfs.py             native NGFS
|   |   |-- archives/              tar, zip (native) + lha/rar/7z (host tools)
|   |   |-- sync.py                rsync-style incremental sync
|   |   |-- image.py               DiskImage facade: detection, volume dispatch
|   |   `-- cli.py                 amidisk CLI (reference command set)
|   `-- tests/                     smoke + unit tests
|
|-- amidisk_cpp/                   C++ port (C++20, functional parity)
|   |-- CMakeLists.txt             CMake build (CLI11 + nlohmann/json via FetchContent)
|   |-- docker/Dockerfile          reproducible Linux build + test
|   |-- src/
|   |   |-- commands.cpp/h         CLI commands (port of cli.py and sync.py)
|   |   |-- blkdev/                BlockDevice, image_file, part_blkdev, overlay, bulk_cache,
|   |   |                          containers (qcow2, vhd, vdi, vmdk, readonly, chd)
|   |   |-- rdb/                   blocks, rdisk, rescue
|   |   |-- fs/                    ffs, pfs3, sfs, ngfs, volume.h (common interface), util
|   |   |-- archives/              tar, gzip, zip (native) + lha/rar/7z (host tools);
|   |   |                          decoders for zstd, LZMA and DMS
|   |   |-- image.cpp/h            DiskImage facade
|   |   |-- safety.cpp/h           overlay simulate/verify/commit workflow
|   |   |-- cli_util.cpp/h         human_size, parse_size, truncate_name, progress
|   |   |-- output.cpp/h           formatted output helpers
|   |   `-- main.cpp               amidisk CLI (uses CLI11)
|   |-- fuzz/                      fuzzers for volumes, images, containers and archives
|   `-- tests/                     GoogleTest suite
|
|-- data/
|   |-- test/                      fixture images (real handler-written volumes)
|   |-- drivers/                   pfs3aio, FastFileSystem, SmartFilesystem
|   `-- bootblocks/                standard bootblocks (1x, 2x3x)
|
`-- doc/                           architecture, performance, user guide
```

## Testing

### Python

```sh
python3 amidisk_python/tests/smoke.py
# or the full unit suite:
PYTHONPATH=amidisk_python/src python3 -m unittest discover -s amidisk_python/tests -t amidisk_python
```

### C++

```sh
cd amidisk_cpp && cmake --build build && ctest --test-dir build --output-on-failure
```

The C++ test suite (GoogleTest) covers: block devices, image containers, RDB read/write,
FFS read/modify/format/check, PFS3 read/write, SFS and NGFS
(including parity with the Python engines), RDB rescue, archive extraction, bitmap flushing, and performance features.

### Image containers

`tests/test_containers.py` and `test_containers.cpp` make images with
`qemu-img` and `chdman`, compare what amidisk reads with `qemu-img convert`,
and let `qemu-img check` judge the images after writing. Without these
programs only the small images in `data/test/containers` are tested
(made by `amidisk_python/tests/make_container_fixtures.py`).

### Interchangeability of the two tools

`tests/test_cli_parity.py` runs the same command sequences with the Python
tool, with the C++ tool and with both taking turns on one image, for every
filesystem, and compares exit codes, output, volume contents, extracted
files and the partition table:

```sh
cd amidisk_python
AMIDISK_CPP=../amidisk_cpp/build/bin/amidisk python3 -m unittest tests.test_cli_parity
```

Write tests only ever run on temporary copies. The images in `data/`
are never modified by the test suite or by read-only CLI commands.

## License

amidisk is licensed under the [GNU General Public License v3.0](LICENSE).
