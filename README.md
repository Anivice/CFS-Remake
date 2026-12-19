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
| Maintenance | `src/cfs/maintenance.cpp`, `src/include/maintenance.h` | Independently validated reachability, bounded online reclamation, offline repair and the only supported snapshot-deletion path. |
| Storage primitives | `src/cfs/bitmap.cpp`, `block_bitmap.cpp`, `block_attribute_table.cpp`, `journal.cpp`, `block_allocator.cpp` | Allocation bits, mirrored copies, block attributes, the redo journal and block allocation. |
| Volume | `src/cfs/volume.cpp`, `memory_volume.cpp`, `mmap_volume.cpp`, `mapped_file.cpp`, `format.cpp` | The storage boundary, exclusive ownership, block locks, operation undo transactions, banked headers, dirty tracking, WAL dispatch, replay and image creation. |
| Inode layer | `src/cfs/inode_data.cpp`, `inode.cpp` | Block-tree addressing and data I/O (`InodeData`), then CoW-aware metadata, files, directories and snapshots. |
| Filesystem facade | `src/cfs/filesystem.cpp`, `path.cpp` | POSIX/FUSE-style operations, the stable root gate and per-operation WAL commits. It has no terminal or readline dependency. |
| CLI layer | `src/cfs/command_template.cpp`, `line_editor.cpp`, `shell.cpp` | Command metadata, readline editing and the interactive/debug `Shell`. Built as a separate target and linked only when requested. |
| Support | `src/misc/*`, `src/backtracer/error.cpp` | Logging, colours, argument parsing, subprocess helper and error formatting. |

Main type names: `Volume`, `VolumeStorage`, `MemoryVolume`, `MmapVolume`, `Journal`,
`Bitmap`, `MirroredBlockBitmap`, `BlockAttributeTable`, `BlockAllocator`,
`InodeData`, `Inode`, `Directory`, `FileSystem`, `SnapshotMaintenance` and `Shell`.

CoW is mandatory: there is no no-CoW mount flag or bypass. The 4-byte block
attribute stores status, type, a sealed bit, an allocator age and a 22-bit block
checksum. A separate checksummed seal page protects each attribute page. The old
per-block reference count and old CoW backup type are gone. Space is reclaimed
during normal use from verified reachability, not from a per-block ownership
hint; offline maintenance remains available for explicit checks and snapshot
deletion.

### Superblock banks

Each superblock record is self-contained, carries a generation and a CRC64
over the complete 512-byte record. Eight copies are split into two banks: bank 0
occupies head blocks 0-1 and tail blocks N-4..N-3; bank 1 occupies head blocks
2-3 and tail blocks N-2..N-1. An update writes only the bank that is not current
and publishes a new generation. Mount picks the highest-generation valid copy,
repairs corrupt copies inside that winning bank, and falls back to the other
bank if the newest bank was torn. A matching generation is never guessed.

Online reclamation treats the root in every valid bank copy as a retained
reachability root. It therefore does not free the previous generation's tree:
as long as the old bank remains the fallback candidate it is still a complete
fallback, not just an old root pointer. A later transaction overwrites that
inactive bank; only then can blocks exclusive to the older tree be reclaimed.

`RuntimeInfo` is intentionally small: `last_allocated_block` (a scan hint) and
`root_inode_pointer`.

### Snapshots and metadata

Snapshot ownership is recorded by an exact reachability bitmap owned by each
snapshot. The bitmap is ordinary inode data stored after the snapshot root's
compressed dentry payload, followed by a checksummed `SnapshotBitmapFooter` that
locates it. It includes the blocks that store the snapshot's own data and bitmap.
Snapshot deletion is an offline maintenance operation only: normal `FileSystem`,
the shell and the FUSE snapshot ioctl cannot delete snapshots. Maintenance
computes the union of the active tree, both retained superblock roots and all
remaining snapshot bitmaps; a block is reclaimable only when no retained owner
reaches it. Root/metadata inodes do not embed the allocation bitmap or the
attribute map; the derived `block_status` snapshot flags are rebuilt from the
bitmaps after create, rollback and delete.

A checksum proves that a snapshot bitmap was not silently altered; it does not
prove that its bits are semantically correct. Ownership-sensitive passes
independently walk each snapshot tree and compare it with the stored bitmap.
`check()` reports a mismatch as `snapshot_bitmap_mismatches`; repair, snapshot
deletion and online reclamation fail with `snapshot_ownership_mismatch` before
making a destructive edit.

### Write-ahead journal

