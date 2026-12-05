# JexFS v3 on-disk format

JexFS v3 is the format break behind the v2 ceiling: 32-bit block numbers
and 4 KB blocks (16 TiB) instead of 16-bit block numbers and 1 KB blocks
(64 MB), 64-bit file sizes instead of 32-bit, extents instead of direct +
indirect block pointers, and crc32c integrity over metadata.

Phase 1 implements the format, a host builder (`mkjexfs3`), a host
verifier (`jexfsck3`), and a read-only kernel mount.  Phase 2a adds the
metadata journal: its on-disk format, a shared replay path used by the
kernel and the host verifier, and deterministic crash simulation.  Phase
2b adds the writable kernel path: block allocation, ordered data writes
and a journaled metadata transaction that replaces an existing file.
Phase 2c adds file creation and unlinking, including inode allocation and
the free-entry form of a directory entry.  Phase 2h adds hard links, and
phase 2i adds symbolic links, storing the target as ordinary inode data so
the extent, checksum and allocation rules apply unchanged.  Images may
still carry no journal, in which case they remain read-only.

## Block layout

Block numbers are `uint32_t`, block size is 4096 bytes, and every multi-byte
field is little-endian.

| Block(s) | Contents |
|---|---|
| 0 | Primary superblock |
| 1 .. `inode_bitmap_blocks` | Inode bitmap, 1 bit per inode |
| .. `block_bitmap_blocks` | Block bitmap, 1 bit per block |
| .. `inode_table_blocks` | Inode table, 256-byte records |
| .. `journal_blocks` | Journal, when the image has one |
| `first_data_block` .. `backup_block - 1` | File data and extent leaf blocks |
| `backup_block` (last block) | Backup superblock, byte-identical to block 0 |

The journal sits between the inode table and the first data block, so
`first_data_block = inode_table_start + inode_table_blocks + journal_blocks`.
Reserving it at build time keeps the journal out of the allocator's way
and means a torn transaction can only damage blocks the journal owns.

Inode numbers 0 and 1 are reserved and are never allocated; the root is
inode 2.  Their bitmap bits stay clear, so a scanner never expects inode
records that were never written.

## Superblock (256 bytes)

| Offset | Field | Notes |
|---:|---|---|
| 0 | `magic` | `0x3353464A` ("JFS3" little-endian) |
| 4 | `version` | 3 |
| 8 | `block_size` | 4096 |
| 12 | `total_blocks` | Device size in blocks |
| 16 | `total_bytes` | `total_blocks * block_size` |
| 24 | `uuid[16]` | Name-based, derived from the packed tree |
| 40 | `generation` | Bumped when the superblock itself changes |
| 44 | `feature_compat` | Read/write-compatible features (`DIRHASH` = 0x1) |
| 48 | `feature_ro_compat` | Read-only-compatible features (0 today) |
| 52 | `feature_incompat` | Unknown bit means "do not mount" |
| 56 | `inode_count` | Inode records in the table |
| 60 | `inode_size` | 256 |
| 64 | `inode_bitmap_start` | 1 |
| 68 | `inode_bitmap_blocks` | `ceil(inode_count / 32768)` |
| 72 | `block_bitmap_start` | Follows the inode bitmap |
| 76 | `block_bitmap_blocks` | `ceil(total_blocks / 32768)` |
| 80 | `inode_table_start` | Follows the block bitmap |
| 84 | `inode_table_blocks` | `ceil(inode_count * 256 / 4096)` |
| 88 | `first_data_block` | First block after the inode table and journal |
| 92 | `journal_start` | First journal block, 0 when there is no journal |
| 96 | `journal_blocks` | Journal length in blocks, 0 when there is no journal |
| 100 | `root_inode` | 2 |
| 104 | `checksum_type` | 1 = crc32c |
| 108 | `checksum` | crc32c over the full 4 KB block, this field zeroed |
| 112 | `backup_block` | `total_blocks - 1` |
| 116 | `backup_generation` | Generation of the backup copy |
| 120 | `label[32]` | Human-readable label |

