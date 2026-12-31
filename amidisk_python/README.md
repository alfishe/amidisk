# amidisk — Python library + CLI

Python reference implementation of the amidisk toolkit: reliable
read/write access to Amiga hard-disk images (HDF), disk images of emulators
(qcow2, VHD, VDI, VMDK and more) and floppy ADFs on modern systems — full RDB partition handling, native OFS/FFS
read/write for all classic dostypes, native PFS3, SFS and NGFS read/write,
filesystem check/repair, and an RDB rescue tool for disks whose partition
table was overwritten.

This is the **reference implementation** — it defines the feature set and
on-disk semantics that the C++ port (`../amidisk_cpp`) matches. See the
[project root README](../README.md) for the full support matrix,
architecture overview, and dual-implementation details.

No external dependencies, Python >= 3.9.

## Install

```sh
pip install -e .                     # installs the 'amidisk' command
# or run without installing:
PYTHONPATH=src python3 -m amidisk.cli
```

## CLI

See the [command reference](../README.md#cli), shared with the C++ tool.
`amidisk help all` prints every option. Without installing:
`PYTHONPATH=src python3 -m amidisk`.

## Library

```python
from amidisk import open_image

with open_image("data/OS-3.2.3.vhd") as img:          # writable=True to write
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
`amidisk.containers` (`open_container` and the image containers),
`amidisk.rdb` (`RDisk`, block classes — a port of amitools' rdblib —
and `rescue`), `amidisk.fs.ffs` / `fs.pfs3` / `fs.sfs` / `fs.ngfs`,
`amidisk.sync`, `amidisk.tarreader`.

## Layout

```
amidisk_python/
  pyproject.toml             package metadata + 'amidisk' entrypoint
  src/amidisk/
    blkdev.py                L0/L1: raw images as block devices + COW overlay
    containers/              qcow2, VHD, VDI, VMDK, VHDX, qcow, CHD, gzip, DMS
    rdb/blocks.py            RDSK/PART/FSHD/LSEG structures (amitools rdblib port)
    rdb/rdisk.py             RDB orchestration: parse, create, partition CRUD
    rdb/rescue.py            lost-partition scanner + RDB rebuilder
    fs/ffs.py                native OFS/FFS engine (read/write/format/check/repair)
    fs/pfs3.py               native PFS3 engine (pfs3aio structures)
    fs/sfs.py                native SFS\0 and SFS\2 engine
    fs/ngfs.py               native NGFS engine
    archives/                tar, zip (native) + lha/rar/7z (host tools)
    sync.py                  rsync-style incremental sync
    compose/                 disks from layers of host folders (amidisk compose)
    tarreader.py             streaming tar reader
    image.py                 DiskImage facade: detection, volume dispatch
    cli.py                   amidisk CLI
  tests/
    smoke.py                 integration test suite (uses ../../data/ images)
```

## Testing

```sh
python3 tests/smoke.py
# full unit suite:
PYTHONPATH=src python3 -m unittest discover -s tests -t .
```

PFS3 unit tests in `tests/pfs3/`, SFS in `tests/sfs/`, NGFS in `tests/ngfs/`. hst-imager interop
tests skip unless the `HST_IMAGER` environment variable points at the binary.

`tests/test_containers.py` tests the image containers against `qemu-img` and
`chdman`; without them only the images in `../data/test/containers`.

`tests/test_cli_parity.py` compares this tool with the C++ one; set
`AMIDISK_CPP` to the C++ binary to run it.

Write tests only ever run on temporary copies. The images in `../../data/`
are never modified by the test suite or by read-only CLI commands.

## License

amidisk is licensed under the [GNU General Public License v3.0](LICENSE).
