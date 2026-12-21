"""Qualify writable QEMU storage with flushed bytes, interruption and removal."""
import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import socket
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WORK = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
CUT = runpy.run_path(str(ROOT / "scripts/image-pi5-cut.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
SENTINEL = "storage-durability"
CUT_HASH = hashlib.sha256(bytes((i * 29 + 7) & 255 for i in range(4096))).hexdigest()
FLUSH = {
    "usb": "BOT SYNCHRONIZE CACHE or verified write-through",
    "sd": "SDHCI waits for card ready. Card-internal cache persistence is unverified.",
    "nvme": "NVMe Flush completion",
}


@contextmanager
def guest(kernel, disk, log, transport, spare=None, medium=None):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    command = [str(QEMU), "-machine", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
               "-accel", "tcg", "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio",
               "-kernel", str(kernel), "-append", "ouros.startup=monitor",
               "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on", "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"file={disk},if=none,format=raw,cache=writeback,id=disk" + (",discard=unmap" if transport == "virtio" else "")]
    if transport in ("usb", "usb3"):
        controller = "qemu-xhci,id=xhci,p2=0,p3=1" if transport == "usb3" else "qemu-xhci,id=xhci,p3=0"
        command += ["-device", controller,
                    "-device", "usb-storage,bus=xhci.0,drive=disk,id=removable"]
    else:
        command += ["-device", "virtio-blk-device,drive=disk,id=removable"]
    if medium == "usb":
        command += ["-device", "qemu-xhci,id=xhci,p3=0",
                    "-drive", f"file={spare},if=none,format=raw,cache=writeback,id=usb",
                    "-device", "usb-storage,bus=xhci.0,drive=usb"]
    if medium == "nvme":
        command += ["-device", "pcie-root-port,id=nvport,chassis=1",
                    "-drive", f"file={spare},if=none,format=raw,cache=writeback,id=nv",
                    "-device", "nvme,drive=nv,serial=SPARE0,bus=nvport,id=spare"]
    if medium == "sd":
        command += ["-drive", f"file={spare},if=none,format=raw,cache=writeback,id=sd",
                    "-device", "sdhci-pci", "-device", "sd-card,drive=sd"]
    with WORK["Guest"](QEMU, kernel, disk, 0, log, command=command) as session:
        deadline = time.monotonic() + 10
        while True:
            try:
                connection = socket.create_connection(("127.0.0.1", port), timeout=10)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        with connection, connection.makefile("rwb") as qmp:
            json.loads(qmp.readline())

            def rpc(operation, **kwargs):
                qmp.write(json.dumps({"execute": operation, "arguments": kwargs}).encode() + b"\n")
                qmp.flush()
                while True:
                    reply = json.loads(qmp.readline())
                    if "return" in reply or "error" in reply:
                        return reply

            assert "return" in rpc("qmp_capabilities")
            yield session, rpc


def boot_only(g):
    g.wait("Kernel monitor ready", 60)
    g.expect("irqinit", "GICv2 initialization: ok")
    g.expect("timerstart", "Periodic physical timer started")


def cached_write(g, text):
    g.expect("appshell", "OurOS EL0 shell")
    g.expect(f"write /data/proof.txt {text} && sync && echo flushed", "^flushed$")
    g.expect("exit", "App resources restored")


def raw_check(disk, expected, compiler):
    read_file = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))["read_file"]
    observed, _ = read_file(disk, "proof.txt")
    assert observed in (expected.encode(), (expected + "\n").encode())
    assert "Journal empty." in WORK["fsck"](disk, compiler)
    return hashlib.sha256(observed).hexdigest()


def qualify_disk(args, work, transport):
    disk = work / f"{transport}.img"
    WORK["format_v7"](args.source, disk, 32, path_cow=True, large_index=True)
    for case in ("clean", "kill", "remove"):
        text = f"{SENTINEL}-{transport}-{case}"
        with guest(args.kernel, disk, args.output / f"{transport}-{case}.log", transport) as (g, rpc):
            g.boot(data_expected="/data: OurFS v7")
            if transport == "usb3":
                assert any("speed_id=4" in line for line in g.lines), "SuperSpeed transport was not selected"
            cached_write(g, text)
            result = {"flush": "PASS"}
            if case == "clean":
                if transport == "virtio":
                    g.expect("datatrim", r"Trim blocks=[1-9]\d* next=\d+")
                    result["discard"] = "PASS"
                    g.expect("cat /data/proof.txt", f"^{text}$")
                    g.expect("datacheck", "PASS: OurFS v7 inode reachability")
                g.poweroff()
            elif case == "kill":
                g.process.kill()
            else:
                reply = rpc("device_del", id="removable")
                if "error" in reply and transport == "virtio":
                    result["removal"] = reply["error"]["desc"]
                    g.poweroff()
                else:
                    if "error" in reply:
                        raise RuntimeError(reply)
                    observed = g.expect("write /data/removed.txt must-fail", r"storage I/O error|read-only filesystem", timeout=15)
                    result["removal"] = observed.group()
                    g.process.kill()
        with guest(args.kernel, disk, args.output / f"{transport}-{case}-reopen.log", transport) as (g, _):
            g.boot(data_expected="/data: OurFS v7")
            g.expect("cat /data/proof.txt", f"^{text}$")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            if case == "remove":
                g.expect("ls /data/removed.txt", r"fs: path not found")
            g.poweroff()
        result["remount"] = "PASS"
        result["durable_payload_sha256"] = raw_check(disk, text, args.host_compiler)
        yield case, result


def qualify_spare(args, work, medium):
    scratch = work / f"{medium}-journal.img"
    CUT["make_fixture"](scratch)
    cmd = f"{medium}cut"

    def session(case):
        return guest(args.kernel, args.source, args.output / f"{medium}-{case}.log", "virtio", scratch, medium)

    if medium in ("sd", "nvme"):
        original = hashlib.sha256(scratch.read_bytes()).hexdigest()
        with session("roundtrip") as (g, _):
            boot_only(g)
            g.expect(f"{medium}roundtrip", "PASS: SD spare roundtrip and detach" if medium == "sd" else
                     "PASS: NVMe spare recovery and detach", 90)
            g.poweroff()
        assert hashlib.sha256(scratch.read_bytes()).hexdigest() == original, "Spare roundtrip changed fixture bytes"

    with session("before") as (g, _):
        boot_only(g)
        g.expect(f"{cmd} before", "CUT READY: before-publication", 90)
        g.process.kill()
    for boot in range(2):
        with session(f"old-{boot}") as (g, _):
            boot_only(g)
            g.expect(f"{cmd} recover-old", "PASS: unpublished storage checkpoint absent", 90)
            g.poweroff()
    with session("commit") as (g, _):
        boot_only(g)
        g.expect(cmd, f"CUT READY: {medium} sha256={CUT_HASH}", 90)
        g.process.kill()
    with session("replay-cut") as (g, _):
        boot_only(g)
        g.expect(f"{cmd} replay-cut", "CUT READY: replay-home-sector=0", 90)
        g.process.kill()
    for phase in ("replayed", "retained"):
        with session(phase) as (g, _):
            boot_only(g)
            g.expect(f"{cmd} recover", f"PASS: storage cut {phase} {medium} sha256={CUT_HASH}", 90)
            g.poweroff()
    return {"marked_roundtrip": "PASS" if medium in ("sd", "nvme") else "Not run",
            "unpublished_cut": "PASS", "published_cut": "PASS", "replay_cut": "PASS",
            "clean_reopen": "PASS", "durable_payload_sha256": CUT_HASH,
            "flush_contract": FLUSH[medium],
            "surprise_removal": "Unverified in this QEMU test."}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path)
    cli.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    cli.add_argument("--host-compiler", type=Path, required=True)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        work = Path(tmp)
        # Spare-device cases boot from a private copy because poweroff may touch it.
        report = {name: dict(qualify_disk(args, work, name)) for name in ("usb", "usb3", "virtio")}
        source = work / "boot.img"
        shutil.copyfile(args.source, source)
        args.source = source
        report["usb"]["journal_cuts"] = qualify_spare(args, work, "usb")
        for medium in ("sd", "nvme"):
            report[medium] = qualify_spare(args, work, medium)
        report["physical"] = dict.fromkeys(("usb", "sd", "nvme"), "Pending hardware evidence")
        report["scope"] = "QEMU process stops and device emulation. Physical power and cache loss are untested."
    (args.output / "matrix.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
