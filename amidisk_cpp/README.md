# amidisk — C++ implementation

High-performance C++20 port of the amidisk toolkit. Functional parity
with the Python reference implementation (`../amidisk_python`), sharing the
same on-disk format knowledge and architecture described in
[`../doc/amiga-disk-tool-architecture.md`](../doc/amiga-disk-tool-architecture.md).
See the [project root README](../README.md) for the full support matrix.

## Build

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
# binary at build/bin/amidisk
```

Dependencies are fetched automatically by CMake `FetchContent`:
- [CLI11](https://github.com/CLIUtils/CLI11) v2.4.1 — command-line parsing
- [nlohmann/json](https://github.com/nlohmann/json) v3.11.3 — JSON output
- [GoogleTest](https://github.com/google/googletest) — unit tests

No manual installation of these is required — just CMake >= 3.16 and a
C++20 compiler (GCC 10+, Clang 12+, or MSVC 2019 16.11+).

### Docker (reproducible Linux build)

```sh
docker build -f docker/Dockerfile -t amidisk-linux .
docker run --rm amidisk-linux              # runs the test suite
docker run --rm amidisk-linux ./build/bin/amidisk --help
```

## CLI

The commands, options, output and exit codes are those of the Python tool:
see the [command reference](../README.md#cli). `amidisk help all` prints
every option.

## Library

`libamidisk` is a static library with the same four-layer architecture as
the Python implementation:

```
L1  blkdev/   BlockDevice trait + backends
              ├── image_file   HDF / raw / ADF (sparse-friendly)
              ├── container    detection and base classes of the image containers
              ├── qcow2, vhd, vdi, vmdk   read and write
              ├── readonly, chd   VHDX, qcow v1, gzip, DMS; CHD
              ├── part_blkdev  partition-scoped block device
              ├── overlay      copy-on-write (safety / dry-run)
              └── bulk_cache   write-coalescing for mass imports

L2  rdb/      RDB partition engine
              ├── blocks       RDSK / PART / FSHD / LSEG
              ├── rdisk        parse, create, partition CRUD, fs embed/extract
              └── rescue       lost-partition scanner + RDB rebuilder

L3  fs/       Filesystem engines (common Volume interface)
              ├── volume.h     VolumeInfo, Entry, CheckReport, WriteParams
              ├── ffs          OFS/FFS DOS\0-\7 (read/write/format/check/repair)
              ├── pfs3         PFS3 (read/write/format, pfs3aio structures)
              ├── sfs          SFS\0 and SFS\2 (read/write/format/check)
              ├── ngfs         NGFS (read/write/format/check)
              └── util         shared helpers

    archives/ Archive streaming (tar, gzip, zip native; lha/rar/7z via host tools),
              decoders for zstd, LZMA and DMS
    image.*   DiskImage facade — detection, volume dispatch
    safety.*  overlay simulate / verify / commit
```

### Usage

```cpp
#include "image.h"
#include "fs/volume.h"

auto img = amidisk::DiskImage::open("work.hdf", /*read_only=*/false);
auto* vref = img->get_volume("DH0");
auto* vol  = vref->mount();              // returns amidisk::Volume*

auto info = vol->get_info();             // VolumeInfo: label, free, dostype
for (const auto& e : vol->list_dir("S"))
    std::cout << e.name_str() << "  " << e.size << "\n";

vol->makedirs("Data/Incoming");
std::vector<uint8_t> data = /* ... */;
amidisk::WriteParams wp;
wp.comment = "imported";
vol->write_file("Data/Incoming/x.bin", data, wp);
vol->rename("Data/Incoming/x.bin", "Data/x.bin");
vol->delete_path("Data/Incoming", /*recursive=*/true);

auto report = vol->check(/*deep=*/true);  // CheckReport: ok, files, dirs, errors
```

### Key types

| Type | Header | Purpose |
|---|---|---|
| `BlockDevice` | `blkdev/blkdev.h` | Abstract block I/O (read/write/flush/geometry) |
| `BulkWriteCache` | `blkdev/bulk_cache.h` | Write-back cache for bulk imports (RAII `BulkGuard`) |
| `OverlayBlockDevice` | `blkdev/overlay.h` | Copy-on-write overlay for safe simulation |
| `Volume` | `fs/volume.h` | Common interface for all filesystem engines |
| `VolumeInfo` | `fs/volume.h` | Structured volume metadata (label, free/used, dostype) |
| `Entry` | `fs/volume.h` | Directory entry (name, size, protect, comment, mtime) |
| `WriteParams` | `fs/volume.h` | Optional write metadata (protect, comment, mtime) |
| `CheckReport` | `fs/volume.h` | Filesystem check result (ok, counts, errors, warnings) |
| `RDisk` | `rdb/rdisk.h` | RDB orchestration: parse, create, partition CRUD |
| `DiskImage` | `image.h` | Top-level facade: open, detect layout, volume dispatch |

## Testing

```sh
cmake -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

The GoogleTest suite covers:
- Block devices (image file, partition, overlay)
- Image containers, against `qemu-img` and `chdman` if they are installed
- RDB read/write (create, add/delete partitions, fs embed/extract)
- FFS (read, modify, format, check, bitmap flush, perf features)
- PFS3 (read, write)
- SFS and NGFS (read, write, format, check; parity with the Python engines)
- RDB rescue (scan, rebuild)
- Archive extraction (tar, gzip, external tool delegation)

The command line is tested against the Python tool by
`amidisk_python/tests/test_cli_parity.py` (set `AMIDISK_CPP` to the binary).

## Sanitizers and fuzzing

```sh
# AddressSanitizer + UBSan (use -fsanitize=thread for ThreadSanitizer)
cmake -B build-asan -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined" \
      -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"

# libFuzzer (clang); see fuzz/CMakeLists.txt for MSVC and for valgrind
cmake -B build-fuzz -DAMIDISK_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_CXX_FLAGS="-fsanitize=fuzzer-no-link,address,undefined" \
      -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-fuzz --target fuzz_fs fuzz_image fuzz_input fuzz_container
python3 fuzz/make_seeds.py corpus
mkdir -p found && build-fuzz/bin/fuzz_fs found corpus/fs
```

## License

amidisk is licensed under the [GNU General Public License v3.0](../LICENSE).
