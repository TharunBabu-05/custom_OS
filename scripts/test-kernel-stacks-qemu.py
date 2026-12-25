"""Check per-thread kernel stacks (kernel plan task 523) in QEMU.

1. 1,000 thread create and exit cycles (THRCHK churn) each run on their
   own kernel stack, and afterwards the kernel stack, page and heap
   counts are back at the baseline taken after a warm-up run.
2. Sleeps of two threads, and contended mutex (futex) waits, wait inside
   the kernel (task 524), and every parked wait resumes from the kernel loop.
3. Four SVCFUZZ processes on four CPUs take their system calls on
   per-thread stacks on the worker CPUs; no stack stays allocated.
4. Services wait in one session after another while the monitor steps them
   in between: no parked wait is left behind, and a service that ends
   during a session gives its kernel stack back without failing the
   session's resource check.
5. A recursion on a kernel stack runs into the guard page. The kernel
   names the overflow and the stack and halts instead of faulting again.
"""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
DEPTH_SHARE = 0.75  # share of a kernel stack a test workload may use


def boot(kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-device", "qemu-xhci,id=xhci,p3=0", "-drive",
            f"file={disk},if=none,format=raw,id=fixture", "-device", "usb-storage,bus=xhci.0,drive=fixture"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def stacks(guest):
    line = guest.check("kstackinfo", "Kernel stacks:")
    fields = {key: value for key, value in re.findall(r"(\w+)=(\w+)", line)}
    assert fields["enabled"] == "yes", line
    return {key: int(value) for key, value in fields.items() if value.isdigit()}


def usage(guest):
    guest.send("meminfo")
    allocated = guest.wait("Allocated:")
    guest.send("heapinfo")
    objects = re.search(r"objects=(\d+)", guest.wait("objects=")).group(1)
    return allocated.split()[1], int(objects)


def churn(guest, cycles):
    guest.send(f"appterm 120 /boot/THRCHK.ELF churn {cycles}")
    guest.wait(f"PASS: thread create and exit cycles={cycles}", 180)
    guest.wait("App resources restored", 30)


def ready(guest):
    guest.wait("Kernel monitor ready")
    time.sleep(0.3)
    guest.check("storageinit", "/boot: FAT32")
    guest.check("irqinit", "GICv2 initialization")
    guest.check("timerstart", "Periodic physical timer started")


def session(guest, command, marker, timeout=20):
    """Run a foreground session; stop at once if it fails or the kernel does."""
    guest.send(command)
    seen, deadline = False, time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(0.1, deadline - time.monotonic()))
        assert "FAIL" not in line and "FATAL" not in line, line
        seen |= marker in line
        if "App resources restored" in line:
            assert seen, f"{command} ended without {marker!r}"
            return
    raise AssertionError(f"{command} did not finish in {timeout} s")


def services(kernel, disk):
    with boot(kernel, disk) as process:
        guest = Console(process)
        try:
            ready(guest)
            for command in ("svc start -n parent /boot/IPCECHO.ELF serve parent",
                            "svc start -n child -d parent -r 1 /boot/CORECHK.ELF service-crash",
                            "svc start -n side /boot/IPCECHO.ELF serve side"):
                guest.check(command, "Service started")
            time.sleep(1)  # each has run, and the child has used its restart
            for call in range(6):
                session(guest, f"appexec /boot/IPCECHO.ELF call side call-{call}", f"IPC echo matched: call-{call}")
                time.sleep(0.1)  # the monitor steps the services
            idle = stacks(guest)
            assert idle["parked"] == idle["resumed"] > 0 and idle["live"] == 2, idle
            print(f"PASS: services waited through 6 sessions; {idle['parked']} parked waits all resumed.", flush=True)
            # The service and the session run equally long and the session starts later.
            guest.check("svc start -n ending /boot/PERF.ELF timer 4000", "Service started")
            time.sleep(0.2)
            running = stacks(guest)
            assert running["live"] == 3, running
            session(guest, "appterm 60 /boot/PERF.ELF timer 4000", "timer", 70)
            ended = stacks(guest)
            assert ended["live"] == 2 and ended["freed"] == running["freed"] + 2, (running, ended)
            print("PASS: a service that ended during a session returned its kernel stack.", flush=True)
        finally:
            process.kill()
            process.wait()


