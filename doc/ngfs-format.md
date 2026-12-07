# NGFS (`NGF\0`) on-disk format

Source: static analysis of the AmigaOS 4 driver NGFileSystem 54.34 (PPC32 big-endian ELF), cross-checked
against volumes formatted and written by that driver. Addresses such as `0x010033bc` are function entry points
in that binary. Anything not traced to the driver is listed in section 10, not filled in.

Conventions: all integers are big-endian; block numbers are `u64`, relative to the partition start; `bs` is the
block size, `ss` the sector size. `//` is integer division.

## 0. Verification status

| Claim | How it was checked | Result |
|---|---|---|
| Format algorithm (section 2) | Re-implemented from the code, inputs are only the partition environment, volume name and date stamps. Compared byte for byte on N00..N14 (512/1024/2048-byte blocks) and one more 1024-byte volume | 0 differing blocks (block 0, both roots, all bitmaps, root directory, `.restored`, journal head) |
| Layouts and invariants (sections 3-6) | Independent walker over 19 volumes (4 of them with files, dirs, extensions, comments, soft and hard links, extent extensions) | 0 violations, bitmap equals the set of referenced blocks |
| Driver accepts images written by another implementation | Volumes formatted and filled by amidisk (512/1024/2048-byte blocks; hard, soft and directory links, comments, extent extensions), mounted, read, copied out, modified and deleted from by the driver in QEMU | all content equal, consistency check clean afterwards |
| Journal replay, error paths, edge cases of section 2 | Code reading only | not exercised |

In the byte comparison the date stamps were copied from the image (they are the clock at the time of writing;
the root creation stamp is within 1 s of the "Format date" text). The root directory entries and the bitmap
bits of the objects added after formatting were taken from the image, as was journal head `+0x28`.

## 1. Common structures

### 1.1 Metadata block header

| Offset | Type | Field |
|---|---|---|
| 0x00 | u64 | own block number |
| 0x08 | u64 | parent (meaning depends on the type) |
| 0x10 | u16 | type |
| 0x12 | u16 | flags; not covered by the checksum |
| 0x14 | u32 | checksum |
| 0x18 | u64 | next block of a chain, or 0 |

Checksum (`0x0101954c`): the sum (mod 2^32) of all longs of the block, with the word at `+0x12` counted as 0,
must be 0. Equivalently the plain long sum of the block equals the flags word.

The two root blocks and block 0 use a plain negated sum (`0x01019598`): root over `bs` bytes, block 0 over
`ss` bytes. Their flags are 0.

Flags: the only value the driver sets is 2, on a bitmap block each time it rewrites it (`0x01004148`). No code
that tests it was found.

### 1.2 Types and magics

| Type | Block | Magic offset | Magic |
|---|---|---|---|
| 0x0000 | journal head | 0x30 | 0x4072B926 |
| 0x0001 | file header | 0x180 | 0x4729C275 |
| 0x0002 | directory header | 0x170 | 0x83B56271 |
| 0x000B | root (volume) block | 0x1D0 | 0x58204F52 |
| 0x000C | bitmap | 0x34 | 0x7036E259 |
| 0x000D | directory extension | 0x34 | 0x50672A44 |
| 0x000E | file extent extension | 0x2C | 0x370C2195 |
| 0x000F | comment | 0x20 | 0x1075F243 |
| 0x0010 | accepted by the validators with no magic; use unknown | - | - |
| 0x0100 | soft link (file layout) | 0x180 | 0x4729C275 |
| 0x0101 | hard link to a file (file layout) | 0x180 | 0x4729C275 |
| 0x0102 | hard link to a directory (dir layout) | 0x170 | 0x83B56271 |

The validators (`0x0101a340`, `0x0101b020`) switch on the low type byte, so 0x0100 needs the file magic.

### 1.3 DateStamp (6 bytes, `0x01019d88`, `0x01019bac`)

`u16` days since 1978-01-01, `u16` minutes of the day, `u16` ticks (1/50 s). Validators require
minutes < 1440 and ticks <= 3000.