Required incompat bits are `EXTENTS` (0x1) and `CRC32C` (0x2).
`JOURNAL` (0x4) is set exactly when `journal_blocks != 0`; a set bit
without a region, or a region without the bit, is an invalid superblock.
`DIRHASH` (0x1) is a compat bit: it marks directories that carry a hash
index, but readers may ignore it and scan the dirent chain instead.  A
mount also requires the metadata layout to match the block counts implied
by `inode_count`, `total_blocks` and `journal_blocks`, and the backup
superblock to match the primary byte-for-byte.

## Inode (256 bytes)

| Offset | Field | Notes |
|---:|---|---|
| 0 | `mode` | POSIX type nibble (`0x8000` file, `0x4000` dir, `0xA000` symlink) + permissions |
| 2 | `links` | Files: number of names.  Directories: 2 + subdirectories |
| 4 | `uid`, `gid` | 16 bits each |
| 8 | `flags` | Reserved, 0 |
| 12 | `generation` | Per-inode generation |
| 16 | `size` | File or directory size in bytes (64-bit) |
| 24 | `blocks` | Allocated 4 KB blocks, including every extent block |
| 32 | `data_crc` | crc32c over exactly `size` bytes of file/directory data |
| 36,40,44 | `atime`, `ctime`, `mtime` | Seconds |
| 48 | `extent_count` | Inline extents, or entries in the root extent block |
| 50 | `extent_depth` | 0 = inline, 1 = leaf, 2 = root + leaves |
| 52 | `extent_root` | Root/leaf extent block number, 0 when inline |
| 56 | `inline_extents[4]` | Four 16-byte extents |
| 120 | `checksum` | crc32c over the 256-byte inode, this field zeroed |
| 124 | `dir_hash_root` | Hash index block, 0 when none |
| 128 | `dir_hash_count` | Number of indexed entries |
| 130 | `dir_hash_flags` | Reserved, 0 |
| 132 | `reserved[124]` | Zero |

`dir_hash_root` and the fields after it only apply to directories; files
leave them zero.  `inode->blocks` counts the hash block in addition to the
data blocks and extent blocks.

## Extents

```
struct jexfs3_extent {
    uint32_t logical;    /* first file block */
    uint32_t physical;   /* first on-disk block */
    uint16_t length;     /* blocks covered (1..65535) */
    uint16_t flags;      /* must be 0 */
    uint32_t reserved;
};
```

An inode holds up to four inline extents (depth 0).  A file needing more
gets one leaf block of up to 255 data extents (depth 1).  Above 255 runs
the tree gains a root (depth 2): each root entry's `physical` field names
a leaf extent block, while `logical` and `length` describe that leaf's
logical data coverage.  A leaf's coverage is limited by the u16 `length`
field, so the builder caps leaves at `min(65535 / max_run, 255)` runs.
The kernel reader, writer and host verifier all reject a depth above 2.

The extent list must:
- start at logical block 0 and be contiguous with no holes or overlaps,
- cover exactly `ceil(size / 4096)` blocks,
- point at or above `first_data_block` and end below `backup_block`,
- account for `inode->blocks` as data blocks plus the number of extent
  blocks (one for depth 1, one root plus one per leaf for depth 2).

An extent block is:

```
magic (0x5845334A "J3EX"), depth (1 or 2), count, checksum at offset 8,
reserved, then 255 extent entries
```

Depth 2 uses two extent-block caches in the reader so a root and one leaf
can be held at once; the writer keeps one root buffer plus one leaf
buffer and rewrites the file contiguously back to depth 0.  The
`jexfs3_depth2` kernel test reads a 260-block file built with `--split=1`
across a block boundary, the leaf 0/1 boundary and EOF, then remounts.

## Directories

```
struct jexfs3_dirent {
    uint32_t inode;
    uint16_t rec_len;    /* distance to the next entry */
    uint8_t  name_len;
    uint8_t  file_type;  /* 1 = file, 2 = directory, 3 = symlink */
    char     name[];
};
```

Entries form a `rec_len` chain through each directory block.  The last
entry in a block is stretched to the block boundary, and directory size
is normally a whole number of blocks.  Every directory starts with `.`
(pointing at itself) and `..` (pointing at its parent; the root points at
itself).  Names are 1..255 bytes and are not NUL-terminated on disk.

A dirent with `inode == 0` is free space.  It keeps its `rec_len`, so the
chain still covers its bytes, but `name_len` and `file_type` are zero and
readers skip it.  Unlinking turns an entry into this form instead of
shifting later entries or shrinking the directory, which keeps deletion
to one block image and one journal transaction.  Creating a file reuses a
free entry whole when it fits, or splits the unused tail of an existing
entry.

