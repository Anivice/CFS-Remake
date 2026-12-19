# Copy-on-write File System (CFS)

CFS is a small copy-on-write file system image format and library. It can be
used through a FUSE adapter or manipulated by a command line utility. Snapshots
are stored as directory entries in the root directory.

## Architecture

The code is organised by responsibility instead of by historical accident.
Dependencies only point downwards in the list below.

| Layer | Files | Responsibility |
| --- | --- | --- |
| On-disk format | `src/include/cfs_format.h` | Superblock banks, block attributes, WAL records, snapshot bitmap footer and the inode layout view. This is the only place that describes bytes on disk. |
| Maintenance | `src/cfs/maintenance.cpp`, `src/include/maintenance.h` | Offline ownership verification/repair and the only supported snapshot-deletion path. |
| Storage primitives | `src/cfs/bitmap.cpp`, `block_bitmap.cpp`, `block_attribute_table.cpp`, `journal.cpp`, `block_allocator.cpp` | Allocation bits, mirrored copies, block attributes, the redo journal and block allocation. |
| Volume | `src/cfs/volume.cpp`, `memory_volume.cpp`, `mmap_volume.cpp`, `mapped_file.cpp`, `format.cpp` | The storage boundary, block locks, banked headers, dirty tracking, WAL dispatch, replay and image creation. |
| Inode layer | `src/cfs/inode_data.cpp`, `inode.cpp` | Block-tree addressing and data I/O (`InodeData`), then CoW-aware metadata, files, directories and snapshots. |
| Filesystem facade | `src/cfs/filesystem.cpp`, `path.cpp` | POSIX/FUSE-style operations, the stable root gate and per-operation WAL commits. It has no terminal or readline dependency. |
| CLI layer | `src/cfs/command_template.cpp`, `line_editor.cpp`, `shell.cpp` | Command metadata, readline editing and the interactive/debug `Shell`. Built as a separate target and linked only when requested. |
| Support | `src/misc/*`, `src/backtracer/error.cpp` | Logging, colours, argument parsing, subprocess helper and error formatting. |

Main type names: `Volume`, `VolumeStorage`, `MemoryVolume`, `MmapVolume`, `Journal`,
`Bitmap`, `MirroredBlockBitmap`, `BlockAttributeTable`, `BlockAllocator`,
`InodeData`, `Inode`, `Directory`, `FileSystem`, `SnapshotMaintenance` and `Shell`.

CoW is mandatory: there is no no-CoW mount flag or bypass. The 4-byte block
attribute stores status, type, an allocator age, two reserved bits and a 22-bit
block checksum. The old per-block reference count and old CoW backup type are
gone. Blocks are never reclaimed at runtime from an ownership hint; only offline
maintenance releases blocks that no active root or snapshot bitmap reaches.

### Superblock banks

Each superblock record is self-contained, carries a generation and a CRC64
over the complete 512-byte record. Eight copies are split into two banks: bank 0
occupies head blocks 0-1 and tail blocks N-4..N-3; bank 1 occupies head blocks
2-3 and tail blocks N-2..N-1. An update writes only the bank that is not current
and publishes a new generation. Mount picks the highest-generation valid copy,
repairs corrupt copies inside that winning bank, and falls back to the other
bank if the newest bank was torn. A matching generation is never guessed.

`RuntimeInfo` is intentionally small: `last_allocated_block` (a scan hint) and
`root_inode_pointer`. The old mount/check timestamps, clean flag and cached
non-CoW block counter were removed; statfs counts live logical blocks from the
attribute table.

### Snapshots and metadata

Snapshot ownership is recorded by an exact reachability bitmap owned by each
snapshot. The bitmap is ordinary inode data stored after the snapshot root's
compressed dentry payload, followed by a checksummed `SnapshotBitmapFooter` that
locates it. It includes the blocks that store the snapshot's own data and bitmap.
Snapshot deletion is an offline maintenance operation only: normal `FileSystem`,
the shell and the FUSE snapshot ioctl cannot delete snapshots. Maintenance
computes the union of the active tree and all remaining snapshot bitmaps; a block
is reclaimable only when the deleted snapshot was its sole owner. Root/metadata
inodes no longer embed the allocation bitmap or the attribute map; the derived
`block_status` snapshot flags are rebuilt from the bitmaps after create, rollback
and delete.

### Write-ahead journal

The journal region has one header/commit block followed by a contiguous redo
payload. A transaction records the block index and a complete block-sized
post-image of every dirty home block (the tests use 512-byte blocks; the same
code handles larger block sizes). Its header
contains a sequence id, counts, a payload CRC64 and a header checksum. The state
is either clean or committed; a valid committed header is the commit marker.

Commit ordering is: write all payload blocks; barrier; write the commit-marker
header; barrier; checkpoint every home block; barrier; write a clean header;
barrier. A crash before the marker leaves the old home image; a crash after it is
recovered by replaying every image, which is idempotent, and then clearing the
marker. Mount runs replay in the `Volume` constructor before exposing the volume.
A corrupt committed record throws `journal_corrupt_and_unable_to_recover`. A
single transaction must fit the journal; the formatter reserves 20% of the body
so normal operations fit, and an oversized dirty set is rejected with
`journal_capacity_exceeded` rather than partially persisted. Each successful
mutating `FileSystem` operation commits at return.

