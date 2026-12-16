"""Exercise huge pages, paging under pressure, and kernel debug memory checks."""

import argparse
from contextlib import contextmanager
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from ci_qemu import Evidence

ROOT = Path(__file__).resolve().parents[1]
helpers = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console, QEMU = helpers["Console"], helpers["QEMU"]


@contextmanager
def session(kernel, extra=(), ram=128, boot="ouros.startup=monitor", stderr=None, cpu="cortex-a76"):
    args = [QEMU, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", cpu,
            "-smp", "4", "-m", str(ram), "-display", "none", "-monitor", "none",
            "-net", "none", "-serial", "stdio", "-kernel", kernel.with_suffix(".bin"),
            "-append", boot, *extra]
    evidence = Evidence(args, "qemu-session")
    with evidence.start(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr,
                        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
        failure = None
        try:
            console = Console(process, evidence)
            console.wait("Kernel monitor ready")
            yield console
        except BaseException as error:
            failure = error
            raise
        finally:
            killed = process.poll() is None
            if killed:
                process.kill()
            process.wait()
            evidence.finish(process, failure, killed)


def timer(console):
    console.check("irqinit", "GICv2 initialization")
    console.check("timerstart", "Periodic physical timer started")


def vm(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "swap.img"
        shutil.copyfile(image, disk)
        devices = ["-device", "qemu-xhci,id=xhci,p3=0",
                   "-drive", f"file={disk},if=none,format=raw,id=fixture",
                   "-device", "usb-storage,bus=xhci.0,drive=fixture",
                   "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device"]
        with session(kernel, devices, ram=48) as guest:
            guest.check("storageinit", "/boot: FAT32")
            guest.check("datainit", "/data: OurOS extents v5")
            guest.check("heapblocktest", "PASS: kernel heap L2 block")
            print("PASS: contiguous kernel arena used an L2 block and released its backing.")
            timer(guest)
            guest.check("swapon /data/.vm-swap", "Disk swap enabled.")
            guest.check("appshell", "OurOS EL0 shell")
            guest.check("run /boot/VMCHK.ELF Huge", "PASS: EL0 huge-page faults")
            guest.wait("child exit=0")
            print("PASS: EL0 2 MiB mapping, protection, fork isolation and cleanup.")
            guest.check("run -t 30 /boot/OOMCHK.ELF swapthreads",
                        "PASS: shared VM thread recovered swapped pages.", timeout=40)
            guest.wait("child exit=0")
            guest.check("run -t 30 /boot/OOMCHK.ELF", "PASS: physical pressure reaped", timeout=40)
            guest.wait("child exit=0")
            guest.check("exit", "App resources restored")
            line = guest.check("swapinfo", "Swap RAM used=")
            assert re.search(r"RAM used=0 disk_enabled=1 disk_used=0 compressed_out=[1-9]\d* "
                             r"disk_out=[1-9]\d* compressed_in=[1-9]\d* disk_in=[1-9]\d* errors=0 ram_encrypted=1", line), line
            # The first pass warms the boot-sector cache. Verify the same
            # physical-page baseline before and after a second pressure run.
            baseline = guest.check("meminfo", "allocated_pages=")
            guest.check("appshell", "OurOS EL0 shell")
            guest.check("run -t 30 /boot/OOMCHK.ELF swapthreads",
                        "PASS: shared VM thread recovered swapped pages.", timeout=40)
            guest.wait("child exit=0")
            guest.check("run -t 30 /boot/OOMCHK.ELF", "PASS: physical pressure reaped", timeout=40)
            guest.wait("child exit=0")
            guest.check("exit", "App resources restored")
            recovered = guest.check("meminfo", "allocated_pages=")
            assert baseline == recovered, (baseline, recovered)
            guest.check("svc start -n swapcheck /boot/OOMCHK.ELF swapwait", "Service started.")
            deadline = time.monotonic() + 25
            while time.monotonic() < deadline:
                active = guest.check("swapinfo", "Swap RAM used=")
                if re.search(r"disk_enabled=1 disk_used=[4-8]", active):
                    break
                status = guest.check("svc status swapcheck", "Service name=swapcheck")
                assert "active=yes" in status, status
            else:
                raise RuntimeError(f"Service never filled its disk swap slots: {active}")
            guest.check("swapoff", "Disk swap disabled.")
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                status = guest.check("svc status swapcheck", "Service name=swapcheck")
                if "active=no" in status:
                    assert "last_code=0 cleanup=ok" in status, status
                    break
            else:
                raise RuntimeError("Swap test service did not finish")
            guest.check("datacheck", "matches_mounted=yes")
            before = guest.check("meminfo", "allocated_pages=")
            guest.check("compacttest", "PASS: compaction moved private mappings and reserved a contiguous run.")
            after = guest.check("meminfo", "allocated_pages=")
            assert before == after, (before, after)
            guest.check("fileinfo", "Open files: 0/16")
            print(f"PASS: RAM and disk reclaim, page-in, OOM fallback, and draining live disk slots. {line}")


def debug(kernel):
    port = helpers["local_port"]()
    device = ["-serial", f"tcp:127.0.0.1:{port},server=on,wait=off"]
    with session(kernel, device, boot="ouros.startup=monitor ouros.debug=on") as guest:
        def trigger():
            guest.wait("GDB RSP continued.")
            guest.send("debugwatch")

        for count, (command, report) in enumerate([
            ("watch", "Hardware watchpoint 1"), ("rwatch", "Hardware read watchpoint 1"),
            ("awatch", "Hardware access (read/write) watchpoint 1"),
        ], start=1):
            guest.check("debugbreak", "GDB RSP waiting on UART1")
            output = helpers["gdb_run"](kernel, port, [f"{command} -l debug_watch_value", "continue",
                                                        "delete 1", "hbreak console_write", "continue",
                                                        "detach"], trigger)
            assert report in output and "Breakpoint 2," in output, output
            guest.wait(f"Watchpoint test value={count}")
            print(f"PASS: guest hardware {command}, continue and detach through GDB.")


def pan(kernel, image):
    devices = ["-device", "qemu-xhci,id=xhci,p3=0",
               "-drive", f"file={image},if=none,format=raw,id=fixture,readonly=on",
               "-device", "usb-storage,bus=xhci.0,drive=fixture"]
    marker = "PASS: PAN blocks EL1 reads and writes"
    with session(kernel, devices, cpu="max") as guest:
        guest.check("storageinit", "/boot: FAT32")
        timer(guest)
        guest.check("pantest", marker)
        guest.check("appshell", "OurOS EL0 shell")
        guest.check("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application.")
        guest.wait("child exit=0")
        guest.check("run /boot/FAULT.ELF", "child exit=125")
        guest.check("exit", "cleanup=restored")
        guest.check("pantest", marker)
        guest.check("smpstart", "Secondary CPUs online=3")
        guest.check("smpirq on", "Secondary SGI routes ready")
        guest.send("appmulti -t 1 /boot/SPIN.ELF /boot/SPIN.ELF /boot/SPIN.ELF /boot/SPIN.ELF")
        guest.wait("Multicore EL0 workers=3", 25)
        summary = guest.wait("cleanup=restored")
        assert re.search(r"\bpreemptions=[1-9]\d*", summary), summary
        guest.check("smpirq off", "Secondary SGI routes released")
        guest.check("smpstop", "Secondary CPU stacks released")
        guest.check("pantest", marker)
        guest.check("fileinfo", "Open files: 0/16")
    print("PASS: PAN survives EL0 syscall, fault, shell exit and multicore preemption.")


def hardening(kernel):
    with session(kernel) as guest:
        guest.check("guardedfree", "PASS: freed kernel heap VA is unmapped")
        timer(guest)
        guest.check("preempttest", "PASS: timer preemption preserved EL1 registers")
        guest.check("smpstart", "Secondary CPUs online=3")
        guest.check("smpmem 4", "PASS: SMP memory workers=3")
        guest.check("smpstop", "Secondary CPU stacks released")
        print("PASS: guarded free and randomized canaries survive EL1 task switches and preemption.")
    for command, marker in [
        ("kasanoverflow", "KASAN-lite: poisoned write at"),
        ("kasanuaf", "KASAN-lite: poisoned write at"),
        ("canarycheck", "FATAL: kernel stack canary changed at"),
    ]:
        with session(kernel) as guest:
            guest.check(command, marker)
            print(f"PASS: {command} stopped at {marker}.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    parser.add_argument("--debug-kernel", type=Path, default=ROOT / "build/debug-memory/handoff-test/kernel.elf")
    parser.add_argument("--only", choices=("all", "vm", "debug", "hardening", "pan"), default="all")
    options = parser.parse_args()
    if options.only in ("all", "vm"):
        vm(options.kernel.resolve(), options.image.resolve())
    if options.only in ("all", "debug"):
        debug(options.kernel.resolve())
    if options.only in ("all", "pan"):
        pan(options.kernel.resolve(), options.image.resolve())
    if options.only in ("all", "hardening"):
        hardening(options.debug_kernel.resolve())
