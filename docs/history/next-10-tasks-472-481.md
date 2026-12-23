# Tasks 472–481 — VFS scaling, OurFS v7 maintenance, FAT32 repair and storage durability

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

This batch covers commits `a104ae8` (VFS handles and OurFS v7 inode growth)
and `793dbf4` (background maintenance, FAT32 repair and persistent root),
plus subsequent audit fixes.

| Task | Implementation and acceptance status |
| --- | --- |
| 472 | Implemented. `filesystem/ourfs_v7.c` splits journal, inode allocation, inode index, directory index/edit, extent read/update, scrub and repair units into private `.inc` files with a shared kernel/host entry point (`a104ae8`). |
| 473 | Implemented. `filesystem/vfs.c` allocates mount records and watch queues on demand, adding recursive watch filtering, overflow reporting and disconnect readiness. |
| 474 | Implemented. `filesystem/kfile.c`, `kernel/process/fd.c` and `kernel/syscall/file.c` expand AArch64 descriptor and lock capacity while preserving legacy ABI layouts; `kfile_host.c` verifies 64-bit deadlock cycle tracking across >32 waiters. |
| 475 | Implemented. OurFS v7 adds a fourth inode index group (`ourfs_v7_inode_index.inc`) and publishes large copies through unnamed inodes. Verified with 16,384 host-created files and 10,000 QEMU-created files across reboot and offline fsck (`scripts/test-v7-scale.py`). |
| 476 | Implemented. `user/applications/ubackup.c` restores v7 backup trees through a single directory rename, backed by `fschk.c` checks. |
| 477 | Implemented with audit fixes. `kernel/core/maintenance.c` schedules resumable OurFS v7 scrub and free-block discard. Subsequent fixes populate `*failed_block` for out-of-range extents, corrupt leaf headers and unchecked `FS_IO` reads in `filesystem/ourfs_v7.c`, and cap consecutive revision-change scrub restarts in `maintenance.c` (`SCRUB_RESTART_LIMIT=8`) so active writers cannot spin indefinitely. |
| 478 | Implemented with audit fix. `filesystem/fat32.c` and `scripts/fsck-exchange.py` gate writable exchange mounts on FAT32 consistency, repairing unambiguous mirror damage, orphan allocations and FSInfo while preserving bad-cluster markers. A `block_flush(&v->device)` barrier now separates peer mirror writes from source mirror writes in `check_fat_table()`. |
| 479 | Implemented. `drivers/storage/nvme_core.c` adds deallocation and batches contiguous I/O within the controller DMA limit. Subsequent fixes add pre-write barriers before doorbell writes. |
| 480 | Implemented. Opt-in persistent root with RAMFS fallback (`filesystem/namespace.c`, `filesystem/vfs.c`, `kernel/core/main.c`), PMM-budgeted deferred-write queue (`drivers/storage/block.c`), and per-mount storage counters. Verified via `scripts/test-root-overlay-qemu.py`. |
| 481 | Implemented. Deterministic storage parser fuzz corpus (`tests/storage_corpus_host.c`, `scripts/test-storage-corpus.ps1`) runs 200,000 mutations in CI alongside `scripts/test-fsck-exchange.py` and `scripts/test-exchange-qemu.py`. |

## Verification

- Host sanitizer suites: `test-ourfs-v7.ps1`, `test-files.ps1`, `test-watchdog-nvme.ps1` and `test-storage-corpus.ps1`.
- QEMU suites: `scripts/test-v7-scale.py`, `scripts/test-root-overlay-qemu.py`, `scripts/test-exchange-qemu.py`.
- See [OurFS v7 design](../ourfs-v7.md) and [Batch 2b commit `793dbf4`] for details. Hosted CI and physical Pi 5 power-cut acceptance remain separate gates.
