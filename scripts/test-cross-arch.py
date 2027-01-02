"""Run a shared shell, process, pipeline and persistence matrix."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
ARCH = ("aarch64", "riscv64", "x86_64")
CAPABILITIES = ("Shell", "Exec", "User pointer containment", "Fork", "Pipeline", "Persistent data")
DISKS = {
    "riscv64": "build/riscv64-virt/OurOS-QEMU-RV64-root.img",
    "x86_64": "build/x86_64-virt/OurOS-QEMU-x86_64-root.img",
}


def start(arch, disk, log, kernel=None, *, serial_socket=False, network=False, drive_cache=None,
          icount_shift=None, rng=False):
    qemu = ROOT / f".dist/qemu/qemu-system-{arch}.exe"
    if os.name != "nt":
        qemu = Path(shutil.which(f"qemu-system-{arch}") or f"qemu-system-{arch}")
    if arch == "aarch64":
        return Guest(qemu, kernel or ROOT / "build/handoff-test/kernel.bin", disk, 0, log,
                     serial_socket=serial_socket, drive_cache=drive_cache, icount_shift=icount_shift)
    image = kernel or ROOT / ("build/riscv64-virt/OurOS-QEMU-RV64.img" if arch == "riscv64" else
                             "build/x86_64-virt/OurOS-QEMU-x86_64.img")
    command = [
        qemu, "-display", "none", "-monitor", "none", "-serial", "stdio", "-m", "128M", "-smp", "2",
        "-kernel", image, "-drive", f"file={disk},if=none,format=raw,id=boot",
    ]
    if arch == "riscv64":
        command.extend(["-machine", "virt", "-cpu", "rv64,h=false", "-global", "virtio-mmio.force-legacy=false",
                        "-device", "virtio-blk-device,drive=boot"])
    else:
        command.extend(["-machine", "pc,accel=tcg", "-cpu", "qemu64",
                        "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
                        "-device", "isa-debug-exit,iobase=0xf4,iosize=4"])
    if network:
        nic="virtio-net-device" if arch=="riscv64" else "virtio-net-pci,disable-modern=on,vectors=0"
        command.extend(["-netdev","user,id=lan","-device",f"{nic},netdev=lan"])
    if arch == "riscv64" and (rng or network):
        command.extend(["-device","virtio-rng-device"])
    return Guest(qemu, image, disk, 0, log, command=command, serial_socket=serial_socket)


def shell(guest, arch, v7=False):
    if arch == "aarch64":
        guest.boot(data_expected="/data: OurFS v7" if v7 else "/data: OurOS", enable_v7=v7)
        guest.expect("appshell", "OurOS EL0 shell")
    else:
        guest.wait("OurOS EL0 shell.", 60)


def stop(guest, arch, *, require_worker=False):
    if arch == "aarch64":
        guest.expect("exit", "App resources restored")
        guest.poweroff()
    else:
        guest.send("exit")
        if require_worker:
            guest.wait(r"^Multicore EL0 workers=1 .*", 20)
            guest.wait(r"^Run queues .* dispatches=\d+/[1-9]\d*/", 20)
        expected = 0 if arch == "riscv64" else 33
        actual = guest.process.wait(timeout=30)
        if actual != expected:
            raise RuntimeError(f"{arch} exited with {actual}, expected {expected}. See {guest.log}")


def run(arch, disk, work, results, *, kernel=None, v7=False, boot_marker=None):
    with start(arch, disk, work / f"{arch}-boot.log", kernel, rng=bool(boot_marker)) as guest:
        if boot_marker:
            guest.wait(boot_marker, 60)
        shell(guest, arch, v7)
        guest.expect("echo matrix-shell", r"^matrix-shell$")
        results["Shell"] = "PASS"
        guest.app("run /boot/HELLO.ELF", r"^Hello from an OurOS EL0 application\.$")
        results["Exec"] = "PASS"
        guest.app("run /boot/BADPTR.ELF", r"^PASS: EL0 syscall pointers rejected kernel/null/overflow ranges; valid cursor unchanged\.$")
        results["User pointer containment"] = "PASS"
        if arch == "x86_64":
            guest.app("run /boot/XLIB.ELF", "PASS: x86_64 dependent PIE libraries and private relocation state.")
        if arch == "riscv64" and boot_marker:
            guest.app("run /boot/RVMAP.ELF", "PASS: RV64 shared anonymous fork and private COW.")
            guest.app("run /boot/RVPIE.ELF", "PASS: RV64 static PIE applied a relative relocation.")
            guest.expect("run /boot/RVBADPIE.ELF", "shell: launch/wait failed")
            guest.expect("export PATH=/boot && getenv PATH", r"^/boot$")
            guest.app("run /boot/RVLIBA.ELF fault", status=125)
            guest.expect("/boot/RVLIBA.ELF | /boot/RVLIBB.ELF", "PASS: RV64 shared library calls and private globals.")
            guest.wait(r"^pipeline exit=0$")
        guest.app("run /boot/FORKCHK.ELF", r"^PASS: .*fork (?:context|resumed)")
        if arch != "aarch64":
            name = "RV64" if arch == "riscv64" else "x86_64"
            marker = f"PASS: {name} PID namespace IDs, nested visibility and teardown."
            if marker not in guest.lines:
                raise RuntimeError(f"Missing {marker!r}. See {guest.log}")
        results["Fork"] = "PASS"
        guest.send("echo matrix-pipe | cat")
        guest.wait(r"^matrix-pipe$")
        guest.wait(r"^pipeline exit=0$")
        guest.send("echo matrix-chain | cat | cat")
        guest.wait(r"^matrix-chain$")
        guest.wait(r"^pipeline exit=0$")
        rv_shared = arch == "riscv64" and bool(boot_marker)
        if rv_shared:
            guest.expect("/boot/RVSMP.ELF p | /boot/RVSMP.ELF c", r"^pipeline exit=0$")
            # A broken pipe on the legacy stdout syscall sets the process I/O error status.
            guest.expect("/boot/RVSMP.ELF e | /boot/RVSMP.ELF q", r"^pipeline exit=74$")
        results["Pipeline"] = "PASS"
        guest.expect("write /data/arch-check persistent-matrix && echo matrix-write-ok", r"^matrix-write-ok$")
        guest.expect("cat /data/arch-check", r"^persistent-matrix(?:\s*user:.*)?$")
        guest.expect("sync && echo matrix-sync-ok", r"^matrix-sync-ok$")
        stop(guest, arch, require_worker=rv_shared)
    with start(arch, disk, work / f"{arch}-reopen.log", kernel) as guest:
        if boot_marker:
            guest.wait(boot_marker, 60)
        shell(guest, arch, v7)
        guest.expect("cat /data/arch-check", r"^persistent-matrix(?:\s*user:.*)?$")
        stop(guest, arch)
    results["Persistent data"] = "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="AArch64 two-partition boot image")
    parser.add_argument("--riscv-shared", type=Path, metavar="BUILD_DIR", help="Use the RV64 shared-core build")
    parser.add_argument("--report", type=Path, default=ROOT / "build/arch-acceptance/matrix.md")
    args = parser.parse_args()
    if not args.image and not args.riscv_shared:
        parser.error("provide --image for the full matrix or --riscv-shared for the RV64 column")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=args.report.parent))
    sources = {"aarch64": args.image, **{arch: ROOT / path for arch, path in DISKS.items()}}
    architectures = ARCH if args.image else ("riscv64",)
    rv_options = {}
    if args.riscv_shared:
        shared = args.riscv_shared.resolve()
        sources["riscv64"] = shared / "OurOS-QEMU-RV64-root.img"
        rv_options = {"kernel": shared / "OurOS-QEMU-RV64.img",
                      "boot_marker": "OurOS: RV64 shared process, syscall and VFS core"}
    reports = {}
    errors = []
    with tempfile.TemporaryDirectory(dir=work) as raw:
        for arch in architectures:
            disk = Path(raw) / f"{arch}.img"
            reports[arch] = results = dict.fromkeys(CAPABILITIES, "Untested")
            try:
                shutil.copyfile(sources[arch], disk)
                run(arch, disk, work, results, **(rv_options if arch == "riscv64" else {}))
            except (OSError, RuntimeError, TimeoutError, subprocess.TimeoutExpired) as error:
                errors.append(f"{arch}: {error}")
    names = {"aarch64": "AArch64", "riscv64": "RV64", "x86_64": "x86_64"}
    summary = ["| Check | " + " | ".join(names[arch] for arch in architectures) + " |",
               "|" + " --- |" * (len(architectures) + 1)]
    summary.extend(f"| {name} | " + " | ".join(reports[arch][name] for arch in architectures) + " |"
                   for name in CAPABILITIES)
    summary += ["", f"UART logs: {work}"]
    if errors:
        summary += ["", *errors]
    report = "\n".join(summary) + "\n"
    args.report.write_text(report, encoding="utf-8")
    print(report)
    if errors:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
