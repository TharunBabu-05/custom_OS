"""Exercise AArch64 startup prerequisites and recovery with disposable boot images."""
import argparse
from pathlib import Path
import runpy
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
CROSS = SDK["ARCH"]


def verify(output):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        folder = Path(raw)
        plan = folder / "STARTUP.CFG"
        for name, contents, markers in (
            ("optional", "optional broken - /boot/MISSING.ELF\noptional dependent broken /boot/HELLO.ELF\n"
             "critical independent - /boot/HELLO.ELF\n", ("broken: failed", "dependent: prerequisite failed", "independent: passed")),
            ("critical", "critical root - /boot/MISSING.ELF\ncritical dependent root /boot/HELLO.ELF\n", ("root: failed",)),
            ("invalid", "optional first - /boot/HELLO.ELF\ncritical second unknown /boot/HELLO.ELF\n", ()),
            ("desktop", "critical graphics - /boot/HELLO.ELF\n", ("graphics: passed",)),
        ):
            plan.write_text(contents, encoding="ascii")
            source, disk = folder / f"{name}-source.img", folder / f"{name}.img"
            SDK["make_disk"]("aarch64", source, [plan])
            SDK["V7"]["format_copy"](source, disk, 32)
            if name == "desktop":
                session = CROSS["Guest"](ROOT / ".dist/qemu/qemu-system-aarch64.exe",
                                         ROOT / "build/handoff-test/kernel.bin", disk, 0,
                                         output / "desktop.log", network_args=["-device", "ramfb"], serial_socket=True)
            else:
                session = CROSS["start"]("aarch64", disk, output / f"{name}.log", serial_socket=True)
            with session as guest:
                guest.boot(data_expected="/data: OurFS v7")
                if name == "desktop":
                    guest.expect("bootselect desktop", "Boot default saved")
                guest.send("startup")
                for marker in markers:
                    guest.wait("Startup job " + marker)
                if name == "desktop":
                    guest.wait("Startup target: desktop")
                    guest.wait("Terminal assigned to EL0")
                elif name == "optional":
                    guest.wait("OurOS EL0 shell")
                    CROSS["stop"](guest, "aarch64")
                else:
                    if name == "invalid":
                        guest.wait("Startup plan invalid")
                    guest.wait("Startup recovery: inspect the failed job")
                    assert not any("Hello from an OurOS EL0 application" in line for line in guest.lines)
                    guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
                    guest.poweroff()
    print("PASS: startup prerequisites, independent essential job, critical recovery and validation before execution.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    verify(parser.parse_args().output.resolve())
