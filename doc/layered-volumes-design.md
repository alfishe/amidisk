# Layered volumes — Amiga disk images composed from host folders

**Status:** design v0.8 (2026-12-12). C1–C7 done (`amidisk compose plan|ls|build|image|session|flatten|writeback`, `amicompose.h`, JSON and YAML descriptors).

**One line:** describe an Amiga disk (floppy, or an RDB hard disk with any number of
partitions) as stacks of layers — host folders, existing images and archives — and get a
bootable image that any emulator can use; the guest's changes stay in a session layer and can
be flattened into a new image or written back as file operations into a writable folder layer.

The model is the one unreal-ng uses for FAT/ISO media ("composite media",
`docs/inprogress/2026-10-05-media-multisource/` there), moved onto Amiga file systems. What
differs is the target: unreal-ng synthesises FAT sectors on the fly; here the volume is
**built once with amidisk's own engines**, so every file system amidisk can write is a target
from day one, with the same on-disk results as `amidisk put`.

---

## 1. Goals and non-goals

### 1.1 Goals

- **G1** One disk from layers: an OS from a folder (e.g. the AmigaOS 4.1 FE tree extracted
  once), with any number of layers on top — drivers, patches, games, test data — each a folder,
  an image partition or an archive. Layers are reusable and read-only by default.
- **G2** Every file system amidisk writes: OFS/FFS `DOS\0`–`DOS\7` (international, dircache,
  long names), PFS3 (`PFS\3`, `PDS\3`, `AFS\1`), SFS (`SFS\0`, `SFS\2`), NGFS (`NGF\0`); ADF
  floppies (`DOS\0`/`DOS\1` with a boot block) and RDB hard disks with several partitions,
  boot priorities, bootable flags and embedded file system drivers (`FSHD`/`LSEG`).
- **G3** Amiga metadata survives the host: protection bits, comments, dates, links, names the
  host cannot store; read from the sidecar formats emulators already use (WinUAE
  `_UAEFSDB.___`, FS-UAE `.uaem`) and from amidisk's own.
- **G4** Emulator-neutral runtime: a block device (C++ and C ABI) that x5000-emu (QEMU, C) and
  quaesar-ng (WinUAE-based, C++) both mount; or simply a built image file plus the emulator's own
  overlay (QEMU qcow2).
- **G5** Sessions: the guest writes into a session layer; nothing under a source is changed
  unless asked. Strategies after the session: discard, keep as delta, flatten into a new image,
  write back into a writable folder layer.
- **G6** Deterministic and cached: the same descriptor and the same layer contents give a
  byte-identical image; a content key of the inputs reuses an earlier build.
- **G7** A separate module with its own tests, built and tested without any emulator.

### 1.2 Non-goals (v1)

- **NG1** No on-the-fly sector synthesis (§3.1 explains why build-once).
- **NG2** No live host sync: changes in a source folder take effect at the next build
  (`rebuild` or automatically on the next open, by the content key).
- **NG3** JXFS, FAT/CrossDOS (`MSD\0`, fat95), CDFS/ISO 9660 targets: not in amidisk; FAT may
  come later as its own writer (C7 left it out: amidisk has no FAT engine, and a FAT target
  would be a new writer with its own tests, not compose work).
- **NG4** No merging of two file systems at block level (two partitions are two layer stacks).
- **NG5** No GPT/MBR targets other than the MBR-wrapped RDB amidisk already reads.

---

## 2. Concepts