### Optional hash index

`mkjexfs3 --hash` builds a one-block FNV-1a hash index for each directory
that has more than two entries and at most 191.  The superblock sets the
compat feature bit `JEXFS3_FEATURE_COMPAT_DIRHASH` when any directory is
indexed; readers that do not understand the flag simply scan the dirent
chain.  An index is acceleration, never the authority: the kernel verifies
the name and inode in the target dirent before returning a hit, and falls
back to a linear scan if the index is unreadable.

```
struct jexfs3_dirhash_block {          /* 4096 bytes */
    uint32_t magic;                    /* "J3DH" */
    uint16_t bucket_count;             /* 256 */
    uint16_t entry_count;              /* 1..191 */
    uint32_t checksum;                 /* crc32c, this field zeroed */
    uint32_t reserved;
    uint32_t buckets[256];             /* entry index + 1, 0 = empty */
    struct {
        uint32_t hash;                 /* FNV-1a over the name bytes */
        uint32_t logical;              /* directory data block */
        uint16_t offset;               /* byte offset in that block */
        uint16_t next;                 /* chain index + 1, 0 = end */
        uint32_t inode;                /* expected dirent inode */
    } entries[191];
};
```

A lookup hashes the name, walks that bucket's chain, and reads one
directory data block for a candidate.  `jexfsck3` checks the checksum,
bucket chains, name/hash agreement, duplicates and block accounting;
the kernel checks the header and checksum on verify and again on lookup.
Any directory write drops the index: `update_dir_record()` clears
`dir_hash_root`, frees the block in the staged bitmap and decrements
`inode->blocks`.  This keeps the writer simple — it never has to maintain
a sorted or chained index — at the cost of one index rebuild (by the next
`mkjexfs3`) after a directory changes.

## Symbolic links

A symbolic link is a normal inode whose type is `JEXFS3_TYPE_LINK` (`0xA000`)
and whose data is the target path: `size` is the target length in bytes,
`data_crc` covers exactly those bytes, and the extents name the block or
blocks that hold the text.  There is no trailing NUL and the reserved area
of the inode is not used, so the ordinary read, extent, checksum and
allocation rules apply unchanged.  The dirent type is `3`.

A link's `links` count is the number of dirents that name it, exactly like
a regular file, so a second hard link to a symlink shares one target block
and the last unlink frees it.

Resolution follows a link wherever the path is traversed:

- `jexfs3_lookup()` follows every component, including the final one, so a
  path through a link reaches the referent.
- `jexfs3_readlink()` and `jexfs3_link()` follow intermediate links but not
  the final one: they act on the link itself.
- A relative target resolves against the directory that holds the link; an
  absolute target restarts at the root.
- The expanded path is capped at `JEXFS3_PATH_MAX` (4096) bytes, and a
  chain is capped at `JEXFS3_SYMLINK_MAX` (40) links, after which
  resolution fails with `-ELOOP`.
- A target is 1..4096 bytes (`JEXFS3_SYMLINK_MAX_BYTES`);
  `jexfs3_symlink()` rejects an empty one and the reader refuses to resolve
  one.

`mkjexfs3` reads a source symlink with `lstat()` and `readlink()` and packs
the target text instead of the referent.  `jexfsck3` recomputes the
target's crc, rejects a target over 4096 bytes and, given the source tree,
compares the stored text with `readlink()` on the host link.

## Checksums

All checksums are Castagnoli crc32c (`0x82F63B78` reflected polynomial):

- Superblock: crc32c over the full 4096-byte block with the `checksum`
  field (offset 108) read as zero.  The backup block carries the same
  checksum because it is an identical byte image.
- Inode: crc32c over the 256-byte record with `checksum` (offset 120)
  read as zero.
- Extent leaf: crc32c over the 4096-byte block with `checksum` (offset 8)
  read as zero.
- File and directory data: crc32c over exactly `size` bytes, stored in
  `data_crc`.  Unlike metadata it is not stored in-band, so a data block
  can be verified without trusting the block's contents.

`jexfs3_crc_zeroed()` hashes the zero image of a field without modifying
the buffer, so verifiers never write to media they are only checking.

## Journal

