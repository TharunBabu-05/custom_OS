# Phase 32 Storage and apps

## Mount inventory and AArch64 file handles

`/proc/mounts` lists the root, mounted boot and data volumes, the optional
exchange volume, virtual backends, and named overlays. Its `refs` field
counts open file descriptions that hold the mount. Auxiliary mount lookup
uses the longest component-aligned path. Unmounting an auxiliary volume
with an open reference or a nested mount returns busy.

The AArch64 regular-file table allocates 16-slot slabs as needed, up to
128 kernel handles shared by all tasks and their mapping pins. Empty
trailing slabs return to the heap. The old `FD_LIST` record still reports
at most 16 legacy handles, and numbered descriptor tables keep their
existing limits.

## Host SDK and verified package deployment

The host SDK archive contains the user ABI headers, per-target static
libraries and linker scripts, a cross-compiler driver, and a sample.
The same extracted sample runs in QEMU on AArch64, RV64, and x86_64.
AArch64 also provides the POSIX entry point and wrappers. The mapping
tests cover anonymous private memory, private file copies, shared
file writeback, and synchronous flushes. RV64 and x86_64 ship the native
OurOS runtime interface.

The upstream application fixture builds inih r62's unmodified
`ini_dump.c` with its C parser against the extracted SDK. The QEMU
port test compiles the upstream file-based test and compares its complete
default-mode output with `baseline_multi.txt`. The signed fixture carries
the upstream BSD license. The source tarball SHA-256 is
`9c15fa751bb8093d042dae1b9f125eb45198c32c6704cd5481ccde460d4f8151`.
[inih r62](https://github.com/benhoyt/inih/tree/r62)

The package installer checks payloads in the inactive slot and flushes them
before staging and syncing the replacement index. A single atomic publish
then selects the new payload set. An interrupted install before publication
leaves the previous index authoritative. Application configuration belongs
in an independent path on `/data`, outside the managed package slots.

At the monitor, `pkgservice NAME UID GID PAGES MASK [arguments]` verifies the
installed release and starts it with a nonzero numeric user and group, a
charged-page budget, and the supplied permission mask. The service keeps
those settings on restart. The package slot remains reserved while the
service configuration references it. Use `svc stop` and `svc forget` before
removing its package. This supervisor configuration lives in memory.

`scripts/test-sdk-delivery.py` runs the SDK sample, POSIX behavior checks,
upstream baseline, signed deployment, service restart, and interrupted
package publication on regular QEMU images. It also verifies the
application's configuration after reboot.

## Build and serve signed packages in OurOS

`pkgbuild build MANIFEST KEY /data/NAME.opkg` builds a gzip-compressed,
P-256-signed repository (`OUROSRP1` or multi-arch `OUROSRP2`). Each release lists
up to four files and three dependencies. A v1 catalog holds up to eight releases
and a v2 catalog holds up to 16 releases, with up to 48 KiB per member and
64 KiB for the uncompressed catalog. The output also has to fit the mounted
volume's file limit. Releases may declare `arch` (`any`, `aarch64`, `x86_64`, or
`riscv64`) either inline (`package NAME VERSION ARCH`) or via an `arch ARCH`
line; the builder validates host-architecture or `any` `main.elf` binaries with
the kernel's ELF parser and checks `e_machine` for foreign-architecture ELFs.

The manifest is line-based. Quoted paths may contain spaces.

```text
package demo 1 aarch64
requires support 1
file main.elf /data/demo.elf
file guide.txt /data/guide.txt
package support 1
arch any
file assets.txt /data/assets.txt
```

```text
pkgbuild keygen /tmp/demo-signing.key
run -t 90 /boot/PKGBUILD.ELF build /data/demo.manifest /tmp/demo-signing.key /data/demo.opkg
pkgbuild inspect /data/demo.opkg
pkgbuild discover /tmp/demo-signing.key /data/DISCOVER.SIG aarch64:/demo.opkg:/data/demo.opkg
bg 30 /boot/PKGBUILD.ELF serve 7080 /data/DISCOVER.SIG /data/demo.opkg
```

`keygen` creates a new private file on a filesystem that enforces file modes.
The key in `/tmp` lasts for the current boot. `inspect` verifies and lists the
releases and architectures in a signed `.opkg` catalog. `discover` builds a
signed `OUROSIX2` discovery index mapping up to eight target architectures
(`ARCH:HTTP_PATH:LOCAL_FILE`) to catalog SHA-256 digests and sizes; `scripts/build-repository.py`
supports the same `--v2` catalogs and `--discovery-out` indexes on the host.
`serve` opens a TCP listener for up to four verified `.opkg` or index files and
serves their exact filenames over HTTP (requiring an active TCP session).
The package's ECDSA signature is checked by the recipient against a trusted
public-key fingerprint. The builder prints that fingerprint and the SHA-256
of the compressed download. HTTPS `pkgget` accepts `.opkg`, `.OPR`, and `.SIG`
downloads, checks the supplied SHA-256 before saving them, and `pkgget discover`
fetches and verifies a signed `DISCOVER.SIG` against a pinned signer fingerprint,
selects the host architecture (falling back to `any`), and downloads the matching
catalog.

