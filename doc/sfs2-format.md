# SFS\2 on-disk format (SmartFilesystem 1.293, AmigaOS 4)

Specification for reading, writing, formatting and checking `SFS\2` volumes so
that the AmigaOS 4 handler accepts them. It is derived from the handler binary
`SmartFilesystem` 1.293 (PPC32 big-endian). Rules cite the function they come
from as `[xxxxxxxx]` (virtual address of the function in that binary). What
could not be traced is listed in [Unknowns](#18-unknowns-and-caveats), not
guessed.

The same binary also implements `SFS\0`; where the two differ, both are given.

Conventions:

- All integers are big-endian.
- Block numbers are relative to the partition start; `bs` = block size.
- Divisions are integer (floor) divisions.
- "Object node" / "node" = the 32-bit object number; node 1 is the root
  directory, node 2 is `.recycled`.

## 1. Differences between SFS\0 and SFS\2 at a glance

| Item | SFS\0 | SFS\2 |
|---|---|---|
| Root block id | `SFS\0` | `SFS\2` |
| Root block `version` (u16 @0x0C) | 3 | 4 |
| Checksum: sum of all longwords of a block | `0xFFFFFFFF` | `0xFFFFFFFE` |
| Object record fixed part | 25 bytes | 27 bytes |
| File size field | u32 @0x10 | u48: u16 high @0x10, u32 low @0x12 |
| Date / bits / name offsets in a record | 0x14 / 0x18 / 0x19 | 0x16 / 0x1A / 0x1B |
| Extent leaf node | 14 bytes, `blocks` u16 | 16 bytes, `blocks` u32 |
| Max blocks in one extent | `0xFFFF` | `0x7FFFFFFF` |
| Object-node index shift | `log2(bs) - 5` | `1` for every block size |
| Max file size | write rejected above `0xFFFFFFFD` (error 219) | no check; 48-bit field |

Unchanged: block ids and headers of `ADMC`, `BTMP`, `OBJC`, `HTAB`, `SLNK`,
`NDC `, `BNDC`, `TROK`, `TRFA`, `TRST`; hash function; root info; name and
comment limits.

**The variant is chosen from the partition DosType at mount time, not from the
disk** [init code 0x01001A24..0x01001B40]: if `de_TableSize > 15` and
`de_DosType == 0x53465302` the handler runs in SFS\2 mode, otherwise in SFS\0
mode. A partition whose DosType does not match its root block does not mount.

## 2. Geometry [010217dc, init code]

From the `DosEnvec` of the partition:

```
bs          = de_SizeBlock * 4 * de_SectorsPerBlock
spc         = de_Surfaces * de_BlocksPerTrack          (sectors per cylinder)
start       = de_LowCyl * spc                          (sectors)
end         = (de_HighCyl + 1) * spc                   (sectors, exclusive)
totalblocks = (end - start) / de_SectorsPerBlock
firstbyte   = sectorsize * start                       (u64, device-absolute)
lastbyte    = sectorsize * end                         (u64, NOT firstbyte + totalblocks*bs)
R           = de_Reserved  (envec longword at +24), or 1 if 0
P           = de_PreAlloc  (envec longword at +28), or 1 if 0
```

A trailing partial block is not part of the volume but is counted in
`lastbyte`. If `start == 0` the handler asks the device for its geometry and
uses the device sector count as `end` (see Unknowns).

Derived values:

```
bits_per_bitmap_block = (bs - 12) * 8
nb (bitmap blocks)    = ceil(totalblocks / bits_per_bitmap_block)
```

Capacities per block size:

| bs | NDC leaf `(bs-20)/10` | NDC index `(bs-20)/4` | HTAB `(bs-16)/4` | ADMC `(bs-24)/8` | BNDC leaf `(bs-16)/16` | BNDC index `(bs-16)/8` |
|---|---|---|---|---|---|---|
| 512 | 49 | 123 | 124 | 61 | 31 | 62 |
| 1024 | 100 | 251 | 252 | 125 | 63 | 126 |
| 2048 | 202 | 507 | 508 | 253 | 127 | 254 |
| 4096 | 407 | 1019 | 1020 | 509 | 255 | 510 |
| 8192 | 817 | 2043 | 2044 | 1021 | 511 | 1022 |
| 16384 | 1636 | 4091 | 4092 | 2045 | 1023 | 2046 |
| 32768 | 3274 | 8187 | 8188 | 4093 | 2047 | 4094 |

## 3. Block header and checksum

Every metadata block (not file data):

| Off | Size | Field |
|---|---|---|
| 0x00 | 4 | id |
| 0x04 | 4 | checksum |
| 0x08 | 4 | ownblock = this block's number |

Checksum [0100d978, 0100d9d0, 0100da38]: with `K = 1` (SFS\0) or `K = 2`
(SFS\2),

```
(K + sum of all bs/4 longwords of the block) mod 2^32 == 0
```

To set it: zero the field, then `checksum = -(K + sum)`. (The incremental
update helper is [0101e1a8]; it is only an optimisation.)

Every metadata read verifies id, checksum and `ownblock` [010117bc].

## 4. Root blocks (block 0 and block totalblocks-1)

| Off | Size | Field |
|---|---|---|
| 0x00 | 4 | id = DosType (`SFS\2`) |
| 0x04 | 4 | checksum |
| 0x08 | 4 | ownblock: 0, or totalblocks-1 for the second copy |
| 0x0C | 2 | version = 4 (SFS\0: 3) |
| 0x0E | 2 | sequencenumber (format writes 0) |
| 0x10 | 4 | datecreated |
| 0x14 | 1 | bits: 0x80 case sensitive, 0x40 recycled enabled |
| 0x15 | 11 | zero |
| 0x20 | 8 | firstbyte |
| 0x28 | 8 | lastbyte |
| 0x30 | 4 | totalblocks |
| 0x34 | 4 | blocksize |
| 0x38 | 40 | zero |
| 0x60 | 4 | bitmapbase |
| 0x64 | 4 | adminspacecontainer (first ADMC) |
| 0x68 | 4 | rootobjectcontainer |
| 0x6C | 4 | extentbnoderoot |
| 0x70 | 4 | objectnoderoot |
| 0x74 | .. | zero |

Both copies are identical except `ownblock` and checksum.

## 5. What the handler validates at mount [0101207c]

1. Block 0 **and** block `totalblocks-1` (computed from geometry) are read.
   Both need a valid checksum and `id == DosType`; block 0 needs `ownblock 0`;
   the last block needs `ownblock == its own totalblocks - 1`. Any failure:
   the volume is NDOS. There is no fallback from one copy to the other, and the
   sequence numbers are not compared.
2. From block 0: `blocksize`, `firstbyte`, `lastbyte`, `totalblocks` must equal
   the values computed from the geometry (section 2).
3. `version` must be 4 (3 for SFS\0), else an "unsupported format" requester.
4. The five tree pointers and the two flag bits are loaded.
5. Block `rootobjectcontainer + 2` must have a valid checksum and ownblock,
   else the mount fails [0101fdf4]. `TRFA` or `TRST` there means an unfinished
   transaction, which is replayed (section 15). Any other id: nothing to do.
6. The root object container is read as `OBJC`; the volume name, root date and
   root info come from it. `rootinfo.datecreated` identifies the volume.
7. At random (when `ds_Tick % 25 == 0`) the free blocks are recounted over all
   bits of all `BTMP` blocks and written to `rootinfo.freeblocks`. Therefore
   bits beyond `totalblocks` **must be 0**.

## 6. Object containers (`OBJC`)

| Off | Size | Field |
|---|---|---|
| 0x0C | 4 | parent: object node of the directory (0 in the root container) |
| 0x10 | 4 | next container (0 = end) |
| 0x14 | 4 | previous container (0 = head) |
| 0x18 | .. | object records, packed back to back |

### 6.1 Object record (SFS\2)

| Off | Size | Field |
|---|---|---|
| 0x00 | 2 | owner uid |
| 0x02 | 2 | owner gid |
| 0x04 | 4 | objectnode |
| 0x08 | 4 | protection = AmigaDOS protection `^ 0x0000000F` |
| 0x0C | 4 | data: file = first extent key (0 if empty); directory = HTAB block; soft link = SLNK block |
| 0x10 | 2 | file: size bits 32..47. Directory: high half of firstdirblock |
| 0x12 | 4 | file: size bits 0..31. Directory: see below |
| 0x16 | 4 | datemodified |
| 0x1A | 1 | bits |
| 0x1B | .. | name, NUL, comment, NUL |

For a **directory** the longword at **0x10** is `firstdirblock` (head of its
container chain, 0 if empty) and the two bytes 0x14..0x15 are zero.

SFS\0 record: same up to 0x0F, then size / firstdirblock u32 @0x10, date @0x14,
bits @0x18, name @0x19.

Record length = `27 + len(name) + 1 + len(comment) + 1`, rounded up to even
(SFS\0: 25 instead of 27) [01019fe4]. The pad byte is zero.
[01011cdc, 0101b108]

Bits: `0x80` directory, `0x40` link, `0x20` hard link (no code path creating it
was found), `0x08` ring list, `0x04` quick directory, `0x02` undeletable,
`0x01` hidden. A plain file has 0, a directory 0x80, a soft link 0x40.

Dates are seconds since 1978-01-01: `days*86400 + minutes*60 + ticks/50`
[0101e0c0, 0101e100].

### 6.2 End of the record list [0101a0ec, 0101a3e4]

The list ends at offset `o` when `o >= bs - 28 - 2` (SFS\0: `bs - 26 - 2`)
**or the first name byte of the record at `o` is 0**. The object node field is
not the terminator. All free space in a container must be zero (new records
rely on it).

### 6.3 Names and comments

- Path components are truncated to the maximum name length, default **107**
  (configurable 30..107) [0101de94, init code].
- Comment: at most **79** bytes, longer is error 220 [0101c2f4].
- Volume name (format / relabel): up to 255 bytes [0101dfb8]; must be non-empty,
  without `:` or `/`, without bytes below 0x20 or in 0x7F..0x9F [0101df20].
  Relabel writes the name followed by two NULs (name terminator, empty comment).

## 7. Root object container and root info

The root container (block `rootobjectcontainer`) holds exactly one record, the
root directory: node 1, bits 0x80, name = volume name (at block offset 0x33;
SFS\0 0x31), its date at 0x2E (SFS\0 0x2C), `data` = root HTAB.

The last 36 bytes of this block are the root info:

| Off | Field |
|---|---|
| bs-0x24 | deletedblocks (blocks held by files in `.recycled`) |
| bs-0x20 | deletedfiles (objects in `.recycled`) |
| bs-0x1C | freeblocks |
| bs-0x18 | datecreated |
| bs-0x14 | lastallocatedblock |
| bs-0x10 | lastallocatedadminspace |
| bs-0x0C | lastallocatedextentnode |
| bs-0x08 | lastallocatedobjectnode |
| bs-0x04 | rovingpointer |

The handler maintains the first three [0101a6f0, 01014214]; it never writes the
last five (they stay 0).

## 8. Directories and hashing

### 8.1 Hash [0101ddc4]

```
h = length of the name (up to NUL or '/')
for each byte c: h = (h * 13 + up(c)) & 0xFFFF
```

`up` is the identity on case-sensitive volumes. Otherwise (table at
0x01023CF4): `a..z -> A..Z`, `0xE0..0xFE` except `0xF7` -> `c - 0x20`, all other
bytes unchanged. Name comparison [0101a24c] uses the same table.

### 8.2 Hash table (`HTAB`)

| Off | Field |
|---|---|
| 0x0C | parent: object node of the directory |
| 0x10 | `(bs-16)/4` longwords: object node of the chain head (0 = empty) |

Slot = `h % ((bs-16)/4)`. Chain link = `next` field of the object node
(section 9); the node also stores `hash16 = h`. New entries are inserted at the
chain head. Unlinking [0101a8c4] does not clear the removed node's `next`.

Every directory gets an `HTAB` when created. The exception is `.recycled`
(`data == 0`): lookups there scan the containers linearly [0101a48c], and
objects moved into it keep **stale** `next` and `hash16` values. A checker must
not validate those two fields for children of node 2.

### 8.3 Soft link block (`SLNK`)

`parent` = object node of the link @0x0C, `next` = 0 @0x10, `previous` = 0
@0x14, target path NUL-terminated from 0x18. [0101b108]

## 9. Object node tree (`NDC `)

Block: `nodenumber` @0x0C (first node covered), `nodes` @0x10, entries @0x14.

**Leaf** (`nodes == 1`): `(bs-20)/10` entries of 10 bytes:

| Off | Field |
|---|---|
| 0 | data: block of the `OBJC` holding the object (0 = free node, 0xFFFFFFFF = reserved) |
| 4 | next: next node in the same hash chain |
| 8 | hash16 |

Node number of entry `i` = `nodenumber + i`.

**Index** (`nodes > 1`): `(bs-20)/4` longwords, each
`(child_block << shift) | full`, 0 = absent. `full` is bit 0. `nodes` = number
of node numbers covered by one slot. Child index for node `n`:
`(n - nodenumber) / nodes` [01019360].

`shift` = **1 in SFS\2** for every block size (SFS\0: `log2(bs) - 5`). A block
number must satisfy `block >> (32 - shift) == 0`.

The root of the tree is the fixed block `objectnoderoot`.

### 9.1 Allocate a node [010198b4]

1. In an index block take the first non-zero slot whose full bit is clear and
   descend.
2. If there is none, take the first zero slot and create a child: its
   `nodenumber = parent.nodenumber + slot * parent.nodes`;
   `nodes = 1` if `parent.nodes == leafcap`, else `parent.nodes / indexcap`;
   slot value = `block << shift`.
3. If there is no zero slot either, add a level (9.2) and restart.
4. In a leaf take the first entry with `data == 0`. If no free entry remains
   after it, set the full bit of this leaf in the parent [01019618], and
   recursively upwards while all `indexcap` slots of a block are non-zero and
   full [010192fc].

### 9.2 Add a level [010196e4]

Copy the root (nodenumber, nodes, all `bs-20` entry bytes) to a new admin
block. In the root: `nodes = leafcap` if it was 1, else `nodes * indexcap`;
entry 0 = `(newblock << shift) | 1`; all other entries 0.

### 9.3 Free a node [01019e48]

Only `data` is set to 0. If the leaf now has exactly one free entry, clear the
full bits upwards [0101954c]. If all entries of the leaf are free, free the
leaf block and zero its slot in the parent, recursively [01019ce4]. Levels are
never removed.

## 10. Extent tree (`BNDC`)

One B-tree for the whole volume, root at the fixed block `extentbnoderoot`.
The key of an extent is its first data block.

| Off | Size | Field |
|---|---|---|
| 0x0C | 2 | nodecount |
| 0x0E | 1 | isleaf |
| 0x0F | 1 | nodesize: 16 leaf (SFS\0: 14), 8 index |
| 0x10 | .. | nodes, sorted by key; capacity `(bs-16)/nodesize` |

Leaf node (SFS\2):

| Off | Size | Field |
|---|---|---|
| 0 | 4 | key = first block of the extent |
| 4 | 4 | next: key of the next extent of the file, 0 = last |
| 8 | 4 | previous: key of the previous extent; **for the first extent `0x80000000 | objectnode`** [01010310, 0100ea10] |
| 12 | 4 | blocks (SFS\0: u16) |

Index node: key u32, child block u32 (plain block number, no shift).

Search: in each block take the last node with `key <= wanted`, else the first
[010151c4, 010152f0]. Separator keys are therefore allowed to be lower than the
first key of the child and are not updated on ordinary deletes.

Max `blocks` per extent: `0x7FFFFFFF` (SFS\0 `0xFFFF`). On append the handler
extends the last extent when the new blocks are contiguous and the sum fits,
else adds a new extent [01010310, 0100eb84, 0100eda4].

Invariant for every file: `sum(blocks over the chain) == ceil(size / bs)`.

### 10.1 Insert and split [010161c0, 01015e80]

Splitting the root: copy the root into a new admin block; the root becomes an
index block (`isleaf 0`, `nodesize 8`) with one entry `(key 0, newblock)`; then
split that child as a normal node.

Normal split: the lower `max/2` nodes stay, the upper `max - max/2` move to a
new block; `(first key of the new block, block)` is inserted into the parent,
which is split first if full.

Hence a non-root block holds at least `max/2` (floor) nodes: 15 of 31 at 512
bytes.

### 10.2 Delete [0101565c, 01015df8]

After removing a node, if `nodecount < (max+1)/2`:

- root: if it is an index block with exactly 1 child, copy the child into the
  root block and free the child;
- other: take the next sibling, else the previous one (parent found by
  [01015528]). If both together hold more than `max` nodes, redistribute so
  that this block gets `total/2` and update the separator in the parent;
  otherwise merge into the left block, free the right one and delete its entry
  from the parent (recursively).

## 11. File size [010108ec, 01011060]

- SFS\2 stores the size as 48 bits (hi u16 @record+0x10, lo u32 @+0x12). The
  write path has no size limit. SFS\0 refuses a write if the result would
  exceed `0xFFFFFFFD` (error 219) [01004644, ACTION_WRITE]. `ExAll` reports
  `0xFFFFFFFE` for files of 4 GiB or more.
- On first write `data` is set to the first extent key if it was 0.
- Shrinking: same block count changes only the size; otherwise the tail is
  freed. If the cut falls on the start of an extent, that extent is freed and
  the previous `next` (or the object's `data`) becomes 0 [0100e90c].

## 12. Space management

### 12.1 Bitmap (`BTMP`)

`nb` consecutive blocks from `bitmapbase`. Bitmap data from offset 0x0C,
`(bs-12)/4` longwords, MSB first: bit of block `n` is bit `n` of the
concatenated stream. **1 = free**, 0 = used. Used are: reserved start/end,
bitmap blocks, all admin areas (all 32 blocks), all file extents.
`rootinfo.freeblocks` = number of 1 bits. Marking updates the count
[01014638 used, 01014290 free].

Data allocation requires `free >= blocks pending in the transaction + n + 8`
[01014ca4]. The placement strategy [01015008] is not a format rule.

### 12.2 Admin space (`ADMC`)

All metadata except the bitmap and the root blocks lives in admin areas of 32
contiguous blocks.

| Off | Size | Field |
|---|---|---|
| 0x0C | 4 | **next** ADMC |
| 0x10 | 4 | **previous** ADMC |
| 0x14 | 1 | 32 |
| 0x15 | 3 | zero |
| 0x18 | .. | `(bs-24)/8` entries `(space u32, bits u32)` |

In `bits`, MSB = block `space + 0`, 1 = used.

Allocate [010134a4]: first clear bit of any entry with `space != 0` (the block
buffer starts zeroed). If none, take 32 contiguous free blocks from the bitmap
(first fit from block 0 [010150d4, 010148a4]) and record them in the first entry
with `space == 0` (bits 0). If no entry is free, create a new ADMC in the first
block of the new area: `last.next = new`, `new.previous = last`, byte 0x14 = 32,
entry 0 = `(new, 0x80000000)`.

Free [0101337c]: only the bit is cleared. Areas are never returned to the
bitmap.

## 13. Update rules for a writer

### 13.1 Create an object [0101b108]

1. Refuse creation inside `.recycled` and duplicate names.
2. "Touch" the parent directory [0101ab34]: `date = now`, stored protection
   `&= ~0x10` (clears the archived bit).
3. Find room: walk the parent's containers from `firstdirblock`; a container
   fits if `len(name) + len(comment) + 28 + 2 <= bs - end` (SFS\0: 26). Quick
   directory: only the head is tried; ring list: the chain is a ring.
4. If none fits, allocate an admin block and **prepend** it: `parent` = dir
   node, `next` = old head, `previous` = 0, old head `.previous` = new,
   directory `firstdirblock` = new.
5. Append the record. Defaults: uid/gid 0, protection 0x0F, size 0, date now.
6. Object node: `data` = container block, `hash16`, insert into the parent's
   hash chain.
7. Directory (bits 0x80): allocate an `HTAB`, record `data` = it,
   `firstdirblock` = 0. Soft link (bits 0x40): allocate an `SLNK`.

Closing a modified file touches the file itself (date, archived bit).
Opening an existing file with `MODE_NEWFILE` deletes it (so it goes to
`.recycled`) and creates a new object.

### 13.2 Remove a record from its container [0101ac3c]

- If the container's parent is node 2: `deletedfiles -= 1`,
  `deletedblocks -= ceil(size/bs)`.
- If it was the **only** record: unlink the container (`next.previous =
  previous`; if `previous == 0` the directory's `firstdirblock = next` (0 for a
  ring), else `previous.next = next`) and free the admin block. This includes
  the head container. An empty container must not remain.
- Otherwise move the following records down and zero the vacated tail.
- Touch the parent.

### 13.3 Delete [0101c8cc]

- Stored protection bit 0 must be set (else 222); `UNDELETABLE` gives 202; a
  directory with `firstdirblock != 0` gives 216.
- A plain file with `size != 0`, recycled enabled and parent != `.recycled` is
  **moved** into `.recycled` (a clashing name gets a `$XXX` suffix), then
  `deletedfiles += 1`, `deletedblocks += ceil(size/bs)`.
- Otherwise: unhash, remove the record, free the object node [0101b020]; then
  free the extents (file) or the admin block `data` (directory HTAB, SLNK).
- The oldest recycled files (last container) are purged when the disk is full
  or more than 350 files are in `.recycled` [0101cdc8].

A writer may delete permanently instead of recycling; counters must stay
consistent.

### 13.4 Rename / move, comment, attributes

Rename [0101bc8c] removes and re-creates the record keeping node, protection,
date, uid/gid, comment, bits and data/size (or HTAB/firstdirblock), re-hashes
into the new parent and touches it; a directory cannot move into its own
subtree. SetComment resizes the record in place or removes and re-creates it
[0101c2f4]. The root object is excluded from protection/date/owner changes.

## 14. FORMAT [01004644, ACTION_FORMAT and private packet 0xF00067]

Preconditions: volume inhibited, not write protected,
`totalblocks << shift <= 2^32` (SFS\2: `totalblocks <= 2^31`), else "disk full".

Options (tags): `0x80000001` name, `..02` disable recycled, `..03` case
sensitive, `..04` show recycled, `..05` recycled name (validated, but the
literal `.recycled` is written). Plain `ACTION_FORMAT`: recycled enabled,
case insensitive, `.recycled` hidden.

One timestamp `T` is used everywhere. Every written block is zero except as
listed; header and checksum per section 3.

| Block | Content |
|---|---|
| `R+0` | `ADMC`: next = previous = 0, byte 0x14 = 32, entry 0 = `(R, 0xFE000000)`; without recycled `0xFC000000` |
| `R+1` | root `OBJC`: parent 0; record at 0x18: node 1, protection 0x0F, data = `R+2`, firstdirblock = `R+6` (0 without recycled), date T, bits 0x80, name = volume name. Root info: deletedblocks 0, deletedfiles 0, freeblocks = `totalblocks - 32 - R - P - nb`, datecreated T, rest 0 |
| `R+2` | `HTAB` parent 1; with recycled: slot `hash(".recycled") % ((bs-16)/4)` = 2 |
| `R+3` | `TROK` (header only) |
| `R+4` | `BNDC`: nodecount 0, isleaf 1, nodesize 16 (SFS\0: 14) |
| `R+5` | `NDC `: nodenumber 1, nodes 1. Entry node 1: data = `R+1`. Entry node 2: data = `R+6`, hash16 = hash(".recycled") (without recycled: data = 0xFFFFFFFF, hash 0). Entries nodes 3..6: data = 0xFFFFFFFF |
| `R+6` | only with recycled: `OBJC` parent 1 with one record: node 2, protection 0x0C, data 0, firstdirblock 0, date T, bits 0x87 (0x86 if "show"), name `.recycled`, empty comment |
| `R+32 ..` | `nb` x `BTMP`: blocks `0 .. R+32+nb-1` used, then free up to `totalblocks-P`, all later bits 0 |
| `0` | root block (section 4): sequencenumber 0, datecreated T |
| `totalblocks-1` | second root block |

`bitmapbase = R+32`, `adminspacecontainer = R`, `rootobjectcontainer = R+1`,
`extentbnoderoot = R+4`, `objectnoderoot = R+5`.

## 15. Transactions

State is held in block `rootobjectcontainer + 2`: `TROK` = clean, `TRFA` or
`TRST` = committed but possibly not yet written in place.

Commit [0101f400]: flush data; write the `TRST` chain into **free** blocks (they
are not allocated in the bitmap); if it is a single block and
`SectorsPerBlock == 1` it is written directly to `rootobjc+2`, else a `TRFA`
(first `TRST` block @0x0C) is written there; then the modified blocks are
written in place [0101f310]; then `TROK` [0101f230].

`TRST`: header, `next` @0x0C, byte stream from 0x10 (`bs-16` bytes per block,
records may span blocks). Records, in ascending block-number order (they are
kept in a tree keyed by block):

| Size | Field |
|---|---|
| 2 | len |
| 4 | block |
| 1 | flags: 1 = new block (do not read the old content), 2 = freed block (len 0, record from [0101ec94]) |
| len | difference data |

Record size = `(len | 1) + 7`.

Difference data [0101d864]: opcode byte `b`, `n = (b & 0x3F) + 1` longwords,
`b >> 6`: 0 = fill with 0, 1 = skip (keep), 2 = fill with 0xFFFFFFFF,
3 = `n` literal longwords follow. With flag 1 the data is applied to a fresh
buffer, otherwise to the block's current disk content
[0101ee88, 01016eb0, 0101ef8c].

**Driver quirk:** replay [0101fbf8] stops at the first record with `len == 0`.
Freed records have `len == 0` and are written into the stream, and such records
followed by ordinary ones are present in leftover `TRST` chains of a real
volume. So the handler's own replay can apply only a prefix. A tool replaying a
pending transaction should skip `(len 0, flags 2, block != 0)` records and end
at `len 0, flags 0`; this matches the intent but deliberately differs from the
handler in that case.

Rules for a third-party writer:

- Before any write, check `rootobjc+2`. If it is `TRFA`/`TRST`, replay it (or
  refuse to write). Writing around a pending transaction will be undone or
  corrupted at the next mount.
- Leave a valid `TROK` there.

## 16. Checker invariants

1. Both root blocks valid and consistent with the geometry.
2. `rootobjc+2` is `TROK` (else report a pending transaction).
3. Every metadata block: id, checksum, ownblock; referenced exactly once;
   marked in admin space; no admin bit without an owner (none was seen on any
   sample).
4. Bitmap = exactly the usage of section 12.1; `freeblocks` = number of 1 bits;
   bits beyond `totalblocks` are 0.
5. Directory tree: container `parent`/`previous` links, no empty containers,
   zero free space, unique names, node `data` points back to the container,
   hash chains contain exactly the children (not for `.recycled`).
6. Node tree: `nodenumber`/`nodes` consistent, full bit set exactly when the
   child is completely full, no allocated node without an object (reserved
   `0xFFFFFFFF` excepted).
7. Extent tree: sorted, within separator bounds, non-root count in
   `[max/2, max]`, chain `previous` links including the `0x80000000|node` head,
   block sum equals `ceil(size/bs)`, no orphan or overlapping extents.
8. `deletedfiles` / `deletedblocks` match the content of `.recycled`.

## 17. How this was verified

An independent checker implementing section 16 reports no errors on 14 volumes
written by the real handler: freshly formatted volumes (512 and 4096), the same
after a workload (1100-file directory with deletions, rename/move, soft link,
comments, protection bits, recycled files), two volumes of a real X5000 recovery
disk (without `.recycled`, extents up to 124413 blocks, 3-level extent tree,
several ADMC blocks, 3-level object node tree), and eight test partitions with block sizes 512..32768 and
one of 5 GiB.

Section 14 plus the create rules of 13.1 were used to **regenerate every
metadata block** of the two fresh volumes and the eight test partitions (which
contain the files created right after format). Result: byte-identical, with
dates, protection values and data block placement taken from the image.

The `TRST` record and difference encoding was checked against leftover chains in
free space: complete chains decode cleanly, every record expands to exactly
`bs` bytes, and "new block" records reproduce valid metadata blocks.

Not exercised by any sample: files of 4 GiB or more, a pending transaction,
case-sensitive volumes, `R`/`P` other than 2/1, SFS\0 volumes, hard links.

## 18. Unknowns and caveats

- No sample with a file of 4 GiB or more: the 48-bit size is from the code only.
- No sample with a pending transaction: replay is from the code and from
  leftover (already committed) chains.
- Whether any sector-count or block-count limit below `2^31` applies elsewhere
  in the handler or in `dos.library` was not established.
- The packet-device / 2048-byte-sector (CD) mount path and the
  `LowCyl == 0` device-geometry path were not analysed beyond section 2.
- Ring list, quick directory (other than on `.recycled`) and hard link bits:
  only the places mentioned here were seen; no code creating hard links was
  found.
- The defragmenter [0100f9ac] and the placement strategies were not analysed.
- SFS\0 statements come from the shared binary only; no SFS\0 volume was
  tested.
- Whether dates are local time or UTC is a convention of the OS clock, not of
  the filesystem code.