### 1.4 Address range

`first_alloc = root_no + 1`, `last_alloc = total - 2`, where `root_no` is `de_Reserved`, or 2 if that is 0.
Every metadata or extent address must be inside this range (`0x0101a24c`, `0x01003258`).

## 2. Format (`0x010068a0`)

### 2.1 Block size (`0x010033bc`, table at 0x01020470)

`size = (HighCyl - LowCyl + 1) * Surfaces * SectorsPerTrack * ss` (bytes). Require `size >= 1 MiB` and
`size <= 0x01900000_00000000`. Take the first row with `size <= limit`; `bs = max(ss, row)`.

| limit | 1 MiB | 10 MiB | 100 MiB | 1 GiB | 10 GiB | 100 GiB | 1 TiB | 10 TiB | 100 TiB | 1 PiB | 10 PiB | 100 PiB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| bs | 512 | 512 | 1024 | 1024 | 2048 | 2048 | 4096 | 4096 | 8192 | 8192 | 16384 | 16384 |

(Binary units.) The format code does not read `de_SectorPerBlock`, although the driver's documentation says a
larger value is honoured.

`spb = bs // ss`, `total = sectors // spb`.

### 2.2 Layout

    first_alloc = root_no + 1
    J    = 33                      # NFS_BLOCKS_PER_CLUSTER + 1 if that variable is set (0x010068a0)
    L    = (bs - 0x40) // 4        # bitmap longs per map
    bpm  = 32 * L                  # blocks per full map
    base = first_alloc + 1 + J
    X    = base
    loop:
        N = ceil((total - X) / bpm)
        r = (total - X) % bpm      # bits in the last map
        if base + N == X: break
        X = base + N

    bitmap  = first_alloc + (N // 2) * bpm - ((bpm - r) if N is even else 0)
    journal = bitmap + N
    rootdir = journal + J

`longs_last = ceil(r / 32)`.

The maps cover exactly `[first_alloc, bitmap)` and `[rootdir, total - 1)`. The bitmap and journal blocks,
blocks below `first_alloc` and the backup root (`total - 1`) are not covered.

Edge cases present in the code and never seen in a sample: if `r == 0` the driver stores 0 as the size of the
last map although that map is counted in `N`; the loop has no guard against oscillating between two values of
`N`. An implementation should refuse (or shrink the partition by a few blocks) instead of copying this.

### 2.3 What is written, in order

1. Block 0 (section 2.4).
2. Backup root at `total - 1`, then primary root at `root_no` (`0x01013564`, `0x0101303c`).
3. `N` bitmap blocks (section 2.6).
4. Journal head at `journal + 32` if journaling is enabled (default) (`0x01012b7c`, `0x01012de4`).
5. Root directory (`0x01013460`).
6. After mounting the new volume: an ordinary directory `.restored` in the root (`0x0100ec84`).

Nothing else. The driver writes no fill pattern to data blocks and contains no such constant, so a pattern
found on a volume comes from somewhere else and is **not required**. Block 1 and the rest of the journal can be
zero. `Disk.info`, `Trashcan`, `Trashcan.info` on the samples are not created by the driver.

`.restored` is only created by format. It receives objects recovered by a private packet (`0x9CC1A`,
`0x0100ed3c`), which falls back to the root if it is missing. Directory listing hides it while it is empty
(`0x0100b13c`).

### 2.4 Block 0 (`0x01014ff4` write, `0x0101524c` / `0x0101a79c` read)

| Offset | Content |
|---|---|
| 0x00 | `NGF\0` |
| 0x04 | u32 checksum: negated long sum of the first `ss` bytes |
| 0x08 | NUL-terminated ASCII text, rest of the block zero |

Text, exactly (each line ends with `\n`, numbers are decimal):

    Amiga Partition:
    SectorSize = 512
    Surfaces = 1
    SectorsPerBlock = 2
    SectorsPerTrack = 63
    JournalBlocks = 33
    Reserved = 2
    PreAlloc = 0
    LowCyl = 13013
    HighCyl = 22765
    Variant = 4
    Format date = 6-Dec-2026 19:30:56

The date is `%ld-%s-%ld %ld:%ld:%ld` (no zero padding, English month abbreviation). `Reserved` is the
environment value, not `root_no`.

Mount requires: magic, checksum, the `Amiga Partition:` line, `Variant` in 1..4 (format writes 4; this
document describes 4 only), and `LowCyl`, `HighCyl`, `Reserved`, `PreAlloc` equal to the DosEnvec.
`SectorsPerBlock` defines `bs` and `total`; `JournalBlocks` is parsed. Errors are 0x438..0x43D.

### 2.5 Root block (type 0x0B)

Header: self, parent 0, type 0x0B, flags 0, next 0.

| Offset | Type | Field |
|---|---|---|
| 0x20..0x33 | | 0 |
| 0x34 | DateStamp | volume creation |
| 0x3A | DateStamp | volume modification (equal to 0x34 at format) |
| 0x40 | u16 | volume name length |
| 0x42 | char[] | volume name, NUL |
| 0x158 | u64 | partition size in bytes, `sectors * ss` (so 0x15C is its low long) |
| 0x160 | u64 | sectors |
| 0x168 | u64 | total blocks |
| 0x170 | u64 | first sector, `LowCyl * Surfaces * SectorsPerTrack` |
| 0x178 | u64 | last sector, `(HighCyl + 1) * Surfaces * SectorsPerTrack - 1` |
| 0x180 | u64 | first_alloc |
| 0x188 | u64 | last_alloc |
| 0x190 | u64 | rootdir |
| 0x198 | u64 | bitmap start |
| 0x1A0 | u32 | number of bitmap blocks `N` |
| 0x1A4 | u32 | bits per full map `bpm` |
| 0x1A8 | u32 | bits in the last map `r` |
| 0x1AC | u16 | longs per full map `L` |
| 0x1AE | u16 | longs in the last map |
| 0x1B0 | u64 | journal start |
| 0x1B8 | u32 | journal blocks `J` |
| 0x1BC | u16 | 0 |
| 0x1BE | u16 | sectors per block |
| 0x1C0 | u16 | sector size |
| 0x1C2 | u16 | 1 (constant from the size table) |
| 0x1C4 | u16 | log2(sector size) |
| 0x1C6 | u16 | log2(block size) |
| 0x1C8 | u32 | block size |
| 0x1CC | u32 | 0 |
| 0x1D0 | u32 | magic 0x58204F52 |

The rest is zero. Primary and backup differ only in self and checksum.

Validation (`0x0101ae88`, `0x0101a45c`): magic; long sum over `bs` bytes is 0; self equals the location; type;
both dates; first sector, last sector, byte size and sector size match the DosEnvec;
`sectors == last - first + 1`; rootdir in the valid range; block size is a power of two from 512 to 32768 and
equals `spb * ss`. The two log2 fields are silently corrected. The total, bitmap and journal fields are **not**
validated, so a writer must get them right. The primary is used if valid, else the backup, else error 0x447
(`0x01013168`).

Volume rename (`0x01017010`; at most 255 bytes) updates 0x40, 0x42, 0x3A and writes both roots.

### 2.6 Bitmap blocks (`0x01006558`)

Map `i` is block `bitmap + i`. Maps alternate above and below the bitmap area:

    i even:                 first = rootdir + (i // 2) * bpm
    i odd, not the last:    first = bitmap  - ((i + 1) // 2) * bpm
    i odd, the last:        first = bitmap  - (i // 2) * bpm - r        (= first_alloc)

Every map covers `bpm` blocks except map `N - 1`, which covers `r`.

| Offset | Type | Field |
|---|---|---|
| 0x00 | | header: self, parent 0, type 0x0C, next 0 |
| 0x20 | u32 | longs in use (`L`, or `longs_last`) |
| 0x24 | u32 | 0 |
| 0x28 | u64 | first covered block |
| 0x30 | u32 | number of covered blocks |
| 0x34 | u32 | magic |
| 0x38 | u32[L] | bits; bit 31 of long 0 is `first`; **1 = used** |

The last 8 bytes of the block are zero. Every bit from `nbits` up to `L * 32` must be 1: the free count of a
map is the number of zero bits in its first "longs in use" longs (`0x010062f0`).

At format, bit 0 of map 0 (the root directory) is set. In the last map, long `longs_last - 1` is **assigned**
`0xFFFFFFFF >> (r % 32)` (or 0 if `r % 32 == 0`) and all longs after it are `0xFFFFFFFF`. (With `N == 1` and
`longs_last == 1` this assignment would erase the root directory bit; set it anyway.)

Block to map (`0x010063d4`): `first_alloc <= b < bitmap`: `2 * ((bitmap - b - 1) // bpm) + 1`;
`b >= rootdir`: `2 * ((b - rootdir) // bpm)`. Bit offsets use the on-disk `+0x28` / `+0x30`.

### 2.7 Root directory (`0x01013460`)

An ordinary directory header (section 3) with: self = rootdir, parent 0, type 2, name length 0, ref count
(0x144) = 1, both slot counters, magic, and the two dates.

## 3. Objects

### 3.1 Object header (files, directories, links)

The first 0x158 bytes are the driver's in-memory node and are written back as a whole (`0x01009d34`).

| Offset | Type | Field |
|---|---|---|
| 0x00 | | header; parent = directory that lists the object; next = first extension block |
| 0x20 | u64 | comment block, or 0 |
| 0x28 | u32 | AmigaDOS protection bits |
| 0x2C | u32 | owner UID (`0x01018870`) |
| 0x30 | u32 | group GID (`0x01018a88`) |
| 0x34 | DateStamp | creation |
| 0x3A | DateStamp | modification |
| 0x40 | u16 | name length |
| 0x42 | char[] | name, NUL (bytes after the NUL may be stale after a rename) |
| 0x140 | u32 | 0; use unknown; overlaps the end of a 255-byte name |
| 0x144 | u32 | reference count (reported as `ed_RefCount`, 0 shown as 1) |
| 0x148 | u64 | hard link chain, towards older links |
| 0x150 | u64 | hard link chain, towards the target |

A new object has 0x144 = 1 (`0x01008c20`). That function also sets the in-memory value to 1 on every load, so
the stored count is not reliable; do not treat a mismatch as damage.

### 3.2 File header (type 1), soft link (0x100), file hard link (0x101)

| Offset | Type | Field |
|---|---|---|
| 0x158 | u16 | `max = (bs - 0x188) // 12` |
| 0x15A | u16 | used extent slots |
| 0x160 | u64 | size in bytes |
| 0x180 | u32 | magic 0x4729C275 |
| 0x188 | u64[max] | extent start blocks |
| 0x188 + 8*max | u32[max] | extent lengths in blocks |

(`0x0100f598`.) Extents are listed in file order. Loading (`0x0100faec`) reads at most
`min(used, max)` slots from the header and stops at the first zero length; it follows `next` only after reading
header extents. Each extension block therefore needs at least one extent, and an empty header table must not
have extensions. Slots at and beyond `used` are not read (they may be stale).

The driver may leave more blocks allocated than `ceil(size / bs)` (section 6.3); normal samples have one spare
block, an empty file can have two. A zero-length last extent inside `used` can result from truncation.

A 0x101 block has `max` set, no extents, no data. A 0x100 block is a file whose data is the link target: the
raw bytes without NUL, size in 0x160 (`0x010181e0`; read back from the first extent by `0x01017fa8`).

### 3.3 Extent extension (type 0x0E)

| Offset | Type | Field |
|---|---|---|
| 0x00 | | header; next = following extension |
| 0x08 | u64 | copy of the parent field of the previous chain block, i.e. the file's directory (not the file) |
| 0x20 | u64 | file header block (in every extension) |
| 0x28 | u16 | `max = (bs - 0x30) // 12` |
| 0x2A | u16 | used |
| 0x2C | u32 | magic |
| 0x30 | u64[max] | starts |
| 0x30 + 8*max | u32[max] | lengths |

(`0x01009dc4`, `0x0100dc70`.) Rename does not rewrite extensions, so 0x08 can be stale after a move.

### 3.4 Directory header (type 2) and directory hard link (0x102)

| Offset | Type | Field |
|---|---|---|
| 0x15C | u16 | slots, `(bs - 0x178) // 8` |
| 0x15E | u16 | free slots |
| 0x170 | u32 | magic 0x83B56271 |
| 0x178 | u64[slots] | child object blocks, 0 = free |

There is no hash and no on-disk order: lookup uses a tree built in memory (`0x01013e48`, `0x01013c00`).
A 0x102 block has the counters initialised (all free) and no entries.

### 3.5 Directory extension (type 0x0D)

| Offset | Type | Field |
|---|---|---|
| 0x00 | | header; next = following extension |
| 0x08 | u64 | copy of the previous block's parent field (the directory's parent; 0 for the root directory) |
| 0x20 | u64 | previous block in the chain (header or extension) |
| 0x28 | u64 | directory header block |
| 0x30 | u16 | slots, `(bs - 0x38) // 8` |
| 0x32 | u16 | free |
| 0x34 | u32 | magic |
| 0x38 | u64[slots] | child blocks |

### 3.6 Comment (type 0x0F)

Header with parent = **the object** that owns the comment; `+0x20` magic, `+0x24` u16 length, `+0x26` text and
NUL. Maximum length `bs - 0x27`; longer text is cut (`0x010174dc`). (The driver's documentation says
"block size - 20"; the code is authoritative.) One block per object. Loading requires type 0x0F (`0x010172c4`).

## 4. What the driver validates

| Item | When | Check | On failure |
|---|---|---|---|
| Block 0 | mount | section 2.4 | not mounted |
| Root block(s) | mount | section 2.5 | backup, else error 0x447 |
| Journal head | mount | section 7.3 | no replay |
| All bitmap blocks | mount (`0x01004544`) | self inside `[bitmap, bitmap+N)`, type 0x0C, checksum (`0x0101ad94`) | volume flagged (bit 3), writes refused |
| Root directory chain | mount (`0x0101aa50`) | magic, self, parent, dates, checksum, next | result is ignored |
| Object header | load (`0x01009050`) | self in range, magic for the low type byte (`0x0101a340`). No checksum | object not loaded |
| Directory slots | read (`0x0100bb68`, `0x0100b9cc`) | non-zero slot in valid range; chain block type 0x0D | error 0xFE |
| Comment | load | type 0x0F (checksum computed, ignored) | |
| Directory delete (`0x0100adcc`) | | header name equals the in-memory name | error 0xD2 |
| Block being freed (`0x01004794`) | | valid run, bits currently set | error |
| Orphan restore only (`0x0101b020`) | packet 0x9CC1A | range, magic, dates, checksum | rejected |

The in-memory parent of a loaded object is replaced by the directory that listed it. A writer must still set
correct checksums, parents, free counters and slot counts: counters are trusted on insert, and an external
checker can reasonably require them. The mount also counts used space as `first_alloc + N + J` plus the set
bits (`0x01001114`); nothing like a free-block count is stored.

## 5. Names

- Stored as raw bytes. 254 bytes plus NUL fit below 0x140; the driver documentation states 255, and no length
  check was found in the create or rename paths (`0x01008c20`, `0x01016c08`).
- No `:` or `/` check was found in the filesystem (lookup receives one component).
- Comparison is case-insensitive (`0x01013c00`, `0x01013e48`). With utility.library >= 54 it calls the
  library's UTF-8 compare (kernel `0x104a1bc`: decode, Unicode upper-case, compare). That returns 0x7FFFFFFF
  for invalid UTF-8, and the driver then (also with older libraries) compares bytes folding only `a`-`z`.
  So bytes >= 0x80 of a Latin-1 name are not case-folded, while valid UTF-8 names are folded per Unicode
  (for code points up to 0xFF: `a-z` and U+00E0..U+00FE except U+00F7 minus 32; U+00B5 to U+039C; U+00FF to
  U+0178).
- A directory must not contain two names equal under these rules.

## 6. Update rules for a writer

### 6.1 Allocation

Any free block in the valid range works on disk; bits are set on allocation and cleared on free. The driver's
own policy (`0x01003d4c`), for reference: start with the map containing a hint block (map 0 if the hint is the
root directory); inside a map take the first free bits starting from the lowest long that has one (not from the
hint). Metadata blocks (`0x01009dc4`) are one block, contiguous; the hint is the file's last extension if any,
else: the parent directory for file and directory headers, the previous chain block for extensions, the object
for comments. File data: hint = header (create) or end of the last extent (append); a request may be satisfied
by several runs (`0x01004f80`, `0x01005bc0`); further maps are tried in index order, or by distance on both
sides for appends (`0x01004cc4`).

Whenever a bitmap block changes: recompute its checksum; the driver also sets flags = 2.

Errors: a volume with any bad bitmap is write protected, so never leave a bitmap checksum stale.

### 6.2 Creating objects

All new metadata blocks start zeroed (`0x01009dc4`), then: header (self, parent, type); file-like: magic,
`max`, both dates = now; directory-like: magic, both slot counters, both dates = now. Then name, ref count 1.

### 6.3 File data and extents

- Appending a run (`0x0100dc70`): if the current table is full, allocate a new extension first (the run is not
  merged across blocks, even if adjacent). Otherwise, if the run starts where the previous extent ends, add to
  that length; else write the next slot and increment `used`.
- New extension: link `previous.next`, set fields of 3.3.
- Driver-only habits: create and soft link allocate 2 blocks, growth allocates at least 2 (`0x0100e748`,
  `0x0100f0a8`, `0x010160b8`); on close of a modified file it trims only if at least 2 blocks of slack exist and
  more than 2 blocks are allocated, then keeps `ceil(size / bs)` (`0x0100c820`, `0x0100ca70`). An offline writer
  may allocate exactly `ceil(size / bs)`.
- Truncation (`0x0100ca70`): shorten the extent containing the new end, free the rest, zero the following slots,
  set `used`, clear `next` of the last block kept and free the later extension blocks.
- **Give every file at least one extent with a non-zero length, also an empty one** (the driver's own new empty
  file has 2 blocks). With no extent the list loads as empty (`0x0100faec`) and then positioning
  (`0x01007394`) and truncation (`0x0100ca70`) use the missing last node without a check, and write and set-size
  fail on `mNode != NULL` (`0x010160b8`, `0x0100f0a8`). The truncation code can itself leave `used = 1` with
  length 0 (shrinking a file of more than 2 blocks to size 0); a checker should report that state, and a writer
  should repair it by allocating a block when it rewrites the file.

### 6.4 Directory insert (`0x0100a70c`, `0x0100b798`)

1. Header has free > 0: take the first zero slot, decrement free, update the directory's date (6.9).
2. Else the first extension in chain order with free > 0 (the driver caches where it is): first zero slot,
   decrement free. The directory header date is not touched on this path.
3. Else allocate an extension after the last chain block (fields of 3.5), child in slot 0.

Set the child's parent to the directory **header** block, also when the slot is in an extension.

### 6.5 Directory remove (`0x0100be40`)

Zero the slot, increment free. No compaction. If an extension becomes empty, free it:
`previous.next = it.next`, and `it.next.previous = it.previous`. The directory header itself is never freed
this way. The directory date is updated (header slot, or when the freed extension followed the header).

### 6.6 Delete

Delete protection (protection bit 0) of the object and of the parent is checked first. Dispatcher `0x01008a30`:
the root is refused.

- File or soft link (`0x0100d7a8`): remove from the directory; free the comment; free the header's extents
  (first `used`), the header, then each extension's extents and the extension.
- Directory (`0x0100adcc`): only if all header slots are 0 and `next == 0`; remove, free comment and block.
- Hard link, or an object that has links: 6.7.

### 6.7 Hard links

Chain: `target.0x148` = newest link; `link.0x148` = next older link or 0; `link.0x150` = next newer link, or the
target; `target.0x150 = 0`. Resolution follows `0x150` until 0 (`0x0101840c`). Lookup follows links, so
operations act on the target.

Create (`0x01017bec`): the name must be free; the target must be type 1 or 2 (soft links rejected); a directory
target must not be the root or an ancestor of the new link's directory (error 0xCA). New block of type
`target | 0x100` with the layout of 6.2, its protection copied from the target; insert into the directory;
then

    old = target.0x148
    link.0x150 = target;  target.0x148 = link;  target.0x144 += 1
    if old:  old.0x150 = link;  link.0x148 = old

Delete a link (`0x01017964`):

    P = link.0x150 (must be non-zero);  O = link.0x148
    P.0x148 = O;  if O: O.0x150 = P
    target.0x144 -= 1;  free the link block;  remove its directory slot

Delete a target that has links (`0x0101857c`): the target block survives and takes the place of its newest link.

    L = target.0x148;  M = L.0x148
    if M: M.0x150 = target
    target.0x148 = M
    delete L (its slot and block) as an ordinary empty file / directory
    move the target to L's directory under L's name (remove it from its old directory)

The driver does not decrement `target.0x144` on this path.

### 6.8 Comment, rename, links of other kinds

- Comment (`0x010174dc`): allowed on types 1, 2, 0x100. First comment: allocate a 0x0F block and point
  `object.0x20` at it; change: rewrite the same block; empty comment: free it and zero `0x20`. No date changes.
  Refused if the directory is write protected (bit 2) when a new block is needed.
- Rename (`0x01016c08`): an existing destination name gives 0xCB (changing only the case of the same object is
  allowed); a directory cannot move into itself or a descendant (0xCA). Remove from the old directory, set name
  length, name and NUL, insert into the new one, set the parent. The comment stays; the object's dates are not
  set. Extension blocks of the object are not rewritten.
- Soft link (`0x010181e0`): create a file, set type 0x100, write the target string as its data, set 0x160.

### 6.9 Dates and the archive bit (`0x0100a114`)

"Update with date" means: `0x3A = now` and clear protection bit 4 (archive). "With parents" also does this to
the parent directory, and (queued, on by default) raises the date of further ancestors if older (`0x0100a4cc`).

| Operation | Effect |
|---|---|
| directory slot insert into header, remove | that directory, with parents |
| create file | new file gets now (no parent update beyond the insert rule) |
| create directory | new directory, with parents |
| close of a modified file, set size, overwrite open | file, with parents |
| SetDate (`0x01018cd8`) | the object's `0x3A` = given date, archive cleared, parents untouched; refused for soft links |
| SetProtection, owner, group (`0x0101897c`) | field only |
| comment, rename | no date on the object itself (rename touches directories via insert/remove) |

Creation date `0x34` is only set when the block is created. The root block date is not changed by file
operations; it changes on volume rename and through `0x01018b94`.

## 7. Journal

The journal is a physical redo log holding one cluster of `C` consecutive blocks at a time.

### 7.1 Cluster size (`0x0101042c`)

`C` = `ENVARC:NFS_BLOCKS_PER_CLUSTER`, default 32; accepted 16, 32, 64, otherwise 32. It is reduced if
`J < C + 1`, and may be halved to 16 on low memory. With the formatted `J = 33`, `C` is 32 (or 16).

### 7.2 Head block (block `journal + C`)

| Offset | Type | Field |
|---|---|---|
| 0x00 | u64 | self = `journal + C` |
| 0x08 | u64 | 0 |
| 0x10 | u16 | 0 |
| 0x14 | u32 | checksum (section 1.1) |
| 0x28 | u64 | home block of the saved cluster |
| 0x30 | u32 | magic 0x4072B926 |
| 0x34 | u32 | number of blocks to replay; 0 = nothing pending |

Commit (`0x01011074`, `0x01012eb4`): cluster start = `address & ~(C - 1)`; write the `C` data blocks to
`journal[0 .. C-1]` and the head to `journal + C` in one request; then write the cluster to its home, skipping
blocks below `first_alloc`; after the flush rewrite the head with `0x34 = 0` (`0x01011178`, `0x01012de4`),
leaving `0x28`. For the short cluster at the end of the volume only `count + 1` blocks are written, so no head
lands at `journal + C` and such a transaction cannot be replayed.

Journal data blocks therefore hold stale copies; when a home cluster overlaps the journal itself (small volumes)
they are overwritten again. Their content is irrelevant while `0x34 = 0`.

### 7.3 Replay (`0x01012c54`, called by `0x01001aa8`)

At mount (not during format), after the root block and before the root directory and bitmaps are read, if
journaling is active and `J != 0`: take block `journal + C`; if self matches, magic matches, checksum is valid
and `0x34 != 0`, copy `0x34` blocks from `journal[0..]` to `0x28` (nothing skipped), then write the head with
`0x34 = 0`. There is no sequence number, date or volume check.

### 7.4 Rule for an offline writer

1. Before reading or changing anything, look for a head at `journal + 32`, `journal + 16` (and `journal + 64`
   if `J > 64`) with matching self, magic, checksum and `0x34 != 0`. If found, replay it as above (or refuse).
2. Leave every such head with `0x34 = 0` and a valid checksum. Then the driver never replays over your changes.
3. A formatter writes the head at `journal + 32` with `0x34 = 0` (`0x28` is ignored then), and clears old
   heads at the other candidate positions.

## 8. Suggested consistency check

Derived from the above; the driver itself checks much less (section 4).

- Block 0 and both roots per 2.4 / 2.5; roots identical except self and checksum; geometry equals 2.2.
- Each bitmap: header, checksum, magic, coverage per 2.6, trailing bits set.
- No pending journal transaction.
- Tree walk: self, type, magic, checksum, parent, name, dates, slot and free counters, chain back pointers,
  extension `used >= 1`, enough blocks for the size, comment owner, mutual hard link pointers, links resolving
  to an object of the matching type, no duplicate names.
- Set of referenced blocks plus bitmap-covered used bits must match exactly; no block referenced twice.
- Informational only: ref count, parent field of extension blocks, spare blocks after the file end.

## 9. Protection bits tested by the driver

Bit 0 delete forbidden, bit 2 write forbidden, bit 4 archive (cleared on modification). Opening an existing
file in new-file mode fails with 0xDE if bit 0 is set (`0x0100e748`).

## 10. Unknown or not verified

- Observed in QEMU, not confirmed on hardware: after a remount, appending to a file whose last block is partly
  used (`type x >>file`) zeroes the old bytes of that block. It happens to files created by the driver itself on a
  volume formatted by the driver, so it is not a property of the image. Appending in the same session that created
  the file keeps the data.
- Block type 0x10: accepted by validators, never seen created.
- Object `+0x140`; root `+0x1BC`, `+0x1CC` (written 0), `+0x1C2` (constant 1); bitmap `+0x24` (0); the second
  column (0x20 / 0x40) of the size table.
- Variants 1..3 of block 0 and how their volumes differ.
- Which DOS operation reaches `0x01018b94` (updates the root block and root directory dates).
- Who writes the fill pattern seen on some fully formatted volumes (not this driver).
- Block sizes 4096 and above and sector sizes other than 512: from code only, no sample.
- Any use of `de_PreAlloc` beyond the block 0 comparison was not traced.
- `NFS_SETTINGS` bits other than 0x10 (trim on close), 0x40 (journal) and 0x4000 (ancestor dates).
- Behaviour with duplicate names, and ordering when valid and invalid UTF-8 names are mixed.
- The checking tool shipped with the OS was not analysed; it may require more than the driver does.