At the monitor, `pkgtrust FINGERPRINT` pins the signing key, `pkglist /data/demo.opkg`
lists signed catalog releases with their architectures, and
`pkginstall /data/demo.opkg demo 1 [/data/DISCOVER.SIG]` installs the matching
host-architecture (or `any`) release and its dependencies on `/data` v5 or v7.
`pkgstart demo` starts the installed ELF. Existing `.OPR` repositories use the
same trust and installation commands.

## Host v6 extent images

`scripts/data-v6-extents.ps1` creates a sparse `.v6extents` file under
`build/` with 2–64 GiB of logical capacity. It can import a host tree or a
verified v4/v5 backup, append a generation, and inspect the latest complete
generation. Inspection reports paths, kinds, lengths, extent counts and file
SHA-256 hashes. The current format allows 4096 entries and streams file data
through a 64 KiB buffer. Files may span multiple extents. Each retained
generation uses its own payload blocks.

The format uses 4096-byte blocks and little-endian fields. Blocks 0 and 1
contain identical `OUROSE06` superblocks with the block size, slot count,
volume block count, slot block count, allocation bitmap length, and first
payload block at offsets 8, 12, 16, 24, 28 and 32, respectively. A SHA-256 of
the first 64 bytes sits at offset 64. Four equal metadata slots follow the
superblocks. Each has a header block and room for the volume allocation
bitmap plus up to 2 MiB of entries.

Generation `g` uses slot `(g - 1) % 4`. Its `OUROSX06` header stores the
64-bit generation, 32-bit index length, 32-bit entry count and 64-bit used
block count at offsets 8, 16, 20 and 24. The index and header SHA-256
digests begin at offsets 32 and 64. The index starts with one bit per
volume block, with least-significant bits first in each byte. Each entry
has a 16-bit path length, 16-bit kind (file 1, directory 2), 32-bit extent
count, 64-bit byte length and 32-byte content digest. The relative ASCII
path and the extent list follow. An extent is a 64-bit starting block and
a 32-bit block count. Directories carry zero content, extents and digest.

The writer reserves extents outside every retained generation, flushes
retired headers, then flushes the payload, index and new commit header in
that order. Inspection checks both superblocks, validates paths and parents,
checks extent bounds and overlaps, reconciles the bitmap and hashes file
contents. It selects the highest complete generation. The extent image
layout is separate from the earlier `.v6img` prototype described below.

The host suite covers v4/v5 archive imports, 132 entries, a multi-extent
file over 16 MiB, a read at the final block of a 3 GiB image, superblock
fallback, slot wrap and corrupt-checkpoint recovery.

    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-data-v6-extents.ps1

## Read-only v6 kernel mount

The kernel recognizes the same v6 layout inside a 2–64 GiB MBR type-DA
partition. It verifies the mirrored superblocks, then checks generations
from newest to oldest until it finds a valid index and payload. Mount and
`datacheck` hash file contents, so their time grows with stored bytes.
`datacheck` rereads all four slots and reports the matching mounted
checkpoint. Read failures abort verification. A checkpoint with inconsistent
metadata or content permits fallback to an older complete generation.

The VFS mounts v6 as read-only `/data` by default. Directory listing and
file statistics report 64-bit file sizes. The existing descriptor offsets
support streaming reads for files up to 4 GiB minus one byte. Use the host
extent tool for v4/v5 archive import. The kernel archive commands still
serve the earlier formats.

The QEMU test uses a scratch disk built from three host tool generations.
It checks directory listing above the v5 node limit, streaming across an
extent boundary, read-only enforcement on USB, and fallback after allocation
map, payload and superblock corruption. The fallback run uses read-only
virtio.

    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -ExtentsV6 -Image build/rpi5-header/OurOS-Pi5-header-experimental-sd.img

## Writable v6 transactions

At the monitor, `datawrite on` enables synchronous updates for the mounted
v6 partition after a successful device flush. Each reboot starts read-only.
The writer supports file creation, replacement, positioned writes and
truncate, directory creation and removal, and atomic file rename and
replacement. Updated file contents are limited to 1 MiB per file. Existing
larger files can still be read or renamed.

An update reuses the extent records of unchanged files and reserves the
payload blocks referenced by the retained checkpoints. It flushes and reads
back the retired slot header, then writes and verifies the changed file
and the new index in that order. The new commit header is published, flushed,
and read back last. An I/O failure latches the write error and keeps the old
view in memory. The next mount selects the latest complete checkpoint. An
error during publication can leave a complete new checkpoint on disk.

The native test checks drop, torn-write, and ambiguous-completion outcomes
at each sector write and flush boundary for one update. It also checks a
failed final header read, deliberate prepublication interruption, and a
successful update after remount. The QEMU suite exercises the monitor and
descriptor paths on emulated USB and rereads the result with both read-only
virtio and the independent PowerShell inspector.

    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-data-v6-writes.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -ExtentsV6Write -Image build/rpi5-header/OurOS-Pi5-header-experimental-sd.img

The existing `datacut` spare-media guard also applies to v6. A test volume
needs the exact boot marker described below and a `/data/cut32.txt` file
containing `before-cut`. The command stages and verifies the replacement
payload and index, then stops before publishing the commit header.