The journal is one metadata transaction slot, deliberately not an ext4
log.  There is no circular buffer, no checkpointing, no revoke records
and no multi-transaction state machine: a transaction either has a valid
commit block or it is ignored.

```
journal_start:      header     (immutable, written at format time)
journal_start + 1:  descriptor (magic "J3DS", count, target[count])
journal_start + 2:  data block 0
                    ...
                    data block count-1
                    commit     (magic "J3CM", count, crc32c)
```

The header records the journal magic (`0x4E4A334A`), version 1, block
size, length and a crc32c at offset 16.  It never changes after format,
so a torn transaction cannot lose the record of where the journal is.

The descriptor carries up to 64 target block numbers.  Its targets must
be inside the image, outside the journal itself, and unique; duplicates
or a count above `journal_blocks - 3` are rejected.  The commit block's
crc32c covers the descriptor block and every data block, so a commit
proves the whole transaction reached the disk.

Replay rules:

- validate the header, descriptor magic, target list and commit crc;
- a missing or invalid commit abandons the transaction without writing
  any target, so the old on-disk state survives;
- a valid commit applies each data block to its target, flushes, then
  clears the descriptor magic;
- applying the same transaction twice is harmless, because a data block
  is a whole block image rather than a delta.  A crash between the apply
  and the clear only repeats the same writes on the next mount.

File data is never journaled.  The writer follows ordered data: write the
new data blocks to their final homes and flush, then write the
transaction (descriptor, data, commit) and only then apply the metadata.
That is enough for this filesystem because a replayed inode must never
point at data that had not reached the disk.

A committed transaction on a read-only device is a mount failure
(`-EROFS`), not a silent mount with stale metadata.  A journal with no
committed transaction does not require write access at all.

## Writing files

Phase 2b replaces the contents of an existing regular file; phase 2c
creates and unlinks them; phase 2d writes a range or appends; phase 2e
creates and removes empty directories; phase 2f grows a directory whose
dirent tail is full; phase 2g renames and moves entries.  Truncating to
an exact size reads the kept prefix and feeds it to the replacement
path, so shrinking, extending with zeroes and truncating to zero all
inherit the same crash guarantee.

An offset write is a recomposition rather than an in-place edit: the
writer reads the old bytes, splices the new range, fills a gap past EOF
with zeroes, and hands the result to the replacement path.  That costs
one full read and one full rewrite, but it inherits the replacement's
crash proof exactly — a crash leaves the old file or the complete new
one, and no data block that the old inode still references is touched
before the commit.  In-place edits are not possible while
`data_crc` covers the whole file: data written before a metadata commit
would not match the old crc, so a crash would leave a verifiable
disagreement rather than an old-or-new state.  The in-place append fast
path arrives with the extent-tree work in phase 3.

The write path lives in `src/fs/jexfs3_write.c` and is shared by the
kernel and the host tools.  A replacement:

1. validates the old inode and its extent list;
2. allocates a fresh contiguous run from the block bitmap, never a block
   the old inode still references;
3. writes and zero-pads the new data blocks, then flushes them;
4. builds the new inode (one contiguous inline extent chain, split into
   65535-block pieces) and the modified block-bitmap block(s);
5. logs the changed bitmap block(s) and inode as one transaction, then
   applies and clears it.

New data goes to fresh blocks so a crash before the commit leaves the old
inode, old blocks and old data intact.  A crash after the commit replays
the bitmap and inode together, so the new file appears complete.  Blocks
allocated by a write that never commits stay marked free: their contents
are garbage, but no inode references them.  One consequence is that a
rewrite needs free space for the whole new file; the old blocks are not
available to the allocator until the transaction commits.  Delayed
allocation in phase 3 can lift that constraint.

The replacement is contiguous, so it needs no extent leaf.  A file that
would need more than four inline extents (more than 262140 blocks) is
rejected with `-EFBIG`; that limit is far above the test images.  A file
written this way can free an old leaf extent block, because the old
extent list is walked and every block it names returns to the bitmap in
the same transaction.

Creation and unlinking share the same staging rules:

- Creating a file picks the lowest free inode, writes a zero-length inode
  record, claims its inode-bitmap bit and adds a dirent to the parent,
  then recomputes the parent's data crc.  All of those blocks are one
  transaction, so a crash leaves the file absent or complete.