| Term | Meaning |
|------|---------|
| **Descriptor** | A JSON or YAML file (`*.amicompose.json`, `*.amicompose.yaml`) that describes the disk: geometry, partitions, and per partition a layer stack and write policy. |
| **Layer** | A source of files: `folder`, `image` (a partition of an HDF/ADF/VHD, or an ADF), `archive` (LHA, ZIP, TAR, 7z, RAR — amidisk's readers). Bottom first. |
| **Merged tree** | The union of a partition's layers after whiteouts, opaque directories, include/exclude and mount points: the files the built volume will hold, with metadata. |
| **Build** | Format the partition with its file system and write the merged tree through the engine (bulk mode); the result is the **base image**, immutable once built. |
| **Session layer** | The guest's block writes over the base image (`OverlayBlockDevice`: RAM, spilling to a file). |
| **Flatten** | What happens to a session: `discard`, `delta` (keep the session file next to the descriptor, restored at the next open), `flat` (write base + session to a new image), `write-back` (diff and apply as file operations to a writable folder layer). |

---

## 3. Architecture

```
descriptor ──► DescriptorParser ──► DiskSpec { geometry, partitions[ PartSpec{ fs, layers[] } ] }
                                            │
       per partition                        ▼
  Layer sources ──► LayerScanner ──► UnionBuilder ──► MergedTree (+ UnionReport)
  (folder/image/archive)                    │
                                            ▼
                              ContentKey (descriptor + scans) ── cache hit? ──► base image
                                            │ miss
                                            ▼
                          ImageBuilder: create image, RDB (amidisk rdb/), per partition
                          format + bulk write via amidisk Volume engines, FSHD/LSEG,
                          boot block ──► base image (sparse raw/HDF) in the cache
                                            │
                                            ▼
        Runtime: ComposedDisk = base image (read-only) + OverlayBlockDevice (session)
                 C++ BlockDevice / C ABI (amicompose_*) / or path for QEMU + qcow2
                                            │
                                            ▼
        Flatten: discard | delta | flat | write-back ── ChangeAttributor (tree diff)
                                                         ──► WriteBackPlan ──► folder layer
```

### 3.1 Why build once, not synthesise sectors

unreal-ng synthesises FAT on the fly because FAT is flat (a FAT plus directory clusters and
contiguous file runs). The Amiga file systems are not: FFS hash tables and extension chains,
PFS3 anode trees and deldirs, SFS B-trees, object containers and bitmap blocks, NGFS's own
trees. Generating them per sector would mean a second implementation of every one of them.
amidisk already writes all of them, verified against the real handlers, and its bulk mode
imports thousands of files quickly. A build is a one-off cost per change of the inputs and
is cached (G6). Files are streamed from the sources (no temp copies).

### 3.2 Layer sources

- **folder**: a host directory. Scanned for names, sizes, host mtimes and sidecar metadata
  (§4); contents are read only during the build. Per layer: `mount` (target sub-path), `from`
  (source sub-path), `include`/`exclude` (glob on Amiga paths), `whiteout` (paths removed from
  lower layers), `opaque` (directories whose lower content is hidden), `conflict`
  (`shadow`, default, or `error`), `writable` and `on_delete` (§6).
- **image**: a partition of an existing image (`image: path`, `partition: DH0|index`) or an ADF,
  read through amidisk's engines; metadata comes from the file system itself.
- **archive**: TAR, tar.gz, LHA, ZIP, 7z, RAR, unpacked by the same code as `amidisk put`
  (`cli::put_archive`) into a sparse scratch NGFS volume under `.amicompose-cache/` next to the
  descriptor (254-byte names, dates kept), then read like an image layer; the scratch file is
  removed after the build. Amiga protection bits and comments inside archives are not carried
  yet (the archive readers do not report them).

### 3.3 Union rules

Bottom first; an upper entry shadows a lower one with the same path under the **target file
system's name equivalence**: case-insensitive, with the ASCII upper-casing of `DOS\0`/`DOS\1`
and the international (Latin-1) upper-casing of `DOS\2`+, PFS3, SFS and NGFS. Directories merge;
files replace. Within one layer two names that differ only in case are a conflict (reported;
`error` policy fails the build). A name longer than the target's limit (30 bytes FFS, 107 long
names/PFS3/SFS/NGFS — `Volume::name_limit()`) or containing `:` or `/` is reported and skipped,
or shortened under `on_bad_name: truncate`. Every shadowing, whiteout, opaque hide and skip goes
into a `UnionReport` (CLI `plan` prints it).

### 3.4 Build

- **Image**: sparse raw/HDF (default), VHD fixed on request; size from the descriptor or
  computed from the merged trees plus `free` headroom per partition.
- **Layout**: ADF (880 KB/1.76 MB, boot block `1x`/`2x3x`/file), RDB-less single volume, or RDB
  with partitions (geometry, `bootpri`, bootable, `dostype`, block size, mask, max transfer),
  file system drivers embedded from files (`fs_driver`), as `amidisk rdb`/`part add`/`fs-add`
  do.
- **Fill**: format, then write the merged tree in a fixed order (directories breadth-first by
  byte-wise name, then files), bulk mode on, dates and protection from the merged tree, the
  volume date from the descriptor (`fixed_time`) or the newest input; links last (§4.3).
