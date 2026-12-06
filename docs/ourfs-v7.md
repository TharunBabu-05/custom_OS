# OurFS v7 redo journal

The journal prototype records up to eight 512-byte sector replacements in one
transaction. Targets are 64-bit LBAs inside a caller-supplied home range. The
engine flushes the payload before publishing the commit marker, flushes the
marker before overwriting home sectors, and flushes the home writes before
clearing the marker. A SHA-256 seal covers the destinations and payloads.
Replay verifies the complete transaction before writing any home sector.

`scripts/fsck-v7.ps1` checks a regular image given its journal and home-range
geometry. With `-Replay` it applies a valid committed transaction and clears
the marker. The storage transport must guarantee atomic single-sector writes
and durable flushes. The host test varies which unflushed sectors survive,
interrupts both commit and recovery, and checks complete old or new contents
at LBAs above 4 GiB.

The prototype supplies sector-level transactions and an offline journal
checker. On-disk inode and extent trees, allocation metadata, a v7 mount path,
and filesystem-wide checking are still pending.
