"""Verify OurHV's nested guest, vCPU scheduling and restart on a scratch disk."""

import argparse
import hashlib
from contextlib import contextmanager
from pathlib import Path
import re
import runpy
import shutil
import socket
import struct
import tempfile
import threading
import time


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


def inventory(image, kernel, emulator, logs):
    guest_type = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
    write_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as scratch:
        work = Path(scratch).resolve()
        seed = work / "seed.bin"
        with image.open("rb") as source:
            source.seek(470)
            first, sectors = struct.unpack("<II", source.read(8))
            source.seek(first*512)
            seed.write_bytes(source.read(sectors*512))
        base = work / "BASE.IMG"
        base.write_bytes(bytes(16*1024))
        with base.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        profile = work / "GUEST.CFG"
        profile.write_text("ourhv 1 1 8192 flat /boot/HVGUEST.BIN /boot/BASE.IMG /data/unused.ov\n", encoding="ascii")
        cut_base = work / "CUT.IMG"
        cut_base.write_bytes(bytes(1024**2))
        cut_profile = work / "CUT.CFG"
        cut_profile.write_text(profile.read_text(encoding="ascii").replace("/boot/BASE.IMG", "/boot/CUT.IMG"),
                               encoding="ascii")
        bad = work / "BAD.CFG"
        bad.write_text(profile.read_text(encoding="ascii").replace("/boot/HVGUEST.BIN", "/boot/MISSING.BIN"),
                       encoding="ascii")
        reject = work / "REJECT.OSH"
        reject.write_text("run /boot/SLEEP.ELF 1000\n"*5+
                          "/boot/OURVM.ELF inventory update primary /boot/GUEST.CFG\n"
                          "/boot/OURVM.ELF inventory reclaim primary\n", encoding="ascii")
        apps = ROOT / "build/apps"
        bad_manifest = work / "BADMAN.BIN"
        bad_ready = work / "BADRDY.BIN"
        kernel_digest = hashlib.sha256((ROOT / "build/ourhv/HVGUEST.BIN").read_bytes()).digest()
        # Five vCPUs exceed the supported guest topology.
        bad_manifest.write_bytes(struct.pack("<8s8sIIII128s128s128s32s32s32sI", b"OUROVMX1", b"OUROVM1",
            1, 5, 8192, 2, b"/boot/HVGUEST.BIN", b"/boot/BASE.IMG", b"/data/ourhv/primary.ov",
            bytes.fromhex(digest), kernel_digest, bytes(32), 0))
        bad_ready.write_bytes(hashlib.sha256(bad_manifest.read_bytes()).digest())
        boot, disk = work / "boot.img", work / "inventory.img"
        write_disk(boot, seed, [*(apps / name for name in ("SHELL.ELF", "OURVM.ELF", "SLEEP.ELF")),
                               ROOT / "build/ourhv/HVGUEST.BIN", base, profile, bad, cut_base, cut_profile, reject, bad_manifest, bad_ready],
                   boot_sectors=258048)
        format_disk(boot, disk, 64, data_mib=16, large_index=True)
        cmd = "run -t 120 /boot/OURVM.ELF inventory"

        def vm(log):
            return guest_type(emulator, kernel, disk, 0, logs / f"{log}.log",
                              serial_socket=True, virtio_storage=True)

        def shell(guest):
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")

        with vm("register") as guest:
            shell(guest)
            guest.app(f"{cmd} register primary /boot/GUEST.CFG", "Inventory change committed")
            guest.app(f"{cmd} clone replica primary", "Inventory change committed")
            guest.app(f"{cmd} register cut-source /boot/CUT.CFG", "Inventory change committed", timeout=90)
            guest.send(f"{cmd} clone interrupted cut-source")
            guest.wait("Verifying clone base for interrupted")
            guest.process.kill()
        with vm("reboot") as guest:
            shell(guest)
            guest.app(f"{cmd} inspect interrupted", status=1)
            guest.app(f"{cmd} start interrupted", status=1)
            guest.app(f"{cmd} inspect primary", f"base sha256={digest}")
            guest.app(f"{cmd} inspect replica", f"base sha256={digest}")
            guest.app(f"{cmd} update primary /boot/BAD.CFG", "Inventory change refused", status=1)
            guest.app(f"{cmd} limits '1 8192 1 2'", "Inventory limits guests=1")
            guest.app(f"{cmd} start primary replica", "Inventory admission refused", status=1)
            guest.app(f"{cmd} limits '2 16384 2 4'", "Inventory limits guests=2")
            guest.expect("bg 45 /boot/SHELL.ELF -c 'source /boot/REJECT.OSH'", "job pid=")
            guest.send(f"{cmd} start primary replica")
            guest.wait("Inventory charges guests=2 pages=16384 cpus=2 devices=4")
            guest.wait("Inventory console primary")
            guest.wait("OurOS guest shell")
            for _ in range(2):
                guest.wait("Inventory change refused")
            guest.expect("inc", "sector=01")
            guest.serial.sendall(bytes([16]))
            guest.wait("Paused primary")
            guest.serial.sendall(bytes([14]))
            guest.wait("Selected replica")
            guest.wait("OurOS guest shell")
            guest.expect("read", "sector=00")
            guest.expect("inc", "sector=01")
            guest.expect("inc", "sector=02")
            guest.serial.sendall(bytes([19,14,16]))
            guest.wait("Stopped replica")
            guest.wait("Inventory charges guests=1 pages=8192 cpus=1 devices=2")
            guest.wait("Selected primary")
            guest.wait("Resumed primary")
            guest.expect("read", "sector=01")
            guest.serial.sendall(bytes([24]))
            guest.wait("Inventory charges guests=0 pages=0 cpus=0 devices=0")
            guest.wait("^child exit=0$")
            guest.app(f"{cmd} export primary /data/migrate", "Inventory change committed")
            guest.app(f"{cmd} import moved /data/migrate", "Inventory change committed")
            guest.expect(f"{cmd} start moved", "Inventory console moved")
            guest.wait("OurOS guest shell")
            guest.expect("read", "sector=01")
            guest.serial.sendall(bytes([24]))
            guest.wait("^child exit=0$")
            guest.expect("write /data/migrate/overlay.ov corrupt && echo damaged", "^damaged$")
            guest.app(f"{cmd} import corrupt /data/migrate", "Inventory change refused", status=1)
            guest.app(f"{cmd} inspect corrupt", status=1)
            guest.expect("mkdir /data/bad-migration && echo created", "^created$")
            guest.expect("cp /boot/BADMAN.BIN /data/bad-migration/manifest && echo copied", "^copied$")
            guest.expect("cp /boot/BADRDY.BIN /data/bad-migration/ready && echo copied", "^copied$")
            guest.app(f"{cmd} import incompatible /data/bad-migration", "Inventory change refused", status=1)
            guest.app(f"{cmd} inspect incompatible", status=1)
            guest.app(f"{cmd} export cut-source /data/empty-migration", "Inventory change committed")
            guest.app(f"{cmd} import empty-copy /data/empty-migration", "Inventory change committed")
            guest.app(f"{cmd} reclaim empty-copy", "Inventory change committed")
            guest.app(f"{cmd} reclaim replica", "Inventory change committed")
            guest.app(f"{cmd} inspect replica", status=1)
            guest.expect("stat /data/ourhv/replica.ov || echo reclaimed", "^reclaimed$")
            guest.app(f"{cmd} update primary /boot/GUEST.CFG", "Inventory change committed")
            guest.expect("exit", "App resources restored")
            guest.expect("hvinfo", "OurHV v2 VMs=0 pages=0")
            guest.expect("fileinfo", "Open files: 0/16")
            guest.poweroff()
        with vm("restart-primary") as guest:
            shell(guest)
            guest.app(f"{cmd} limits", "Inventory limits guests=2 pages=16384 cpus=2 devices=4")
            guest.app(f"{cmd} inspect moved", "guest moved profile=v1 cpus=1 pages=8192 mode=flat")
            guest.app(f"{cmd} list", "^guest primary profile=v1")
            guest.expect(f"{cmd} start primary", "Inventory console primary")
            guest.wait("OurOS guest shell")
            guest.expect("read", "sector=01")
            guest.serial.sendall(bytes([24]))
            guest.wait("^child exit=0$")
            guest.expect("exit", "App resources restored")
            guest.poweroff()
    print("PASS: OurHV inventory, admission limits, charge release, stopped migration, corrupt/incompatible rejection, and restart.")


