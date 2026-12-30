# amidisk User Guide

`amidisk` is a high-performance command-line utility for manipulating Amiga Hard Disk Files (HDF), the disk images of emulators and virtual machines (qcow2, VHD, VDI, VMDK and others), and Floppy Disk Images (ADF). It natively understands Amiga Rigid Disk Block (RDB) partition tables and the OFS/FFS, PFS3, SFS (`SFS\0`, `SFS\2`) and NGFS filesystems, allowing you to interact with Amiga storage from modern systems exactly as if you were on a real Amiga.

Examples are written as `amidisk ...`. The Python and C++ tools take the same
commands; without installing, the Python one runs as
`PYTHONPATH=amidisk_python/src python3 -m amidisk`.

## Table of Contents
1. [Core Concepts](#core-concepts)
2. [Creating & Formatting New Disks](#creating--formatting-new-disks)
3. [Managing Files & Directories](#managing-files--directories)
4. [Inspecting & Benchmarking](#inspecting--benchmarking)
5. [Repair & Recovery](#repair--recovery)
6. [Disk images of emulators](#disk-images-of-emulators)

---

## Command Index

| Command       | Description |
|---------------|-------------|
| `info`        | Show image, RDB, and volume overview |
| `ls`          | List a directory (`VOL:Path`) |
| `cat`         | Print a file to stdout |
| `extract`     | Copy files out of the image to the host |
| `put`         | Copy a host file/dir into the image |
| `cp`          | Copy between host and image, or between two images |
| `sync`        | Incrementally synchronize directories (rsync-style) |
| `mkdir`       | Create a new directory |
| `rm`          | Delete a file or directory (recursive) |
| `mv`          | Rename or move files within a volume |
| `create`      | Create a new blank image file (HDF/ADF) |
| `format`      | Format a volume (OFS/FFS, PFS3, SFS, NGFS) |
| `rdb-init`    | Write a fresh RDB partition table |
| `part-add`    | Add a partition to the RDB |
| `part-del`    | Remove a partition from the RDB |
| `check`       | Verify filesystem structures and block allocation bitmap |
| `bench`       | Benchmark file reads |
| `rdb-scan`    | Scan a disk for lost partitions (overwritten RDB) |
| `rdb-rebuild` | Rebuild an overwritten RDB from found partitions |
| `repair`      | Rebuild the FFS allocation bitmap from the directory tree |
| `fs-extract`  | Extract embedded RDB filesystem drivers (like PFS3/SFS) |
| `fs-add`      | Embed a filesystem driver into the RDB |
| `bootblock`   | Install a custom bootblock |

---

## Core Concepts

### Path Syntax
When interacting with files inside an image, `amidisk` uses the classic Amiga `Drive:Path` or `Volume:Path` syntax. You must combine the path to your host disk image with the internal Amiga path separated by a colon (`:`).

* **Single Partition Info:** `amidisk info my_image.hdf:DH0`
* **File Operations:** `amidisk cat my_image.hdf:DH0/S/Startup-Sequence`
* **Directory Listing:** `amidisk ls my_image.hdf:System/Devs`

> [!NOTE]
> You can reference partitions either by their RDB Drive Name (e.g. `DH0`) or by their formatted volume label (e.g. `System`). If an image only has a single partition (like an ADF floppy), you can omit the drive name and leave it empty: `my_floppy.adf:/S/Startup-Sequence`.

---

## Creating & Formatting New Disks

You can build complete, ready-to-use Amiga hard drives from scratch.

### One-Shot Fast Track (Recommended)
You can create the raw image, initialize the RDB, allocate multiple partitions, and format them all simultaneously in a single command using the `--layout` parameter.

```bash
# Create a standard 4GB disk, 1 partition (DH0), fully formatted & bootable
amidisk create my_new_disk.hdf --size 4G --layout default

# Create a custom split: 500M Bootable System partition, and fill the rest as 'Work'
amidisk create my_disk.hdf --size 4G --layout "DH0:500M:ffs-intl:System:boot,DH1:*:sfs2:Work"
```

*Syntax:* `--layout DriveName:Size:DosType:FormatLabel:Boot`
*(Separate multiple partitions with a comma. Use `*` for size to use all remaining space).*

### Manual Step-by-Step Approach

**1. Create the Blank Image**
Creates a raw, uninitialized sparse file on your host machine.
```bash
amidisk create my_new_disk.hdf --size 10G
```

### 2. Initialize the Rigid Disk Block (RDB)
Writes a fresh Amiga RDB partition table to block 0, calculating the optimal CHS (Cylinder/Head/Sector) geometry for the disk size.
```bash
amidisk rdb-init my_new_disk.hdf
```
*(Tip: Use `--force` to wipe and re-initialize a disk that already has an RDB).*

### 3. Add Partitions
Allocates cylinders to a new partition. By default, it will use all available space.
```bash
amidisk part-add my_new_disk.hdf DH0 --dostype ffs-intl
```
You can create multiple partitions using the `--size` parameter (e.g., `--size 2G`).
*Common `--dostype` values:* `ffs-intl`, `ffs-dc`, `ffs-intl-lnfs`, `pfs3`, `sfs`, `sfs2`, `ngfs`.

### 4. Format the Partition
Formats the partition with the Amiga filesystem so it is ready to accept files.
```bash
amidisk format my_new_disk.hdf:DH0 "My_System_Drive"
```

---

## Managing Files & Directories

`amidisk` allows you to seamlessly push, pull, and manipulate files inside the Amiga image.

### Reading & Extracting
* **View a text file:**
  `amidisk cat my_image.hdf:DH0/S/Startup-Sequence`
* **Extract a single file or directory to your host OS:**
  `amidisk extract my_image.hdf:DH0/Games ./host_folder/ -r`
* **List directory contents (supports `--json` output):**
  `amidisk ls my_image.hdf:DH0/Devs`

### Writing & Modifying
* **Copy a file/directory from your host OS into the Amiga image:**
  `amidisk put -r ./my_host_app my_image.hdf:DH0/Apps`
* **Direct Archive Streaming (Zero-Extraction):**
  If the source is an archive (`.tar`, `.tar.gz`, `.zip`, `.lha`, `.7z`, `.rar`), `amidisk` unpacks it straight into the Amiga filesystem. See the [archive table](../README.md#cli) for the host tools some formats need.
  `amidisk put ./games.tar my_image.hdf:DH0/Games`
* **Create a new directory:**
  `amidisk mkdir my_image.hdf:DH0/NewFolder`
* **Move or rename files inside the image:**
  `amidisk mv my_image.hdf:DH0/old_name my_image.hdf:DH0/new_name`
* **Delete files or directories:**
  `amidisk rm -r my_image.hdf:DH0/JunkFolder`

*(Names longer than the target filesystem allows are shortened, keeping the extension.)*

---

## Inspecting & Benchmarking

### `info`
Provides a deeply parsed, highly readable overview of the disk's geometry, RDB configuration, and filesystem statistics.
* **Global Image Info:** `amidisk info my_image.hdf`
* **Specific Partition Details:** `amidisk info my_image.hdf:DH0`

> [!TIP]
> The single-partition view exposes crucial hardware compatibility values like `MaxTransfer`, `Mask`, and `Buffers` read directly from the RDB `DosEnvec`.

### `check`
Verifies filesystem structures, validates the block allocation bitmap, and counts files/directories.
```bash
# Fast check (structure only)
amidisk check my_image.hdf DH0

# Deep check (also reads file data blocks)
amidisk check my_image.hdf DH0 --deep
```

### `bench`
Benchmarks the pure read-speed of the filesystem implementation.
```bash
amidisk bench my_image.hdf:DH0
```

---

## Repair & Recovery

`amidisk` contains powerful forensic tools to recover data from corrupted Amiga drives.

### RDB Recovery
If a disk's RDB partition table is overwritten or corrupted, you can scan the disk to locate lost filesystem boundaries:
```bash
amidisk rdb-scan my_image.hdf
```
Once located, you can automatically rebuild the RDB based on the discovered filesystem headers:
```bash
amidisk rdb-rebuild my_image.hdf           # dry run
amidisk rdb-rebuild my_image.hdf --write   # apply
```
*(This operates in simulation mode first so you can verify the proposed partition table before writing).*

### Filesystem Repair
If the FFS allocation bitmap is corrupted (e.g., resulting in "Disk Validating" loops on a real Amiga), you can rebuild it:
```bash
amidisk repair my_image.hdf DH0            # dry run
amidisk repair my_image.hdf DH0 --write    # apply
```
This command traverses the entire directory tree, identifies all legitimately owned blocks, and completely reconstructs the bitmap from scratch.

### Filesystem Driver Extraction
If your RDB contains embedded filesystems (like PFS3 or SFS) loaded by the Kickstart ROM during boot, you can extract the raw binaries:
```bash
amidisk fs-extract my_image.hdf pfs3aio.bin --dostype pfs3
```

---

## Disk images of emulators

Every command takes an image container directly, without converting it:

```sh
amidisk info disk.qcow2
amidisk ls disk.qcow2:DH0/S
amidisk put driver.kmod overlay.qcow2:DH0/Kickstart/
amidisk ls Workbench.dms:
```

`info` shows the container in the line `format:`. The format is found by the
signature in the file; the name does not matter.

| Format | Read | Write | Refused |
|---|---|---|---|
| qcow2 v2, v3 | yes | yes | encryption, external data file, unknown features; writing if the image is marked dirty or corrupt |
| VHD fixed, dynamic | yes | yes | |
| VHD differencing | yes | no | |
| VDI dynamic, fixed | yes | yes | differencing images |
| VMDK sparse and flat, in one file or split | yes | yes | ESX formats; writing with a parent, or if an extent lies in another folder |
| VMDK stream-optimized | yes | no | |
| VHDX dynamic, fixed | yes | no | differencing images, a log that must be replayed |
| qcow v1 | yes | no | encryption |
| CHD v5 hard disk | yes | no | other versions, CD-ROMs, images with a parent |
| `.adz`, `.hdz`, `.dms` | yes | no | encrypted DMS, DMS files with a part of a disk |

Before you write to such an image:

* **Stop the emulator first.** amidisk does not lock the image, and two
  programs that write to it at the same time destroy it.
* **Overlays.** A write to an image with a backing file goes to that image
  only; the backing file is opened read-only. Do not write to an image that
  serves as the backing file of others: their content would change. qcow2 does
  not record this, so amidisk cannot warn. A VMDK gets a new content id, and
  programs then refuse the images made from it.
* **Snapshots.** Clusters shared with an internal qcow2 snapshot are copied,
  the snapshot keeps its content.
* **Compression.** A compressed cluster that you change is stored
  uncompressed. The file grows; `qemu-img convert -c` packs it again.
* **Dirty bitmaps** (for incremental backups with QEMU) become invalid, as the
  qcow2 specification demands. `qemu-img check` then reports their clusters as
  leaked.
* If amidisk is killed while it writes, a qcow2 image can contain unused
  clusters. `qemu-img check -r leaks` removes them.

`create` makes raw images only, whatever the file name. For a container, make
it with the tool of the emulator and continue with amidisk:

```sh
qemu-img create -f qcow2 disk.qcow2 4G
amidisk rdb-init disk.qcow2
amidisk part-add disk.qcow2 DH0 --dostype ngfs --format Work
```

The Python tool has its own zstd decoder, which reads about 1 to 2 MB/s. From
Python 3.14 on it uses the fast one of the standard library.
