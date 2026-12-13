# Raspberry Pi 5 release acceptance

## Verify a new release on the existing USB installation

Use the release ZIP and its detached `.manifest.json` from the same build.
The sidecar records the source revision, a SHA-256 fingerprint of the source
inputs in the build workspace, the target, the filesystem feature flags,
and the ZIP and member hashes. A dirty source stamp identifies a build
from working-tree changes over the recorded revision. Obtain the sidecar
through a trusted channel. The installer separately checks the trial
bundle's ECDSA signature with its enrolled signer.

To preserve `/data`, stage a signed update on the existing A/B USB drive.
At the monitor, run `bootslot`, `osstatus`, `datacheck`, and
`cat /data/acceptance.txt` before preparing the update. Use the opposite of
the reported active slot as the trial slot. The new sequence must exceed
the current `active_seq`. The candidate updates the kernel and acceptance
apps and sets the inactive slot to start at the monitor.

```powershell
Set-Location 'C:\Users\tharu\custom_OS'
$base = 'image_files/OurOS-Pi5-header-AB-release'
$sequence = 1 + [int](Read-Host 'Enter the active_seq printed by osstatus')
python scripts/release-manifest.py verify pi5 "$base.zip" "$base.manifest.json"
if ($LASTEXITCODE) { throw 'Release verification failed.' }
python scripts/prepare-pi5-release-trial.py "$base.zip" "$base.manifest.json" build/pi5-trial --sequence $sequence
if ($LASTEXITCODE) { throw 'Trial preparation failed.' }
```

After shutting down the Pi, connect the USB drive to Windows. Copy
`build/pi5-trial/RELNEXT.ORB` and `TRIALKEY.TXT` to the
`OUROSEXCHNG` partition. Eject the drive and boot the known-good slot.
At the monitor enter `exchange on` and `cat /exchange/TRIALKEY.TXT`.
Use the printed fingerprint as the argument to `pkgtrust`, then enter
`osupgrade boot /exchange/RELNEXT.ORB`. Wait for a staged trial. For
an installation that already has a signing key, pass `--signer` when
preparing the bundle and use its existing enrolled fingerprint.

Close the serial console. To capture the trial reboot while retaining the
monitor prompt, use your console to send `reboot tryboot` and immediately
close it so the acceptance runner can open COM3. Set `-ExpectedSlot` to the
pending slot and use the exact sentinel read from the known-good slot.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-pi5-hil.ps1 -Port COM3 -Capture build/pi5-hil/release-trial.txt -DataFormat v7 -ExpectedSlot B -ExpectedTryboot 1 -ExpectedSentinel ouros-release-acceptance-sentinel -ReleaseManifest "$base.manifest.json"
```

Follow the prompts to unplug and reconnect the direct USB keyboard and
type the verification command on it. The harness checks the boot stamp
and mounted kernel hash, firmware-selected partition and mounted slot,
storage read, PAN, child cleanup, resource counts and both sentinel reads.
It leaves the decision to commit the trial with the operator. Use the same
arguments with `-Replay build/pi5-hil/release-trial.txt` in place of
`-Port COM3 -Capture build/pi5-hil/release-trial.txt` to recheck the capture.

## Factory acceptance images

Use the [full-distribution acceptance ZIP](../image_files/OurOS-Pi5-header-distribution-health.zip)
on a spare USB drive. Flashing its disk image replaces the drive contents.
Partitions 1 and 4 contain the same header-console kernel. Partition 2 uses
checked, ownership-enabled OurFS v7 and contains `/data/acceptance.txt`.
Partition 3 holds `SLOTSTAT.BIN`, the signer fingerprint in `TRUST.TXT`,
and two signed release fixtures. The test key was generated for this image.

The full-distribution image was built from the streaming installer and trial
health changes over `07ccb21`. The [earlier release acceptance ZIP](../image_files/OurOS-Pi5-header-release-acceptance.zip)
was built from the release recovery changes over `a62a498`.

| Artifact | SHA-256 |
| --- | --- |
| Full-distribution ZIP | `2a5dcb63198f7e19a08962ccabcc68897045bf78d140d4e15be2e8dfcc9817c0` |
| Extracted full-distribution image | `236b83bda707f73847be2b550816b8373a61fe674e56a020b11028f842135217` |
| Full-distribution `OUROS.IMG` in both slots | `2aa47b865228ab565187ca2c58fbb1777079fc3075192f6c608ab3f41c8f7380` |
| Earlier release ZIP | `daf1ac0ec311f9e34cc5e28fa253c0d65c16426ec19e17858da45967ca73d24a` |
| Extracted earlier image | `66100f0d0e78171f447888f5e02b99c194306e88cbdca8d2e518ff3dd5f4e1e8` |
| Earlier `OUROS.IMG` in both slots | `81f3651732b1f78ebb73838cfb39fb7e1061f552f57ec074e32129023a3d9932` |

## UART acceptance sequence

Close any serial console before starting the Windows HIL runner. Run it
before powering on the Pi to catch the full boot banner.

```powershell
Set-Location 'C:\Users\tharu\custom_OS'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-pi5-hil.ps1 -Port COM3 -DataFormat v7 -ExpectedSlot A -ExpectedTryboot 0 -ExpectedSentinel ouros-release-acceptance-sentinel
```

Then open a UART console. All release commands run at the OurOS monitor
(`>`). At an EL0 shell prompt, use `exit` first. Enter one command at a
time and wait for the prompt.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Log proofs/pi5-release-acceptance.txt
```

