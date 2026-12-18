# Raspberry Pi 5 release handoff

Use the [current Pi 5 A/B candidate](../image_files/OurOS-Pi5-header-AB-release-gates.zip)
and its [detached manifest](../image_files/OurOS-Pi5-header-AB-release-gates.manifest.json).
The factory sequence below starts at slot A, sequence 1. Flashing replaces the USB drive's
contents. If this is your only boot drive, back it up before flashing. Start
the UART capture before powering on the Pi. Use a new log for each test and
enter monitor commands at the `>` prompt.

```powershell
New-Item -ItemType Directory -Force build/pi5-handoff | Out-Null
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Log build/pi5-handoff/ab.txt
```

Before the first boot, read back the flashed USB drive through your disk
imaging tool. Save exactly the first `payloads[release.disk].bytes` bytes
as `flash-readback.img`. The manifest's disk member gives the expected
image size, and the verifier checks the readback SHA-256 before accepting
any UART evidence. Keep the same boot drive through the sequence. Record
the firmware `boardrev` line before each boot banner.

## USB A/B cold boot, commit and watchdog fallback

For each of the five boots below, run the following monitor checks. If EL0
started automatically, enter `exit` first. If storage is not mounted, run
`storageinit` and `datainit` before the checks.

```text
bootslot
osstatus
datacheck
appshell
```

In the shell, run these commands and substitute the current partition's
`boot_kernels` SHA-256 from the detached manifest for `KERNEL_SHA256`.
Use the following PowerShell commands to generate both exact shell commands.

```powershell
$manifestPath = 'image_files/OurOS-Pi5-header-AB-release-gates.manifest.json'
$release = Get-Content -Raw -LiteralPath $manifestPath | ConvertFrom-Json
$partition = '1' # Use '4' for slot B.
$sentinel = "ouros-release-acceptance-sentinel`n"
$sha = [System.Security.Cryptography.SHA256]::Create()
try {
    $digest = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($sentinel))).Replace('-', '').ToLowerInvariant()
}
finally { $sha.Dispose() }
"sha256 /boot/OUROS.IMG $($release.boot_kernels.$partition)"
"sha256 /data/acceptance.txt $digest"
```

Enter both generated commands and then `exit`. Check the firmware partition
and the mounted `/boot` partition separately.

| Boot | Expected firmware and mounted slot | Installer state | Action after the common checks |
| --- | --- | --- | --- |
| Cold boot | Partition 1, A, `tryboot=0` | Steady at sequence 1 | Run `exchange on` and `cat /exchange/TRUST.TXT`. Run `pkgtrust` with the printed fingerprint, then `osupgrade boot /exchange/REL2.ORB` and `reboot tryboot`. |
| Healthy trial | Partition 4, B, `tryboot=1` | Active A, pending B, staged sequence 2 | Run `appterm 10 /boot/HELLO.ELF`. After it exits successfully, run `oscommit boot` and `reboot`. |
| Committed boot | Partition 4, B, `tryboot=0` | Steady at sequence 2 | Run `exchange on` and enroll the same fingerprint from `/exchange/TRUST.TXT` for this boot. Run `osupgrade boot /exchange/REL3.ORB` and `reboot tryboot`. |
| Uncommitted trial | Partition 1, A, `tryboot=1` | Active B, pending A, staged sequence 3 | Run `sync` and `watchdog arm 10000`. Leave the Pi powered and keep recording until it resets. |
| Recovered boot | Partition 4, B, `tryboot=0` | Recovered at sequence 2 | Finish the common checks, then close the UART console. |

```powershell
python scripts/pi5-release-proof.py build/pi5-handoff/ab.txt "$manifestPath" --lifecycle
```

## Ethernet and Wi-Fi failover

Use the [same-destination route sequence](p2-wired-acceptance.md#route-selection).
Choose one echo host reachable through both gateways. A direct cable with
just the DHCP fixture cannot provide that path. Write the UART log to
`build/pi5-handoff/routes.txt`. On the echo host, run the following command
before each of the three half-close tests, updating `$piSource` to match that
phase's `netroute` output. Set `$peer` to the echo server's IPv4 address.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/tcp-echo.ps1 -BindAddress $peer -PeerAddress $piSource -Port 4041 -WaitForClientFin | Tee-Object -FilePath build/pi5-handoff/echo-host.txt -Append
```