### Pi v6 spare-media acceptance

`image-rpi5.ps1 -Console header -DataVersion 6 -SpareRecoveryTest` builds
a sparse bootable disk image with a 2 GiB v6 data partition. The builder
imports the included v4 archive into generation 1 and places `CUTTEST.TAG`
on the FAT32 boot volume labeled `OUROSV6CUT`. Its verifier compares every imported path and
content hash against the archive and extracts the boot files independently.
For a normal v6 image, omit `-SpareRecoveryTest`. An optional `-DataBackup`
supplies a verified v4 or v5 archive for the initial checkpoint.

The build prints the exact image path. Flash it only to a designated
spare drive because a full image replaces both partitions. Use the
Windows host tool to inspect the v6 partition in the regular image file.
Windows shows the `OUROSV6CUT` label after flashing and mounting the
spare's FAT32 partition. A blank spare or a spare with an older image
will have a different label.

    $build = powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 6 -SpareRecoveryTest -KeepBuildFiles
    if ($LASTEXITCODE -ne 0) { throw 'Spare image build failed' }
    $image = ($build | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1).Substring(7)
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/data-v6-extents.ps1 -Image $image -Disk
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -ExtentsV6Cut -Image $image

After booting the spare, exit the shell and run `datainfo` at the Pi
monitor. Continue only when it prints `/data: OurOS extents v6 read-only`.
After initial verification, `datacheck` should show checkpoint 0 at
generation 1, and `cat /data/cut32.txt` should print `before-cut`.

    datainfo

    datacheck
    cat /data/restore.txt
    cat /data/cut32.txt
    datawrite on
    datacut

Disconnect the Pi's power only after `CUT READY`. Reconnect power with
the same spare, exit the shell and run:

    datacheck
    cat /data/cut32.txt
    datawrite on
    write /data/after-cut recovered
    datacheck
    poweroff

The first post-cut check should show generation 1 with `before-cut`
still present. Generation 2 should contain the subsequent successful
write. After the orderly power-off and another cold boot, use
`datacheck` and `cat /data/after-cut` to check retention. The QEMU test
exercises the same sequence using a scratch copy. Physical Pi acceptance
remains open.

## Transaction write cache

The boot CPU allocates twelve 4 KiB pages for storage caching. Eight pages
cache clean reads. Four pages keep dirty sectors for the active write
transaction. Repeated writes to the same pending sector coalesce, and
adjacent sectors can share a USB write even across a page boundary. When
all four dirty pages are occupied, the oldest page drains to make room.

Filesystem barriers drain queued writes, flush the device and then allow
uncached verification reads. Failed transactions discard pending sectors.
The v5 file API and the v6 `datawrite on` mode commit synchronously.

`storageinfo` reports the current dirty page and sector counts and the
peak number of dirty pages. Native USB and filesystem tests exercise
cross-page batching, eviction, flush failure and checkpoint recovery.

### Deferred v6 file writes

`datawrite deferred` enables write-back for v6 descriptor writes and
truncation. The first edit verifies the existing file's digest. Up to four
files of at most 1 MiB each can hold pending data in PMM pages. Reads,
directory listings and file sizes reflect those pending edits immediately.
`datainfo` reports how many files and pages are pending. Closing a file
releases the handle and leaves the buffered contents visible.

`sync` in the shell or monitor, an orderly shutdown, and switching back to
`datawrite on` flush the pending files. A fifth dirty file flushes the oldest
entry to make room. Each file publishes its own v6 checkpoint. Creation,
whole-file replacement and namespace operations stay synchronous. A rename
flushes a dirty source first. Successful replacement or removal drops the
superseded buffer.

A crash can lose edits that are still pending. A failed barrier is reported
to the caller and leaves uncommitted buffers visible in that boot. A
multi-file sync can commit some files before a later file fails. Reboot
recovers the last complete checkpoint. `datacut` requires an empty pending
queue so the intentional recovery test has an unambiguous starting point.

The QEMU test checks live visibility, loss on an abrupt stop before sync,
EL0 `sync`, eviction under pressure, and retention after orderly poweroff.

    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -ExtentsV6Deferred -Image build/rpi5-header/OurOS-Pi5-header-experimental-sd.img

## Host v6 journal prototype

`scripts/data-v6-journal.ps1` imports verified v4 or v5 backups or a host
directory tree into a project-local `.v6img`. Each committed snapshot can
hold up to 128 nodes, up to 256 KiB per file and just under 4 MiB in total.
It uses eight rotating slots and flushes the payload before publishing the
checksummed commit record. Inspection selects the newest valid snapshot
and reports paths and file hashes. The host tests exercise both backup
versions, slot wrap and fallback after corruption of the newest payload
or its commit record.

This prototype is a host tool. The kernel mount uses the extent layout above.

