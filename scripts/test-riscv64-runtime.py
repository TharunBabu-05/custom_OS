"""Verify RV64 shared-library rejection and writable OurFS v7 recovery in QEMU."""

import argparse
import hashlib
from pathlib import Path
import runpy
import struct
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]


def boot(qemu, kernel, disk, log, readonly, hypervisor=False, *, shared=False):
    command = [qemu, "-machine", "virt", "-cpu", "rv64,h=true" if hypervisor else "rv64,h=false", "-smp", "4" if hypervisor else "2", "-m", "128M",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", kernel,
               "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"file={disk},if=none,format=raw,id=boot,readonly={'on' if readonly else 'off'}",
               "-device", "virtio-blk-device,drive=boot"]
    if shared:
        command.extend(("-device", "virtio-rng-device"))
    return Guest(qemu, kernel, disk, 0, log, command=command)


def finish(guest, *, shared=False):
    guest.expect("exit", "App resources restored; monitor ready." if shared else "restored allocator baseline")
    if guest.process.wait(timeout=10):
        raise RuntimeError(f"RV64 guest failed to shut down. See {guest.log}")


def reject_libraries(qemu, kernel, build, work, *, shared=False):
    write_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    library = build / "libuos.so"
    wrong_machine = work / "wrong-machine.so"
    data = bytearray(library.read_bytes())
    struct.pack_into("<H", data, 18, 183)
    wrong_machine.write_bytes(data)
    original = build / "RVLIBB.ELF"
    unsupported = work / "BADREL.ELF"
    data = bytearray(original.read_bytes())
    # Change one known relocation to the unsupported ELF COPY relocation.
    shoff, = struct.unpack_from("<Q", data, 40)
    entsize, count = struct.unpack_from("<HH", data, 58)
    for i in range(count):
        offset = shoff + i*entsize
        if struct.unpack_from("<I", data, offset+4)[0] == 4:  # SHT_RELA
            reloc, size = struct.unpack_from("<QQ", data, offset+24)
            if size >= 24:
                struct.pack_into("<I", data, reloc+8, 4)  # R_RISCV_COPY
                break
    else:
        raise RuntimeError("Library client has no relocations to use for the rejection check")
    unsupported.write_bytes(data)
    apps = [build / name for name in ("SHELL.ELF", "HELLO.ELF", "RVLIBA.ELF", "RVLIBB.ELF")]
    for name, candidate in (("missing", None), ("wrong-machine", wrong_machine), ("relocation", library)):
        disk = work / f"{name}.img"
        write_disk(disk, build / "data-v5.bin", apps + [unsupported], library=candidate)
        with boot(qemu, kernel, disk, build / f"rv64-library-{name}.log", True, shared=shared) as guest:
            guest.wait("OurOS EL0 shell")
            if shared:
                guest.expect("export PATH=/boot && getenv PATH", r"^/boot$")
            if name == "relocation":
                # The first stage has loaded the library when the second launch fails.
                guest.expect("/boot/RVLIBA.ELF | /boot/BADREL.ELF", r"^shell: launch/wait failed$")
                guest.expect("/boot/RVLIBA.ELF | /boot/RVLIBB.ELF", "private globals")
                guest.wait(r"^pipeline exit=0$")
            else:
                guest.expect("run /boot/RVLIBA.ELF", r"^shell: launch/wait failed$")
            guest.app("run /boot/HELLO.ELF", r"^Hello from an OurOS EL0 application\.$")
            finish(guest, shared=shared)
    print("PASS: RV64 missing and wrong-architecture libraries, unsupported relocation, and launch cleanup.")


def volume_check(qemu, kernel, disk, work, compiler, *, shared=False):
    fixture = runpy.run_path(str(ROOT / "scripts/test-ourfs-v7-qemu.py"))["fixture"]
    v7 = work / "v7.img"
    fixture(disk, v7, checked=True, pending=True)
    build = disk.parent
    with v7.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").digest()
    with boot(qemu, kernel, v7, build / "rv64-v7-pending-readonly.log", True, shared=shared) as guest:
        guest.wait(r"^RV64 persistent /data unavailable$")
        guest.wait("OurOS EL0 shell")
        finish(guest, shared=shared)
    with v7.open("rb") as source:
        if hashlib.file_digest(source, "sha256").digest() != before:
            raise RuntimeError("A read-only RV64 boot changed the queued v7 journal")
    with boot(qemu, kernel, v7, build / "rv64-v7-write.log", False, shared=shared) as guest:
        if not shared:
            guest.wait("replayed the OurFS v7 redo journal")
        guest.wait("OurFS v7 writable")
        guest.wait("OurOS EL0 shell")
        guest.expect("cat /data/docs/replay.txt", r"^v7-replayed-payload$")
        guest.app("run /boot/RVMAP.ELF", "PASS: RV64 shared anonymous fork and private COW.")
        guest.app("run /boot/RVV7.ELF", r"^PASS: RV64 v7 descriptor")
        guest.app("run /boot/RVV7.ELF pending", r"^PASS: RV64 waitpid leaves a pending child alone")
        guest.expect("mkdir /data/docs/test && echo created", r"^created$")
        guest.app("echo rv64-v7-durable > /data/docs/test/incoming")
        guest.expect("mv /data/docs/test/incoming /data/docs/test/final && echo published", r"^published$")
        guest.expect("sync && echo durable", r"^durable$")
        finish(guest, shared=shared)
    with boot(qemu, kernel, v7, build / "rv64-v7-reopen.log", True, shared=shared) as guest:
        guest.wait("OurFS v7 read-only")
        guest.wait("OurOS EL0 shell")
        guest.expect("cat /data/docs/replay.txt", r"^v7-replayed-payload$")
        guest.expect("cat /data/docs/test/final", r"^rv64-v7-durable$")
        guest.expect("mkdir /data/docs/blocked || echo read-only", r"^read-only$")
        finish(guest, shared=shared)
        if any("replayed the OurFS v7 redo journal" in line for line in guest.lines):
            raise RuntimeError("RV64 replayed an already cleared journal")
    fsck = work / "fsck-v7.exe"
    subprocess.run([compiler, "-std=c11", "-O2", "-Iinclude", "scripts/fsck-v7.c", "filesystem/ourfs_v7.c",
                    "drivers/storage/block.c", "lib/sha256.c", "lib/compress.c", "-o", fsck], cwd=ROOT, check=True)
    with v7.open("rb") as source:
        source.seek(470)
        start, sectors = struct.unpack("<II", source.read(8))
    subprocess.run([fsck, v7, str(start+8), str(start+80), str(sectors-80), "--journal-sectors", "33",
                    "--volume", str(start)], check=True)
    print("PASS: RV64 v7 journal replay, revision persistence, read-only restart and offline validation.")


