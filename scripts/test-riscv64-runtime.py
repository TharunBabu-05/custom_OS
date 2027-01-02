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


def boot(qemu, kernel, disk, log, readonly, hypervisor=False, *, harts=None, selftest=False):
    command = [qemu, "-machine", "virt", "-cpu", "rv64,h=true" if hypervisor else "rv64,h=false",
               "-smp", str(harts or (4 if hypervisor else 2)), "-m", "128M",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", kernel,
               "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"file={disk},if=none,format=raw,id=boot,readonly={'on' if readonly else 'off'}",
               "-device", "virtio-blk-device,drive=boot"]
    command.extend(("-device", "virtio-rng-device"))
    if selftest:
        command.extend(("-append", "ouros.rv64.selftest=1"))
    return Guest(qemu, kernel, disk, 0, log, command=command)


def finish(guest):
    guest.expect("exit", "App resources restored; monitor ready.")
    if guest.process.wait(timeout=10):
        raise RuntimeError(f"RV64 guest failed to shut down. See {guest.log}")


def reject_libraries(qemu, kernel, build, work):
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
        with boot(qemu, kernel, disk, build / f"rv64-library-{name}.log", True) as guest:
            guest.wait("OurOS EL0 shell")
            guest.expect("export PATH=/boot && getenv PATH", r"^/boot$")
            if name == "relocation":
                # The first stage has loaded the library when the second launch fails.
                guest.expect("/boot/RVLIBA.ELF | /boot/BADREL.ELF", r"^shell: launch/wait failed$")
                guest.expect("/boot/RVLIBA.ELF | /boot/RVLIBB.ELF", "private globals")
                guest.wait(r"^pipeline exit=0$")
            else:
                guest.expect("run /boot/RVLIBA.ELF", r"^shell: launch/wait failed$")
            guest.app("run /boot/HELLO.ELF", r"^Hello from an OurOS EL0 application\.$")
            finish(guest)
    print("PASS: RV64 missing and wrong-architecture libraries, unsupported relocation, and launch cleanup.")


def volume_check(qemu, kernel, disk, work, compiler):
    fixture = runpy.run_path(str(ROOT / "scripts/test-ourfs-v7-qemu.py"))["fixture"]
    v7 = work / "v7.img"
    fixture(disk, v7, checked=True, pending=True)
    build = disk.parent
    with v7.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").digest()
    with boot(qemu, kernel, v7, build / "rv64-v7-pending-readonly.log", True) as guest:
        guest.wait(r"^RV64 persistent /data unavailable$")
        guest.wait("OurOS EL0 shell")
        finish(guest)
    with v7.open("rb") as source:
        if hashlib.file_digest(source, "sha256").digest() != before:
            raise RuntimeError("A read-only RV64 boot changed the queued v7 journal")
    with boot(qemu, kernel, v7, build / "rv64-v7-write.log", False) as guest:
        guest.wait("OurFS v7 writable")
        guest.wait("OurOS EL0 shell")
        guest.expect("cat /data/docs/replay.txt", r"^v7-replayed-payload$")
        guest.app("run /boot/RVMAP.ELF", "PASS: RV64 shared anonymous fork and private COW.")
        guest.app("run /boot/RVV7.ELF", r"^PASS: RV64 v7 descriptor")
        guest.app("run /boot/RVV7.ELF pending", r"^PASS: RV64 waitpid leaves a pending child alone")
        guest.app("uwasm /boot/QTESTWIO.BIN /boot/QTESTIN.BIN /data/wasm-copy")
        guest.expect("cat /data/wasm-copy", r"^wasmcopy$")
        guest.expect("mkdir /data/docs/test && echo created", r"^created$")
        guest.app("echo rv64-v7-durable > /data/docs/test/incoming")
        guest.expect("mv /data/docs/test/incoming /data/docs/test/final && echo published", r"^published$")
        guest.expect("sync && echo durable", r"^durable$")
        finish(guest)
    with boot(qemu, kernel, v7, build / "rv64-v7-reopen.log", True) as guest:
        guest.wait("OurFS v7 read-only")
        guest.wait("OurOS EL0 shell")
        guest.expect("cat /data/docs/replay.txt", r"^v7-replayed-payload$")
        guest.expect("cat /data/docs/test/final", r"^rv64-v7-durable$")
        guest.expect("mkdir /data/docs/blocked || echo read-only", r"^read-only$")
        finish(guest)
    fsck = work / "fsck-v7.exe"
    subprocess.run([compiler, "-std=c11", "-O2", "-Iinclude", "scripts/fsck-v7.c", "filesystem/ourfs_v7.c",
                    "drivers/storage/block.c", "lib/sha256.c", "lib/compress.c", "-o", fsck], cwd=ROOT, check=True)
    with v7.open("rb") as source:
        source.seek(470)
        start, sectors = struct.unpack("<II", source.read(8))
    subprocess.run([fsck, v7, str(start+8), str(start+80), str(sectors-80), "--journal-sectors", "33",
                    "--volume", str(start)], check=True)
    print("PASS: RV64 v7 journal replay, revision persistence, read-only restart and offline validation.")


