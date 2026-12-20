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

## Admission limits and stopped guest migration

```text
ourvm inventory limits
ourvm inventory limits '2 16384 2 4'
ourvm inventory start primary replica
```

The fields are guest count, 4 KiB memory pages, virtual CPUs, and guest
virtual device slots. The default is two guests, 32768 pages, four vCPUs,
and eight devices. Limits persist in `/data/ourhv/limits`. Admission checks
all requested profiles before creating any guest. A managed session owns the
inventory edit lease until its guests are destroyed, so a second session
cannot consume the same pool. Charges reflect reserved profile capacity,
including paused guests. Console stop and session exit report reduced
charges. The kernel releases guest resources when the owning process exits.

```text
ourvm inventory export primary /data/migration
ourvm inventory import transferred /data/migration
ourvm inventory inspect transferred
ourvm inventory start transferred
```

The version-one stopped-guest bundle contains `manifest`, `ready`, and
`overlay.ov` when the guest has an overlay. The manifest records the
hardware profile, guest CPU count, memory, mode, kernel and base SHA-256,
and overlay SHA-256. The readiness file contains the manifest digest and
is written after the payload is flushed. Import requires the same kernel
and base paths and hashes on the compatible AArch64 host. Copy the entire
bundle directory through a trusted transfer or backup mechanism. The
import validates the bundle, checks the hardware profile and overlay,
probes the guest configuration, and publishes a new inventory record last.
An existing destination cannot be overwritten. The bundle covers stopped
guest storage and configuration; RAM and registers use checkpoint export.
