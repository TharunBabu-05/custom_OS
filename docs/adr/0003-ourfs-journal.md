# 0003 Publish OurFS v7 transactions through the redo journal

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

Embedded and removable-media deployments experience abrupt power loss during file writes, renames, reflinks and snapshots. In-place metadata updates risk torn directories, leaked extents or corrupt superblocks, while writable FAT32 exchange partitions lack a journal and depend on mirror consistency.

## Decision

Stage complete OurFS v7 redo transactions in the journal (`filesystem/ourfs_v7.c`, `filesystem/ourfs_v7_journal.inc`) and flush them to durable storage before publishing the committed transaction record. On mount after an unclean stop, replay committed records to their home blocks, flush, and clear the journal. If publication fails with uncertain durability, block further writes until recovery runs.

For copy-on-write reflinks and snapshots (`ourfs_v7_extent_update.inc`, `ourfs_v7_inode_allocation.inc`), publish new extent references and allocation updates together so reclamation never frees a block still referenced by a live file or snapshot. Report failing physical block numbers (`*failed_block`) across scrub errors, out-of-range extents and unchecked `FS_IO` reads, and bound consecutive revision-change scrub restarts in `kernel/core/maintenance.c` (`SCRUB_RESTART_LIMIT=8`).

For dual-mirror FAT32 repair (`filesystem/fat32.c`, `check_fat_table()`), issue `block_flush(&v->device)` between repairing the peer mirror and modifying the source mirror so a power cut between writes preserves at least one intact copy.

## Alternatives considered

- **In-place metadata writes without journaling:** rejected because abrupt-stop tests lose directory integrity.
- **Updating both FAT32 mirrors before flushing:** rejected because write reordering can corrupt both mirrors during a single cut.

## Consequences

- Durability is verified across abrupt-stop replay suites (`scripts/test-v7-scale.py`, `scripts/test-fsck-exchange.py`, `tests/ourfs_v7_host.c`, `tests/storage_corpus_host.c`).
- Active writers may defer a background scrub rather than spinning maintenance continuously; deferred runs are logged explicitly to `/data/maintenance.log`.
