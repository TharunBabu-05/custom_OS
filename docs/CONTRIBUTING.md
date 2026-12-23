# OurOS maintainer and hardware bench guide

Tharun Babu created and maintains OurOS. Anyone may read, use and change the
code under the [MIT license](../LICENSE), and contributions are welcome. Open
an issue to discuss a larger change first, then send a pull request that
passes the checks below. Report security problems privately as described in
[SECURITY.md](../SECURITY.md), not in a public issue.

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

## Code style and commits

C sources follow [`.clang-format`](../.clang-format): one statement per line,
120 columns, LF line endings, and short guard clauses such as
`if (!p) { return false; }` on one line. String literals are never split, so a
message can still be found by searching the source. The formatter is pinned to
clang-format 23.1.5 so local and CI output match. Format before committing:

```powershell
python -m pip install --only-binary=:all: --require-hashes --target build/clang-format -r scripts/ci-format-requirements.txt
python scripts/format-code.py --fix
```

Frozen hardware-only paths (below) and third-party code are not reformatted.

A formatting change keeps every C token: `scripts/proof-index.py` and
`scripts/check-commit-scope.py` compare files token by token, so a reformatted
file neither marks Pi evidence stale in the README *Hardware check* column nor
counts toward a commit's size. Keep reformatting in its own commit anyway, so
review stays readable.

Write each commit subject as `type(scope): summary` in the imperative, at most
72 characters with no final period, for example
`fix(net): derive TCP initial sequence numbers per RFC 6528`. Types are
`feat`, `fix`, `docs`, `test`, `chore`, `refactor`, `perf`, `ci`, `build`,
`style` and `revert`. The body says what changed, why, and how it was tested.

After cloning, run this once so `git blame` skips formatting-only commits
listed in [`.git-blame-ignore-revs`](../.git-blame-ignore-revs). GitHub's
blame view reads that file without setup. [`.mailmap`](../.mailmap) gives
each author one name in `git log` and `git shortlog`.

```powershell
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

Keep each commit to three subsystems or fewer, with their tests, headers and
scripts, and under 1,500 changed code lines. A subsystem is a directory such as
`kernel/process`, `drivers/storage`, `network` or `lib`.
`python scripts/check-commit-scope.py HEAD` checks the last commit's size and
subject, and CI checks every pushed commit. If a change must be larger or wider, say why in a
trailer line:

```text
Scope-Exception: one ABI change has to land in all three kernels together
```

## Documentation and build lists

[`docs/README.md`](README.md) lists every document by category and is
generated by `python scripts/docs-index.py --update`. A new document must match
a category in that script. Finished task batches and the development log live
in [`docs/history/`](history/) and are not current guidance.

The AArch64 kernel source lists and the per-file `-Os` and Armv8.0-baseline
lists are in [`scripts/kernel-sources.psd1`](../scripts/kernel-sources.psd1).
Add new kernel files there. `python scripts/check-sources.py` fails when a
kernel, driver, filesystem, network or library source is not used by any build
or test. `check-doc-sync.ps1` runs both checks.

## Tracked release archives

The 191 historical ZIPs in `image_files/` stay tracked on purpose
([ADR 0005](adr/0005-release-archives.md)). `boards/legacy-zip-allowlist.txt`
freezes that set and `check-repo-bloat.py` fails on any new `.zip` or `.img`,
so new images go to GitHub Releases through `scripts/publish-release.py`.

If the archives ever need to leave the tree, upload them to the
`legacy-archives-v1` release and retire the ones whose SHA-256 matches:

```powershell
gh release create legacy-archives-v1 --title "Legacy image archives" image_files/*.zip
python scripts/check-repo-bloat.py --retire
python scripts/check-repo-bloat.py --verify-remote
```

`--retire` downloads each asset, compares it with
`boards/archive-retirement.json`, and only for matching archives marks them
retired, removes them from the allowlist and the index (the local file stays),
and points Markdown links at the release URL. Commit the result. Shrinking
existing clones would need a history rewrite, which this project has rejected.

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