- Unlinking finds the dirent.  While another name still refers to the
  inode, only the dirent turns into a free entry and the link count falls,
  in one transaction; the data and extent blocks stay with the surviving
  names.  On the last name it returns the file's data and extent blocks to
  the block bitmap and clears the inode-bitmap bit as well.  The inode
  record is left on disk; a clear bitmap bit means it is not in use.
- Linking adds a dirent for an existing regular file or symlink without
  copying its data: the new entry and the incremented `links` field commit
  together, so a crash leaves one name or two, never a name whose count
  disagrees.  Directories are rejected with `-EISDIR`, a taken name with
  `-EEXIST`, and a count already at 65535 with `-EMLINK`.
- Creating a symbolic link writes the target text into a fresh data block,
  flushes it, then commits the inode, its inode-bitmap bit and the parent
  dirent together.  The target is not followed while the link is created or
  removed: unlinking uses the same counted rule as a file, keeping the
  target block while another name survives and freeing it with the last.
- If the parent has no free entry and no used entry with enough unused
  tail, `dir_grow` appends one data block.  Its first dirent covers the
  whole block and holds the new name; the block is written and flushed
  before any metadata is logged, so an uncommitted attempt leaves only
  an unreferenced free block.  The last inline extent is extended when
  the new block is physically contiguous with it, and a fifth
  non-contiguous run fails with `-ENOSPC` until the phase-3 extent tree
  lands.  Staged bitmap images are consulted during allocation so two
  allocations in one transaction cannot reuse the same block.

Creating a directory allocates one data block holding `.` and `..`, with
`..` stretched to the block end exactly as `mkjexfs3` writes it.  The
block is written and flushed before the inode that names it is logged,
then the inode bitmap, block bitmap, new inode, parent dirent and parent
inode commit together.  The parent's link count rises by one, because a
directory's links are 2 plus its subdirectory count.  Removing a
directory requires that count to be exactly 2 and that a scan of its data
find nothing but `.` and `..`; otherwise it fails with `-ENOTEMPTY`.  An
accepted removal drops the entry, lowers the parent's link count, returns
the child's data block to the bitmap and clears its inode bit in the same
transaction.

A rename moves only the dirent: the inode and its data blocks do not
change.  A rename in one directory rewrites the existing dirent when the
new name fits it, otherwise it grows the directory while removing the old
entry in the same transaction.  A move across directories adds the new
dirent, removes the old one, and, for a directory, rewrites its `..` entry
and adjusts both parents' link counts.  A target name that already exists
returns `-EEXIST`, and a directory cannot be moved into its own subtree.
Directory checksums are computed over staged block images as well as the
device, so two edits to one directory in a single transaction produce the
right `data_crc`.

Every one of these operations stages each metadata block it touches and
commits them together, so the inode bitmap, block bitmap, inode records
and directory cannot disagree after a crash.  The journal can hold 64
data blocks; an operation that would need more (a very wide block bitmap
or a parent directory in another inode-table block) fails with `-ENOSPC`.

## Host tools

```bash
./build/tools/mkjexfs3 <out.img> <blocks> [--split=N] [--journal=N] [--hash] <dir...>
./build/tools/jexfs2to3 <v2.img> <v3.img> [--tree DIR] [--journal=N] [--hash]
./build/tools/jexfsck3 <image.img> [--replay] [dir...]
./build/tools/j3crash <image.img> [--out DIR] [--depth2] [--hash]
```

`mkjexfs3` merges one or more source directories into the image root and
packs regular files, directories and symbolic links (the target text, not
the referent).  `--split=N` caps each extent at N
blocks, which is how the test image gets a file with five extents and a
leaf block; production images leave it unset so files are one extent when
possible.  `--journal=N` reserves N blocks (0, or at least 4) and writes
an empty journal header.  Above 255 runs the builder emits a depth-2 root
plus leaves.  It reserves 16 spare inodes past the packed tree, with their
bitmap bits clear, so a freshly built image can accept new files without
being rebuilt.  The format implementation is in `tools/jexfs3_image.c`;
both `mkjexfs3` and `jexfs2to3` call it so they emit identical metadata.