The prototype starts with one 512-byte `OUROSJ06` superblock. Each of the
eight 4 MiB slots begins with an `OUROSC06` commit sector. The commit stores
a 64-bit generation at offset 8, the payload length at offset 16, the
payload SHA-256 at offset 32 and a SHA-256 of bytes 0 through 63 at offset 64.
Generation `g` occupies slot `(g - 1) % 8`. The payload is a sequence of
records with a 16-bit path length, a 16-bit kind and a 32-bit byte length,
followed by the relative ASCII path and file data. Integers are little-endian.
Each directory has its own empty record. The writer invalidates the old
slot header and flushes, writes and flushes the snapshot, then publishes
and flushes the new commit sector. Recovery checks the surviving slots and
validates every selected path, parent and file range.

## Serial console on Windows

Close PuTTY to release COM3. From an interactive PowerShell or Windows
Terminal tab, run one of these commands.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Log build/pi-phase32.log
& 'C:\Program Files\PuTTY\plink.exe' -serial COM3 -sercfg '115200,8,n,1,N'
```

The PowerShell console sends characters at 10 ms intervals and logs Pi
output. Use Ctrl+Shift+V to paste one command in Windows Terminal. Wait
for the next Pi prompt before pasting again. Press Ctrl+] to close the
PowerShell serial console. Keep serial flow control set to None so
Ctrl+S and Ctrl+Q reach the full-screen editor. Ctrl+X discards changes
and returns to the shell.

## Signed packages

A signed `.OPR` repository fits in 64 KiB. A v1 catalog holds eight
releases and allows 32 KiB per member. A v2 catalog holds 16 releases and
allows 48 KiB per member when the mounted filesystem supports that size.
A release includes up to four files,
plus up to three exact-version dependencies. Include `main.elf`
when the release has an executable. A release can also contain
data files alone. Up to four packages can be active on a mounted
v5 or v7 volume, within its available nodes and extents.

The repository signature uses ECDSA P-256 over the complete
catalog and payloads. `pkgtrust` pins the SHA-256 of the release
signer's public key for the current boot. The installer verifies
the signature, each file digest, the ELF, and the requested dependency
graph before staging. Exact version constraints and cycle checks apply to
the complete selection. The installer stages dependencies first, verifies
the staged files by reading them back, then publishes the complete active
selection with a single filesystem rename. An
interrupted install can leave files in an inactive slot. A retry
reclaims that slot before staging.

| Monitor command | Effect |
| --- | --- |
| `pkgtrust <SHA-256>` | Replace the current trust set with one publisher pin |
| `pkgtrust add <SHA-256>` | Add a publisher while retaining the existing pins, up to four |
| `pkgtrust drop <SHA-256>` | Remove a retired publisher pin |
| `pkgtrust list` | Display the active pins |
| `pkgtrust clear` | Clear all boot-local pins |
| `pkgtrust save` | Persist the active pin set and epoch to `/data/.pkg/trust` |
| `pkgplan <REPO.OPR\|@catalog> NAME VERSION [SIG]` | Validate the full selection and print staging order without writing |
| `pkgimport <REPO.OPR> NAME VERSION` | Verify a complete local bundle and atomically replace the cached catalog |
| `pkgrefresh <REPO.OPR> [DISCOVER.SIG]` | Verify and cache a signed repository catalog to `/data/.pkg/catalog` |
| `pkgrotate <ROTATE.SIG>` | Verify a signed `OUROSKR1` rotation record and atomically retire the old pin for the new key |
| `pkginstall /boot/REPO.OPR pkgdemo 1` | Install version 1 with its dependencies |
| `pkginstall @catalog pkgdemo 1` | Install from the verified cached catalog in `/data/.pkg/catalog` |
| `pkginstall /data/REPO.OPR pkgdemo 1 /data/INDEX.SIG` | Require both the catalog signature and a trusted index signature |
| `pkglist` / `pkglist available` | Print active versions or releases available in `/data/.pkg/catalog` |
| `pkginfo [NAME]` | Show installed versions, signer IDs, catalog hashes and expected member hashes |
| `pkgverify [NAME]` | Re-read installed members and report individual mismatches |
| `pkgstart pkgdemo` | Verify the installed files and run the executable |
| `pkgpath pkgbase` | Print the active directory of a dependency |
| `pkgprune [pkgbase]` | With a name, reclaim the inactive slot once pinned refs are released; without a name, reclaim stale `.next` files and orphaned/unverified slots while retaining active, pinned, and valid rollback slots and reporting `bytes_reclaimed` |
| `pkgrollback <name>` | Verify and atomically roll back an active package to the previous version recorded in `/data/.pkg/rollback` |
| `pkgremove pkgdemo` | Unregister and reclaim an app's releases |

A v3 catalog (`OUROSRP3`, task 607) can ship a member as a delta: COPY
and ADD operations ([lib/package_delta.c](../lib/package_delta.c))
against the installed member whose SHA-256 the record names. The member's
length and digest still describe the finished file. The installer checks
that every delta's base is installed before staging, rebuilds the member
from the active slot, checks its digest (and that `main.elf` loads), and
then stages it like a full member, so upgrade, rollback and crash
atomicity are unchanged. Without the base the install stops with
"Package delta base missing"; install the full release first. In
`build-repository.py` a file entry `{"source": NEW, "delta_from": OLD}`
produces a delta; `compat.txt` must stay full.
`scripts/test-package-delta.py` installs a release, upgrades it through
deltas (a 454-byte catalog instead of 8,377), refuses the delta without
its base and a dependency conflict, and rolls back.

Packages use `uos_package_path` to find installed assets. Only the
monitor installer can modify the package store during normal use.
Removing a package required by another active release is refused.
A package upgrade can change several dependency selections in one
commit when they remain compatible with the rest of the active set.
The AArch64 dynamic loader resolves package libraries from the signed
dependency closure of the active executable and checks the member digest.
Live processes and their forked children keep the selected slot pinned
until exec or exit. A second upgrade that would overwrite a pinned slot
waits for the caller to retry after that slot is released.
Named ELF applications retain their existing `appadd`, `appupgrade`,
`approllback`, and `appuninstall` commands.

### Offline rescue and installed provenance

Copy the signed self-contained `.OPR` to the boot or exchange volume. In the
rescue monitor run `storageinit`, then `exchange mount` if needed. Use a
persisted publisher pin or enroll the independently obtained pin with
`pkgtrust SHA256`. Run `rescue pkginstall /boot/REPO.OPR NAME VERSION` (or use
`/exchange/REPO.OPR`). The bundle must contain the full requested dependency
graph, including variants for the running architecture. This command grants
write access to a healthy, unencrypted checked OurFS v7 volume for the package
transaction and restores its read-only state afterward. The boot and exchange
volumes stay read-only throughout the rescue install.

Run `osprovenance` for the running source revision, mounted slot's kernel
signer and kernel, config and command-line hashes. It also reports the active
signed package set when `/data` is mounted. `osverify` compares the mounted
kernel against the A/B state and re-reads the active package members. Older
registries and factory images can report an unknown signer. An install or
removal writes the provenance-capable package registry. Older kernels that
only understand the original registry cannot read it after an OS rollback.
Configuration hashes are informational. The checks use the installed registry
and A/B state as their reference.

### Supervised service trees

`svc boot /PATH` reads up to eight named service specifications. Write one
`svc start` argument list per line without the command itself. Blank lines and
lines beginning with `#` are allowed. The supervisor checks the entire tree
for missing parents, duplicate names and cycles before loading it. A startup
failure stops services started by the same command in reverse order.

