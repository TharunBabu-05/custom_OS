"""Verify OurHV's nested guest, vCPU scheduling and restart on a scratch disk."""

import argparse
from contextlib import contextmanager
from pathlib import Path
import re
import runpy
import shutil
import socket
import struct
import tempfile
import threading


ROOT = Path(__file__).resolve().parents[1]
qemu = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))
OUT = qemu["OUT"]


def operations(image, kernel, emulator, logs):
    """Verify quota enforcement and publication boundaries on a private v7 copy."""
    guest_type = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as scratch:
        disk = Path(scratch) / "hv-operations.img"
        shutil.copyfile(image, disk)
        base = "/data/hv-base.img"
        digest_pattern = r"^([0-9a-f]{64})  /data/hv-base\.img$"
        with guest_type(emulator, kernel, disk, 0, logs / "before-cut.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.app(f"datagen > {base}")
            digest = guest.expect(f"sha256 {base}", digest_pattern)[1]
            guest.app(f"run -t 60 /boot/OURVM.ELF envelopecheck {base}", "PASS: OurHV resource envelopes")
            guest.app(f"run -t 60 /boot/OURVM.ELF overlaycheck {base}", "PASS: shared base and isolated overlays")
            guest.expect("exit", "App resources restored")
            guest.expect("hvinfo", "OurHV v2 VMs=0 pages=0")
            guest.expect("fileinfo", "Open files: 0/16")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect(f"ourvm boot-overlay /boot/HVGUEST.BIN {base} /data/hv-left.ov /data/hv-overlay.cp",
                         "OurOS guest shell")
            guest.expect("read", "sector=01")
            guest.expect("save", "ourvm: checkpoint committed")
            guest.wait("guest resumed")
            guest.expect("incvolatile", "sector=02")
            guest.process.kill()
        with guest_type(emulator, kernel, disk, 0, logs / "after-cut.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.expect("appshell", "OurOS EL0 shell")
            if guest.expect(f"sha256 {base}", digest_pattern)[1] != digest:
                raise RuntimeError("The shared base image changed")
            guest.app("ourvm inspect /data/hv-overlay.cp", r"checkpoint v4 .*devices=0x3")
            guest.expect("ourvm load /data/hv-overlay.cp", "guest resumed")
            guest.expect("read", "sector=01")
            guest.app("quit")
            guest.expect(f"ourvm boot-overlay /boot/HVGUEST.BIN {base} /data/hv-right.ov", "OurOS guest shell")
            guest.expect("read", "sector=02")
            guest.app("quit")
            guest.expect("mv /data/hv-left.ov /data/hv-held.ov && echo overlay-moved", "^overlay-moved$")
            guest.expect("cp /data/hv-right.ov /data/hv-left.ov && echo overlay-replaced", "^overlay-replaced$")
            guest.app("ourvm inspect /data/hv-overlay.cp", "incompatible checkpoint", status=1)
            guest.app("ourvm load /data/hv-overlay.cp", "ourvm: restore failed", status=1)
            guest.expect("exit", "App resources restored")
            guest.expect("hvinfo", "OurHV v2 VMs=0 pages=0")
            guest.expect("fileinfo", "Open files: 0/16")
            guest.poweroff()
    print("PASS: OurHV v4 inventory, isolated overlays, unpublished write loss, incompatible disk rejection and unchanged base.")


def stop(guest, expect_smp=False):
    guest.check("exit", "App resources restored")
    info = guest.check("hvinfo", "OurHV v2 VMs=0 pages=0")
    if expect_smp:
        if not re.search(r"pairs=[1-9]\d*", info) or not re.search(r"worker_slices=[1-9]\d*", info):
            raise RuntimeError(f"Expected active secondary core slices in hvinfo: {info}")
        if "nat_flows=0" not in info:
            raise RuntimeError(f"Expected NAT flows cleaned up in hvinfo: {info}")
        guest.check("qnet down", "virtio-net stopped.")
        guest.check("smpirq off", "Secondary SGI routes released.")
        guest.check("smpstop", "Secondary CPU stacks released.")
    guest.check("fileinfo", "Open files: 0/16")
    guest.check("poweroff", "Poweroff: storage synchronized and idle")
    if guest.process.wait(timeout=10):
        raise RuntimeError("The outer guest did not shut down cleanly")


@contextmanager
def udp_echo():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(30)
        errors, payloads = [], []

        def serve():
            try:
                data, addr = sock.recvfrom(2048)
                payloads.append(data)
                sock.sendto(data, addr)
            except OSError as error:
                errors.append(error)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        yield sock.getsockname()[1]
        thread.join(timeout=10)
        if errors:
            raise errors[0]
        if payloads != [b"ourhv-nat-udp"]:
            raise RuntimeError(f"Unexpected NAT UDP payload: {payloads!r}")


@contextmanager
def tcp_echo_nat():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(30)
        errors, seen = [], []

        def serve():
            try:
                conn, _ = listener.accept()
                with conn:
                    conn.settimeout(15)
                    data = conn.recv(1024)
                    seen.append(data)
                    if data:
                        conn.sendall(data)
            except OSError as error:
                errors.append(error)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        yield listener.getsockname()[1]
        thread.join(timeout=10)
        if errors:
            raise errors[0]
        if seen != [b"ourhv-nat-tcp"]:
            raise RuntimeError(f"Unexpected NAT TCP payload: {seen!r}")


def run(image, kernel, emulator, stock=None):
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT, prefix="ourhv-") as directory:
        disk = Path(directory) / "guest-test.qcow2"
        with qemu["guest_machine"](emulator, kernel, image, disk, cpus=2) as (guest, mount):
            if "extents v6" in mount:
                guest.check("datawrite on", "extents v6 writable")
            guest.check("hvtest", "PASS: OurHV guest boot")
            guest.check("smpstart", "Secondary CPUs online=1")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            qemu["network"](guest)
            guest.check("appshell", "OurOS EL0 shell")
            guest.send("runlim 0 /boot/OURVM.ELF check")
            guest.wait("ourvm: EL2 device unavailable or access denied")
            guest.wait("child exit=1")
            guest.send("run -t 45 /boot/OURVM.ELF check")
            print(guest.wait("PASS: OurHV mapped more than 1024 pages", 55))
            print(guest.wait("PASS: OurHV round robin", 55))
            guest.wait("child exit=0")
            print(guest.check("run -t 45 /boot/OURVM.ELF smpcheck",
                              "PASS: OurHV concurrent secondary core SMP execution."))
            guest.wait("child exit=0")
            with udp_echo() as udp_port, tcp_echo_nat() as tcp_port:
                print(guest.check(f"run -t 45 /boot/OURVM.ELF natcheck 10.0.2.2 {udp_port} {tcp_port}",
                                  "PASS: OurHV uplink NAT served guest DHCP, ICMP, UDP and TCP.", 45))
                guest.wait("child exit=0")
            print(guest.check("run -t 45 /boot/OURVM.ELF natpeercheck",
                              "PASS: OurHV routed guest-to-guest NAT frames cleanly.", 30))
            guest.wait("child exit=0")
            print(guest.check("run -t 45 /boot/OURVM.ELF netcheck /data/hv-net.cp",
                              "PASS: OurHV restored partially transferred RX and TX frames."))
            guest.wait("child exit=0")
            print(guest.check("ourvm linkcheck", "PASS: OurHV switched Ethernet frames between two guests."))
            guest.wait("child exit=0")
            guest.check("datagen > /data/hv-live.img", "child exit=0")
            guest.send("ourvm boot /boot/HVGUEST.BIN /data/hv-live.img /data/hv-live.cp")
            guest.wait("OurOS guest shell", 15)
            guest.check("inc", "sector=01")
            guest.check("irq", "virtual timer IRQ delivered")
            guest.check("hold", "guest secondary online")
            guest.check("save", "ourvm: checkpoint committed")
            print(guest.wait("PASS: guest FP/SIMD checkpoint state."))
            guest.wait("guest resumed")
            guest.check("release", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("smp", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            print("PASS: nested guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("quit", "child exit=0")
            stop(guest, expect_smp=True)
        with qemu["guest_machine"](emulator, kernel, image, disk, cpus=2, reuse=True) as (guest, mount):
            if "extents v6" in mount:
                guest.check("datawrite on", "extents v6 writable")
            guest.check("appshell", "OurOS EL0 shell")
            print(guest.check("ourvm load /data/hv-live.cp", "PASS: guest FP/SIMD checkpoint state."))
            guest.wait("guest resumed")
            guest.check("release", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("read", "sector=01")
            guest.check("irq", "virtual timer IRQ delivered")
            guest.check("inc", "sector=02")
            guest.check("quit", "child exit=0")
            guest.check("ourvm load /data/hv-live.cp", "ourvm: restore failed")
            guest.wait("child exit=1")
            stop(guest)
        if stock:
            stock_disk = Path(directory) / "stock-test.qcow2"
            with qemu["guest_machine"](emulator, kernel, image, stock_disk, cpus=2) as (guest, _):
                guest.check("appshell", "OurOS EL0 shell")
                status = guest.check(f"run -t 180 /boot/OURVM.ELF kernelcheck {stock}", "child exit=", 200)
                proof = "PASS: OurHV booted the unmodified OurOS kernel ELF and executed an interactive monitor command."
                if not status.endswith("child exit=0") or not any(proof in line for line in guest.recent):
                    raise RuntimeError("\n".join(guest.recent))
                print(proof)
                guest.send(f"run -t 300 /boot/OURVM.ELF kernel {stock}")
                guest.wait("Kernel monitor ready.", 240)
                guest.send("echo ourhv-interactive-ok")
                for _ in range(4):
                    if guest.wait("ourhv-interactive-ok") == "ourhv-interactive-ok":
                        break
                else:
                    raise RuntimeError("Missing nested monitor reply")
                guest.process.stdin.write(b"\x18")
                guest.process.stdin.flush()
                if not guest.wait("child exit=").endswith("child exit=0"):
                    raise RuntimeError("Closing the interactive VM failed:\n" + "\n".join(guest.recent))
                print("PASS: interactive nested OurOS monitor and Ctrl+X close.")
                stop(guest)
    print("PASS: nested OurOS console and disk persisted across the outer QEMU restart.")
    print("PASS: restored both vCPUs and device state, rejected a stale disk checkpoint, and released all resources.")


def nested_run(image, kernel, emulator, nested_kernel):
    create_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    fixture = runpy.run_path(str(ROOT / "scripts/test-ourfs-v7-qemu.py"))["fixture"]
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT, prefix="ourhv-nested-") as work:
        directory = Path(work)
        v5 = directory / "data-v5.bin"
        with image.open("rb") as disk:
            disk.seek(470)
            first,sectors = struct.unpack("<II", disk.read(8))
            if sectors != 2048:
                raise RuntimeError("Nested test expects a standard v5 source image")
            disk.seek(first*512)
            v5.write_bytes(disk.read(sectors*512))
        apps = ROOT / "build/apps"
        nested_base = directory / "nested-base.img"
        create_disk(nested_base,v5,[apps/"HELLO.ELF",apps/"SHELL.ELF"])
        nested_disk = directory / "NESTED.IMG"
        fixture(nested_base,nested_disk,checked=True,pending=False)
        guest_elf = directory / "KERNEL.ELF"
        shutil.copyfile(nested_kernel,guest_elf)
        outer = directory / "outer.img"
        create_disk(outer,v5,[apps/"SHELL.ELF",apps/"OURVM.ELF",guest_elf,nested_disk],
                    label=b"OUROSHV    ",boot_sectors=165888)
        with qemu["guest_machine"](emulator,kernel,outer,directory/"outer.qcow2",cpus=2) as (guest,_):
            guest.check("appshell","OurOS EL0 shell")
            guest.send("run -t 240 /boot/OURVM.ELF kernelcheck /boot/KERNEL.ELF /boot/NESTED.IMG")
            proof = "PASS: OurHV nested EL0 ran HELLO.ELF and read its own /data."
            guest.wait(proof,250)
            if not guest.wait("child exit=",10).endswith("child exit=0"):
                raise RuntimeError("\n".join(guest.recent))
            print(proof)
            guest.send("run -t 240 /boot/OURVM.ELF kernel /boot/KERNEL.ELF /boot/NESTED.IMG")
            guest.wait("OurOS EL0 shell.",240)
            guest.send("echo nested-pty-ok")
            guest.wait("echo nested-pty-ok",30)
            if guest.wait("nested-pty-ok",30).strip()!="nested-pty-ok":
                raise RuntimeError("\n".join(guest.recent))
            guest.process.stdin.write(b"\x18")
            guest.process.stdin.flush()
            if not guest.wait("child exit=0",30).endswith("child exit=0"):
                raise RuntimeError("\n".join(guest.recent))
            print("PASS: interactive nested EL0 shell on the PTY.")
            stop(guest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=qemu["QEMU"])
    parser.add_argument("--stock", help="Guest path to the unmodified QEMU virt kernel ELF")
    parser.add_argument("--nested-kernel", type=Path, help="Build scratch media and verify the nested EL0 shell")
    parser.add_argument("--operations-logs", type=Path, help="Run resource, checkpoint and overlay checks on a v7 image")
    args = parser.parse_args()
    inputs = (args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.qemu.resolve(strict=True))
    if args.operations_logs:
        operations(*inputs,args.operations_logs)
    elif args.nested_kernel:
        nested_run(*inputs,args.nested_kernel.resolve(strict=True))
    else:
        run(*inputs,args.stock)