`jexfs2to3` converts an existing v2 image.  It walks every directory
reachable from the v2 root through the same direct/single/double-indirect
mapping the kernel uses, extracts the files into a host tree, then calls
the shared builder.  The output keeps the source byte capacity (a 64 MiB
v2 image at 1 KB/block becomes a 64 MiB v3 image at 4 KB/block), gets a
64-block journal by default, and can carry hash indexes with `--hash`.
`--tree DIR` keeps the extracted tree; without it a temporary tree is
removed after the build.  Handing that tree to `jexfsck3` verifies every
converted file byte-for-byte, so `make check-convert` builds the
test-flavor v2 image (the one build that stays v2 after the flip) and
checks the result in one step.  Mode bits, uid/gid and timestamps use
the builder defaults — the converter's contract is the tree and contents.

`jexfsck3` validates both superblocks, the layout, every used inode and
extent checksum, coverage and bounds, directory chains and link counts,
the inode and block bitmaps, and each file's data crc.  Given the same
source directories, it also compares every file and every symlink target
byte-for-byte and reports missing or extra entries.  A pending transaction
is reported, not applied, unless `--replay` is given; replay calls the same
code the kernel uses at mount.

`j3crash` runs twelve scenarios.  First it logs a two-block transaction
(a generation bump written to both superblock copies), then replays every
truncation point of it against a scratch copy.  Each prefix stands for a
crash boundary; every resulting image must hold either the old generation
or the new one, never a torn pair, and must keep a valid superblock
checksum.  One extra case commits the journal and then applies only the
first target, which is the other crash window; replay must finish the
transaction and clear the descriptor.

The second scenario crashes the real writer: it calls
`jexfs3_image_replace_file()` with a callback that fails after every
possible number of block writes, then replays the surviving journal as a
mount would.  The target file must be exactly old or exactly new.  It
does this for an inline-extent file and for a file that frees a leaf
extent block, so both the data blocks and the leaf are checked against
the block bitmap by `jexfsck3`.

The third scenario does the same for `jexfs3_image_create_file()` and
`jexfs3_image_unlink_file()`.  A crashed create must leave no dirent or
an empty file; a crashed unlink must keep the file with its old contents
or remove it completely.  The verifier then checks the inode and block
bitmaps and the directory chain of every resulting image.

The fourth scenario crashes `jexfs3_image_write_file()` while appending
to `hello.txt` and while overwriting the middle of `inline.bin`.  The
recomposition passes through the replacement path, so every budget must
leave the old file or the complete new one; the expected bytes are
recomposed by the checker from the image, not taken from the writer.

The fifth scenario crashes `jexfs3_image_create_dir()` and
`jexfs3_image_unlink_dir()`.  A crashed mkdir must leave the entry absent
or a complete directory with its one data block; a crashed rmdir must
keep it untouched or remove it.  Every image then goes through
`jexfsck3`, which checks the parent's link count as well as the bitmaps.

The sixth scenario creates a 255-character name in `growth/`, which the
test image builds with 15 such names so its one block has only 108 bytes
of tail.  The create must append a block; a crashed attempt must replay
to the one-block directory with no new entry or to the complete two-block
directory with the file.

The seventh scenario renames a file in place and moves a directory into
another parent.  At every write boundary the inode must be reachable by
exactly one of the two names, and a moved directory's `..` must name the
parent that the replayed transaction chose.

The eighth scenario, enabled by `--depth2`, rewrites a 260-block file
whose extents need a root and two leaves.  Replay must leave the old tree
or the complete small file, with every freed block back in the bitmap.

The ninth scenario, enabled by `--hash`, creates a file in a directory
with an on-disk hash index.  Replay must leave the old directory with its
index intact or the complete new one with the index dropped and its block
freed.  Both dedicated images are verified by `jexfsck3 --replay` at every
write boundary.

A tenth scenario truncates `hello.txt` through
`jexfs3_image_truncate_file()`.  Replay must leave the old file or the
complete shortened one.

An eleventh scenario links `hello.txt` to a second name, then builds the
two-name image and crashes an unlink that drops one of them.  Every budget
must replay to exactly one name with a count of one or two names with a
count of two, and the data must be byte-identical in both outcomes.

A twelfth scenario creates a symlink whose target is inode data, then
builds the one-link image and crashes the unlink.  Every budget must replay
to no link or the complete link with its exact target, and the target's
block must return to the bitmap when the last name goes.

