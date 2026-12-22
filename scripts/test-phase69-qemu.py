"""Exercise Phase 69 device drivers live in QEMU virt: PL061 GPIO IRQ, /dev/gpio, SBSA-GWDT watchdog, sdhci-pci, NVMe core, and BT H4 loopback."""

from pathlib import Path
import argparse
import hashlib
import runpy
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
memory = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
session, timer = memory["session"], memory["timer"]
DEFAULT_KERNEL = ROOT / "build/handoff-test/kernel.elf"
make_cut_fixture = runpy.run_path(str(ROOT / "scripts/image-pi5-cut.py"))["make_fixture"]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def check_clean_claims(guest) -> None:
    line = guest.check("resinfo", "Resource claims:")
    assert line.strip() == "Resource claims: 4/16", f"Leaked resource claims: {line}\n" + "\n".join(guest.recent)


def run_gpio_and_watchdog(kernel: Path) -> None:
    extra = ["-device", "sbsa-gwdt"]
    with session(kernel, extra) as guest:
        timer(guest)
        guest.send("ls /dev")
        guest.wait("f 0 gpio")
        guest.wait("f 0 fuse")
        guest.check("gpiostatus", "GPIO controller=arm,pl061 base=0x0000000009030000 pins=8 intid=39")
        guest.check("gpioirq 0", "PASS: PL061 GPIO IRQ delivered and pin/route/claims restored.")

        guest.check("watchdog status", "Watchdog kind=arm,sbsa-gwdt armed=0 timeout_ms=0 feeds=0 barks=0 irq_intid=42")
        guest.check("watchdog arm 2000", "Watchdog armed.")
        guest.check("resinfo", "owner=watchdog")
        guest.check("watchdog feed", "Watchdog refreshed.")
        guest.check("watchdog off", "Watchdog disarmed and claims released.")
        check_clean_claims(guest)

        guest.check("watchdog test", "PASS: sbsa-gwdt WS0 bark IRQ delivered, fed/disarmed, and claims restored.")
        guest.check("btloop", "PASS: Bluetooth H4 framing, command encode and local-version loopback verified.")
        guest.wait("PASS: Bluetooth simulated passive LE scan and disable verified.")
        guest.check("btinfo", "Bluetooth HCI UART unavailable on this board DT.")
        guest.check("rp1businfo", "RP1 header bus commands require a Raspberry Pi 5.")
        guest.check("sdwrite", "microSD spare write test requires a Raspberry Pi 5.")
        guest.check("networktest routes", "PASS: IPv4 wired preference, fallback, socket loss and restoration.")
        check_clean_claims(guest)
    print("PASS: QEMU PL061 GPIO IRQ, /dev/gpio, SBSA-GWDT bark/arm/feed/off, BT H4 loopback, and resource cleanup.")


def run_sdhci_and_nvme(kernel: Path) -> None:
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        sd_path = Path(directory) / "sd.raw"
        sd_seed = bytearray(bytes((i * 17 + 3) & 0xff for i in range(16 * 1024 * 1024)))
        sd_seed[510] = 0x55
        sd_seed[511] = 0xaa
        sd_path.write_bytes(sd_seed)
        sd_digest = sha256_bytes(bytes(sd_seed))

        nv_path = Path(directory) / "nvme.raw"
        nv_data = bytearray(bytes(range(256)) * 2048)
        nv_marker = b"OUROS NVME SCRATCH"
        nv_data[:len(nv_marker)] = nv_marker
        nv_path.write_bytes(nv_data)
        nv_digest = sha256_bytes(bytes(nv_data))

        extra = [
            "-device", "sdhci-pci,id=sdhci0",
            "-drive", f"file={sd_path},if=none,format=raw,readonly=off,id=sd0",
            "-device", "sd-card,drive=sd0",
            "-drive", f"file={nv_path},if=none,format=raw,readonly=off,id=nv0",
            "-device", "nvme,serial=p69nvme,drive=nv0",
        ]
        with session(kernel, extra) as guest:
            timer(guest)
            guest.check("sdhciinfo", "state=idle")
            guest.check("sdhcitest", "PASS: QEMU sdhci-pci read, write, flush, recovery and detach restored.")
            guest.check("sdhciinfo", "state=idle")
            guest.check("nvmetest write", "PASS: NVMe write, flush, readback, restore and queue wrap.")
            check_clean_claims(guest)

        assert sha256_bytes(sd_path.read_bytes()) == sd_digest, "SD image digest altered after write/restore test"
        assert sha256_bytes(nv_path.read_bytes()) == nv_digest, "NVMe image digest altered after write/restore test"
    print("PASS: QEMU sdhci-pci + sd-card write/flush/recovery and NVMe shared core verified with intact disk digests.")


def run_cut_recovery(kernel: Path, host_compiler: Path | None) -> None:
    offline_fsck = runpy.run_path(str(ROOT / "scripts/verify-p2-platform.py"))["offline_fsck"]
    digest = hashlib.sha256(bytes((i * 29 + 7) & 255 for i in range(4096))).hexdigest()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        for medium in ("sd", "nvme"):
            image = Path(directory) / f"cut-{medium}.img"
            make_cut_fixture(image)
            extra = ["-drive", f"file={image},if=none,format=raw,id=cut"]
            if medium == "sd":
                extra += ["-device", "sdhci-pci", "-device", "sd-card,drive=cut"]
            else:
                extra += ["-device", "nvme,serial=p2-cut,drive=cut"]
            with session(kernel, extra) as guest:
                timer(guest)
                guest.check(f"{medium}cut", f"CUT READY: {medium} sha256={digest}")
            for action in ("replayed", "retained"):
                with session(kernel, extra) as guest:
                    timer(guest)
                    guest.check(f"{medium}cut recover", f"PASS: storage cut {action} {medium} sha256={digest}")
                    check_clean_claims(guest)
            if host_compiler:
                offline_fsck(image, host_compiler)
    print("PASS: SD and NVMe survived QEMU termination with a durable redo journal and matching payload hashes.")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, default=DEFAULT_KERNEL)
    parser.add_argument("--host-compiler", type=Path, help="Also check the recovered images with offline fsck")
    args = parser.parse_args()
    run_gpio_and_watchdog(args.kernel)
    run_sdhci_and_nvme(args.kernel)
    run_cut_recovery(args.kernel, args.host_compiler)


if __name__ == "__main__":
    main()
