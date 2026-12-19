# Copy-on-write File System (CFS)

CFS is a small copy-on-write file system image format and library. It can be
used through a FUSE adapter or manipulated by a command line utility. Snapshots
are stored as directory entries in the root directory.

## Architecture

The code is organised by responsibility instead of by historical accident.
Dependencies only point downwards in the list below.

| Layer | Files | Responsibility |
| --- | --- | --- |
| On-disk format | `src/include/cfs_format.h` | Superblock, block attributes, journal records, the inode layout view and shared enums. This is the only place that describes bytes on disk. |
| Maintenance | `src/cfs/maintenance.cpp`, `src/include/maintenance.h` | Offline ownership verification/repair and the only supported snapshot-deletion path. |
| Storage primitives | `src/cfs/bitmap.cpp`, `block_bitmap.cpp`, `block_attribute_table.cpp`, `journal.cpp`, `block_allocator.cpp` | Allocation bits, mirrored copies, block attributes, the transaction journal and block allocation. |
| Volume | `src/cfs/volume.cpp`, `memory_volume.cpp`, `mmap_volume.cpp`, `format.cpp` | The storage boundary, per-block locks, dirty-block tracking, header runtime state, image creation and superblock diagnostics. |
| Inode layer | `src/cfs/inode_data.cpp`, `inode.cpp` | Block-tree addressing and data I/O (`InodeData`), then CoW-aware metadata, files and directories (`Inode`, `Directory`). |
| Filesystem facade | `src/cfs/filesystem.cpp`, `path.cpp` | The POSIX/FUSE-style operations (`do_getattr`, `do_read`, ...), path lookup and namespace manipulation. It has no terminal or readline dependency. |
| CLI layer | `src/cfs/command_template.cpp`, `line_editor.cpp`, `shell.cpp` | Command metadata, readline editing and the interactive/debug `Shell`. Built as a separate target and linked only when requested. |
| Support | `src/misc/*`, `src/backtracer/error.cpp` | Logging, colours, argument parsing, subprocess helper and error formatting. |

Main type names: `Volume`, `VolumeStorage`, `MemoryVolume`, `MmapVolume`, `Journal`,
`JournalTransaction`, `Bitmap`, `MirroredBlockBitmap`, `BlockAttributeTable`,
`BlockAllocator`, `InodeData`, `Inode`, `Directory`, `FileSystem`, `SnapshotMaintenance` and `Shell`.

CoW is mandatory: there is no no-CoW mount flag or bypass. The 4-byte block
attribute stores status, type, the old CoW type, an allocator age and a 22-bit
block checksum; the former per-block reference-count field no longer exists.

Each superblock record is self-contained, carries a generation and a CRC64
checksum, and is stored in four copies at the beginning and four copies at the
end of the volume. A mount accepts a copy only when at least five of the eight
copies agree and validates its checksum. A torn 4/4 image is rejected rather than guessed at.

Snapshot ownership is recorded by an exact reachability bitmap in each
snapshot entry, not by per-block reference counts. Snapshot deletion is an
offline maintenance operation only: normal `FileSystem`, the shell and the FUSE
snapshot ioctl cannot delete snapshots. Maintenance computes the union of the
active tree and all remaining snapshot bitmaps; a block is reclaimable only
when the deleted snapshot was its sole owner.

`Volume` is the storage boundary. It owns a `VolumeStorage` (size, writable
bytes and a byte-range `sync`) and exposes the same CFS operations to the
higher layers regardless of where those bytes live. `MemoryVolume` backs the
volume with one memory image, while `MmapVolume` owns an mmap of a block file
and performs page-aligned `msync` for the requested range. `FileSystem` owns a
`std::unique_ptr<Volume>`; it never opens files or maps memory itself.

Writes acquire a mutable block view, which marks the block dirty. `Volume::sync()`
hands only the dirty blocks to its `VolumeStorage`, one byte range per block;
it never asks the backend to sync the whole volume. The memory backend's sync
is a no-op.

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

Tests are self-contained (no external test framework). `cfs_core_tests` covers
bitmaps, block attributes, the journal, the allocator, formatting and volume
locks; `cfs_volume_tests` covers memory and mmap Volume construction, dirty
block tracking, retrying a failed block sync, and persisting a file system
through a storage that only commits the ranges passed to `sync`; `cfs_inode_tests` covers inode data I/O, resize and multi-level trees;
`cfs_filesystem_tests` exercises the public filesystem API; `cfs_snapshot_tests`
runs multiple snapshots, rollback, offline deletion and repair on an 8 MiB
contiguous memory volume; `cfs_command_tests` validates command-template parsing. Every test creates its
own temporary volume image so tests can run in any order or in parallel.
A single suite can be filtered by substring, e.g.
`./build-tests/src/tests/cfs_core_tests journal`.

## Utilities

- `mkfs.cfs -p <image> [-b <block-size>] [-L <label>]` — format an image file.
- `mount.cfs -p <image> -e <mountpoint>` — mount (needs `BUILD_WITH_FUSE=ON`).
- `cfs -p <image> -c "<command>"` — run one utility command (needs `BUILD_WITH_COMMAND=ON`).
- `fsck.cfs -p <image>` — read-only ownership/accounting check.
- `fsck.cfs -p <image> --repair` — rebuild ownership-derived statuses and release unreferenced blocks.
- `fsck.cfs -p <image> --delete-snapshot <name>` — offline snapshot deletion.

Snapshot deletion is intentionally unavailable while a filesystem is mounted.
The journal is currently still an action log; a write-ahead crash-recovery
implementation remains future work.

CFS is licensed under GPLv3.
