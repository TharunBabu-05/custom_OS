# Descriptor conformance and OurHV inventory

The SDK contract runs the same process and descriptor fixture on AArch64,
RV64, and x86_64. It checks mixed pipe, file, and TCP readiness, duplicate
rows, wait deadlines, TCP half-close, descriptor reuse, process-budget
cancellation, and cleanup. The producer syncs file updates during the
pipeline and uses an application processor on x86_64. Use
`scripts/test-sdk-contract.py --descriptor-only` for a focused run with
an SDK ZIP, Clang, and the three QEMU builds. The output includes the
operation list for each passing target and UART logs.

## Managed guests

Run these commands in the AArch64 EL0 shell on an OurFS v7 data volume
with writes enabled. Supply an existing OurHV profile with a `/boot/`
guest binary and base image.

```text
ourvm inventory register primary /boot/GUEST.CFG
ourvm inventory list
ourvm inventory inspect primary
ourvm inventory clone replica primary
ourvm inventory start primary replica
ourvm inventory reclaim replica
```

The inventory pins both boot-file digests and stores one record per guest
under `/data/ourhv`. The supplied profile's overlay path is replaced with
`/data/ourhv/NAME.ov`. A clone starts from the same read-only base with
an empty overlay. The overlay file is allocated when the guest flushes
its first writes.

Within the managed console, Ctrl+N selects a guest, Ctrl+P pauses or
resumes it, Ctrl+S stops the selected guest, and Ctrl+X closes the
session. Profiles and flushed disk data persist across host reboots.
Use the existing checkpoint commands when guest RAM and CPU state also
need to be saved. Use `ourvm inventory update NAME /boot/NEW.CFG` for a
stopped guest. Reclaiming a stopped guest removes its inventory record
and overlay. Each new record is published in a single filesystem
transaction after validation.
