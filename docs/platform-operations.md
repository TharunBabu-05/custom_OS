# Platform validation and hardware onboarding

Start with the [compatibility catalog](compatibility-catalog.md) and [platform profiles](../boards/profiles).
Register the individual board and serial endpoint in a local JSON file. The following example uses placeholder board and firmware revisions until the operator reads them from the device.

```json
{
  "device": "lab-pi5-01",
  "profile": "rpi5-header",
  "port": "COM7",
  "baud": 115200,
  "board_revision": "d04171",
  "firmware_revision": "replace-with-eeprom-revision"
}
```

Use the matching unpacked kernel, complete release image and full release revision. Run the collector on an idle serial port, then boot the prepared media. For the Pi 5 rescue profile initialize storage, IRQs and the timer, start secondary CPUs and SGIs, run `platformcheck` and `bootstats`, and request `poweroff` once the checks finish. Use your board's normal boot and power procedures.

```powershell
python scripts/hardware-runner.py `
  --profile boards/profiles/rpi5-header.json --registration build/device-registration.json `
  --kernel $kernel --image $image --revision $releaseRevision `
  --output build/hardware-result.json --save-uart build/hardware-uart.log
```

The collector reads UART and hashes the supplied files. Prepare or flash physical media separately. A missing endpoint produces `pending`. `pass` covers the UART checks, declared media and required driver IDs. The report records the shutdown request and the image hash supplied by the operator. A flash readback and observation of actual power-off provide separate evidence. `--replay` tests the collector against a capture and labels the result as a replay. Results cover a single boot.

## Diagnostics

Export a support bundle from a single-boot capture before sharing with an issue. Add `--counters` with a regular guest `support export` JSON file to include its validated counter sections.

```powershell
python scripts/read-support-bundle.py build/hardware-support.json `
  --uart build/hardware-uart.log --profile boards/profiles/rpi5-header.json
```

The export includes allowlisted build and platform metadata, device bindings, and check order. AArch64 includes tick-based boot stages and a numeric exception class when recorded. The shareable file excludes raw UART, addresses, crash component paths, credentials and keys. Keep raw captures local.

## Automated qualification

- `test-runtime-recovery.py` verifies bounded retries of transient and persistent VirtIO read errors, recovery on a clean boot, and a crash support export.
- `test-storage-durability.py` exercises USB removal, guest error delivery and flushed-file integrity after remount. It also tests storage journal cut points across supported transports.
- `test-qemu-uplink.py` verifies application timeout with a silent peer, route and socket behavior on link loss, and successful fresh traffic after recovery.
- Release artifacts include a benchmark for each QEMU reference. Boot time is host process launch to the UART allocator snapshot. Idle memory is allocated managed-page memory at that milestone. Storage throughput includes the filesystem and its caches. TCP throughput measures loopback with checked payloads. Power on a physical board and native NIC/disk rates require separate measurements.
- `release-metrics.py` compares runs within a matching target, QEMU executable, host and guest configuration, and workload revision. Preserve those dimensions in shared reports.

After collecting evidence, regenerate the catalog with `python scripts/compatibility-catalog.py`. CI uses `--check` to enforce profile and catalog consistency.