`make check-v3` builds the test trees and images and runs the verifier
over each.  `make crash-sim` runs `j3crash` over the main image, the
depth-2 image with `--depth2` and the hash image with `--hash`, writes all
crash images, and runs the full verifier with `--replay` over each of the
246 resulting images (221 main, 11 depth-2, 14 hash).
`make FLAVOR=test run-test` packs four images into the v2 test rootfs:
`/jexfs3.img` (the extent test), `/jexfs3-journal.img` (a 48-block
image with an 8-block journal), `/jexfs3-deep.img` (260 one-block
extents behind a root and two leaves) and `/jexfs3-hash.img` (root and
nested hash indexes over 34 files).  The kernel test mounts the first image,
then copies the second into a RAM buffer so it can log a transaction, tear
off its commit block, mount (must ignore it), restore the commit, mount
again (must replay it exactly once), and finally confirm that a pending
transaction on a read-only device fails with `-EROFS`.  A further test
creates two files, writes one through `jexfs3_replace_file()`, unlinks
it, walks the directory (the free entry must not appear), remounts and
confirms the surviving file, and checks that a read-only device refuses
create and unlink.  A hard-link test adds a second name in the root and a
third in a subdirectory, writes through the shared inode, removes the
names one at a time, and confirms the data survives until the last name
and the blocks are freed after it, across two remounts.  Another appends,
overwrites a middle range and writes
past EOF, then checks the zero-filled gap and the remounted bytes.  The
one creates a directory, checks `.` and `..`, refuses `rmdir` while a
file or subdirectory remains, removes the tree, and confirms the link
counts and the remount.  Another creates a file in the full `growth/`
directory, verifies the appended block through `readdir` and a remount,
then frees the whole tree again.  The last renames a file in place and
into another directory, forces a rename that has to grow its directory,
moves a directory and checks its `..`, rejects a cycle and verifies after
remount.  A symlink test resolves relative, parent-relative, absolute,
directory and chained targets, checks `readlink` truncation and `-ELOOP`,
and confirms the symlink dirent type; the writable test creates links,
remounts, and reads the targets back.

## Kernel API

`src/include/jexfs3_fs.h` is the driver interface:

- `jexfs3_mount(dev)` / `jexfs3_unmount()` / `jexfs3_mounted()`
- `jexfs3_superblock(out)`
- `jexfs3_lookup(path, &inode)`
- `jexfs3_lookup_at(base, path, &inode)`
- `jexfs3_get_inode(index, &out)`
- `jexfs3_read_file(inode, buf, size, offset)`
- `jexfs3_replace_file(inode, buf, size)`
- `jexfs3_write_file(inode, buf, size, offset)`
- `jexfs3_truncate(inode, size)`
- `jexfs3_create_file(path, &inode)`
- `jexfs3_unlink_file(path)`
- `jexfs3_link(target_path, new_path)`
- `jexfs3_symlink(target, path, &inode)`
- `jexfs3_readlink(path, buf, size)`
- `jexfs3_create_dir(path, &inode)`
- `jexfs3_unlink_dir(path)`
- `jexfs3_rename(old_path, new_path)`
- `jexfs3_readdir(inode, &cookie, name, cap, &child, &type)`
- `jexfs3_verify()`

The device supplies `read_block(ctx, block, buf)`, plus optional
`write_block` and `flush` callbacks for journal replay and file writes.
A single 4 KB static cache keeps metadata parsing off the 8 KB kernel
stack, and a mutex makes the cache safe for concurrent readers and
serialises writers; a write invalidates the cache afterwards.  Mount
validates both superblocks, replays a committed transaction (re-reading
and revalidating the superblock afterwards, since a transaction can
rewrite it), then checks the root inode.  `jexfs3_verify()` walks every
allocated inode, recomputes its data crc, checks dirent chains and child
types, requires each regular file's and symlink's link count to equal its
number of names, and confirms every allocated inode is reachable from the
root.

`src/include/jexfs3_journal.h` exposes the shared journal API
(`check`, `replay`, `write`, `clear`) used by the kernel, `jexfsck3` and
`j3crash`.  `src/include/jexfs3_write.h` exposes the shared image writer
(`jexfs3_image_replace_file`, `jexfs3_image_write_file`,
`jexfs3_image_create_file`, `jexfs3_image_unlink_file`,
`jexfs3_image_link`, `jexfs3_image_symlink`, `jexfs3_image_create_dir`,
`jexfs3_image_unlink_dir`) used by the kernel wrapper and `j3crash`.
One implementation of each rule means the verifier cannot accept a
transaction the kernel would reject.

