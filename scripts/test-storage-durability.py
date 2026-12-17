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


@contextmanager
def guest(kernel, disk, log, transport, spare=None):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    command = [str(QEMU), "-machine", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
               "-accel", "tcg", "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio",
               "-kernel", str(kernel), "-append", "ouros.startup=monitor",
               "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on", "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"file={disk},if=none,format=raw,cache=writeback,id=disk"]
    if transport == "usb":
        command += ["-device", "qemu-xhci,id=xhci,p3=0",
                    "-device", "usb-storage,bus=xhci.0,drive=disk,id=removable"]
    else:
        command += ["-device", "virtio-blk-device,drive=disk,id=removable"]
    if spare:
        command += ["-device", "pcie-root-port,id=nvport,chassis=1",
                    "-drive", f"file={spare},if=none,format=raw,cache=writeback,id=nv",
                    "-device", "nvme,drive=nv,serial=SPARE0,bus=nvport,id=spare"]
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
            cached_write(g, text)
            result = {"flush": "PASS"}
            if case == "clean":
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
                    observed = g.expect("write /data/removed.txt must-fail", r"storage I/O error|read-only filesystem")
                    result["removal"] = observed.group()
                    g.process.kill()
        with guest(args.kernel, disk, args.output / f"{transport}-{case}-reopen.log", transport) as (g, _):
            g.boot(data_expected="/data: OurFS v7")
            g.expect("cat /data/proof.txt", f"^{text}$")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.poweroff()
        result["remount"] = "PASS"
        result["durable_payload_sha256"] = raw_check(disk, text, args.host_compiler)
        yield case, result


def qualify_nvme(args, work):
    scratch = work / "nvme.img"
    CUT["make_fixture"](scratch)
    with guest(args.kernel, args.source, args.output / "nvme-before.log", "virtio", scratch) as (g, _):
        boot_only(g)
        g.expect("nvmecut before", "CUT READY: before-publication", 90)
        g.process.kill()
    for boot in range(2):
        with guest(args.kernel, args.source, args.output / f"nvme-old-{boot}.log", "virtio", scratch) as (g, _):
            boot_only(g)
            g.expect("nvmecut recover-old", "PASS: unpublished storage checkpoint absent", 90)
            g.poweroff()
    with guest(args.kernel, args.source, args.output / "nvme-commit.log", "virtio", scratch) as (g, _):
        boot_only(g)
        g.expect("nvmecut", f"CUT READY: nvme sha256={CUT_HASH}", 90)
        g.process.kill()
    with guest(args.kernel, args.source, args.output / "nvme-replay-cut.log", "virtio", scratch) as (g, _):
        boot_only(g)
        g.expect("nvmecut replay-cut", "CUT READY: replay-home-sector=0", 90)
        g.process.kill()
    for phase in ("replayed", "retained"):
        with guest(args.kernel, args.source, args.output / f"nvme-{phase}.log", "virtio", scratch) as (g, _):
            boot_only(g)
            g.expect("nvmecut recover", f"PASS: storage cut {phase} nvme sha256={CUT_HASH}", 90)
            g.poweroff()
    return {"unpublished_cut": "PASS", "published_cut": "PASS", "replay_cut": "PASS",
            "clean_reopen": "PASS", "durable_payload_sha256": CUT_HASH,
            "surprise_removal": "Unverified. Guest has no NVMe PCI hotplug support."}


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
        # The NVMe fixture boots from a private copy because poweroff may touch it.
        report = {name: dict(qualify_disk(args, work, name)) for name in ("usb", "virtio")}
        source = work / "boot.img"
        shutil.copyfile(args.source, source)
        args.source = source
        report["nvme"] = qualify_nvme(args, work)
    (args.output / "matrix.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
