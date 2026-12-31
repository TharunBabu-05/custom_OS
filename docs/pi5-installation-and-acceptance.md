# Pi 5 guided installation and release acceptance

## 306 - Guided installation

Use a dedicated USB drive, microSD card or firmware-supported NVMe device with 512-byte logical sectors. Keep a verified backup of any existing installation. The guide accepts a Pi A/B release ZIP, its manifest, a detached SHA-256 signature of that manifest, and the release authority's trusted public key. Obtain the public key independently of the archive. An authorized release signer can create the signature with `openssl dgst -sha256 -sign RELEASE_PRIVATE.pem -out release.sig release.manifest.json`.

Run in an administrator PowerShell terminal. Keep the target offline while writing so Windows cannot change FAT metadata. The installer refuses system/boot disks, unsupported buses, ambiguous IDs, undersized or read-only targets, and an existing primary or backup GPT header. Windows removable-device drivers that cannot expose an offline exclusive handle require an external imaging tool and a separate exact readback. The installer writes the authenticated image prefix; sectors beyond the image are left untouched.

```powershell
$archive = 'build/phase306-310-candidate/pi5/OurOS-Pi5-header-AB-release.zip'
$manifest = $archive.Replace('.zip','.manifest.json')
$signature = 'release.sig'
$public = 'trusted-release-public.pem'
$compiler = '.dist/msys-clang/clang64/bin/clang.exe'
python scripts/install-pi5.py list
$id = Read-Host 'Exact dedicated target ID from the list'
python scripts/install-pi5.py preview --archive $archive --manifest $manifest --signature $signature --public-key $public --host-compiler $compiler --target-id $id
```

Review the four-partition layout, image digest, capacity and data impact. After backing up the dedicated device and taking it offline via Windows disk management, select the same identity again and explicitly authorize the write.

```powershell
$confirm = Read-Host 'Type the exact ID to authorize replacing the disk contents'
python scripts/install-pi5.py apply --archive $archive --manifest $manifest --signature $signature --public-key $public --host-compiler $compiler --target-id $id --confirm-id $confirm --readback build/flash-readback.img --report build/installation.json
```

`READBACK VERIFIED` means the bytes stored on the target match the signed image digest. It also verifies the source A/B layout and clean filesystem before writing. When a readback path is supplied, the capture is staged in that directory and published only after its digest and disk flush succeed. On the Pi, capture the firmware source, `bootslot`, `osstatus`, `datacheck` and `sha256 /boot/OUROS.IMG DIGEST` inside `appshell`, then `exit`, using the correct digest from the manifest. The existing USB physical verifier binds these observations to the flash readback. SD and NVMe boot acceptance requires a capture of the actual medium and firmware profile.

## 307 - Distinct-version upgrade

Begin with the verified older release at active slot A with its active sequence recorded. Populate a test account, a configured network profile, a document and a runnable application under `/data`. Record the file SHA-256 values and retain the original image/backup. Use an explicitly selected signing key for the two trial bundles.

```powershell
python scripts/pi5-version-upgrade.py prepare --old-archive $oldArchive --old-manifest $oldManifest --new-archive $archive --new-manifest $manifest --sequence 1 --signer $trialSigner --output build/version-trial
```

This prepares a bounded signed kernel and selected runtime-file upgrade, using the current ORB format (12 files, 4 MiB maximum including headers and signature). Bundles above 2 MiB require an installer or recovery image that supports the 4 MiB limit. Additional boot applications must follow their signed package/update procedures. Copy `upgrade/RELNEXT.ORB` to `/exchange/UPGRADE.ORB` and `failed-trial/RELNEXT.ORB` to `/exchange/FAIL.ORB` on the selected spare installation after shutdown. Enroll the shared fingerprint from `TRIALKEY.TXT` in each boot that stages a trial.

Capture five consecutive boots in **separate** files. Each must contain firmware `boardrev`, the kernel `Build commit` and USB boot source. At each monitor, initialize storage, data, IRQ and timer if needed. Run the following in order, using the kernel and data file hashes for that boot from the plan and fixture.