## Live v3 root

`src/fs/jexfs3_dev.c` turns the media-agnostic driver into a bootable
root: a GRUB module and the primary IDE master both implement the block
callbacks.  The module path is usable from an initcall because it only
touches RAM; the disk path sleeps on the IDE mutex and is deferred to the
process context of `jexfs_mount_persistence()`.  Each v3 block is eight
512-byte sectors, and the adapter reports the image size (not the drive
size) as `media_bytes`, which is what the superblock check compares.

`src/fs/jexfs3_root.c` adapts the driver to the v2-shaped API the shell,
VFS and apps already use.  Names are resolved against an explicit base
directory; a relative path is made absolute by walking `..` to the root
and recovering each component's name from its parent.  The adapter
mirrors v2 semantics: an empty name returns the base inode, a leading
`/` starts at the v3 root, a trailing slash requires a directory
(`-ENOTDIR` for a file), `create` returns an existing inode, and POSIX
mode bits are translated to the v2 type/permission layout.  Path buffers
are heap-allocated because the kernel stack cannot hold a 4 KB path.

`src/fs/jexfs.c` keeps its v2 implementation and adds a runtime dispatch:
when the mounted root is v3, every public entry point forwards to the
compatibility layer, `cwd_inode` starts at `JEXFS3_ROOT_INODE`, and the
banner reports the real version and backing store.  The v3 probe runs
first for both a disk image and a module, so a v3 root wins over a v2 one.
`jexfs_init()` only discovers a v3 module; mounting happens after IRQs are
enabled because journal replay can write.

`make run-test-v3` builds the production v3 disk, boots the test kernel
with it as the IDE disk, and runs the suite.  The v2 API tests then
exercise the compatibility layer against the live v3 root; the v3 fixture
tests report themselves skipped because the live root already owns the
driver's single mount.  Keeping the test flavor on v2 is what gives those
fixtures their own root in `make run-test`, so both paths stay covered.

## Phase status

| Phase | Scope | Status |
|---|---|---|
| 0 | Disk-first v2 mount, module pages returned to the PMM | done |
| 1 | Format, `mkjexfs3`, `jexfsck3`, read-only kernel mount | done |
| 2a | Journal format, shared replay, deterministic crash simulation | done |
| 2b | Writable kernel path (allocation, metadata transactions) | done |
| 2c | File lifecycle: create and unlink | done |
| 2d | Offset writes and append (copy-on-write recomposition) | done |
| 2e | Directory creation and removal | done |
| 2f | Directory growth by appending one block | done |
| 2g | Rename, cross-directory moves and directory reparenting | done |
| 2h | Hard links: second dirent, counted unlink | done |
| 2i | Symbolic links: target as inode data, resolution, `readlink` | done |
| 3a | Depth-2 extent trees (root + leaves), reader/writer/fsck | done |
| 3b | Delayed allocation (whole-file COW with contiguous commit) | done |
| 3c | Optional on-disk directory hash indexes | done |
| 4 | v2→v3 host converter + shared builder, docs | done |
| 5 | Truncate to an exact size (replacement path) | done |
| 6 | Live v3 root: module/IDE adapter, v2-shaped compat layer, boot dispatch | done |
| 7 | Flip default build/delivery to v3; keep the test flavor on v2 for fixtures | done |

Phase 2b replaces existing regular files, phase 2c creates and unlinks
them, phase 2d writes ranges and appends, phase 2e creates and removes
empty directories, phase 2f grows a full directory by one block, phase 2g
renames and moves entries, phase 2h adds hard links with a counted
unlink, and phase 2i adds symbolic links whose targets are inode data.
Phase 4 adds a host v2→v3 converter whose output is verified byte-for-byte
by `jexfsck3`.  Truncating to an exact size is in, with a crash scenario
at every write boundary.  Phase 6 mounts v3 as the live root over a module
or IDE disk and keeps the v2-shaped kernel API working through a
compatibility layer; phase 7 makes that the default, so the normal build
and delivery targets assemble v3 images.  The test flavor still builds v2
on purpose: the v3 fixture tests need a live root they can mount beside.