`MmapVolume` maps a private, writable staging view; nothing reaches the file
until `VolumeStorage::sync(offset, length)` uses `pwrite`, and `barrier()` uses
`fsync`. Thus the kernel cannot write back a home block before the WAL marker
does. `MemoryVolume` keeps the same interface with an in-memory byte vector and
a no-op sync/barrier. The formatter writes raw ranges explicitly before a Volume
exists.

### Checksum verification and EIO poison

Every data, pointer and inode block reached through `InodeData` is checked
against its attribute-table `block_checksum` before the bytes are used. Fresh
allocations start with checksum zero ("unsealed"); their first page access
seals the current bytes. All checksums are refreshed before the enclosing WAL
commit, so committed metadata and its checksum are one transaction.

A mismatch emits a warning once, latches volume-wide corruption state, and
throws. All normal `FileSystem` operations from then on return `-EIO` for every
thread, including reads and writes of otherwise unaffected files. The poisoned
volume skips journal commits and dirty-block sync in its destructors; remount
is required. The FUSE `statfs` callback also returns `-EIO`. The 22-bit
checksum detects accidental/silent damage; it is not a cryptographic MAC.

### Locking and FUSE threads

Public `FileSystem` operations take a stable root gate (a reserved BlockLockTable
slot after the real block range) before reading the superblock's root pointer.
The root inode block changes on every root CoW, so the previous per-root-wrapper
lock was not a stable outer lock; per-object `Inode`, `InodeData`, allocator,
journal, header and bitmap mutexes were redundant and have been removed.
`Volume::BlockLockTable` keeps its mutex/condition variable because the inode
block locks, the root gate and the attribute logical locks use it. FUSE is not
run with `-s`; libfuse dispatches worker threads (and parallel dirops are
enabled), and the root gate plus inode locks serialise filesystem work.

### Targets

- `cfs_core` — the storage engine and `FileSystem`; links no readline/ncurses.
- `cfs_cli` — command templates (always) and the readline `Shell` (when `BUILD_WITH_COMMAND` is enabled).
- `cfs` — the executable (routes to `mkfs.cfs`, `mount.cfs`, `fsck.cfs` or the utility).
- `snapshot` — the legacy snapshot ioctl helper.

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

Options:

- `BUILD_WITH_TESTS=ON` — build and register the unit tests.
- `BUILD_WITH_COMMAND=ON` — build the readline based command utility (bundled readline/ncurses).
- `BUILD_WITH_FUSE=ON` — build the FUSE adapter.
- `SANITIZER=address` or `SANITIZER=thread` — instrument Debug builds.

## Tests

```sh
cmake -S . -B build-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_WITH_TESTS=ON
cmake --build build-tests
ctest --test-dir build-tests --output-on-failure
```

Tests are self-contained (no external test framework). The eight suites cover:
`cfs_volume_tests` (memory/mmap storage, block-scoped sync, failed-sync retry and
persistence through a recording storage); `cfs_snapshot_tests` (multiple
generations, rollback, offline deletion, ownership/status repair on an 8 MiB
contiguous memory volume); `cfs_wal_tests` (WAL ordering, a crash injected before
and after every durability boundary, header/payload corruption, idempotent mount
replay, capacity rejection and a filesystem-level interrupted checkpoint);
`cfs_corruption_tests` (silent data/inode checksum damage, the warning latch,
EIO for all later readers/writers and clean remount);
`cfs_core_tests` (bitmaps, block attributes, allocator, block locks, formatting,
banked header ping-pong and fallback); `cfs_inode_tests` (inode data I/O, resize
and multi-level trees); `cfs_filesystem_tests` (public API, snapshots, reopen and
concurrent operations serialised by the root gate); `cfs_command_tests` (command
template parsing). Every test creates its own temporary image so tests can run in
any order or in parallel. A single suite can be filtered by substring, e.g.
`./build-tests/src/tests/cfs_wal_tests wal_`.

## Utilities

- `mkfs.cfs -p <image> [-b <block-size>] [-L <label>]` — format an image file.
- `mount.cfs -p <image> -e <mountpoint>` — mount (needs `BUILD_WITH_FUSE=ON`).
- `cfs -p <image> -c "<command>"` — run one utility command (needs `BUILD_WITH_COMMAND=ON`).
- `fsck.cfs -p <image>` — read-only ownership/accounting check.
- `fsck.cfs -p <image> --repair` — rebuild ownership-derived statuses and release unreferenced blocks.
- `fsck.cfs -p <image> --delete-snapshot <name>` — offline snapshot deletion.

Snapshot deletion is intentionally unavailable while a filesystem is mounted.
Disk format version 3 is not compatible with images written by the earlier
experimental layouts; there is no migration tool. `debug cat journal` prints the
current WAL sequence and state rather than an action history.

CFS is licensed under GPLv3.
