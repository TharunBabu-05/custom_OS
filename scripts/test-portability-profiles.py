"""Qualify low-memory and headless reference profiles and a UEFI PXE path."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import socket
import tempfile
import time
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
PROFILES = {row["id"]: row for row in json.loads(
    (ROOT / "boards/workload-profiles.json").read_text(encoding="utf-8"))["profiles"]}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def memory(guest):
    row = guest.expect("meminfo", r"managed_pages=(\d+) free_pages=(\d+) allocated_pages=(\d+)")
    managed, free, allocated = map(int, row.groups())
    if free + allocated != managed:
        raise RuntimeError("allocator accounting differs")
    peak = int(guest.wait(r"peak_allocated_pages=(\d+)")[1])
    if peak<allocated:
        raise RuntimeError("allocator peak is smaller than current allocation")
    return {"managed_pages": managed, "allocated_pages": allocated, "peak_allocated_pages": peak}


def zero(output, emulator_only=False):
    kernel = ROOT / "build/rpi_zero2w/kernel.bin"
    archive = output / "zero2w.zip"
    if emulator_only:
        disk = output / "zero2w.img"
        runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"](
            disk, None, [ROOT / "build/apps" / name for name in ("SHELL.ELF", "HELLO.ELF")],
            label=b"OUROSZERO2W", boot_sectors=129024)
    else:
        builder = runpy.run_path(str(ROOT / "scripts/image-zero2w.py"))
        builder["build"](kernel, ROOT / "build/apps", archive, ROOT / "build/zero2w-firmware")
        with ZipFile(archive) as package:
            disk = Path(package.extract(next(n for n in package.namelist() if n.endswith(".img")), output))
    command = [QEMU, "-M", "raspi3b", "-display", "none", "-monitor", "none",
               "-serial", "stdio", "-kernel", kernel, "-drive", f"file={disk},if=sd,format=raw"]
    initial = digest(disk)
    with Guest(QEMU, kernel, disk, 0, output / "zero2w.log", command=command) as g:
        g.wait("Kernel monitor ready", 60)
        before = memory(g)
        g.expect("irqinit", "BCM2836 local IRQ initialization: ready")
        g.expect("timerstart", "Periodic physical timer started")
        g.expect("timertest", "PASS: periodic timer IRQs delivered")
        g.expect("storageinit", "/boot: FAT32")
        g.expect("appshell", "OurOS EL0 shell")
        g.app("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application")
        g.expect("exit", "App resources restored")
        after = memory(g)
    if digest(disk) != initial:
        raise RuntimeError("SD read-only guest changed the fixture")
    return {"boot": before, "after_shell": after, "native_sd": "QEMU SDHCI PASS",
            "physical": "pending", "network": "native Zero 2 W networking pending",
            "power": "physical measurement pending", "image_sha256": digest(disk)}


def echo(port):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
        peer.sendall(b"headless-profile")
        peer.shutdown(socket.SHUT_WR)
        received = bytearray()
        while chunk := peer.recv(64):
            received.extend(chunk)
        if received != b"headless-profile":
            raise RuntimeError("headless echo payload differs")


def listener_ready(g):
    deadline = time.monotonic()+10
    while time.monotonic()<deadline:
        if g.expect("qnet", r"tcp_handles=(\d+)")[1]=="1":
            return
        time.sleep(.1)
    raise RuntimeError("headless listener did not become ready")


def service_done(g):
    deadline = time.monotonic()+10
    while time.monotonic()<deadline:
        row = g.expect("svc status headless-echo", r"Service name=.*active=(yes|no).*last_code=(\d+).*cleanup=(\w+)")
        if row[1]=="no":
            if (row[2],row[3])!=("0","ok"):
                raise RuntimeError(row[0])
            return
        time.sleep(.1)
    raise RuntimeError("echo service did not finish")


def server(image, output):
    profile = PROFILES["headless-128"]
    disk = output / "server.img"
    shutil.copyfile(image, disk)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    with Guest(QEMU, KERNEL, disk, port, output / "server.log",
               append=profile["bootargs"], memory_mib=profile["memory_mib"]) as g:
        g.wait("Headless server: primary-bound TCP fixture started", 60)
        g.wait("Kernel monitor ready")
        listener_ready(g)
        g.expect("svc matrix", r"headless-echo .*permissions=2 tcp_bind=7018 interface=0 family=4")
        footprint = memory(g)
        echo(port)
        service_done(g)
        g.expect("svc restart headless-echo", "Service restarted")
        listener_ready(g)
        g.expect("qnet down", "virtio-net stopped")
        g.expect("svc stop headless-echo", "active=no")
        g.expect("qnet static 10.0.2.15", "virtio-net static /24 started")
        deadline = time.monotonic()+25
        while time.monotonic()<deadline:
            if g.expect("qnet", r"virtio-net (ready|down) address=")[1]=="ready":
                break
            time.sleep(.2)
        else:
            raise RuntimeError("headless recovery did not restore the static interface")
        g.expect("svc restart headless-echo", "Service restarted")
        listener_ready(g)
        echo(port)
        service_done(g)
        g.poweroff()
        no_nic = list(g.command)
    for option, predicate in (("-device", lambda value: value.startswith("virtio-net-device,")),
                              ("-netdev", lambda value: value.startswith("user,id=lan"))):
        index = next(i for i, value in enumerate(no_nic[:-1])
                     if value==option and predicate(no_nic[i+1]))
        del no_nic[index:index+2]
    with Guest(QEMU, KERNEL, disk, 0, output / "server-no-nic.log", command=no_nic) as g:
        g.wait("Headless server startup failed; serial recovery available",60)
        g.wait("Kernel monitor ready")
        g.expect("netdiag", "Primary/wired offline")
        g.expect("svc status headless-echo", "No such service")
        g.poweroff()
    return {"serial_recovery": "PASS", "primary_bound_echo": "PASS", "ram_mib": profile["memory_mib"],
            "network_service_memory": footprint, "missing_nic_recovery": "PASS", "physical": "pending"}


def stage_network_payload(candidate, destination, expected):
    payload = candidate.read_bytes()
    if hashlib.sha256(payload).hexdigest() != expected:
        return False
    destination.write_bytes(payload)
    return True


def laptop(image, output):
    profile = PROFILES["laptop-uefi"]
    qemu = QEMU.with_name("qemu-system-x86_64.exe")
    firmware = QEMU.parent / "share/edk2-x86_64-code.fd"
    variables = output / "vars.fd"
    shutil.copyfile(firmware.with_name("edk2-i386-vars.fd"), variables)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    command = [qemu, "-M", "q35", "-cpu", "qemu64", "-m", str(profile["memory_mib"]), "-smp", "2",
               "-display", "none", "-serial", "stdio", "-monitor", "none",
               "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off",
               "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={firmware}",
               "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
               "-drive", f"file={image},if=none,format=raw,id=root,readonly=on",
               "-device", "virtio-blk-pci,drive=root,disable-modern=on,disable-legacy=off,vectors=0,bootindex=0",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=4"]
    rpc = runpy.run_path(str(ROOT / "scripts/test-x86_64.py"))["qmp_request"]
    with Guest(qemu, image, image, 0, output / "laptop.log", command=command) as g:
        g.wait("ACPI_PC_POWER_V1 fixed_button=available",60)
        g.wait(r"^ACPI_PC_POWER_CAPS_V1 sci=0*9 hardware_reduced=no low_power_s0=unadvertised acpi_mode=(enabled|disabled)$")
        g.wait(r"^ACPI_PC_PM_TIMER_V1 state=ticking port=0*[1-9a-f][0-9a-f]* bits=0*(18|20) delta=0*[1-9a-f][0-9a-f]*$")
        g.wait(r"^X86_INPUT_V1 i8042=present serial=available$")
        g.wait(r"^X86_CLOCK_V1 source=acpi-pm-timer$")
        g.wait("OurOS EL0 shell",60)
        with socket.create_connection(("127.0.0.1",port), timeout=10) as connection, connection.makefile("rwb") as qmp:
            json.loads(qmp.readline())
            rpc(qmp, "qmp_capabilities")
            rpc(qmp, "system_powerdown")
            g.wait("ACPI fixed power-button event observed",10)
            g.expect("echo laptop-after-button", r"^laptop-after-button$")
            rpc(qmp, "system_powerdown")
            g.wait("ACPI fixed power-button event observed",10)
            for key in ("e","c","h","o","spc","o","shift-k","kp_enter"):
                rpc(qmp, "human-monitor-command", {"command-line": f"sendkey {key} 50"})
                time.sleep(.08)
            g.wait(r"^oK$")
            g.expect("echo laptop-serial-ok", r"^laptop-serial-ok$")
        g.send("exit")
        g.wait(r"^X86_CONSOLE_IDLE_V1 waits=0*[1-9a-f][0-9a-f]*$")
        if g.process.wait(timeout=15)!=33:
            raise RuntimeError("Laptop reference guest did not exit cleanly")
    shutil.copyfile(firmware.with_name("edk2-i386-vars.fd"), variables)
    serial_only = command.copy()
    serial_only[serial_only.index("-M") + 1] = "q35,i8042=off"
    qmp_index = serial_only.index("-qmp")
    del serial_only[qmp_index:qmp_index+2]
    with Guest(qemu, image, image, 0, output / "laptop-serial-only.log", command=serial_only) as g:
        g.wait(r"^X86_INPUT_V1 i8042=unavailable serial=available$",60)
        g.wait("OurOS EL0 shell",60)
        g.expect("echo serial-only-ok", r"^serial-only-ok$")
        g.send("exit")
        g.wait(r"^X86_CONSOLE_IDLE_V1 waits=0*[1-9a-f][0-9a-f]*$")
        if g.process.wait(timeout=15)!=33:
            raise RuntimeError("Serial-only reference guest did not exit cleanly")
    return {"fixed_button": "PASS", "fixed_button_events": 2, "pm_timer": "PASS", "fixed_power_inventory": "PASS",
            "pm_timer_calibration": "PASS", "console_idle": "PASS", "serial_only": "PASS",
            "ps2_input": "PASS", "serial_recovery": "PASS",
            "battery": "pending physical AML/EC support", "ac": "pending",
            "lid": "pending", "suspend": "pending", "physical": "pending"}


def network(image, output):
    efi = ROOT / "build/x86_64-virt/BOOTX64.EFI"
    qemu = QEMU.with_name("qemu-system-x86_64.exe")
    firmware = QEMU.parent / "share/edk2-x86_64-code.fd"
    expected = digest(efi)
    local_digest = digest(image)
    results = {}
    for case in ("network", "corrupt", "missing-payload"):
        with tempfile.TemporaryDirectory(dir=output) as raw:
            work = Path(raw)
            tftp = work / "tftp"
            tftp.mkdir()
            variables = work / "vars.fd"
            shutil.copyfile(firmware.with_name("edk2-i386-vars.fd"), variables)
            if case == "network":
                assert stage_network_payload(efi, tftp / efi.name, expected)
            elif case == "corrupt":
                invalid = work / "bad.efi"
                invalid.write_bytes(efi.read_bytes()+b"corrupt")
                assert not stage_network_payload(invalid, tftp / efi.name, expected)
            command = [qemu, "-M", "pc", "-cpu", "qemu64",
                       "-m", "256", "-smp", "2", "-display", "none", "-monitor", "none",
                       "-serial", "stdio",
                       "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={firmware}",
                       "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
                       "-netdev", f"user,id=lan,tftp={tftp},bootfile={efi.name}",
                       "-device", "e1000,netdev=lan,bootindex=1,romfile=efi-e1000.rom",
                       "-boot", "order=nc,menu=off",
                       "-drive", f"file={image},if=none,format=raw,id=root,readonly=on",
                       "-device", "virtio-blk-pci,drive=root,disable-modern=on,vectors=0,bootindex=2",
                       "-device", "isa-debug-exit,iobase=0xf4,iosize=4"]
            with Guest(qemu, efi, image, 0, output / f"pxe-{case}.log", command=command) as g:
                g.wait("UEFI handoff: ExitBootServices", 120)
                record = g.wait(r"UEFI_HANDOFF_V1 .*device_path=([0-9a-f]+)")
                path = bytes.fromhex(record[1])
                at, network_path = 0, False
                while at+4<=len(path):
                    length = int.from_bytes(path[at+2:at+4], "little")
                    if length<4 or at+length>len(path):
                        raise RuntimeError("malformed firmware device path")
                    network_path |= path[at]==3 and path[at+1] in (11,12,13,24)
                    at += length
                if network_path and case!="network":
                    raise RuntimeError(f"unexpected firmware path for {case}: {path.hex()}")
                g.wait("OurOS EL0 shell", 60)
                g.app("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application")
                g.send("exit")
                if g.process.wait(timeout=15)!=33:
                    raise RuntimeError("UEFI guest did not shut down cleanly")
            results[case] = {"status": "pending" if case=="network" and not network_path else "PASS",
                             "network_path": network_path, "fallback_shell": not network_path}
    if digest(image)!=local_digest:
        raise RuntimeError("local fallback image changed")
    return {"cases": results, "efi_sha256": expected, "local_image_sha256": local_digest, "network_timeout": "pending",
            "scope": "trusted host staging check; firmware transport authentication pending"}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=("zero", "server", "network", "laptop"))
    parser.add_argument("--image", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--emulator-only", action="store_true", help="Use a firmware-free Zero 2 W SD fixture")
    parser.add_argument("--require-pxe", action="store_true", help="Require an observed firmware network boot")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    if args.suite != "zero" and not args.image:
        parser.error("--image required")
    result = zero(output, args.emulator_only) if args.suite == "zero" else globals()[args.suite](args.image.resolve(), output)
    result["source_revision"] = next((line.removeprefix("Build commit=") for log in output.glob("*.log")
                                      for line in log.read_text(encoding="utf-8").splitlines()
                                      if line.startswith("Build commit=")), None)
    (output / "result.json").write_text(json.dumps(result, indent=2)+"\n", encoding="utf-8")
    if args.suite=="network" and result["cases"]["network"]["status"]=="pending":
        print(f"PASS: verified staging and local fallback. Firmware PXE pending. {output}")
        if args.require_pxe:
            raise SystemExit(1)
    else:
        print(f"PASS: {args.suite} reference checks. {output}")
