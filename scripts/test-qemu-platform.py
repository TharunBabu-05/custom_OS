"""Check UEFI/ACPI, PCIe, SMMUv3, the VirtIO balloon, and SMP idle telemetry."""
from pathlib import Path
import argparse
import json
import re
import shutil
import runpy
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
memory = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
session, timer, Console, QEMU = (memory[k] for k in ("session", "timer", "Console", "QEMU"))
KERNEL = ROOT / "build/handoff-test/kernel.elf"


def verify_efi_handoff(line, radix):
    record = re.search(r"UEFI_HANDOFF_V1 map_bytes=([0-9a-f]+) descriptor_bytes=([0-9a-f]+) device_path=([0-9a-f]+)$", line)
    assert record, line
    size, stride = (int(value, radix) for value in record.groups()[:2])
    path = bytes.fromhex(record.group(3))
    assert size >= stride >= 40 and size % stride == 0, line
    assert len(path) > 4 and path[-4:] == b"\x7f\xff\x04\x00", line
    print(line)


def uefi(image=None):
    subprocess.run([sys.executable, ROOT / "scripts/build-uefi.py"], check=True)
    firmware = QEMU.parent / "share/edk2-aarch64-code.fd"
    esp = ROOT / "build/uefi/esp"
    args = [QEMU, "-M", "virt-9.2,gic-version=2,acpi=on", "-cpu", "cortex-a76",
            "-smp", "4", "-m", "128", "-display", "none", "-monitor", "none",
            "-serial", "stdio", "-bios", firmware,
            "-drive", f"if=none,format=raw,readonly=on,id=esp,file=fat:{esp}",
            "-device", "virtio-blk-pci,drive=esp,bootindex=0"]
    no_acpi = args.copy()
    no_acpi[2] = "virt-9.2,gic-version=2,acpi=off"
    if image:
        args += ["-global", "virtio-mmio.force-legacy=false",
                 "-drive", f"file={image},if=none,format=raw,id=root,readonly=on",
                 "-device", "virtio-blk-device,drive=root"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            guest = Console(process)
            guest.wait("Kernel monitor ready", 50)
            guest.check("acpiinfo", "ACPI firmware handoff: MADT CPUs=4")
            verify_efi_handoff(guest.wait("UEFI_HANDOFF_V1"), 10)
            secure = guest.wait("UEFI_SECURE_BOOT_V1 state=").strip()
            assert secure.endswith(("state=disabled", "state=unknown")), secure
            timer(guest)
            guest.send("pciscan")
            guest.wait("vendor=0x0000000000001af4")
            guest.wait("PCI ECAM scan complete.")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpstop", "Secondary CPU stacks released")
            if image:
                guest.check("storageinit", "/boot: FAT32 read-only")
                guest.check("appshell", "OurOS EL0 shell.")
                guest.check("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application.")
                # Type the next command only after the child is reaped: a byte
                # typed while its pages are freed can outlast the UART's wait.
                guest.wait("child exit=0")
                guest.check("exit", "App resources restored")
                print("PASS: AArch64 UEFI reached the EL0 shell using a read-only VirtIO root fixture.")
            guest.check("poweroff", "PLATFORM_CHECK_V1 shutdown=REQUESTED")
            assert process.wait(timeout=15)==0
            print("PASS: UEFI boot consumed firmware ACPI for four CPUs, GICv2, timer and PCI ECAM.")
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
    with subprocess.Popen(no_acpi,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT) as process:
        try:
            print(Console(process).wait("OurOS: ACPI RSDP missing.", 50))
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()


def uefi_pc(root=None):
    qemu = QEMU.with_name("qemu-system-x86_64.exe")
    firmware = QEMU.parent / "share/edk2-x86_64-code.fd"
    root = root or ROOT / "build/x86_64-virt/OurOS-QEMU-x86_64-root.img"
    for machine, roots in (("pc", 0), ("q35", 1)):
        with tempfile.TemporaryDirectory(dir=ROOT / "build", prefix="uefi-pc-") as raw:
            directory = Path(raw)
            variables, disk = directory / "vars.fd", directory / "root.img"
            shutil.copyfile(firmware.with_name("edk2-i386-vars.fd"), variables)
            shutil.copyfile(root, disk)
            args = [qemu, "-M", machine, "-cpu", "qemu64", "-m", "256", "-smp", "4",
                    "-display", "none", "-serial", "stdio", "-monitor", "none", "-nic", "none",
                    "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={firmware}",
                    "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
                    "-drive", f"if=none,format=raw,id=root,file={disk}",
                    "-device", "virtio-blk-pci,drive=root,disable-modern=on,disable-legacy=off,vectors=0,bootindex=0",
                    "-device", "isa-debug-exit,iobase=0xf4,iosize=4"]
            with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
                try:
                    guest = Console(process)
                    verify_efi_handoff(guest.wait("UEFI_HANDOFF_V1", 60), 16)
                    secure = guest.wait("UEFI_SECURE_BOOT_V1 state=").strip()
                    assert secure.endswith(("state=disabled", "state=unknown")), secure
                    row = guest.wait("ACPI_PC_V1")
                    fields = dict(re.findall(r"(\w+)=([0-9a-f]+)", row))
                    assert tuple(int(fields[key], 16) for key in ("cpus", "ioapics", "pci_roots")) == (4, 1, roots), row
                    assert int(fields["lapic"], 16) == 0xfee00000 and int(fields["pm1a"], 16), row
                    print(row)
                    if roots:
                        print(guest.wait("ACPI_PC_ROOT_V1"))
                    guest.wait("IOAPIC UART IRQ and local APIC timer")
                    guest.wait("INIT-SIPI-SIPI secondary CPUs")
                    print(guest.wait("PASS: UEFI GOP shared framebuffer renderer and pixel readback."))
                    print(guest.wait("live output and scroll enabled."))
                    guest.wait("VirtIO block and shared FAT32 mounted")
                    guest.wait("OurOS EL0 shell.")
                    guest.send("exit")
                    assert process.wait(timeout=15)==33
                    print(f"PASS: {machine} EFI removable-media boot, ACPI discovery, timer, SMP, shell and shutdown.")
                finally:
                    if process.poll() is None:
                        process.kill()
                    process.wait()


def pci(isolate):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "nvme.raw"
        disk.write_bytes(bytes(range(256)) * 4096)
        extra = ["-device", "pcie-root-port,id=storage,chassis=1",
                 "-device", "pcie-root-port,id=other,chassis=2",
                 "-device", "x3130-upstream,id=switch,bus=storage",
                 "-device", "xio3130-downstream,id=disk_port,bus=switch,chassis=3",
                 "-drive", f"file={disk},format=raw,if=none,id=d",
                 "-device", "nvme,serial=ours,drive=d,bus=disk_port",
                 "-device", "virtio-gpu-pci,bus=other", "-netdev", "user,id=lan",
                 "-device", "virtio-net-pci,netdev=lan"]
        if isolate:
            peer = Path(directory) / "peer.raw"
            shutil.copyfile(disk, peer)
            extra.extend(("-machine", "iommu=smmuv3",
                          "-device", "pcie-root-port,id=peer_port,chassis=4",
                          "-drive", f"file={peer},if=none,id=peer,format=raw",
                          "-device", "nvme,serial=peer,drive=peer,bus=peer_port",
                          "-device", "virtio-rng-pci,disable-legacy=on,iommu_platform=on"))
        with session(KERNEL, extra) as guest:
            timer(guest)
            guest.send("pciscan bars")
            guest.wait("PCI ECAM scan complete.")
            report = "\n".join(guest.recent)
            for marker in ("class=0x0000000000010802", "size=0x0000000000004000",
                           "class=0x0000000000038000", "class=0x0000000000020000"):
                assert marker in report, report
            if isolate:
                guest.check("smmu on", "SMMUv3 Stage-1 enabled")
                guest.check("nvmetest smmu", "PASS: mapped NVMe DMA worked")
                guest.check("nvmetest smmu-pair", "PASS: NVMe peer DMA survived requester revoke and reattach")
                guest.check("rngpcitest", "PASS: PCI VirtIO RNG DMA and cleanup")
                guest.check("smmu info", "domains=0")
                print("PASS: PCI DMA isolation blocked an unmapped write and released the domain.")
                return
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.send("cpuidle")
            for cpu in range(4):
                line = guest.wait(f"CPU {cpu} online")
                if cpu:
                    # A routed worker sleeps in WFI or, chosen by the idle governor, CPU_SUSPEND (task 584).
                    assert re.search(r"wfi_us=[1-9][0-9]* |suspend_us=[1-9][0-9]* ", line), line
            for cpu in range(1, 4):
                guest.send("nvmetest msix auto")
                line = guest.wait("MSI-X SPI=")
                assert re.search(rf"delivered=[1-9][0-9]* cpu={cpu}$", line), line
                guest.wait("PASS: NVMe MSI-X")
            guest.check("smpirq off", "Secondary SGI routes released")
            guest.check("smpstop", "Secondary CPU stacks released")
            print("PASS: PCIe bridges, BAR sizing, NVMe MSI-X and secondary WFI accounting.")


def rpc(stream, command, arguments=None):
    request = {"execute": command}
    if arguments:
        request["arguments"] = arguments
    stream.write(json.dumps(request).encode("ascii") + b"\n")
    stream.flush()
    while True:
        line = stream.readline()
        if not line:
            raise RuntimeError("QEMU closed its monitor")
        reply = json.loads(line)
        if "error" in reply:
            raise RuntimeError(reply["error"])
        if "return" in reply:
            return reply["return"]


def usb_hubs(image):
    if not image:
        raise ValueError("--root-image is required for usb-hubs")
    with socket.socket() as port:
        port.bind(("127.0.0.1",0))
        qmp_port=port.getsockname()[1]
    devices=["-device","qemu-xhci,id=xhci,p3=0",
             "-device","usb-hub,bus=xhci.0,port=1,id=hub",
             "-device","usb-hub,bus=xhci.0,port=1.1,id=nested",
             "-drive",f"file={image},if=none,format=raw,readonly=on,id=usb",
             "-device","usb-storage,bus=xhci.0,port=1.1.1,drive=usb",
             "-device","usb-kbd,bus=xhci.0,port=1.1.2,id=keys",
             "-device","usb-mouse,bus=xhci.0,port=1.2,id=mouse",
             "-qmp",f"tcp:127.0.0.1:{qmp_port},server=on,wait=off"]
    with (session(KERNEL,devices) as guest,socket.create_connection(("127.0.0.1",qmp_port),5) as qmp,
          qmp.makefile("rwb") as stream):
        assert "QMP" in json.loads(stream.readline())
        rpc(stream,"qmp_capabilities")
        timer(guest)
        guest.send("storageinit")
        guest.wait("USB hub ready root=1 storage child=1.1",40)
        guest.wait("/boot: FAT32 read-only")
        guest.check("usbkbd auto","USB keyboard console=")
        guest.check("usbmouse auto","USB mouse=")

        def wait_port(command, prefix, marker):
            deadline=time.monotonic()+8
            while time.monotonic()<deadline:
                row=guest.check(command,prefix,5)
                if marker in row:
                    return
                time.sleep(0.25)
            raise RuntimeError(f"{command} did not reach {marker!r}: {row}")

        wait_port("usbkbd","USB keyboard console=","port=1.1.2")
        wait_port("usbmouse","USB mouse=","port=1.2")
        guest.send("usbcheck")
        guest.wait("300 descriptor/No-op pairs")
        rpc(stream,"device_del",{"id":"keys"})
        guest.wait("sector zero unchanged",40)
        wait_port("usbkbd","USB keyboard console=","waiting")
        wait_port("usbmouse","USB mouse=","port=1.2")
        rpc(stream,"device_add",{"driver":"usb-kbd","bus":"xhci.0","port":"1.1.2","id":"keys"})
        wait_port("usbkbd","USB keyboard console=","port=1.1.2")
        guest.check("storageinfo","USB BOT: ready")
        print("PASS: two USB2 hub tiers, storage and pointer continuity during keyboard removal, and keyboard reattach.")


def usb_irqs():
    cases=(("irq","INTx","msi=off,msix=off"),("msi","MSI","msi=on,msix=off"),
           ("msix","MSI-X","msi=off,msix=on"))
    for command,name,options in cases:
        with session(KERNEL,["-device",f"qemu-xhci,addr=0x3,{options}"]) as guest:
            timer(guest)
            guest.check("smpstart","Secondary CPUs online=3")
            guest.check("smpirq on","Secondary SGI routes ready")
            print(guest.check(f"usbtest {command} 0x2",f"PASS: xHCI worker acknowledged four {name} events;"))


def virtio():
    with socket.socket() as port:
        port.bind(("127.0.0.1", 0))
        number = port.getsockname()[1]
    options = ["-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
               "-device", "virtio-balloon-device", "-overcommit", "mem-lock=off", "-qmp", f"tcp:127.0.0.1:{number},server=on,wait=off"]
    with (tempfile.TemporaryFile() as log, session(KERNEL, options, stderr=log) as guest,
          socket.create_connection(("127.0.0.1", number), 5) as qmp):
        with qmp.makefile("rwb") as stream:
            assert "QMP" in json.loads(stream.readline())
            rpc(stream, "qmp_capabilities")
            guest.check("rngtest", "PASS: virtio-rng")
            timer(guest)
            guest.check("balloon on", "VirtIO balloon attached")
            for mib, pages in ((120, 2048), (128, 0)):
                rpc(stream, "balloon", {"value": mib << 20})
                deadline = time.monotonic() + 12
                while time.monotonic() < deadline:
                    if rpc(stream, "query-balloon")["actual"] == mib << 20:
                        break
                    time.sleep(0.08)
                else:
                    raise RuntimeError(f"Balloon did not reach {mib} MiB")
                guest.check("balloon info", f"actual_pages={pages} pending_pages=0")
    print("PASS: VirtIO RNG and QMP-controlled balloon inflation and deflation.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root-image", type=Path, help="AArch64 read-only root disk for EFI and USB tests")
    parser.add_argument("--pc-root-image", type=Path, help="Installed x86_64 disk for the UEFI PC test")
    parser.add_argument("checks", nargs="*", metavar="CHECK")
    args = parser.parse_args()
    checks = {"uefi": lambda: uefi(args.root_image), "uefi-pc": lambda: uefi_pc(args.pc_root_image),
              "usb-hubs": lambda: usb_hubs(args.root_image), "usb-irqs": usb_irqs,
              "pci": lambda: pci(False), "smmu": lambda: pci(True), "virtio": virtio}
    selected = args.checks or ("uefi", "pci", "smmu", "virtio")
    for name in selected:
        if name not in checks:
            parser.error(f"Unknown check {name!r}. Choose from {', '.join(checks)}.")
        checks[name]()