The journal starts with two independent, checksummed header blocks ('Prepared',
'Committed' or 'Clean'); the contiguous redo payload starts after both. A
transaction records the block index and a complete block-sized post-image of
every dirty home block (the tests use 512-byte blocks; the same code handles
larger block sizes). Header checksums cover the whole record and the payload
CRC64 covers indexes and images.

Commit ordering is:

1. write all payload blocks, then barrier;
2. write Prepared to both header slots (durably, one at a time);
3. write Committed to both header slots;
4. checkpoint every home block, then barrier;
5. write Clean to both header slots.

Prepared retires the previous Clean copies before any commit becomes visible.
Checkpointing starts after both Committed copies are durable. Recovery uses
the highest valid sequence. At that sequence, Committed takes precedence
over Clean and Prepared, so replay can resume after interrupted cleanup.
Prepared and Committed must describe the same payload when both are present.
Recovery rejects conflicting records before writing any home blocks.

A lone Prepared state means the transaction never committed. A Clean and
Prepared pair at the same sequence means cleanup was interrupted after
discard or durable replay. Recovery finishes cleanup in either case.
If one header is invalid, recovery replaces that slot first to preserve the
surviving copy during a torn repair. If neither header is valid, recovery
throws `journal_corrupt_and_unable_to_recover`. Sequence numbers never wrap.
Mount runs recovery in the `Volume`
constructor before exposing the volume.

For `J` journal blocks, `B` bytes per block and `D` distinct dirty home blocks
the two headers give bounds `D <= floor((J - 2) * B / (B + 8))` and
`J >= 2 + ceil(D * (B + 8) / B)`. A single transaction must fit. The formatter's
default remains 20% of the body (at least 64 blocks), because reducing it would
shrink the largest atomic operation; `mkfs.cfs --journal-blocks N` selects a
different budget and the `FormatReport` prints actual journal, payload and
maximum dirty-block capacity. An oversized dirty set is rejected atomically,
not partially persisted. Each successful mutating `FileSystem` operation
commits at return.

`MmapVolume` maps a private, writable staging view; nothing reaches the file
until `VolumeStorage::sync(offset, length)` uses `pwrite`, and `barrier()` uses
`fsync`. Thus the kernel cannot write back a home block before the WAL marker
does. `MemoryVolume` keeps the same interface with an in-memory byte vector and
a no-op sync/barrier. The formatter writes raw ranges explicitly before a Volume
exists.

### Operation transactions and failure fencing

Each mutating `FileSystem` operation runs inside a `Volume::Transaction`.
Before a block first changes (including bitmap, attribute, attribute-seal and
header copies), its original bytes are retained; the dirty set and logical
header state are also captured. The guard restores all of them when an
allocation failure, WAL capacity rejection, validation error or exception makes
the operation return before its commit is accepted. Consequently debris from a
failed operation cannot be committed by a later successful operation or by
shutdown.

A journal commit that fails before any persistence error (for example because
the dirty set exceeds the configured capacity) is rolled back in memory and
reported as `-ENOSPC`. Once a persistence call fails, the outcome is uncertain
and the volume is fenced: all normal operations return `-EIO` until it is
reopened. Reopen either replays a complete committed record or discards a
provably uncommitted one. Cleanup and snapshot deletion that are intentionally
split across several transactions leave each completed batch durable and each
unfinished batch rollback-safe.

### Online reclamation and space reporting

Before a mutation, if allocator-free space is at or below 25% of the data region
(at least 64 blocks), `FileSystem` runs a reachability pass while holding the
root gate. `do_flush()` forces the same pass. The pass protects the active tree,
all snapshot trees and every valid superblock fallback root; it validates
snapshot bitmaps independently first. It clears allocation bits only for
allocated blocks that no protected root reaches, and resets their attributes to
an unsealed free state. Work is split into WAL transactions bounded by the
journal's dirty-block capacity. A crash between batches leaves a consistent
image and the remaining candidates are reclaimable on the next pass.

`FileSystem::do_fstat` reports `f_bfree`/`f_bavail` as exactly the blocks whose
allocation bit is clear. A stale `CowRedundancy` type no longer makes an
allocated block look free. `FileSystem::space_info()` reports that allocatable
capacity plus `reclaimable_blocks` separately, and only when ownership checks
(missing reachable allocations and independent snapshot bitmap comparison) pass.
Blocks still reachable from a fallback bank are retained, not reported as
reclaimable.

### Checksum verification and EIO poison

