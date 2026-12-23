# Tasks 502–511 — Pi hardware and peripheral qualification

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

| Task | Implementation and acceptance status |
| --- | --- |
| 502 | Physical acceptance pending. QEMU passed 1920x1080 scanout, window drag and taskbar hit testing. The physical HDMI0 console and desktop visual capture have not been collected. |
| 503 | Partial. Bounded HID relative pointer and NKRO bitmap parsing support a single numbered or unnumbered report, up to 16 mouse buttons, signed axes up to 16 bits, wheel, padding and non-boot single-interface report devices. Native sanitizer tests verified ten simultaneous keyboard keys and 50,000 mutations per parser. QEMU USB2 hub keyboard/mouse reconnect, wheel, redraw and click tests passed with boot devices. Multiple report IDs, live NKRO hardware, USB3 hub topology and physical hotplug remain open. |
| 504 | Partial. The existing SuperSpeed BOT path passed 1024-byte endpoint and host-matched sector hash checks. Clean shutdown, process termination and simulated removal preserved the flushed payload in the QEMU durability suite. UASP streams and physical USB3 throughput measurement remain open. |
| 505 | Physical acceptance pending. SDHCI native open/write/batch/CMD13 flush/removal tests and the QEMU SD spare-media cut/replay/reopen suite passed, including the independent journal and data checksums. Physical UHS/HS retry behavior and power-cut capture remain open. |
| 506 | Physical acceptance pending. Native NVMe DMA/flush/shutdown and QEMU NVMe spare-media cut/replay/reopen passed. The real NVMe HAT and PCIe link/reset behavior require hardware. |
| 507 | Partial. Existing RP1 MSI-X/MIP programming, conflict detection and rollback tests passed. QEMU SMMUv3 DMA isolation passed. Cached RP1 DMA passed previously on commit `b6d669b` (`proofs/pi5-hardware-acceptance-2026-12-05.txt:25`); fresh physical MSI-X delivery and current-revision cached RP1 DMA acceptance remain open. |
| 508 | Physical acceptance pending. The native thermal curve, hysteresis, invalid-sample cooling, RTC readback, short-response and alarm recovery fixtures passed, as did GPIO/I2C/SPI/PWM restoration tests. Subsequent fixes correct `pi5_mailbox.c` 4-byte short RTC reply parsing (`message[5]` instead of `message[6]`, matching updated `tests/pi5_health_host.c`) and add the bounded `rp1i2cprobe <addr7>` monitor command in `drivers/gpio/rp1_bus.c`. A new physical fan, alarm and bus fixture run remains necessary. |
| 509 | Hardware-blocked pending Pi sink implementation. The existing QEMU HDA EDF application passed two-stream playback and non-silent PCM validation. `kernel/core/platform_health_commands.c` reports `HDMI playback controller unavailable.`; HDMI MAI or RP1 I2S/PWM PCM output requires physical Pi hardware and datasheet-verified backend validation. |
| 510 | Partial. HCI command status errors are handled, and the bounded `btscan` monitor command performs BD_ADDR and passive BLE scan with stale-FIFO drain, wall-clock-accurate spin guards, `BT_HCI_RESTORE` error propagation and scan-disable cleanup. Host and QEMU simulated UART peers exercise command exchange and report parsing; the host fixture also rejects malformed reports. Patchram (`.hcd`), inquiry, pairing/L2CAP and physical scan acceptance remain open pending hardware. |
| 511 | Partial. BCM283x SDHCI now supports opt-in writable data storage. The new Zero 2 W image contains a 64 MiB v7 partition with checked path-copy extents. QEMU raspi3b verified two boots, synchronous writes, persistence and independent SD image content checksums. The evidence checker accepts matching reboot captures and validates an offline v7 readback. Physical boot and four-core SMP remain open. |

## Local evidence

- Native USB, Bluetooth, RP1, SDHCI, watchdog/NVMe, Pi health and GPIO bus suites.
- QEMU USB2 hub hotplug, USB3 BOT, 1080p desktop, HDA EDF and SMMUv3 isolation.
- QEMU storage durability across USB2, USB3, VirtIO, SDHCI and NVMe. The matrix is generated at `build/batch5-durability/matrix.json`.
- Zero 2 W image and manifest generated under `build/batch5-zero2w/`. Firmware bytes are hash-checked against the pinned revision. The image is a candidate for physical acceptance.
- P2 evidence regression tests, frozen ABI and classified historical captures.

Follow [P2 physical platform acceptance](../p2-platform-acceptance.md) for the remaining UART, storage-readback and display evidence. The hosted GitHub Actions workflow and fresh physical acceptance are pending.