def workload(kernel, disk):
    with boot(kernel, disk) as process:
        guest = Console(process)
        try:
            ready(guest)
            churn(guest, 10)  # warm the block cache and shared ELF pages
            before, base = usage(guest), stacks(guest)
            assert base["live"] == 0 and base["failures"] == 0, base
            churn(guest, 1000)
            after, end = usage(guest), stacks(guest)
            assert end["live"] == 0 and end["failures"] == 0 and end["deferred"] == 0, end
            assert end["allocated"] - base["allocated"] >= 1001, (base, end)
            assert end["freed"] == end["allocated"], end
            assert after == before, (before, after)
            print(f"PASS: 1000 thread cycles used {end['allocated'] - base['allocated']} kernel stacks; "
                  f"pages {after[0]} MB and {after[1]} heap objects match the baseline.", flush=True)
            guest.send("appterm 30 /boot/THRCHK.ELF sleep")
            guest.wait("PASS: two threads slept 40 times while the main thread computed.", 40)
            guest.wait("App resources restored", 30)
            slept = stacks(guest)
            parks = slept["parked"] - end["parked"]
            assert parks >= 40 and slept["resumed"] == slept["parked"] and slept["live"] == 0, (end, slept)
            print(f"PASS: {parks} sleeps waited inside the kernel and each one resumed from the kernel loop.",
                  flush=True)
            guest.send("appterm 30 /boot/THRCHK.ELF mutexes")
            guest.wait("PASS: contended mutex sleeps and wakes", 40)
            guest.wait("App resources restored", 30)
            locked = stacks(guest)
            waits = locked["parked"] - slept["parked"]
            assert waits > 0 and locked["resumed"] == locked["parked"] and locked["live"] == 0, (slept, locked)
            print(f"PASS: {waits} contended mutex (futex) waits parked inside the kernel and resumed.", flush=True)
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready")
            ids = re.findall(r"\bUOS_SYS_\w+\s*=\s*\d+", (ROOT / "include/user_abi.h").read_text())
            guest.send("appmulti -t 20 " + " ".join(["/boot/SVCFUZZ.ELF"] * 4))
            for _ in range(4):
                guest.wait(f"PASS: SVCFUZZ covered {len(ids)} syscall IDs", 40)
            guest.wait("App resources restored")
            final = stacks(guest)
            assert final["live"] == 0 and final["failures"] == 0, final
            assert final["deepest"] < final["bytes"] * DEPTH_SHARE, final
            guest.check("smpirq off", "Secondary SGI routes released")
            guest.check("smpstop", "Secondary CPU stacks released")
            print(f"PASS: four-CPU SVCFUZZ on per-thread stacks; deepest use {final['deepest']} of {final['bytes']} bytes.",
                  flush=True)
        finally:
            process.kill()
            process.wait()


def overflow(kernel, disk):
    with boot(kernel, disk) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready")
            time.sleep(0.3)
            guest.send("kstacktest overflow")
            report = guest.wait("FATAL: kernel stack overflow", 20)
            owner = guest.wait("Kernel stack owner:", 5)
            guest.wait("CPU halted", 5)
            fields = dict(re.findall(r"(\w+)=(0x[0-9a-f]+)", report))
            low, high = (int(value, 16) for value in report.split("stack=")[1].split()[0].split("-"))
            far = int(fields["far"], 16)
            size = high - low
            assert size >= 16384 and low - size <= far < low, report
            time.sleep(1.5)
            repeated = [line for line in guest.recent if "FATAL" in line]
            assert len(repeated) == 1, repeated
            print(f"PASS: guard page fault at {fields['far']} reported once; {owner}", flush=True)
        finally:
            process.kill()
            process.wait()


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "kernel-stacks.img"
        shutil.copyfile(image, disk)
        workload(kernel, disk)
        services(kernel, disk)
        overflow(kernel, disk)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