Every data, pointer and inode block reached through `InodeData` is checked
against its attribute-table checksum before the bytes are used. The attribute
has an explicit `checksum_sealed` bit: a fresh allocation clears it and its
first page access seals the current bytes, while a sealed block is always
verified even when its 22-bit hash is zero. Clearing only the checksum field
therefore cannot opt out of verification. Each attribute page has an independent
magic+CRC64 seal in the attribute-checksum region; every attribute access checks
it and every attribute change recomputes the page seal in the same WAL
transaction. A raw bit flip in an attribute field (including a snapshot-entry
status) is detected from the page seal. All block checksums are likewise
refreshed before the enclosing WAL commit.

A mismatch emits a warning once, latches volume-wide corruption state, and
throws. All normal `FileSystem` operations from then on return `-EIO` for every
thread, including reads and writes of otherwise unaffected files. The poisoned
volume skips journal commits and dirty-block sync in its destructors; remount
is required. The FUSE `statfs` callback also returns `-EIO` (the no-errno
internal `do_fstat` returns zeroed statistics). The checksums detect
accidental/silent damage; they are not cryptographic MACs.

### Exclusive image ownership

Opening a mapped image takes a nonblocking exclusive `flock` on its descriptor
before `mmap`, replay, header repair or any modification. A second opener, in
the same process or another one, gets `FileOpenError`; mount, fsck and the shell
therefore cannot create an independent writer for a live image. The lock is
released when the descriptor closes, including process crash. This is a
writable-owner lock for file-backed volumes; an in-memory `MemoryVolume` has
process-local ownership and must not be shared through another `Volume` on the
same bytes. The offline repair command is not a read-only rescue mode: it still
takes the exclusive lock and may recover/normalize the journal before checking.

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

Tests are self-contained (no external test framework). The nine suites (88 test
cases) cover: `cfs_volume_tests` (memory/mmap storage, block-scoped sync,
failed-sync retry and persistence through a recording storage);
`cfs_snapshot_tests` (multiple generations, rollback, offline deletion,
ownership/status repair on an 8 MiB contiguous memory volume);
`cfs_wal_tests` (dual-header ordering, Prepared/Committed/Clean crash boundaries,
torn committed markers, missing-initialized and payload corruption, idempotent
mount replay and capacity rejection); `cfs_corruption_tests` (silent data/inode
damage, sealed-zero verification, attribute-page and snapshot-flag damage, the
warning latch, EIO for all later readers/writers and clean remount);
`cfs_core_tests` (bitmaps, block attributes, sealed state, allocator, block
locks, format solver/layout, banked header ping-pong and fallback);
`cfs_inode_tests` (inode data I/O, resize and multi-level trees);
`cfs_filesystem_tests` (public API, snapshots, reopen, concurrent root-gate
serialisation, explicit space accounting); `cfs_design_tests` (optimal format
fit, rollback after journal-capacity and allocation failures, exclusive image
ownership, repeated-overwrite reclamation, fallback-tree retention and separated
free/reclaimable reporting); `cfs_command_tests` (command template parsing).
Every test creates its own temporary image so tests can run in any order or in
parallel. A single suite can be filtered by substring, e.g.
`./build-tests/src/tests/cfs_wal_tests wal_`.

## Utilities

- `mkfs.cfs -p <image> [-b <block-size>] [-L <label>] [--journal-blocks <n>]` — format an image file; the journal budget includes both redundant header blocks and actual capacity is printed.
- `mount.cfs -p <image> -e <mountpoint>` — mount (needs `BUILD_WITH_FUSE=ON`).
- `cfs -p <image> -c "<command>"` — run one utility command (needs `BUILD_WITH_COMMAND=ON`).
- `fsck.cfs -p <image>` — read-only ownership/accounting check.
- `fsck.cfs -p <image> --repair` — rebuild ownership-derived statuses and release unreferenced blocks.
- `fsck.cfs -p <image> --delete-snapshot <name>` — offline snapshot deletion.

Snapshot deletion is intentionally unavailable while a filesystem is mounted.
Disk format version 4 is not compatible with images written by the version-3
layout (the attribute seal bit, attribute-checksum region and dual journal
headers changed the bytes); there is no migration tool. `debug cat journal`
prints the current WAL sequence and state rather than an action history.

Deliberate limits of this design: there is no read-only rescue mode yet (fsck
takes the exclusive owner lock and may normalize/replay before inspecting); a
single transaction still cannot exceed journal capacity, so the default 20% is
not lowered without measured operation budgets or split transactions; the
checksums are integrity hashes, not MACs; and indexed random I/O, inline files
and bounded-memory large snapshot scans remain future efficiency work. Online
reclamation keeps the inactive superblock bank's tree alive, so a write-heavy
workload needs room for at least the current and one prior generation.

CFS is licensed under GPLv3.
