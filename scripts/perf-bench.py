"""Measure OurOS in QEMU with a copy-on-write disk and a host TCP echo peer."""

import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import runpy
import socket
import subprocess
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
Console = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))["Console"]

METRICS = {
    "fork": ("us/op", lambda n, t: t / n),
    "page-fault": ("faults/s", lambda n, t: 1000000 * n / t),
    "memcpy": ("GB/s", lambda n, t: n / (1000 * t)),
    "pipe": ("MB/s", lambda n, t: n / t),
    "tcp": ("Mbps", lambda n, t: 8 * n / t),
    "extent-sync": ("us/op", lambda n, t: t / n),
}


@contextmanager
def guest_machine(qemu, kernel, image, disk, cpus=1, reuse=False, mount_expected="/data: OurOS"):
    if not reuse:
        qemu_img = qemu.with_name("qemu-img.exe" if qemu.suffix == ".exe" else "qemu-img")
        subprocess.run([qemu_img, "create", "-q", "-f", "qcow2", "-F", "raw", "-b", str(image), disk], check=True)
    arguments = [
        qemu, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-accel", "tcg",
        "-smp", str(cpus), "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio",
        "-kernel", kernel, "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
        "-netdev", "user,id=lan", "-device", "virtio-net-device,netdev=lan",
        "-device", "virtio-rng-device", "-device", "qemu-xhci,id=xhci,p3=0",
        "-drive", f"file={disk},if=none,format=qcow2,cache=writeback,id=disk",
        "-device", "usb-storage,bus=xhci.0,drive=disk",
    ]
    with subprocess.Popen(arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
        try:
            guest = Console(process)
            guest.wait("Kernel monitor ready", 45)
            time.sleep(0.4)
            guest.check("irqinit", "GICv2 initialization: ok")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("storageinit", "/boot: FAT32")
            mount = guest.check("datainit", mount_expected)
            yield guest, mount
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)


def network(guest):
    guest.check("qnet up", "virtio-net DHCP started")
    for _ in range(48):
        if "virtio-net ready" in guest.check("qnet", " address="):
            return
        time.sleep(0.5)
    raise RuntimeError("QEMU did not bring up its TCP interface")


@contextmanager
def tcp_echo(expected=256 * 1024):
    """One local fixture receives exactly one benchmark connection."""
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(85)
        errors, totals = [], []

        def reply():
            try:
                stream, _ = listener.accept()
                with stream:
                    stream.settimeout(65)
                    total = 0
                    while data := stream.recv(4096):
                        stream.sendall(data)
                        total += len(data)
                    totals.append(total)
            except OSError as error:
                errors.append(error)

        thread = threading.Thread(target=reply, daemon=True)
        thread.start()
        yield listener.getsockname()[1]
        thread.join(timeout=10)
        if errors:
            raise errors[0]
        if (expected is None and (len(totals) != 1 or totals[0] <= 0)) or (expected is not None and totals != [expected]):
            raise RuntimeError(f"TCP echo byte count differs: {totals}")


def read_measurements(guest, command, names, timeout=85):
    guest.send(command)
    measurements = {}
    for _ in names:
        line = guest.wait("PERF {", timeout)
        record = json.loads(line.split("PERF ", 1)[1])
        name = record["name"]
        if name not in names or name in measurements or record["amount"] <= 0 or record["us"] <= 0:
            raise RuntimeError(f"Invalid benchmark record: {record}")
        unit, convert = METRICS[name]
        measurements[name] = {**record, "value": convert(record["amount"], record["us"]), "unit": unit}
    guest.wait("child exit=0", timeout)
    return measurements


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def ring_check(guest):
    guest.check("run -t 30 /boot/PERF.ELF ring /boot/ELFCHK.ELF", "PASS: blocking ring timeout")
    guest.wait("child exit=0")
    with tcp_echo(expected=1) as port:
        guest.check(f"run /boot/PERF.ELF splice 10.0.2.2 {port}", "PASS: blocking batch spliced")
        guest.wait("child exit=0")


def run(image, kernel, qemu, output, repeat, baseline):
    OUT.mkdir(parents=True, exist_ok=True)
    batches = []
    with tempfile.TemporaryDirectory(prefix="perf-", dir=OUT) as staging:
        disk = Path(staging) / "perf.qcow2"
        with guest_machine(qemu, kernel, image, disk) as (guest, mount):
            if "extents v6" not in mount:
                raise RuntimeError("Use a v6 image to measure extent checkpoint flushes")
            guest.check("datawrite deferred", "extents v6 writable")
            network(guest)
            guest.check("appshell", "OurOS EL0 shell")
            ring_check(guest)
            for sample in range(repeat):
                reply = read_measurements(guest, "run -t 90 /boot/PERF.ELF",
                                          {"fork", "page-fault", "memcpy", "pipe"})
                reply.update(read_measurements(guest, "run -t 90 /boot/PERF.ELF sync /data/.perf-scratch",
                                               {"extent-sync"}))
                with tcp_echo() as port:
                    reply.update(read_measurements(guest, f"run -t 90 /boot/PERF.ELF tcp 10.0.2.2 {port}", {"tcp"}))
                batches.append(reply)
                print(f"PASS: benchmark sample {sample+1} verified against expected data", flush=True)
            guest.check("exit", "App resources restored")
            guest.check("poweroff", "Poweroff: storage synchronized and idle")
            if guest.process.wait(timeout=10):
                raise RuntimeError("QEMU exited with a storage error")
    from statistics import median
    summary = {name: {"unit": METRICS[name][0], "median": median(row[name]["value"] for row in batches)}
               for name in METRICS}
    if baseline:
        old = json.loads(baseline.read_text(encoding="utf-8"))
        for name, row in summary.items():
            prior = old["summary"][name]
            if prior["unit"] != row["unit"] or prior["median"] <= 0:
                raise ValueError(f"Invalid baseline for {name}")
            row["change_percent"] = 100 * (row["median"] / prior["median"] - 1)
    report = {"version": 1, "commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
              "working_tree_dirty": bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT)),
              "kernel_sha256": digest(kernel), "image_sha256": digest(image),
              "qemu": subprocess.check_output([qemu, "--version"], text=True).splitlines()[0],
              "samples": batches, "summary": summary}
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    for name, row in summary.items():
        delta = f" ({row['change_percent']:+.1f}%)" if "change_percent" in row else ""
        print(f"{name:12} {row['median']:10.3f} {row['unit']}{delta}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=QEMU)
    parser.add_argument("--output", type=Path, default=OUT / "perf-bench.json")
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--ring-only", action="store_true")
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    image, kernel, qemu = (p.resolve(strict=True) for p in (args.image, args.kernel, args.qemu))
    if args.ring_only:
        with tempfile.TemporaryDirectory(prefix="ring-", dir=OUT) as staging:
            with guest_machine(qemu, kernel, image, Path(staging) / "ring.qcow2") as (guest, _):
                network(guest)
                guest.check("appshell", "OurOS EL0 shell")
                ring_check(guest)
                guest.check("exit", "App resources restored")
                guest.check("fileinfo", "Open files: 0/16")
        print("PASS: blocking I/O ring with file and TCP splice in QEMU.")
    else:
        run(image, kernel, qemu, args.output.resolve(), args.repeat, args.baseline)