def stop(guest, expect_smp=False, expected_lanes=None):
    guest.check("exit", "App resources restored")
    info = guest.check("hvinfo", "OurHV v2 VMs=0 pages=0")
    if expected_lanes is not None:
        assert f"peak_guest_lanes={expected_lanes} " in info, info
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


def four_vcpus(image, kernel, emulator):
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT, prefix="ourhv-four-") as directory:
        work = Path(directory)
        base, disk = work / "four.img", work / "four.qcow2"
        format_copy = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
        format_copy(image, base, 32, path_cow=True)
        with qemu["guest_machine"](emulator, kernel, base, disk, cpus=4, mount_expected="/data: OurFS v7") as (guest, _):
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            guest.check("datawrite on", "OurFS v7 writable")
            qemu["network"](guest)
            guest.check("appshell", "OurOS EL0 shell")
            guest.check("datagen > /data/four.img", "child exit=0")
            guest.check("ourvm --nat --cpus 4 boot /boot/HVGUEST.BIN /data/four.img /data/four.cp",
                        "OurOS guest shell")
            guest.check("inc", "sector=01")
            guest.check("hold4", "PASS: four vCPUs online with distinct affinities.")
            guest.check("save", "ourvm: checkpoint committed")
            guest.wait("PASS: guest FP/SIMD checkpoint state.")
            guest.wait("guest resumed")
            guest.check("release4", "PASS: all secondary vCPUs handled SGIs and stopped.")
            guest.check("quit", "child exit=0")
            stop(guest, expect_smp=True, expected_lanes=4)
        with qemu["guest_machine"](emulator, kernel, base, disk, cpus=4, reuse=True,
                                   mount_expected="/data: OurFS v7") as (guest, _):
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            guest.check("datawrite on", "OurFS v7 writable")
            qemu["network"](guest)
            guest.check("appshell", "OurOS EL0 shell")
            row = guest.check("ourvm inspect /data/four.cp", "checkpoint v6")
            assert "vcpus=4" in row, row
            guest.wait("child exit=0")
            guest.check("ourvm load /data/four.cp", "PASS: guest FP/SIMD checkpoint state.")
            guest.wait("guest resumed")
            guest.check("release4", "PASS: all secondary vCPUs handled SGIs and stopped.")
            guest.check("hold4", "PASS: four vCPUs online with distinct affinities.")
            with udp_echo() as udp_port, tcp_echo_nat() as tcp_port:
                guest.check(f"nat 10.0.2.2 {udp_port} {tcp_port}", "PASS: guest NAT DHCP, ICMP, UDP and TCP.", 45)
            guest.check("release4", "PASS: all secondary vCPUs handled SGIs and stopped.")
            guest.check("read", "sector=01")
            guest.check("irq", "virtual timer IRQ delivered")
            guest.check("quit", "child exit=0")
            stop(guest, expect_smp=True, expected_lanes=4)
    print("PASS: four OurHV vCPUs retained affinity, SGIs, VirtIO disk and NAT across checkpoint and host reboot.")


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
        with qemu["guest_machine"](emulator,kernel,outer,directory/"outer.qcow2",cpus=4) as (guest,_):
            guest.check("appshell","OurOS EL0 shell")
            guest.send("run -t 240 /boot/OURVM.ELF kernelcheck /boot/KERNEL.ELF /boot/NESTED.IMG")
            proof = "PASS: OurHV nested EL0 ran HELLO.ELF and read its own /data."
            # A guest that faults ends early. The nested shell prints its own
            # "child exit=0", so only a failing code ends the wait.
            deadline, line = time.monotonic()+250, ""
            while proof not in line:
                line = guest.wait("",deadline-time.monotonic())
                if line.startswith("child exit=") and line!="child exit=0":
                    raise RuntimeError("\n".join(guest.recent))
            if not guest.wait("child exit=",10).endswith("child exit=0"):
                raise RuntimeError("\n".join(guest.recent))
            print(proof)
            guest.check("exit", "App resources restored")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            guest.check("appshell", "OurOS EL0 shell")
            guest.send("run -t 240 /boot/OURVM.ELF --cpus=4 kernel /boot/KERNEL.ELF /boot/NESTED.IMG")
            guest.wait("OurOS EL0 shell.",240)
            guest.send("echo nested-pty-ok")
            guest.wait("echo nested-pty-ok",30)
            if guest.wait("nested-pty-ok",30).strip()!="nested-pty-ok":
                raise RuntimeError("\n".join(guest.recent))
            guest.check("exit", "App resources restored")
            guest.check("smpstart", "Secondary CPUs online=3", 45)
            guest.check("smpstop", "Secondary CPU stacks released.", 45)
            guest.process.stdin.write(b"\x18")
            guest.process.stdin.flush()
            if not guest.wait("child exit=0",30).endswith("child exit=0"):
                raise RuntimeError("\n".join(guest.recent))
            print("PASS: interactive nested EL0 shell and four guest CPUs discovered through PSCI.")
            stop(guest, expect_smp=True, expected_lanes=4)


