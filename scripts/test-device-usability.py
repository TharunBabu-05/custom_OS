"""Rehearse persistent startup selection, display preferences and secondary FAT32 eject in QEMU."""
import argparse
from pathlib import Path
import runpy
import shutil
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WORK = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def verify(source, output):
    kernel = ROOT / "build/handoff-test/kernel.bin"
    with tempfile.TemporaryDirectory(dir=output) as directory:
        boot = Path(directory) / "boot.img"
        secondary = Path(directory) / "secondary.img"
        WORK["format_v7"](source, boot, 32, path_cow=True)
        shutil.copyfile(source, secondary)
        def guest(name, startup="monitor"):
            return WORK["Guest"](QEMU, kernel, boot, 0, output / f"{name}.log",
                                 append=f"ouros.startup={startup}", virtio_storage=True,
                                 nvme_disk=secondary, network_args=["-device", "ramfb"], serial_socket=True)

        with guest("configure") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("bootselect rescue", "Boot default saved")
            g.expect("desktop on", "desktop active")
            g.expect("display preview 15", "Display preview")
            g.expect("display keep", "Display refresh limit saved")
            time.sleep(0.25)
            g.expect("display preview 60", "Display preview")
            g.wait("Display preview expired", 25)
            g.expect("desktop stats", "refresh_hz=15")
            g.expect("desktop off", ">")
            g.expect_command("removable mount rw", "Secondary FAT32 mounted")
            g.expect("write /removable/PROOF.TXT durable", ">")
            g.expect_command("cat /removable/PROOF.TXT", "^durable$")
            handle = g.expect_command("fopen /removable/PROOF.TXT r", r"Opened handle=(\d+)").group(1)
            g.expect_command("removable eject", "Secondary volume busy")
            g.expect_command(f"fclose {handle}", "File closed")
            g.expect("cd /removable", ">")
            g.expect("removable eject", "Secondary volume busy")
            g.expect("cd /", ">")
            g.expect("removable eject", "Secondary volume flushed and detached")
            g.expect("removable mount", "Secondary FAT32 mounted")
            g.expect("cat /removable/PROOF.TXT", "^durable$")
            g.expect("devices", "Mount /removable")
            g.expect("removable eject", "Secondary volume flushed and detached")
            g.expect("ls /boot", "SHELL.ELF")
            g.poweroff()
        with guest("reopen", "shell") as g:
            g.wait("Selected recovery diagnostics", 60)
            g.wait("Kernel monitor ready")
            g.expect("bootselect", "Boot default: rescue")
            g.expect("display info", "Saved refresh limit=15")
            g.expect("datawrite on", "/data: OurFS v7 writable")
            g.expect("write /data/boot-profile invalid", ">")
            g.expect("bootselect", "Boot default: shell")
            g.poweroff()
    print("PASS: boot profile persistence/fallback, display confirmation/rollback, busy eject and remount.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    verify(args.source.resolve(), args.output.resolve())