Use a separate host terminal for the held connection. Run the same echo
script with `-Hold -TimeoutSeconds 35` in place of `-WaitForClientFin`.
Pull Ethernet when TCPCHK prints its connected marker. Let the hold
listener exit before starting the next echo on port 4041. Keep the DHCP
service running while reconnecting and wait for a fresh wired lease.

```powershell
python scripts/verify-p2-platform.py routes build/pi5-handoff/routes.txt --peer $peer --host build/pi5-handoff/echo-host.txt
```

## Spare microSD and NVMe recovery

Use the [marked spare-media procedure](p2-platform-acceptance.md#sd-and-nvme-interrupted-write-recovery).
Keep the Pi booting from USB. Use a dedicated microSD or an NVMe behind a
firmware-enabled Pi 5 M.2 HAT, and back up any content before writing the
fixture. Only interrupt power after the `CUT READY` and flush lines.

On the recovery boot, capture `resinfo` before recovery and again after it.
For SD, run `sdcut recover` between the two samples. For NVMe, run
`pcienvme attach`, `nvmecut recover` and `pcienvme detach` between them.
After shutdown, save a read-only raw copy of the recovered spare using your
disk-imaging tool. A copy of its first 2 MiB is sufficient. Keep the MBR
and partition bytes in the copy. Replay evidence and inspect the copy
without repair or further replay.

Run `bootslot` and the generated kernel SHA-256 command before the cut
and again on the recovery boot. Close the shell before running the
storage commands. Use the firmware-reported boot partition to select
the expected kernel hash.

```powershell
$compiler = '.dist/host-gcc15/mingw64/bin/gcc.exe'
python scripts/verify-p2-platform.py sd build/pi5-handoff/sd-cut.txt build/pi5-handoff/sd-reboot.txt --disk build/pi5-handoff/sd-readback.img --host-compiler $compiler
python scripts/verify-p2-platform.py nvme build/pi5-handoff/nvme-cut.txt build/pi5-handoff/nvme-reboot.txt --disk build/pi5-handoff/nvme-readback.img --host-compiler $compiler
```

## HDMI, keyboard and mouse

Run the [1080p framebuffer sequence](p2-platform-acceptance.md#hdmi-desktop-at-19201080)
through the first `desktop stats`. Leave the desktop running. Use
`usbkbd auto` and `usbmouse auto` to enable input if needed. For each device,
capture a status sample while active, another while unplugged, and a third
after reconnect. Use `usbkbd` for the keyboard and `usbmouse` for the mouse.
Type `echo usb-keyboard-reconnected` on the USB keyboard. Move and click
with the mouse while recording the display. Record wheel behavior if the
mouse reports a wheel in boot protocol. Finish with
`desktop stats`, `desktop off`, `storagetest` and `datacheck`.
Record the same `bootslot` and kernel SHA-256 checks as for the spare-media
test. Include a window resize and a successful mouse click after reconnect
in the video.

```powershell
python scripts/verify-p2-platform.py hdmi build/pi5-handoff/hdmi.txt --visual build/pi5-handoff/hdmi.mp4
```

Review the video for 1080p output, visible pointer and keyboard interaction,
a resized window, and redraw after reconnect. Pass `--reviewed-resize`
only after reviewing the recording. The verifier checks the UART and
hashes the recording. Visual behavior requires the review.

## Bind the capture to the release

Generate a capture kit in a new directory before connecting the Pi. It
contains the expected digests, output filenames, UART launcher and
candidate-specific replay command.

```powershell
$base = 'image_files/OurOS-Pi5-header-AB-release-gates'
python scripts/pi5-acceptance.py kit "$base.zip" "$base.manifest.json" --output build/pi5-capture-kit
```

### Recovery diagnostics and target preflight

On the rescue monitor, select **D** and press Enter. Use `rescue menu` to
open the same menu from a regular monitor. The output between the
`RECOVERY DIAGNOSTICS` markers can be saved in the existing UART log.
The HDMI mirror displays the same report when a framebuffer is available.
The report reads installer state and the volume header without mounting
the data partition or reconciling a pending trial. A detected volume
format establishes the header type. Use the separate integrity check
for a complete filesystem assessment.

Use the image SHA-256 in the detached manifest to run the read-only
target preflight. With no target ID, it lists eligible identities and
requires an explicit selection. Windows disk inventory and raw readback
may require an elevated terminal. Pass `--readback` after imaging to
verify the bytes written. Tests can use regular images via repeated
`--fixture` arguments, with the fully resolved file path as the ID.

```powershell
$release = Get-Content -Raw "$base.manifest.json" | ConvertFrom-Json
$sha = $release.payloads.($release.disk).sha256
python scripts/recover-pi5.py preflight $release.disk --image-sha256 $sha
$id = Read-Host 'Exact ID of the intended spare drive'
python scripts/recover-pi5.py preflight $release.disk --image-sha256 $sha --target-id $id
# Run after imaging the spare drive.
python scripts/recover-pi5.py preflight $release.disk --image-sha256 $sha --target-id $id --readback
```

Pass the actual firmware board revision and list the attached devices.
This example uses microSD. For NVMe use `--medium nvme` and the NVMe logs
and readback. Scenario arguments can be added as tests finish. The report
identifies any pending checks and the process returns failure while the
physical suite is incomplete.

```powershell
$base = 'image_files/OurOS-Pi5-header-AB-release-gates'
$capture = 'build/pi5-handoff'
$compiler = '.dist/host-gcc15/mingw64/bin/gcc.exe'
python scripts/pi5-acceptance.py physical "$base.zip" "$base.manifest.json" `
  --report "$capture/physical.json" --flash-readback "$capture/flash-readback.img" `
  --board-revision d04171 --peripheral 'USB boot drive, keyboard, mouse, HDMI display, spare microSD' `
  --ab "$capture/ab.txt" --medium sd --device 'Replace with spare-card model and capacity' `
  --cut "$capture/sd-cut.txt" --reboot "$capture/sd-reboot.txt" --spare-image "$capture/sd-readback.img" `
  --hdmi "$capture/hdmi.txt" --visual "$capture/hdmi.mp4" --reviewed-resize --host-compiler $compiler
```

## Release qualification

The clean-directory replay checks the transported ZIP and sidecar, checks
the factory partition layout, and verifies an exact OurFS v7 backup restore.
An optional AArch64 QEMU test kernel exercises the signed installer and
recovery sequence against a disposable copy of the release. The replay
uses its own report and leaves the original archive intact.

```powershell
python -E -s scripts/pi5-acceptance.py replay "$base.zip" "$base.manifest.json" `
  --host-compiler $compiler --qemu-kernel build/handoff-test/kernel.bin `
  --report "$capture/replay.json"
```

The current candidate targets Pi 5 with the header UART and USB boot.
The local clean-directory replay passed archive verification, backup
restore and signed installation in QEMU. Physical release qualification
remains pending the cold boot, watchdog fallback, spare-media and HDMI
captures. The replay was on the same Windows host in a new directory.
The other architecture archives require their own matching release set.

### Promotion

Use the CI qualification report, the separate Pi 5 physical report and
the independent replay report from a different machine. Supply the
producer's host ID from a local replay report. Compare these reports from
trusted operators and CI artifacts. The host ID is a machine-name digest
and serves as a consistency check. Reports expire after 30 days.

```powershell
$producerHostId = (Get-Content -Raw "$capture/replay.json" | ConvertFrom-Json).replay_host_id
python scripts/promote-release.py "$base.zip" "$base.manifest.json" `
  --ci build/release-summary/qualification.json --physical "$capture/physical.json" `
  --replay "$capture/independent-replay.json" --producer-host-id $producerHostId `
  --output build/release-promotion
```

The command writes `promotion.json` and `handoff.md` with the verdict,
target capabilities, installation paths and blockers. A blocked candidate
returns a nonzero exit status and leaves its release files intact.

The CI summary publishes `qualification.json` with per-target correctness,
latency samples, exact compiler and linker versions, filesystem features,
and image and archive hashes. It binds test results to the verified release
files and requires every named CI job to pass. The Pi 5 physical acceptance
procedure above is a separate requirement.