def managed(image, kernel, emulator, nested_kernel, logs):
    guest_type = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
    write_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as scratch:
        work = Path(scratch).resolve()
        seed = work / "seed.bin"
        with image.open("rb") as source:
            source.seek(470)
            first, sectors = struct.unpack("<II", source.read(8))
            source.seek(first * 512)
            seed.write_bytes(source.read(sectors * 512))
        apps = ROOT / "build/apps"
        nested = work / "seed-nested.img"
        write_disk(nested, seed, [apps / name for name in ("TCPSRV.ELF", "CAT.ELF", "SHELL.ELF")])
        nested_data = work / "NESTED.IMG"
        format_disk(nested, nested_data, 32, data_mib=4, large_index=True)
        nested_elf = work / "KERNEL.ELF"
        shutil.copyfile(nested_kernel, nested_elf)
        sample = work / "SMALL.IMG"
        sample.write_bytes(bytes(1024 * 512))
        profile = work / "GUEST.CFG"
        spec = "ourhv 1 1 8192 nat /boot/KERNEL.ELF /boot/NESTED.IMG /data/nested.ov"
        profile.write_text(spec + "\n", encoding="ascii")
        invalid = work / "BAD.CFG"
        invalid.write_text(spec.replace("ourhv 1", "ourhv 99") + "\n", encoding="ascii")
        boot = work / "boot.img"
        write_disk(boot, seed, [*(apps / name for name in
                                ("SHELL.ELF", "OURVM.ELF", "HASH.ELF")),
                                ROOT / "build/ourhv/HVGUEST.BIN", nested_data, nested_elf, sample,
                                profile, invalid], boot_sectors=258048)
        disk, second = work / "host.img", work / "second.img"
        format_disk(boot, disk, 64, data_mib=96, large_index=True)

        def vm(name, media=disk):
            return guest_type(emulator, kernel, media, 0, logs / f"{name}.log", serial_socket=True)

        def control(guest, key):
            guest.serial.sendall(bytes([key]))

        def nested_network(guest):
            guest.expect("qnet up", "virtio-net DHCP started")
            deadline = time.monotonic() + 75
            while time.monotonic() < deadline:
                state = guest.expect("qnet", r"virtio-net (?:ready|down) address=.*")[0]
                if "ready address=10.77.0.10" in state:
                    return
                time.sleep(0.5)
            raise RuntimeError(f"Nested network did not become ready. See {guest.log}\n{state}")

        def resources(guest):
            guest.expect("hvinfo", r"VMs=0 pages=0 .*nat_flows=0 devices=0 group_pages=0 group_devices=0")
            guest.expect("fileinfo", "Open files: 0/16")

        with vm("stage-overlay") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.app("ourvm profile /boot/BAD.CFG", "profile refused before guest execution", status=1)
            guest.send("ourvm groupcheck")
            if guest.wait(r"^child exit=([01])$", 45)[1]!="0":
                raise RuntimeError("\n".join(guest.lines[-8:]))
            guest.expect("ourvm boot-overlay /boot/HVGUEST.BIN /boot/SMALL.IMG /data/large.ov /data/source.cp",
                         "OurOS guest shell")
            guest.expect("fill", "PASS: 769 overlay sectors", 120)
            guest.expect("save", "ourvm: checkpoint committed", 120)
            guest.wait("guest resumed")
            guest.expect("refill", "PASS: 769 overlay sectors", 120)
            guest.process.kill()
            guest.process.wait(timeout=20)
        with vm("export-overlay") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect("ourvm load /data/source.cp", "guest resumed", 120)
            guest.expect("verify", "PASS: 769 overlay sectors", 120)
            guest.app("quit")
            guest.app("ourvm export /data/bundle /data/source.cp /boot/SMALL.IMG /data/large.ov",
                      "portable bundle exported", timeout=120)
            guest.expect("exit", "App resources restored")
            before_reclaim = int(guest.expect("datainfo", r"v7 blocks reserved=\d+ allocated=(\d+)")[1])
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect("rm /data/large.ov && echo original-overlay-discarded", "^original-overlay-discarded$")
            guest.expect("exit", "App resources restored")
            after_reclaim = int(guest.expect("datainfo", r"v7 blocks reserved=\d+ allocated=(\d+)")[1])
            assert after_reclaim < before_reclaim
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            resources(guest)
            guest.poweroff()
        shutil.copyfile(disk, second)
        with vm("second-host", second) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect("mv /data/bundle/base.img /data/base-hold && echo held", "^held$")
            guest.app("ourvm portable /data/bundle", "restore failed", status=1)
            guest.expect("cp /boot/HVGUEST.BIN /data/bundle/base.img && echo replaced", "^replaced$")
            guest.app("ourvm portable /data/bundle", "restore failed", status=1)
            guest.expect("rm /data/bundle/base.img && mv /data/base-hold /data/bundle/base.img && echo restored",
                         "^restored$")
            guest.expect("ourvm portable /data/bundle", "guest resumed", 120)
            guest.expect("verify", "PASS: 769 overlay sectors", 120)
            guest.app("quit")
            guest.expect("exit", "App resources restored")
            resources(guest)
            guest.poweroff()
        def nested_digest():
            ab=runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
            with disk.open("rb") as stream:
                fat=ab["Fat"](stream,*ab["partition"](ab["read"](stream,0),0)[1:])
                cluster,length=fat.find(b"NESTED  IMG")
                stream.seek(fat.cluster(cluster)*512)
                return hashlib.sha256(stream.read(length)).digest()

        before=nested_digest()
        with vm("nested-recovery") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect("run -t 300 /boot/OURVM.ELF profile /boot/GUEST.CFG /data/nested.cp",
                         "Kernel monitor ready", 120)
            guest.expect("mmuinit", "MMU enabled")
            guest.expect("irqinit", "GICv2 initialization: ok")
            guest.expect("timerstart", "Periodic physical timer started")
            guest.expect("storageinit", "FAT32", 60)
            guest.expect("datainit", "/data: OurFS v7", 45)
            guest.expect("datawrite on", "OurFS v7 writable")
            guest.send("write /data/managed.txt durable-managed")
            guest.expect("cat /data/managed.txt", "^durable-managed$")
            nested_network(guest)
            guest.expect("svc start -n echo /boot/TCPSRV.ELF 7018 90", "Service started")
            control(guest, 20)
            guest.wait("PASS: managed guest service echo.", 45)
            control(guest, 29)
            guest.wait("checkpoint committed", 180)
            control(guest, 24)
            guest.wait("child exit=0")
            guest.app("run -t 180 /boot/OURVM.ELF inspect /data/nested.cp", "checkpoint v5", timeout=200)
            guest.expect("run -t 300 /boot/OURVM.ELF load /data/nested.cp", "Guest console attached", 180)
            guest.expect("cat /data/managed.txt", "^durable-managed$")
            guest.expect("qnet down", "virtio-net stopped")
            nested_network(guest)
            guest.expect("svc restart echo", "Service restarted")
            control(guest, 20)
            guest.wait("PASS: managed guest service echo.", 45)
            control(guest, 24)
            guest.wait("child exit=0")
            guest.expect("exit", "App resources restored")
            resources(guest)
            guest.poweroff()
        assert before==nested_digest()
    print("PASS: governed group, 769-sector cut recovery, cross-host bundle and managed nested service.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=qemu["QEMU"])
    parser.add_argument("--stock", help="Guest path to the unmodified QEMU virt kernel ELF")
    parser.add_argument("--nested-kernel", type=Path, help="Build scratch media and verify the nested EL0 shell")
    parser.add_argument("--operations-logs", type=Path, help="Run resource, checkpoint and overlay checks on a v7 image")
    parser.add_argument("--managed-logs", type=Path)
    parser.add_argument("--inventory-logs", type=Path)
    parser.add_argument("--four-vcpu", action="store_true")
    args = parser.parse_args()
    inputs = (args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.qemu.resolve(strict=True))
    if args.four_vcpu:
        four_vcpus(*inputs)
    elif args.inventory_logs:
        inventory(*inputs,args.inventory_logs.resolve())
    elif args.managed_logs:
        if not args.nested_kernel:
            parser.error("--managed-logs requires --nested-kernel")
        managed(*inputs,args.nested_kernel.resolve(strict=True),args.managed_logs.resolve())
    elif args.operations_logs:
        operations(*inputs,args.operations_logs)
    elif args.nested_kernel:
        nested_run(*inputs,args.nested_kernel.resolve(strict=True))
    else:
        run(*inputs,args.stock)