def staged_redirection(qemu, kernel, disk, work, compiler):
    tools = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
    image = work / "staged-redirection.img"
    tools["format_v7"](disk, image, 32, data_mib=16, path_cow=True, large_index=True)
    with boot(qemu, kernel, image, disk.parent / "rv64-staged-redirection.log", False) as guest:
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
        finish(guest)
    with boot(qemu, kernel, image, disk.parent / "rv64-staged-reopen.log", True) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVV7.ELF read", "PASS: RV64 staged pipeline retained every byte")
        guest.expect("cat /data/append", r"^first$")
        guest.wait(r"^second$")
        finish(guest)
    tools["fsck"](image, compiler)
    print("PASS: RV64 1 MiB staged redirection, failed creation and append, timeout and persistence.")


def shared_boot_modes(qemu, kernel, disk):
    with boot(qemu, kernel.with_name("kernel.elf"), disk, disk.parent / "rv64-shared-elf.log", True,
              True, harts=2, selftest=True) as guest:
        guest.wait("RV64 UART ready")
        guest.send("rx64")
        for marker in ("PLIC claimed and completed UART receive interrupts", "three SBI supervisor timer interrupts",
                       "RV64 Sv39 traps distinguished missing pages from denied reads and writes",
                       "RV64 local and SBI remote fences updated a live mapping on both harts",
                       "RV64 H multi-hart VS ping-pong and VU-mode stage-1 guest"):
            guest.wait(marker)
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF check", "PASS: RV64")
        guest.app("run /boot/JITWX.ELF", r"PASS: one-way JIT W\^X")
        for module in ("QTESTWLP", "QTESTWNM"):
            guest.app(f"uwasm /boot/{module}.BIN")
        guest.app("uwasm /boot/QTESTWNF.BIN", status=1)
        guest.app("uwasm --jit /boot/QTESTWOB.BIN", status=1)
        for module in ("QTESTJOP", "QTESTJIT"):
            for mode in ("--profile", "--jit"):
                guest.app(f"uwasm {mode} /boot/{module}.BIN", "uwasm: elapsed_us=")
        runpy.run_path(str(ROOT / "scripts/wasm_fixtures.py"))["verify_jit_profiles"](guest.lines)
        finish(guest)
    with boot(qemu, kernel, disk, disk.parent / "rv64-shared-single.log", True, harts=1) as guest:
        guest.wait("PLATFORM_CHECK_V1 ipi=SKIP")
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application.")
        guest.app("run /boot/RVHV.ELF check", "H-extension device unavailable", status=1)
        finish(guest)
    print("PASS: shared RV64 boots with one hart and passes the two-hart ELF firmware checks.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("disk", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    args = parser.parse_args()
    qemu, kernel, disk, compiler = (p.resolve(strict=True) for p in (args.qemu, args.kernel, args.disk, args.host_compiler))
    with TemporaryDirectory(dir=disk.parent) as temporary:
        work = Path(temporary)
        shared_boot_modes(qemu, kernel, disk)
        reject_libraries(qemu, kernel, disk.parent, work)
        volume_check(qemu, kernel, disk, work, compiler)
        staged_redirection(qemu, kernel, disk, work, compiler)
        checkpoint(qemu, kernel, disk, work, compiler)


def checkpoint(qemu, kernel, disk, work, compiler):
    tools = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
    image = work / "rv64-checkpoint.img"
    tools["format_v7"](disk, image, 32, data_mib=16, path_cow=True, large_index=True)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-save.log", False, True) as guest:
        guest.wait("OurFS v7 writable")
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF save /data/guest.chk", "PASS: RV64 checkpoint saved", timeout=90)
        for marker in ("PASS: RV64 VirtIO block read and write rejection.", "PASS: RV64 VirtIO console TX.",
                       "PASS: RV64 VirtIO console RX.", "PASS: four RV64 guest harts active."):
            if marker not in guest.lines:
                raise RuntimeError(f"Missing guest evidence {marker!r}. See {guest.log}")
        finish(guest)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-restore.log", True, True) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF restore /data/guest.chk", "PASS: RV64 persistent checkpoint restored", timeout=90)
        finish(guest)
    with boot(qemu, kernel, image, disk.parent / "rv64-checkpoint-reject.log", False, True) as guest:
        guest.wait("OurOS EL0 shell")
        guest.app("run /boot/RVHV.ELF reject /data/guest.chk", "PASS: corrupt RV64 checkpoint rejected", timeout=90)
        finish(guest)
    tools["fsck"](image, compiler)
    print("PASS: RV64 four-hart OurHV checkpoint save, restore, corruption rejection and offline fsck.")


if __name__ == "__main__":
    main()
