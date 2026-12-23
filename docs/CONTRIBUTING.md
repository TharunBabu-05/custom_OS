# OurOS maintainer and hardware bench guide

## Start from a clean checkout

Clone the repository with Git and work from its root. Use Python 3.12, Git for Windows, Node.js (required by the Windows verification scripts and SDK/web test helpers) and the native host compiler from the [Windows setup guide](windows.md). Run the setup script to fetch and verify the pinned Arm toolchain and QEMU. The release BOM records the verified build-tool digests and firmware pins.

```powershell
git clone https://github.com/TharunBabu-05/custom_OS.git
Set-Location custom_OS
Get-Command python, git, node
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/setup-windows.ps1
python scripts/syscall-abi.py
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/check-doc-sync.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify-proof.ps1 -All
python scripts/replay-ci.py --job documentation-evidence --offline --output build/onboarding-docs
```

With the Clang64 compiler installed, set `OUROS_CLANG` to its full path and place its `bin` directory on `PATH` so the ASan runtime DLL is discoverable. Run `python scripts/fuzz-parsers.py --runs 10000` for the bounded native parser sweep. For kernel or ABI work, run the Windows workflow replay and the relevant QEMU group from an exact checkout. [Workflow replay](../scripts/replay-ci.py)

## Change a syscall or add an application

For a compatible syscall addition, append an explicit ID in `include/user_abi.h`, wire the target implementation and update the current ABI table through the procedure in [the ABI decision](adr/0001-syscall-abi.md). Run the ABI checker and include an EL0 verification of valid and rejected inputs.

Put a new application in `user/applications` and register its name in `scripts/build-apps.ps1`. Build it with `-Only NAME`, verify the ELF permissions and exercise its normal monitor or shell entry point. Update the documented application and syscall counts when they change, then rerun `check-doc-sync.ps1`.

## Run the bench and record evidence

Use a dedicated USB drive or microSD and verify the intended disk by model, size and stable identifier before flashing. Compare the image digest with its manifest before the first boot. The Pi 5 release uses the matching RP1 header UART profile. The Zero 2 W uses a dedicated microSD and its own PL011 pinout. [Pi 5 install and rollback](pi5-installation-and-acceptance.md) · [P2 storage and Zero 2 W](p2-platform-acceptance.md)

Start `scripts/serial-console.ps1` before power-on and preserve the build stamp, board identity, commands and output. Keep photos or readback images as acceptance artifacts. Classify the UART transcript in `proofs/captures.json` with its normalized SHA-256 and note any failed attempts. Link it from the scoped feature row, then regenerate and verify the catalog.

```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
$uart = Read-Host 'COM port for the connected USB-to-UART adapter'
New-Item -ItemType Directory -Force build/bench | Out-Null
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port $uart -Log build/bench/uart.log
```

On Linux or macOS, capture at 115200 8N1 without flow control to `build/bench/uart.log` using `screen /dev/ttyUSB0 115200` (or `/dev/ttyACM0`, `/dev/cu.usbserial-*`) or `picocom -b 115200 -f n --imap lfcrlf /dev/ttyUSB0 | tee build/bench/uart.log`.

After closing the capture and adding its catalog entry, run the archive checks.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify-proof.ps1 -All -Update
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify-proof.ps1 -All
```

## Work without hardware

The README feature table has a **Hardware check** column, generated from
`docs/proof-coverage.json`. It shows the build commit of each feature's newest
physical capture and how many files that feature depends on have changed
since. A bold count means the current code has not been run on hardware. Run
`verify-proof.ps1 -All -Update` after each change so the column stays current.

While no Pi 5 is available, the Pi-only drivers listed in
[`docs/hardware-freeze.json`](hardware-freeze.json) are frozen. Nothing in QEMU
or the host suites exercises their hardware paths. CI fails when a commit after
the freeze point touches one of them. Check before committing:

```powershell
python scripts/check-hardware-freeze.py
```

To make a frozen change anyway, for example together with a new Pi capture,
add the commit to `approved` with the reason. To lift the freeze after a
physical run, empty `paths`.

## Stage a candidate release

Build and verify the four target archives plus the exact matching SDK. Review the qualification, then stage `release-sbom.json` and `SHA256SUMS.txt`. Perform a dry-run rehearsal with `python scripts/publish-release.py publish <release_dir> <summary_dir> --output <staging_dir> --tag <tag> --dry-run` (passing `--sdk <path>` when the SDK ZIP lives outside `<release_dir>`) before the hosted tag workflow. Promotion requires the matching CI result, independent replay and physical acceptance evidence. [Release procedure](portable-release.md) · [Archive policy](adr/0005-release-archives.md)