- **Check**: the engine's `check()` after the build (`--no-check` to skip).
- **Cache**: `ContentKey` = hash of the descriptor's normalised form, the amidisk version and
  per layer the scan (path, size, mtime, metadata; archive and image files by size+mtime+hash
  of their headers). The base image is stored as `<cache>/<key>.hdf` with a small manifest;
  `--rebuild` forces a new build.

### 3.5 Runtime

- **C++**: `ComposedDisk` (a `BlockDevice`): base image read-only + `OverlayBlockDevice`; `open`
  builds or reuses the base, restores a `delta` if the policy says so.
- **C ABI** (`amicompose.h`): `amicompose_open(descriptor, options, &err)`, `_size`, `_read`,
  `_write`, `_flush`, `_close(strategy)`, `_last_error`; for QEMU a block driver later, and
  right away the simpler path: `amicompose build` writes the base image and x5000-emu's run
  script opens it with a qcow2 overlay (`-s` already uses snapshot=on).
- **quaesar-ng**: WinUAE hardfiles take a file path: the built base image plus WinUAE's own
  write handling, or the C++ `ComposedDisk` behind its hardfile hooks (phase 5).

### 3.6 Flatten and write-back

- `discard`, `delta` (session blocks to `<descriptor>.delta`, re-applied at the next open
  while the base key is unchanged; a changed key makes the delta unusable: reported),
  `flat` (base + session to a new image).
- Implemented (C4): a disk-level key `"writes": {"session": "discard"|"delta"|"flat",
  "delta": PATH, "flat": PATH}` — the session is one block layer over the whole disk, so it is
  set per disk, not per partition (write-back, C5, stays per layer). `ComposedSession` holds the
  overlay; the delta file is `AMICDLT1` + the base's content key + sector size + count +
  (sector number, bytes) records, written beside and renamed. C interface:
  `amicompose_finish` (apply the policy), `amicompose_save(kind, path)`. CLI: `amidisk compose
  session` (prints the policy and file), `amidisk compose flatten DESC OUT [--delta F]`.
- Emulators with their own copy-on-write format use it for the delta: x5000-emu's run script
  keeps a qcow2 overlay `<descriptor>.delta.qcow2` on the cached base with the key in
  `<descriptor>.delta.qcow2.key` and refuses it when the key changed; `flat` runs on a session
  qcow2 converted to `<descriptor>.flat.hdf` after QEMU exits.