def staged_redirection(qemu, kernel, disk, work, compiler, *, shared=False):
    tools = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
    image = work / "staged-redirection.img"
    tools["format_v7"](disk, image, 32, data_mib=16, path_cow=True, large_index=True)
    with boot(qemu, kernel, image, disk.parent / "rv64-staged-redirection.log", False, shared=shared) as guest:
        guest.wait("OurFS v7 writable")
        guest.wait("OurOS EL0 shell")
        guest.expect("/boot/RVV7.ELF write | cat > /data/stream", r"^pipeline exit=0$", 90)
        guest.expect("/boot/RVV7.ELF fail | cat >> /data/stream", r"^pipeline exit=7$")
        guest.expect("/boot/RVV7.ELF fail | cat > /data/absent", r"^pipeline exit=7$")
        guest.expect("cat /data/absent || echo no-file-published", r"^no-file-published$")
        guest.app("run /boot/RVV7.ELF timeout", "PASS: timed-out staged append was discarded")
        guest.app("run /boot/RVV7.ELF read", "PASS: RV64 staged pipeline retained every byte")
        guest.expect("echo first | cat > /data/append", r"^pipeline exit=0$")
        guest.expect("echo second | cat >> /data/append", r"^pipeline exit=0$")
        finish(guest, shared=shared)
    with boot(qemu, kernel, image, disk.parent / "rv64-staged-reopen.log", True, shared=shared) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVV7.ELF read", "PASS: RV64 staged pipeline retained every byte")
        guest.expect("cat /data/append", r"^first$")
        guest.wait(r"^second$")
        finish(guest, shared=shared)
    tools["fsck"](image, compiler)
    print("PASS: RV64 1 MiB staged redirection, failed creation and append, timeout and persistence.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("disk", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--shared", action="store_true", help="Verify library rejection, v7 recovery and OurHV on the shared core")
    modes.add_argument("--shared-checkpoint", action="store_true", help="Verify OurHV checkpoints on the shared core")
    args = parser.parse_args()
    qemu, kernel, disk, compiler = (p.resolve(strict=True) for p in (args.qemu, args.kernel, args.disk, args.host_compiler))
    with TemporaryDirectory(dir=disk.parent) as temporary:
        work = Path(temporary)
        if not args.shared_checkpoint:
            reject_libraries(qemu, kernel, disk.parent, work, shared=args.shared)
            volume_check(qemu, kernel, disk, work, compiler, shared=args.shared)
            staged_redirection(qemu, kernel, disk, work, compiler, shared=args.shared)
        checkpoint(qemu, kernel, disk, work, compiler, shared=args.shared or args.shared_checkpoint)


def checkpoint(qemu, kernel, disk, work, compiler, *, shared=False):
    tools = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
    image = work / "rv64-checkpoint.img"
    tools["format_v7"](disk, image, 32, data_mib=16, path_cow=True, large_index=True)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-save.log", False, True, shared=shared) as guest:
        guest.wait("OurFS v7 writable")
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF save /data/guest.chk", "PASS: RV64 checkpoint saved", timeout=90)
        for marker in ("PASS: RV64 VirtIO block read and write rejection.", "PASS: RV64 VirtIO console TX.",
                       "PASS: RV64 VirtIO console RX.", "PASS: four RV64 guest harts active."):
            if marker not in guest.lines:
                raise RuntimeError(f"Missing guest evidence {marker!r}. See {guest.log}")
        finish(guest, shared=shared)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-restore.log", True, True, shared=shared) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF restore /data/guest.chk", "PASS: RV64 persistent checkpoint restored", timeout=90)
        finish(guest, shared=shared)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-reject.log", False, True, shared=shared) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF reject /data/guest.chk", "PASS: corrupt RV64 checkpoint rejected", timeout=90)
        finish(guest, shared=shared)
    tools["fsck"](image, compiler)
    print("PASS: RV64 four-hart OurHV checkpoint save, restore, corruption rejection and offline fsck.")


if __name__ == "__main__":
    main()
