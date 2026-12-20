# OurOS 1.0 preview handoff

**Verdict — blocked pending independent acceptance and physical Pi 5 evidence.**

Local QEMU checks covered keyboard-driven setup, serial resume after a
forced restart, network selection, and authenticated desktop login.
The three QEMU targets booted their previous release, upgraded against
the same data volume, and booted the previous release again. The Pi 5
A/B package passed simulated signed installation, interrupted staging,
fallback, and signer rotation. On the physical Pi 5, the clean preview build
`f385bb78c4a8` passed serial setup with the offline choice, signed slot B commit,
ordinary reboot and watchdog rollback from an uncommitted slot A trial. OurFS
passed its checks and the existing account and file survived rollback. The
network profile remained unset, as expected for offline setup. See the
[Pi 5 UART excerpts](../proofs/pi5-preview-uart-2026-12-19.txt).

Formal Pi 5 qualification still needs an exact pre-boot readback, a continuous
five-boot capture with both hashes on each boot, HDMI/HID and spare-media
recovery evidence. Windows added FAT32 system metadata to the tested drive.
Hosted qualification, independent replay and second-operator daily-use
observations also remain pending.

The local Pi 5 acceptance ZIP and QEMU archive pairs below were
built from working-tree inputs with SHA-256
`f87a6d48346d1e909444864774624e88777d07468d33e1d092eb7fa07b70c13a`.
They are development candidates awaiting clean-revision CI.

| Artifact | SHA-256 |
| --- | --- |
| Pi 5 acceptance ZIP | `e1cf78d07469fe1713ca1c90e1bd314826075db89d0e003deefa32318b36db53` |
| Pi 5 uncompressed disk | `ed7d2d42550fb50b51a0350f9be21357483cd0f78ed0e801ae90249fd15a317d` |
| Pi 5 detached manifest | `2b7408b8a32aceddb67172484f30cc314c22d9cc00bb37e2bca94f031110b7e0` |
| Pi 5 stable disk bytes outside exchange, from either staged root | `9d0599d6cc89187c69bf1167de18febe07b559ed6da366575891dcccce96f967` |
| AArch64 ZIP from either staged root | `b87dfe3665f5b4bc45aab4576f45a3e023626ccf6a28183d31f554789468072f` |
| RV64 ZIP from either staged root | `b67d36f8b9f4c5702fb1d158ebfabe62b9413271985a06ed1b125e5f040e508f` |
| x86_64 ZIP from either staged root | `25f0adc9862649bb109f557653d61bce8c4efb0a291d1d567bcac1673d19082a` |

## Installation and first boot

- On Pi 5, use the [release handoff](pi5-release-handoff.md) to verify the
  exact flash readback, test the A/B boot transitions, and recover a failed
  trial. Boot a dedicated USB drive. The physical qualification procedure
  covers UART, HDMI, and spare-media recovery.
- On AArch64 and RV64, use the matching release kernel and disk with QEMU
  `virt`. Use the packaged x86_64 QEMU launcher for x86_64.
- On a fresh ownership-enabled OurFS v7 volume, choose **4 first-boot
  setup** in the boot menu or type `setup` in the monitor after mounting
  storage. Use either the serial console or the HDMI keyboard. Setup
  reserves the first account at UID/GID 1000, creates its private home,
  and asks for the network choice. Choose `ethernet`, `wifi SSID`, or
  `offline` on Pi 5. Use `qemu` with the emulated NIC. Credentials
  are entered separately and remain outside the setup state. To resume
  after a restart, choose the same menu item or run `setup` again.
- The final prompt can start authenticated desktop login. Later, use
  `desktop login NAME` and `netprofile apply` to launch or reconnect.
  Use `datawrite on` from the monitor on later boots when you need to
  edit files. Existing installations retain their prior boot path.

## Migration floor

The QEMU release checks use the following explicit source archives
from `image_files`. They preserve the existing /data volume, verify the
result with the candidate, and boot the previous kernel and boot
partition again against the same data.

| Target | Baseline |
| --- | --- |
| AArch64 | `OurOS-QEMU-AArch64-sdk-delivery.zip`, source `b983dcd76764b5484b7c97a43e980033c01396a8` |
| RV64 | `OurOS-QEMU-RV64-release.zip`, verified with its detached manifest |
| x86_64 | `OurOS-QEMU-x86_64-release.zip`, verified with its detached manifest |
| Pi 5 | The same-kernel signed A/B fixture preserved an existing account and file across physical rollback on OurFS v7. A physical upgrade from a previous release remains pending. |

The AArch64 fixture also reopens a copied executable, an authenticated
account, a saved network profile, and a configuration file after upgrade
and rollback. Earlier filesystem formats and Pi 5 hardware outside the
physical evidence set are outside this migration claim.

## Build and acceptance evidence

Use `scripts/reproduce-release.py --output build/preview-rebuild` to
rebuild each target in two staged roots on the same host with the same
toolchain. A separate-machine replay remains part of the release gate.
The build comparison report records the source
snapshot, toolchain identities, payloads, and archive hashes. QEMU ZIPs
are compared byte for byte. The Pi test uses fresh disposable signing
fixtures and requires matching disk bytes outside that exchange
partition. Both Pi packages independently verify their signed fixtures.

Prepare and review a daily-use run with the current ZIP and its detached
manifest. Replace the example operator and producer names with the
actual people. Keep each capture under the kit directory, enter its
relative path under the relevant check, and write the result and any
issue in the observation file. Preserve the artifact identity fields.

```powershell
python scripts/daily-use-acceptance.py prepare $archive $manifest --producer producer-name --output build/daily-kit
python scripts/daily-use-acceptance.py review $archive $manifest --producer producer-name --operator reviewer-name --observations build/daily-kit/observations.json --output build/daily-report
python scripts/promote-release.py $archive $manifest --preview --ci $ciReport --physical $physicalReport --replay $replayReport --daily-use build/daily-report/daily-use.json --version-upgrade build/version-upgrade.json --installation build/installation.json --producer-host-id $producerHostId --output build/preview-verdict
```

The generated handoff contains the verified archive and image SHA-256
values and the verdict for that exact candidate. Preview promotion
requires the task 211 evidence, reproducible target builds, and complete
daily-use observations from the second operator, an explicit signed installation readback, and a distinct-version upgrade with watchdog fallback. See [guided installation and acceptance](pi5-installation-and-acceptance.md).