- `write-back`: open the session volume with the engine, list it and diff it against the merged
  tree (`ChangeAttributor`): created, modified (size/date/content hash), deleted, renamed (same
  content hash, one delete + one create), mkdir/rmdir, protection/comment/date changes. Each
  operation is attributed to the layer that supplied the original entry. Applied to layers with
  `writable: true`: content into the topmost writable folder layer (copy-up for entries from
  read-only layers); deletions as `on_delete` says — `whiteout` (default: recorded in the
  layer's whiteout list), `delete`, `trash`, `ignore`; metadata into the layer's sidecar.
  A host file changed since the build is a conflict (`on_conflict`: `skip`, default, or
  `overwrite`). Every plan is printed before it is applied (`--dry-run`), and journaled.
- Implemented (C5), with these decisions:
  - The session is compared with the **base image**, not with the merged tree: both sides are
    read by the same engine, so names, dates and bits compare exactly. The union only says which
    layer supplied an entry. A file is *modified* when its size or date differs (every write
    dates it), else a *meta* change (bits, comment, date only); a changed kind or name case is a
    delete plus a create; renames are not detected (a delete plus a create).
  - No per-file conflicts: write-back runs only while the content key of the current inputs
    equals the session's base (the stem of the base image). Any host change since the build is
    refused as a whole (`on_conflict` dropped).
  - The partition's topmost `writable: true` layer takes everything (only folder layers without
    include/exclude may be writable). Created/modified entries are copied into it (copy-up of
    lower files and of the folders on the way). Bits, comment, a name the host cannot carry,
    and a date the host cannot (links; local times the clock skips) go to the folder's
    `.amimeta.json` -- all fields when a `.uaem`/`_UAEFSDB.___` speaks of the entry; dates
    otherwise as host dates (files at once, folders last, deepest first).
  - Deletions, `on_delete`: `whiteout` (default; own copy removed, a lower one listed in the
    layer's `.amicompose-whiteout`, one partition path per line, read by the union),
    `delete` (own copy only; a lower one comes back), `trash` (own copy moved to
    `.amicompose-trash/`, lower ones whited out), `ignore`.
  - Skipped and listed: partitions without a writable layer, paths outside the layer's mount,
    the mount folder itself (its date comes from below), entries a layer above supplies.
  - Every run appends its plan to `<descriptor>.writeback.log`; `--dry-run` prints it only.
  - Surfaces: `write_back(spec, base, session_device)`, `ComposedSession::write_back`,
    `"writes": {"session": "writeback"}` (`finish()`, `amicompose_finish`),
    `amidisk compose writeback DESC [--image RAW --key KEY] [--dry-run]` (exit 3 when
    something was skipped). x5000-emu's run script runs it after QEMU exits on a raw copy of
    its session qcow2.

---

## 4. Amiga metadata on the host

### 4.1 Sidecars read

| Format | Origin | Where | Carries |
|--------|--------|-------|---------|
| `_UAEFSDB.___` | WinUAE `filesys` (generic `fsdb.cpp`) | one per directory, 600-byte records: valid(1) mode(4, BE) aname(257) nname(257) comment(81) | Amiga name (non-host-safe names), protection, comment. WinUAE on Windows keeps a different per-file NTFS stream (604/1632 bytes): not read |
| `*.uaem` | FS-UAE / Amiberry | one text file per entry: `hsparwed YYYY-MM-DD HH:MM:SS.cc comment`, rwed letters = allowed (protection = flags ^ 0xF, FS-UAE `filesys_parse_mask`), date = Amiga time as UTC | protection string, date and time, comment |
| `.amimeta.json` | this module | one per directory | protection, comment, date, link targets, explicit Amiga names |

Precedence, field by field, when several exist for one entry: `.amimeta.json`, then `.uaem`,
then `_UAEFSDB.___`. `.amimeta.json`: `{"entries": {"<host name>": {"name", "protect"
(hsparwed string or number), "comment", "date" (ISO UTC or Unix seconds), "softlink"}}}`. Sidecars are never part of the merged tree. Written back (§3.6) only to
`.amimeta.json`, plus `.uaem` when the layer asks for it (`sidecar: uaem`), so FS-UAE and
Amiberry see the same attributes.

### 4.2 Defaults without a sidecar

Protection `----rwed` (0), comment empty, date = host mtime converted as `amidisk put` and
`amidisk extract` do: an Amiga stamp is local wall-clock time, so a host time becomes the local
wall clock (`"timezone": "local"`, the default; a tree extracted with `amidisk extract` keeps its
Amiga dates through a compose). `"timezone": "utc"` takes host times as Amiga times and undoes
the local conversion of archive imports: builds that do not depend on the machine's time zone.
Dates from sidecars are Amiga times already and are never converted. Host names the Amiga cannot hold are mapped with the UAE `%xx` escaping in
reverse when a sidecar is absent.

### 4.3 Links

Soft links from host symlinks (`link: soft`) or from sidecar entries; hard links from sidecar
entries. Engines that store links (NGFS has hard and soft links; FFS has `ST_SOFTLINK` and
`ST_LINKFILE/LINKDIR`; SFS soft links) need a `Volume` extension:
`make_link(path, target, hard)` and `read_link(path)` — an amidisk library change in phase 2.
Targets without links: the link is resolved (file copied) and reported.

---

## 5. Descriptor (v1, JSON)

```json
{
  "version": 1,
  "disk": { "kind": "rdb", "size": "2G", "heads": 16, "sectors": 63, "image": "hdf" },
  "fixed_time": "2026-12-11T00:00:00Z",
  "writes": { "session": "delta" },
  "partitions": [
    {
      "name": "DH0", "label": "Workbench", "dostype": "SFS\\2", "block_size": 512,
      "bootable": true, "bootpri": 0, "size": "1G", "fs_driver": "drivers/SmartFilesystem",
      "layers": [
        { "name": "os",      "source": { "folder": "~/amiga/os41fe" } },
        { "name": "gfx",     "source": { "folder": "overlays/gfxkernel" }, "mount": "Kickstart" },
        { "name": "no-ahi",  "whiteout": ["Devs/AudioModes/EMU10KX"] },
        { "name": "user",    "source": { "folder": "work/os-user" }, "writable": true,
          "on_delete": "whiteout" }
      ],
      "commit": "none"
    },
    {
      "name": "DH1", "label": "Games", "dostype": "NGF\\0", "size": "*",
      "layers": [ { "source": { "archive": "games/quake2.lha" } },
                  { "source": { "image": "old.hdf", "partition": "DH1" } } ]
    }
  ]
}
```

Implemented keys (C1/C2): top level `version`, `disk` {`kind`, `size`, `heads`, `sectors`},
`fixed_time`, `timezone` (`local` | `utc`), `partitions`; partition `name`, `label`, `dostype`,
`block_size`, `bootable`, `bootpri`, `size`, `bootblock` (`1x`, `2x3x` — amidisk's
`data/bootblocks/` — or a file; DOS\n volumes only), `fs_driver` (a path, or {`path`,
`dostype`, `version` "M.R"}: embedded into the RDB as FSHD/LSEG), `layers`; layer `name`,
`source` {`folder`} | {`image`, `partition`} | {`archive`}, `mount`, `from`, `include`, `exclude`,
`whiteout`, `opaque`, `conflict`, `writable`, `on_delete`; disk level: `writes`.

`kind`: `adf` (`dd`/`hd`), `single` (RDB-less), `rdb`. `dostype` takes amidisk's names
(`ffs-intl`, `pfs3`, `sfs`, `sfs2`, `ngfs`) or `DOS\3`-style strings or hex. Paths are relative
to the descriptor; `~` is the home folder. Unknown keys are errors.

### 5.1 YAML descriptors

A `*.yaml` / `*.yml` descriptor holds the same keys; it is read into the same JSON value, so a
YAML descriptor and its JSON twin have the same content key and share a cached image:

```yaml
version: 1
disk: {kind: rdb, size: 4G}
writes: {session: writeback}
partitions:
  - name: DH0
    label: Workbench
    dostype: NGF\0              # plain text: a backslash is literal outside double quotes
    block_size: 1024
    bootable: true
    size: 1G
    layers:
      - source: {folder: layers/os41fe}
      - source: {image: base.hdf, partition: DH0}
        include: [C, S, "Devs/#?"]   # '?' inside [ ] needs quotes
        mount: "Work:"               # so does a trailing ':'
      - source: {folder: layers/user}
        writable: true
```

The reader (`compose/yaml.{h,cpp}`) is amidisk's own, with no dependency (quaesar-ng embeds the
library): a strict subset of YAML 1.2 — block mappings and sequences (compact `- key: value`
items, sequences at the key's indentation), flow collections that may span lines, plain,
single- and double-quoted scalars, comments, one document with optional `---`/`...`; scalars
by the core schema. What it accepts, YAML parsers read the same way; everything else is an
error with line and column, never a second reading:

- not in the subset: anchors, aliases, tags, directives, block scalars (`|`, `>`), complex keys
  (`?`), multi-line plain or quoted scalars, several documents, tabs outside quotes and
  comments, duplicate keys, keys that are not strings (`1:`, `~:`);
- read differently by YAML 1.1 parsers (PyYAML) or refused by yaml-cpp, so refused here:
  `yes`/`no`/`on`/`off`/`y`/`n` in any case, `0755`, `0o17`, `1_000`, `1:30`, `-0x1F`,
  `1e3`, `-.5`, `<<`; inside `[ ]`/`{ }` plain scalars with `?` or starting with `:`, a plain
  key with its value glued to the `:`, a line starting with `,`.

Checked outside the unit tests against yaml-cpp 0.9 (1.2) and PyYAML 6 (1.1) on 2.7 million
mutated documents (seeds: descriptors and the subset's corner cases): of the 892 691 accepted,
none read differently in either, and none was refused by them except PyYAML on 154 impossible dates
(`2024-0-01T…`, a timestamp to 1.1; the descriptor refuses such a `fixed_time` too). YAML 1.1
timestamps stay strings here, as in 1.2.

---

## 6. Module layout and API

```
amidisk_cpp/src/compose/          libamicompose (static), depends on libamidisk
  descriptor.{h,cpp}              parse + validate + normalise (nlohmann::json)
  sources/folder_source.*         scan + sidecars (uaefsdb.*, uaem.*, amimeta.*)
  sources/image_source.*          a partition through amidisk engines
  sources/archive_source.*        amidisk archive readers
  merged_tree.*, union_builder.*  §3.3, UnionReport
  name_rules.*                    per dostype equivalence, limits, escaping
  content_key.*, build_cache.*    §3.4
  image_builder.*                 §3.4 (rdb/ + fs engines + bulk mode)
  composed_disk.*                 §3.5 runtime BlockDevice
  change_attributor.*, writeback.*   §3.6
  c_api.{h,cpp}                   amicompose_* (extern "C")
amidisk_cpp/src/main.cpp          `amidisk compose plan|build|ls|diff|flatten|writeback`
amidisk_cpp/tests/compose/        gtest, fixtures generated at run time
```

Python (`amidisk_python`) has the same module as `amidisk.compose`, with the same subcommands of
`amidisk compose`; the C interface is C++ only. Descriptors, content keys, cache folders, delta
files, sidecars and write-back are the same, so both tools can work on one disk in turns. SFS and
NGFS images are byte-identical, too; on FFS and PFS3 the two engines place blocks differently.
Messages of the archive import go to stderr: stdout carries results only. Tests: `tests/test_compose.py`,
`tests/test_compose_yaml.py`, and both tools against each other in `tests/test_cli_parity.py`.

---

## 7. Tests (gtest, fixtures generated at run time, no committed binaries)

- **Descriptor**: valid/invalid documents, normalisation, error positions, relative paths.
- **Sidecars**: `_UAEFSDB.___` records (written by a test helper per WinUAE's layout), `.uaem`
  lines (protection strings, dates, comments with spaces), precedence.
- **Union** (per name rule): shadowing, directory merge, whiteout, opaque, include/exclude,
  `mount`/`from`, case conflicts in one layer, over-long and bad names, the report.
- **Build round trip, parametrised over every target** (`DOS\0`–`DOS\7`, PFS3, SFS\0, SFS\2,
  NGF\0, ADF): build, reopen with the engine, compare tree, contents (hash), protection,
  comments, dates; engine `check()` clean.
- **Determinism**: two builds of the same inputs are byte-identical; a changed mtime/size/
  sidecar changes the key; unchanged inputs hit the cache.
- **RDB**: several partitions, bootpri/bootable, FSHD/LSEG embedded and read back.
- **Session/flatten**: writes through `ComposedDisk` never touch the base; `delta` restores;
  `flat` equals base+session; a changed key rejects a stale delta.
- **Write-back**: mutate a built volume with the engine (stand-in for the guest: create,
  modify, delete, rename, protect, comment), diff → exact operation list; apply to a folder
  layer; rebuild → the same tree as the mutated volume; conflicts and `on_delete` modes.
- **C ABI**: open/read/write/close from a C test.
- **Acceptance (outside the unit tests)**: x5000-emu boots AmigaOS 4.1 FE from a composed SFS\2
  disk (OS folder + gfx/kernel overlay + test layer); quaesar-ng boots a composed OS 3.x FFS disk.
- **Performance**: build time of the OS 4.1 FE tree (~20 000 files) per file system, tracked
  (§7.1).

### 7.1 Build times

The AmigaOS 4.1 FE tree (25 815 files, 1 341 folders, 603 MB) into a 1 GB partition of a
1.1 GB RDB image, `amidisk compose build`, Release build, Apple M-series, warm host cache
(seconds; "check" includes the engine's `check()` after the build):

| Target | before C7 | C7 | C7 + check |
|--------|----------:|---:|-----------:|
| DOS\0–DOS\3, DOS\6, DOS\7 | 2.4–3.2 | 2.6–4.9 | 2.7–4.0 |
| DOS\4 | 63.0 | 3.2 | 3.8 |
| DOS\5 | 73.0 | 2.7 | 2.9 |
| PFS\3, PDS\3 | 5.9–6.0 | 6.3–6.5 | 6.1 |
| SFS\0 | 55.0 | 2.9 | 2.9 |
| SFS\2 | 55.4 | 2.9 | 2.9 |
| NGF\0 | 11.2 | 3.2 | 3.4 |

What C7 changed (all three are quadratic or per-file costs that only show on a big tree):

- **SFS**: the allocator's `free_runs` collected each free run to its end before handing it
  over; on a nearly empty volume that is the whole free tail, bit by bit, for every file. Runs
  now go to the caller as soon as they hold what it needs, and free bytes are skipped 8 bits at
  a time. The allocator chooses the same blocks: the images of the eight targets measured
  before and after are byte-identical.
- **NGFS**: every commit flushed the bulk cache and fsync'ed the image. A compose build writes a
  new image under a temporary name, so its bulk cache defers flushes (`BulkGuard(..., true)`)
  and the partition is flushed once at the end. Byte-identical images.
- **FFS with dircache** (DOS\4/5): the directory's cache was rebuilt from all its entries after
  every file, O(n²) in a folder's size. `Volume::set_batch` (used by compose only) lets the
  engine rebuild each touched folder's cache once, in block order, when the batch ends. Block
  layout differs from before; on the OS tree every cache record of all 1 342 folders matches its
  header (size, bits, owner, date, type, name, comment), and the trees are the same as before.
  `amidisk put` keeps rebuilding per file.

---

## 8. Phases

| Phase | Content | Done when |
|-------|---------|-----------|
| C1 | descriptor, folder source (no sidecars), union, name rules, image builder for every target, CLI `plan`/`build`/`ls` | round-trip tests green for all targets |
| C2 | sidecars (`.amimeta.json`, `.uaem`, `_UAEFSDB.___`), image and archive sources, links (Volume API extension), boot block, FSHD/LSEG | done: metadata of files and folders on all 15 targets (`Volume::mkdir_with`, `Volume::set_date` in every engine), soft links on NGFS/SFS (host symlinks, image layers; hard links and FFS/PFS3 links reported), archives through a scratch NGFS volume |
| C3 | content key + cache, `ComposedDisk`, C ABI; x5000-emu: run script takes a descriptor | done: `content_key` (md5 of the normalised descriptor and a stat scan — sizes and dates, not contents, as make does; sidecars by hash), `build_cached` (build beside, then rename), `open_composed` (base read-only + `OverlayBlockDevice`), `amicompose.h` C interface, `amidisk compose image` (path on stdout); x5000-emu `run-x5000.sh -s X.amicompose.json` boots AmigaOS 4.1 FE composed from three layers; a cache hit over the 26 000-file tree takes 0.15 s. No eviction of old cache images yet |
| C4 | session strategies `discard`/`delta`/`flat` | done: disk-level `writes`, `ComposedSession`, delta file bound to the base key, flatten, C interface and CLI; x5000-emu: a delta (qcow2) kept across boots, refused on another base; flat written after exit and passing `amidisk check` |
| C5 | change attributor + write-back + journal | done: on all 15 targets a session (create, modify, copy-up, delete own/lower/both, mkdir, bits+comment) written back and rebuilt equals the session (kinds, bits, comments, dates, data); a second write-back finds nothing; local time zone; on_delete modes; skips; a stale base refused |
| C6 | quaesar-ng integration (hardfile from a descriptor) | done: quaesar-ng (branch dbg-dev, `-DAMIDISK_DIR=`) adds `amidisk_cpp/src` with `AMIDISK_LIBRARY_ONLY` and its own `nlohmann_json::nlohmann_json`; `hardfile_host.cpp` opens `*.amicompose.json` through `amicompose.h` (sector I/O, a bounce buffer for unaligned requests, `amicompose_finish` at close). An A1200 with Kickstart 3.1.4 booted a disk composed from OS 3.1.4 (an image layer) and a writable folder layer: its Startup-Sequence (from the folder) wrote the Version output to SYS:, and at shutdown write-back put the file into the folder and whited out a deleted Disk.info; the next build holds both. libamidisk no longer links CLI11 (only the executable) |
| C7 | YAML descriptors, FAT target (optional), performance work | done: YAML descriptors (§5.1, own strict YAML 1.2 subset, differential-checked against yaml-cpp and PyYAML; same key as the JSON twin), accepted by quaesar-ng and run-x5000.sh; FAT left out (NG3); the OS 4.1 FE tree builds in 3–7 s on every target (§7.1, from up to 73 s) |

---

## 9. Open questions

- Q1 Date semantics: UTC (UAE's choice) vs host local time for Amiga dates — default UTC,
  descriptor `timezone` overrides.
- Q2 Should a build also write `.info`-less drawers' icons? No: files only, as on the host.
- Q3 NGFS and SFS\2 have no second implementation; acceptance under the real handlers (x5000-emu)
  stays the oracle, as for amidisk itself.