```text
bootslot
osstatus
exchange on
cat /exchange/TRUST.TXT
pkgtrust b6d3675585e3ac9d7082ba2e7733218efc86442f2029f304dc31a35888f9baa3
osupgrade boot /exchange/REL2.ORB
reboot tryboot
```

After the trial reboots to B, the recovery monitor starts without storage
mounted. Initialize it and check both reported partitions and the sentinel
before committing.

```text
storageinit
datainit
bootslot
osstatus
datacheck
cat /data/acceptance.txt
```

Check for firmware partition `4 tryboot=1`, mounted `/boot` partition 4,
`state=trial active=A`, and `pending=B attempts=0`. The sentinel must read
`ouros-release-acceptance-sentinel`.

```text
oscommit boot
reboot
```

After B boots normally, verify firmware partition `4 tryboot=0`,
`state=steady active=B active_seq=2`, and stage the second release.

```text
storageinit
datainit
bootslot
osstatus
datacheck
cat /data/acceptance.txt
exchange on
pkgtrust b6d3675585e3ac9d7082ba2e7733218efc86442f2029f304dc31a35888f9baa3
osupgrade boot /exchange/REL3.ORB
reboot tryboot
```

On the A trial, check partition `1 tryboot=1`, mounted partition 1,
`pending=A attempts=0`, and the sentinel. Arm the physical watchdog only
after synchronizing the mounted volume. Leave the Pi powered and capture
the reset over UART.

```text
exit
bootslot
osstatus
datacheck
cat /data/acceptance.txt
sync
watchdog arm 10000
```

Use `exit` only if the startup shell opened. On reboot, run `storageinit`,
`datainit`, `bootslot`, `osstatus`, `datacheck`, and
`cat /data/acceptance.txt`. Expect firmware partition `4 tryboot=0`,
mounted partition 4, `state=recovered active=B active_seq=2`, a v7 PASS,
and the unchanged sentinel. Capture the watchdog arm and following boot
banner in the same log to establish the reset.

Replay the UART capture on Windows after closing the console.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-pi5-hil.ps1 -Replay proofs/pi5-release-acceptance.txt -DataFormat v7 -ExpectedSlot B -ExpectedTryboot 0 -ExpectedSentinel ouros-release-acceptance-sentinel
```

The host installer suite tests cuts before and after selector writes in
both directions. The QEMU image test covers the signed A-to-B commit and
the uncommitted B-to-A trial, including v7 integrity and sentinel readback.
QEMU selects the test slots through an emulated path.

On December 12, 2026, the Pi cold-booted the full-distribution USB image
to slot A. The live UART capture then verified firmware and mounted
`/boot` partition 4 during the B trial, committed sequence 2, and
confirmed an ordinary B reboot. A second signed release entered the
trial in partition 1. The armed BCM2712 watchdog reset the board, and
firmware selected partition 4 with `tryboot=0`. The installer reported
`recovered`, still at sequence 2. All five v7 integrity checks passed
and all five sentinel reads matched.
[Pi 5 UART transcript](../proofs/pi5-release-acceptance-2026-12-12.txt) · [Raspberry Pi firmware tryboot flow](https://www.raspberrypi.com/documentation/computers/config_txt.html#autoboot-txt)

A subsequent cold boot selected partition 4 with `tryboot=0` and mounted
`/boot` from the same partition. The hardware harness passed the USB read,
PAN, namespace, container quota and fork checks. Both v7 integrity checks
and both sentinel reads passed. All 12 child processes were reaped and
the harness found zero open files at the end.
[Slot B cold-boot transcript](../proofs/pi5-slot-b-cold-boot-2026-12-12.txt)

## Automatic health checks during signed trials

Add `ouros.trialhealth=auto` to the candidate slot's `CMDLINE.TXT` in a
signed release to opt in. The startup check requires a valid OurFS v7
volume, then runs a bounded EL0 shell pipeline and launches `HELLO.ELF`.
A successful check commits the observed trial slot. A failed check records
recovery in the installer state, prints the failing stage over UART, and
requests a reboot to the known-good slot. Ordinary boots and manual trials
use their existing paths. The physical sequence above uses manual commit.

On December 12, 2026, a Raspberry Pi 5 exercised automatic rejection and
commit from known-good slot B at sequence 2. The first signed candidate
contained a deliberately invalid `HELLO.ELF`. The shell health check failed
and rebooted the Pi to partition 4 with `tryboot=0`, retaining slot B at
sequence 2. The healthy signed candidate ran the shell pipeline and
`HELLO.ELF`, then committed slot A at sequence 3. The next ordinary reboot
selected partition 1 with `tryboot=0` and mounted `/boot` from partition 1.
All four v7 integrity checks and sentinel reads passed. UART replay reported
nine PASS lines and zero issues.
[Automatic trial health transcript](../proofs/pi5-automatic-trial-health-2026-12-12.txt)

The full-distribution test copies applications, libraries, debug symbols,
and a 5 MiB fixture through the installer into a spare QEMU NVMe image.
The installer streams file data and verifies each destination file before
publishing the initial slot state. This check still uses the target FAT32
volume's file-size and path limits.