```text
bootslot
osstatus
datacheck
netprofile show
appshell
sha256 /boot/OUROS.IMG EXPECTED_KERNEL_SHA256
exit
appterm 120 /boot/LOGIN.ELF owner
sha256 /data/home/owner/document.txt EXPECTED_FILE_SHA256
sha256 /data/app.elf EXPECTED_APP_SHA256
run /data/app.elf
exit
```

| Capture | Kernel | State | Final action |
| --- | --- | --- | --- |
| 01-old.txt | Old A | steady sequence 1 | `exchange on`, `pkgtrust PIN`, `osupgrade boot /exchange/UPGRADE.ORB`, `reboot tryboot` |
| 02-trial.txt | New B | trial sequence 2 | `oscommit boot`, `reboot` |
| 03-committed.txt | New B | steady sequence 2 | `exchange on`, `pkgtrust PIN`, `osupgrade boot /exchange/FAIL.ORB`, `reboot tryboot` |
| 04-failed.txt | Old A | uncommitted trial sequence 3 | `sync`, `watchdog arm 10000` |
| 05-recovered.txt | New B | recovered sequence 2 | finish checks |

The verifier rejects identical kernel versions, wrong build stamps, wrong mounted partition/hash, missing authentication, changed network profiles/files, failed applications and missing commit/rollback commands.

```powershell
python scripts/pi5-version-upgrade.py verify --old-archive $oldArchive --old-manifest $oldManifest --new-archive $archive --new-manifest $manifest --sequence 1 --board d04171 --account owner --profile 'ethernet' --file "/data/home/owner/document.txt=$docHash" --file "/data/app.elf=$appHash" --capture build/01-old.txt --capture build/02-trial.txt --capture build/03-committed.txt --capture build/04-failed.txt --capture build/05-recovered.txt --output build/version-upgrade.json
```

## 308 - Recovery and factory reset

Use the UART or HDMI monitor to enter rescue and inspect the current boot slot. Follow [disaster recovery](pi5-disaster-recovery.md) for `storageinit`, `osstatus`, `rescue export`, offline backup and journal repair. Export a sanitized support bundle using `support export` only after writable data has been restored. Use offline disk images to avoid competing filesystem writers.

The reset command takes an offline copy of the explicitly selected installation and verifies an exact backup/restore before publishing a fresh signed factory image. It retains the original copy even when recovery diagnosis reports damaged installer state. A clean v7 data volume is required for exact backup validation. For damaged data, retain the raw disk first and follow the rescue repair procedure.

```powershell
python scripts/recover-pi5.py factory-reset build/installed.img $archive $manifest $signature $public build/pre-reset.zip build/factory-reset.img --host-compiler $compiler
python scripts/backup-v7.py restore build/pre-reset.zip build/restored.img --host-compiler $compiler
```

Flash the signed factory archive using the guided installer on the selected dedicated disk only after the backup is verified. Boot and confirm initial slot, clean data and removal of fixture files. On separate scratch media, boot the restored image and confirm the saved account, application and document hashes. Preserve other attached disks. The guided installer and reset rehearsal run against disposable files and QEMU; physical UART/HDMI confirmation is separate.

## 309 - Extended independent daily use

Follow [preview handoff](preview-handoff.md) with a second operator and a session spanning at least two hours. Save distinct evidence for setup, file editing, network, signed upgrade, backup restore and periodic desktop/input checks. Supply at least three soak captures and timezone-aware start/end timestamps. Record failures honestly. A separate host must run the existing artifact replay with full signed-install verification.

## 310 - Candidate handoff and publication gate

```powershell
python scripts/release-candidate.py build/phase306-310-candidate --sdk build/phase306-310-candidate/sdk/OurOS-SDK-v1.zip --output build/candidate-handoff
```

The generator verifies the complete four-target archive set and SDK source provenance, records release hashes, migration floors and available matching acceptance evidence. The candidate remains blocked for publication until `promote-release.py --preview` reports `PROMOTABLE` with exact-revision CI, reproducibility, physical installation, real-version upgrade, recovery/daily-use and independent replay reports. Use the updated commands in [preview handoff](preview-handoff.md).
