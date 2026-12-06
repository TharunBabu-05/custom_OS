"""Check UEFI/ACPI, PCIe, SMMUv3, the VirtIO balloon, and SMP idle telemetry."""
from pathlib import Path
import argparse
import json
import re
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


def uefi():
    subprocess.run([sys.executable, ROOT / "scripts/build-uefi.py"], check=True)
    firmware = QEMU.parent / "share/edk2-aarch64-code.fd"
    esp = ROOT / "build/uefi/esp"
    args = [QEMU, "-M", "virt-9.2,gic-version=2,acpi=on", "-cpu", "cortex-a76",
            "-smp", "4", "-m", "128", "-display", "none", "-monitor", "none",
            "-serial", "stdio", "-bios", firmware,
            "-drive", f"if=virtio,format=raw,readonly=on,file=fat:{esp}"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            guest = Console(process)
            guest.wait("Kernel monitor ready", 50)
            guest.check("acpiinfo", "ACPI firmware handoff: MADT CPUs=4")
            timer(guest)
            guest.send("pciscan")
            guest.wait("vendor=0x0000000000001af4")
            guest.wait("PCI ECAM scan complete.")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpstop", "Secondary CPU stacks released")
            print("PASS: UEFI boot consumed firmware ACPI for four CPUs, GICv2, timer and PCI ECAM.")
        finally:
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
            extra.extend(("-machine", "iommu=smmuv3",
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
                    assert re.search(r"wfi_us=[1-9][0-9]* ", line), line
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
    checks = {"uefi": uefi, "pci": lambda: pci(False), "smmu": lambda: pci(True), "virtio": virtio}
    parser.add_argument("checks", nargs="*", metavar="CHECK")
    selected = parser.parse_args().checks or checks
    for name in selected:
        if name not in checks:
            parser.error(f"Unknown check {name!r}. Choose from {', '.join(checks)}.")
        checks[name]()