```text
-n api -d state -r 1 /boot/UHTTPD.ELF http 7018 /data 300
-n state /boot/IPCECHO.ELF serve state
```

The supervisor starts `state` before `api`. The usual configured service
capacity still applies. `-r 1` allows one automatic restart after failure.
The default is two and `-r 0` disables automatic retries for that service.
`svc status NAME` shows the configured and remaining budget. An explicit
`svc restart NAME` resets the budget.

The pinned upstream zlib build retains its license and runs the original
example on AArch64. A separately signed service writes a compressed fixture
to v7. The host reopens the disk after QEMU reboot, independently decompresses
the fixture, and verifies the original SHA-256. RV64 and x86_64 zlib
service acceptance remain open.
[Build](../scripts/build-zlib-port.ps1) · [Package acceptance](../scripts/test-zlib-package.py)

`pkgbuild index FILE.opkg PRIVATE-KEY /data/INDEX.SIG` signs the complete
catalog artifact's length and SHA-256 digest. The index and catalog can use
different pinned keys. `pkgget ADDRESS PORT SHA256 INDEX.SIG` fetches the
index over the pinned HTTPS connection. The installer verifies both
signatures and the index's binding to the exact downloaded catalog bytes
before staging any files. During rotation, add the new pin, verify the new
release, then drop the retired pin. A rejected signature leaves the
previous active release available.

The same signed archive can be copied to `/boot` or fetched to
`/data`. The existing pinned TLS test server accepts `-Package`
with an `.OPR` file of up to 32 KiB. It prints a `PKGGET.ELF`
command that saves `/data/DLREPO.OPR`. After the download, pin the
release key and use `pkginstall /data/DLREPO.OPR pkgdemo 1`.
[TLS setup](package-download.md)

### Build a repository

Create a P-256 key once, then build from a JSON manifest. In
PowerShell, use the following commands with paths for your project.

```powershell
& 'C:/msys64/usr/bin/openssl.exe' genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -out build/release-signing.pem
python scripts/build-repository.py --manifest build/repository.json --key build/release-signing.pem --output build/REPO.OPR
```

Source paths are relative to the manifest. Share the repository
and the printed public-key pin through separate trusted channels.
Keep the signing key in the build environment.

```json
{
  "packages": [
    {"name": "demo", "version": "1", "files": {"main.elf": "apps/HELLO.ELF"},
     "requires": [{"name": "assets", "version": "1"}]},
    {"name": "assets", "version": "1", "files": {"version.txt": "version.txt"}}
  ]
}
```

For the linked demo, `scripts/build-storage-apps-demo.ps1` generates a
fresh test repository and a `PIN.TXT` file. Use the pin paired with
the repository in your image or update.

## Pi acceptance on the current v5 drive

