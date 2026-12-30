"""Take a CPU offline and back online 100 times (kernel plan task 545).

On a four-CPU QEMU guest with secondary SGIs on, `cpu cycle 0x2 100` sends
an IPI round to the other secondaries, then powers CPU 0x2 off with PSCI
CPU_OFF (its UART and SGI routes move first), then brings it back with
CPU_ON, 100 times. Every cycle must complete and the free page count must
be unchanged, so no stack, magazine or page lease is stranded. With the CPU
offline, a multicore run of six FPCHK processes must use the remaining CPUs
and pass; then the CPU comes back online. The startup cases also exercise
automatic init and supervised service placement, and take a CPU offline
and back online while a shell child thread is still running (task 580).
"""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
CYCLES = 100
PASS = "PASS: FP/SIMD fresh zero state, V0-V31 and FPCR preserved"


class Log:
    """Keeps every console line for the counts at the end."""

    def __init__(self):
        self.lines = []

    def capture(self, stream, emit):
        for line in stream:
            self.lines.append(line.decode(errors="replace").rstrip())
            emit(line)

    def assertion(self, marker):
        pass

    def missing(self, eof):
        pass


def run(kernel, image, cycles):
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "hotplug.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("smpstart", "Secondary CPUs online=3", 30)
                guest.check("smpirq on", "Secondary SGI routes ready")
                cycle = guest.check(f"cpu cycle 0x2 {cycles}", "CPU cycle", 300)
                guest.check("cpu offline 0x2", "offline (PSCI CPU_OFF).", 30)
                mark = len(log.lines)
                guest.check("proclimits 7 3", "Process capacity: foreground=7")
                guest.send("appmulti -t 30 -n 6 /boot/FPCHK.ELF")
                summary = guest.wait("Multicore EL0 workers=", 120)
                guest.wait("App resources restored", 60)
                run_lines = log.lines[mark:]
                guest.check("cpu online 0x2", "back online.", 30)
            finally:
                process.kill()
                process.wait()
    assert cycle.startswith("PASS"), cycle
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", cycle)}
    assert fields["offline"] == cycles and fields["online"] == cycles, cycle
    assert fields["free_pages_before"] == fields["after"], cycle
    workers = int(re.search(r"workers=(\d+)", summary)[1])
    passes = "\n".join(run_lines).count(PASS)
    assert workers == 2, summary
    assert passes == 6, f"{passes} of 6 FPCHK runs passed with a CPU offline"
    print(f"PASS: {cycles} offline/online cycles of CPU 0x2 completed with {fields['peer_ipi_replies']} peer IPI "
          f"replies and no page stranded; with it offline, six FPCHK processes ran on {workers} workers and passed.",
          flush=True)


def load_probe(image, disk, work):
    compiler = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"))
    app = work / "CPUHOT.ELF"
    subprocess.run([compiler, "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
                    "-fno-stack-protector", "-fno-pie", "-fno-pic", "-mgeneral-regs-only", "-mno-outline-atomics",
                    "-ffunction-sections", "-fdata-sections", "-nostdlib", "-Iinclude", "-Iuser/runtime",
                    "-Wl,--build-id=none,--gc-sections,-z,max-page-size=4096,-T,user/runtime/user.ld",
                    "user/runtime/start.S", "user/runtime/sigreturn.S", "tests/aarch64_cpu_session.c", "-o", app],
                   cwd=ROOT, check=True)
    shutil.copyfile(image, disk)
    fat = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
    with disk.open("r+b") as file:
        _, start, length = fat["partition"](fat["read"](file, 0), 0)
        volume = fat["Fat"](file, start, length)
        volume.add_file(b"CPUHOT  ELF", app.read_bytes())
        volume.add_file(b"INIT    CFG", b"once cpu /boot/CPUHOT.ELF i\n")


def verify_live(kernel, image, cycles):
    logs = ROOT / "build/handoff-test"
    logs.mkdir(parents=True, exist_ok=True)
    server = runpy.run_path(str(ROOT / "scripts/test-portability-profiles.py"))
    with tempfile.TemporaryDirectory(dir=logs) as raw:
        work = Path(raw)
        disk = work / "cpu-session.img"
        load_probe(image, disk, work)
        for profile in ("init", "server", "shell"):
            port = 0
            if profile == "server":
                with socket.socket() as reserve:
                    reserve.bind(("127.0.0.1", 0))
                    port = reserve.getsockname()[1]
            with Guest(DIAG["QEMU"], kernel, disk, port, logs / f"cpu-session-{profile}.log",
                       append=f"ouros.startup={profile}", smp=4, serial_socket=True) as guest:
                if profile == "shell":
                    guest.wait("Boot menu")
                    guest.send("1")
                guest.wait("Secondary CPUs online=3")
                guest.wait("Secondary SGI routes ready")
                if profile == "init":
                    guest.wait("PASS: init child ran on logical CPU 2")
                    guest.wait("Init shut down cleanly")
                elif profile == "server":
                    guest.wait("Headless server: primary-bound TCP fixture started")
                    guest.wait("Kernel monitor ready")
                    server["listener_ready"](guest)
                    server["echo"](port)
                    server["service_done"](guest)
                    guest.expect("svc start -n cpuprobe /boot/CPUHOT.ELF s", "Service started")
                    until = time.monotonic() + 10
                    while time.monotonic() < until:
                        line = guest.expect("svc status cpuprobe", r"^Service name=cpuprobe .*$")[0]
                        if "active=no" in line:
                            assert "last_reason=1 last_code=0 cleanup=ok" in line, line
                            break
                        time.sleep(0.1)
                    else:
                        raise RuntimeError("Supervised service did not finish on a routed worker")
                else:
                    guest.wait("OurOS EL0 shell")
                    guest.send(f"run -t 180 /boot/CPUHOT.ELF {cycles}")
                    guest.wait("CPU workload pinned to logical CPU 2")
                    guest.serial.sendall(b"\x1e-2")
                    guest.wait("CPU session offline refused: an active task requires that CPU")
                    guest.serial.sendall(b"g")
                    for _ in range(cycles):
                        guest.wait("CPU workload ready to migrate", 15)
                        guest.serial.sendall(b"\x1e-2")
                        guest.wait(r"CPU session logical=2 state=offline mask=0x0*b$")
                        guest.wait("CPU workload resumed on logical CPU 1")
                        guest.serial.sendall(b"\x1e+2")
                        guest.wait(r"CPU session logical=2 state=online mask=0x0*f$")
                    guest.wait("PASS: CPU hotplug thread joined after every migration")
                    guest.wait(r"^child exit=0$")
                    guest.send("exit")
                    guest.wait("App resources restored")
                guest.poweroff()
    print(f"PASS: automatic init and server dispatch on secondary CPUs, and {cycles} live shell hotplug cycles.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--cycles", type=int, choices=range(1, CYCLES + 1), default=CYCLES)
    parser.add_argument("--live-only", action="store_true")
    options = parser.parse_args()
    kernel, image = options.kernel.resolve(), options.image.resolve()
    if not options.live_only:
        run(kernel, image, options.cycles)
    verify_live(kernel, image, options.cycles)