The named-app lifecycle, signed repository, and clean power-cycle
checks can run on the current v5 drive after its Phase 32 boot-file
update. Use a fresh app name and a new retention file. Run the
[named-app commands](#migrate-a-v4-backup-and-test-a-named-app)
starting at `appadd`, and use an existing data file with a known
digest for the before-and-after checks. The
[repository commands](#verify-a-signed-repository) work on the same
drive.

## Pi acceptance using the spare image

Write `build/rpi5-header/OurOS-Pi5-header-phase65-storage-acceptance.img`
to a spare USB drive. The Phase 65 image uses the current kernel and the
Phase 32 storage fixtures. The image is 128 MiB.
Flashing erases the selected target. The image contains a v4 demo
archive, a blank v5 data partition, the signed demo repository,
and the spare-media interruption marker.

Read the matching public-key pin from Windows when you reach the
repository check.

```powershell
Get-Content build/rpi5-header/OurOS-Pi5-header-phase32-signing-pin.txt
```

For the checks on the current v5 drive, apply the following update
with the drive mounted as `D:`.

```powershell
$pkg = 'build/rpi5-header/OurOS-Pi5-header-phase32-storage-apps-boot-update.zip'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory D:\ -Package $pkg
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory D:\ -Package $pkg -Apply
```

### Migrate a v4 backup and test a named app

Boot the spare drive. At `user:/$`, type `exit`. Run these at
the `>` monitor prompt, waiting for each command to finish.

```text
datarestore /boot/DEMO.BAK
appadd phase32check 1 /boot/ECHO.ELF
appstart phase32check managed-one
appupgrade phase32check 2 /boot/HELLO.ELF
appstart phase32check
approllback phase32check
applist
appshell
```

Expect `managed-one`, the HELLO program's greeting, and
`phase32check active=1 previous=2`. At the shell, check the
imported binary and write a separate retention marker.

```text
sha256 /data/pattern.bin
write /data/power32.txt retained-v5
exit
datacheck
poweroff
```

The expected SHA-256 is
`dc404a613fedaeb54034514bc6505f56b933caa5250299ba7d094377a51caa46`.
When shutdown completes, physically remove power, then restore
power and boot the same spare drive. At `user:/$`, run:

```text
cat /data/power32.txt
sha256 /data/pattern.bin
exit
datacheck
appstart phase32check managed-rollback
appuninstall phase32check
applist
```

Expect `retained-v5`, the same digest, `matches_mounted=yes`,
`managed-rollback`, and `Uninstalled phase32check`.

### Verify a signed repository

At the monitor, paste the `pkgtrust` command from the paired Windows
`PIN.TXT` file. Then run:

```text
pkginstall /boot/REPO.OPR pkgdemo 1
pkglist
pkgstart pkgdemo
pkgremove pkgbase
pkginstall /boot/REPO.OPR pkgdemo 2
pkgstart pkgdemo
pkgremove pkgdemo
pkgremove pkgbase
fileinfo
```

The first start prints the two revision-one assets. Removal of
`pkgbase` is refused while `pkgdemo` depends on it. The second
start prints the revision-two assets. The last file count is zero.

### Test an interrupted write

For the standalone migration check on freshly flashed media, run `df /data`
and `cat /boot/CUTTEST.TAG` in the startup shell. Confirm an empty v5 `/data`
and the spare-media marker. Run `exit`, `datarestore /boot/DEMO.BAK`, and
`datacheck` at the monitor. Then run `appshell`, `sha256 /data/pattern.bin`,
and `cat /data/restore.txt`. Check the digest above and the text
`OurOS verified backup restore.`

At the monitor, run `appshell`. At `user:/$`, prepare two committed
versions of the dedicated test file. If the migration check left you in the
shell, continue there.

```text
write /data/cut32.txt older-cut
write /data/cut32.txt before-cut
cat /data/cut32.txt
exit
datacheck
datacut
```

`datacut` is enabled by the spare image marker. It invalidates the
previous bank and verifies the staged replacement data, then stops
before publishing the new index. When it prints `CUT READY`,
physically power off the Pi and boot from the spare drive again.

```text
cat /data/cut32.txt
sha256 /data/pattern.bin
cat /data/restore.txt
exit
datacheck
appshell
write /data/cut32.txt after-boot
cat /data/cut32.txt
exit
datacheck
fileinfo
storagetest
```

Expect `before-cut`, one valid mounted bank and one empty bank, and
then `after-boot` from the new post-remount write. On a fresh Phase 65
image the import commits generation 2. The two test writes reach
generation 4. The power-cut remount must keep generation 4 and the
post-remount write must commit generation 5.

### Release installer, signer rotation, and A/B recovery (Phase 67)

- **Credentials and path isolation**: `UOS_VFS_CHOWN` (`chown()`) and sticky mode `01000` (`FS_MODE_STICKY`) protect `/tmp` and multi-user `/data` directories across RAMFS and OurFS v7 (`accountadd`, `login`). Non-root processes are barred from mutating `/data/.pkg`, `/data/.apps`, `/exchange`, and `/boot`, and cannot read `/data/.pkg` metadata or `/data/.pkg/trust`.
- **Catalog refresh and signer rotation**: `pkgbuild` and `scripts/build-repository.py` generate `OUROSKR1` (`272`-byte) dual-signed key rotation records (`old_sig`, `new_sig`, monotonic epoch) and `OUROSOS1` OS release bundles (`<= 4 MiB` including headers and signature). `pkgtrust save` persists pins and epoch in `/data/.pkg/trust`; `pkgrotate` atomically retires the old key and persists the new epoch; `pkgrefresh` verifies and caches `OUROSRP2` catalogs to `/data/.pkg/catalog`. `pkgget` supports 16 KiB TLS 1.3 application records via `tls13_request_large()` and an `mmap`-backed buffer for downloading release bundles.
- **Spare-drive A/B install and crash recovery**: `osinstall <nvme0|sd|usb|virtio>` partitions a non-active spare drive into dual FAT32 A/B boot partitions (Slot A part 1, Slot B part 4, `/AUTOBOOT.TXT`), an exchange FAT32 partition, and an OurFS v7 `/data` partition with persistent ownership enabled (`OURFS_V7_OWNERS`), initializes `/SLOTSTAT.BIN` and dual ping-pong reserved metadata sectors, and refuses overwriting the active boot disk.
- **Trial boot and recovery**. `osupgrade boot <bundle.ORB> [cut N]` verifies the signed bundle, sequence, and trusted signer before staging on the inactive slot. On Pi 5, `reboot tryboot` records the request and arms the firmware flag after synchronizing storage. `oscommit boot` requires the firmware trial flag and matching partition for the current boot. It records commit intent before writing the firmware selector, so startup can resume either side of an interrupted selector write. A failed or exhausted trial returns to the known-good slot. `osrollback boot` selects the fallback slot and `osrecover boot [sync]` repairs the state or synchronizes core boot files. [Pi 5 acceptance procedure](rpi5-release-acceptance.md)
- **EL0 administration**. `OSCTL.ELF` invokes `UOS_SYS_RELEASE` (`141`) with root UID, `UOS_POLICY_ALL`, and no mount or PID namespace. Denied callers receive `UOS_EACCES` and generate an audit record.

## Verification

Host checks (`scripts/test-installer.ps1`, `scripts/test-package.ps1`,
`scripts/test-ramfs.ps1`, `scripts/test-ourfs-v7.ps1`, and TLS suites) and
end-to-end QEMU acceptance (`scripts/test-release-qemu.py`) passed
spare-drive installation on `nvme0`, direct spare-drive booting into
`OurFS v7`, `alice`/`bob` UID and sticky `/tmp` isolation, non-root
`OSCTL.ELF` denials with audit logging, TLS catalog refresh, `K1` to
`K2` signer rotation with replay/bad-key rejection, refused bad-key and
tampered `.ORB` upgrades, power-cut `SLOTSTAT.BIN` recovery, un-committed
trial fallback, Slot B commit, and Slot A rollback. Physical Pi
verification of the Phase 67 installer and rotation workflow remains open.

Both Cortex-A53 and Cortex-A76 QEMU profiles passed the migration
from a v4 backup, named-app selection and removal, repository
signature and dependency checks, and a remount after the staged
interruption. A separate package test held the registry open,
verified the old selection after publication was refused, and
passed the upgrade retry after remount. Native persistence tests also passed injected read,
write, and flush failures. The Windows TLS fixture transferred the
signed repository byte for byte. The boot updater passed preview,
apply, readback, and rollback against a Phase 31 directory copy.

| Artifact | SHA-256 |
| --- | --- |
| `OurOS-Pi5-header-phase65-storage-acceptance.img` | `0e34198dc89cc1ece9cea3b230c69dc195590fbb041d8682245176a0e1a3a5f8` |
| `OurOS-Pi5-header-phase32-spare-acceptance.img` | `e1794c6225a23f6dcd4cd86dffbda0951e16e3b2748dd2020c116c3326c30ce3` |
| `OurOS-Pi5-header-phase32-storage-apps-boot-update.zip` | `3d333d86afb893d5e372e8c581faed84497e0b4278f31bc8dd9cf89d15f8d07f` |

The physical Pi passed named-app install, upgrade, rollback, and
uninstall, plus signed-package installation, dependency protection, and
upgrade. After a cold power cycle the SanDisk remounted generation 26.
Both installed apps ran and the recovered Phase 31 files still read
`current` and `older`. After removing the test apps, the Pi reported
zero open files and a matching generation 41.
[Phase 32 capture](../proofs/pi5-storage-apps-2026-11-24.txt)

Phase 65 used the verified spare image to import the v4 archive into an
empty v5 volume. The Pi committed generation 2 and both restored files
matched the fixture. After `CUT READY` and physical power removal, the Pi
remounted generation 4, returned `before-cut`, and reproduced the imported
file digest and text. The follow-up write committed generation 5, both banks
validated, and the USB read test passed with zero open files.
[Phase 65 capture](../proofs/pi5-storage-migration-power-cut-2026-11-27.txt)

## Batch 48 · SDK capabilities, package lifecycle, and third-party apps (tasks 236–240)

- **Versioned capability query and compatibility manifest (236)**: `/proc/abi` exposes `sdk_version=1`, `syscall_abi=1`, `arch`, and live `features` (`native,posix,packages,services,positioned_io,file_locks,shared_libc,tls13,gui,canvas` plus `v7` when mounted) without altering frozen syscall ABI v1. The shared freestanding header `include/sdk_caps.h` (exported in the SDK alongside `package_format.h`) provides `sdk_abi_parse`, `sdk_abi_has`, and `sdk_compat_check`, and `user.h` adds `uos_abi_query`. `user/sdk/build.py` adds `caps [--target ARCH]` and `--check-compat compat.txt`. Signed packages may carry an optional `compat.txt` (`sdk=`, `abi=`, `arch=`, `requires=`) validated before `pkgplan`, `pkginstall`, `pkgstart`, `pkgservice`, and `pkgrollback` with a specific diagnostic on mismatch.
- **Upgrade preview with configuration diffs (237)**: `pkgplan` remains strictly read-only (verified against a read-only OurFS v7 disk hash) while emitting `plan_id`, `stage`/`retain` ordering, `detail` version/slot/byte/delta summaries, `space` totals, and bounded line-by-line diffs for `config.txt`, `*.cfg`, and `*.conf` members. `pkginstall` compares the computed plan ID against the last preview in RAM and reports either `Plan matches preview <id>.` or `Plan recalculated: <reason> (<old> -> <new>).` (`installed packages changed`, `catalog changed`, or `selection changed`).
- **Automatic retention, cleanup, and rollback (238)**: Upgrades persist the displaced release metadata in `/data/.pkg/rollback` (`OUROSRB1`, leaving `OUROSPK2` unchanged). `pkgprune` (no arguments) reclaims stale `.next` files and orphaned or unverified inactive slots while preserving active slots, live pinned slots, and verified rollback slots, reporting `bytes_reclaimed`, `kept_rollback`, and `kept_busy`. Committed installs automatically run the same safe cleanup, and `pkgrollback <name>` verifies and atomically restores the saved prior release (swapping the newer release into `/data/.pkg/rollback`).
- **Upstream `tree 1.8.0` port (239)**: `user/runtime/posix/dirent.h` and `user/runtime/posix.c` add `opendir`/`readdir`/`closedir` over `uos_readdir` on AArch64. `scripts/sdk-tree.py` fetches pinned `Old-Man-Programmer/tree` tag `1.8.0` (`sha256: eae2aaf21a272fa2416d43bccdc9eaee736dc3287bef92b2685f266940031c61`) and builds the unmodified core (`tree.c`, `unix.c`, `hash.c`, `strverscmp.c`) from the extracted SDK for AArch64 (`42,784` bytes), RV64 (`46,880` bytes), and x86_64 (`63,200` bytes; `linker/x86_64-user.ld` now merges `.ltext.*`). `scripts/test-tree-port.py` publishes signed `OUROSRP2` packages for AArch64 (`43,131` bytes) and RV64 (`47,225` bytes) and confirms exact output parity against the host build across five depth-limited and filtered cases (`-L 1`, `-P '*.txt'`, `-I 'ignore*'`, `-d`, `-a -L 1`). On x86_64, the large-model ELF exceeds `OUROSRP2`'s `49,152`-byte member limit and `arch/x86_64/virt.c` does not yet implement `UOS_SYS_READDIR`.
- **Out-of-tree graphical SDK app (240)**: The extracted SDK exports `gui_client.h`, `desktop_canvas.h`, and `ui.h` (linked from `libuos.a`). `scripts/test-sdk-gui.py` builds `tests/sdk_gui_app.c` outside the repository tree using only the extracted SDK, packages it with `compat.txt` and `desktop.txt` (`.note`), installs it via `pkginstall`, launches it from the `guicomp` launcher menu, selects `/data/hello.note` via `gui_file_dialog`, verifies clean exit, and confirms `App resources restored`.

### Batch 48 verification artifacts

| Check | Command | Target / result |
| --- | --- | --- |
| Package format & `sdk_caps.h` | `scripts/test-package.ps1 -HostCompiler .dist/host-gcc15/mingw64/bin/gcc.exe` | Host PASS |
| Capabilities, preview, cleanup, rollback | `scripts/test-package-ecosystem.py <image> --sdk build/batch48-sdk/OurOS-SDK-v1.zip` | AArch64 QEMU PASS |
| Package lifecycle regression | `scripts/test-package-lifecycle.py image_files/OurOS-Pi5-header-AB-sdk-ecosystem.zip` | AArch64 QEMU PASS |
| Upstream `tree 1.8.0` port | `scripts/test-tree-port.py --sdk build/batch48-sdk/OurOS-SDK-v1.zip` | AArch64 & RV64 QEMU PASS (x86_64 build PASS; runtime/package limits noted above) |
| External OurGUI SDK app | `scripts/test-sdk-gui.py <image> --sdk build/batch48-sdk/OurOS-SDK-v1.zip` | AArch64 QEMU desktop PASS |
| ABI v1 & doc sync | `python scripts/syscall-abi.py` and `scripts/check-doc-sync.ps1` | PASS (167 apps, 142 syscalls) |
| Pi 5 A/B package | `image_files/OurOS-Pi5-header-AB-sdk-ecosystem.zip` | `OUROS.IMG` SHA-256 `9747a03cea35311fcdb4f12fbd9e4cc462c289d9620a5bcf189672b8e7c19b32`; ZIP SHA-256 `b918542e1237d8fbbfe599925ee08c71035e108f353961d4de4097105d2277d1` (detached manifest verified) |
