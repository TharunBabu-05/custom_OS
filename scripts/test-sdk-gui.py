"""Build a standalone OurGUI app outside the tree using only the extracted SDK and test it in QEMU."""
import argparse
import json
from pathlib import Path
import runpy
import socket
import subprocess
import sys
import tempfile
import time
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
DEV = runpy.run_path(str(ROOT / "scripts/test-qemu-devices.py"))
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
V7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
DEFAULT_ARM_GCC = next(ROOT.glob(".dist/arm-gnu-toolchain*/bin/aarch64-none-elf-gcc.exe"))


def build_package(sdk_dir, arm_gcc, work):
    app_dir = work / "third-party-gui"
    app_dir.mkdir()
    src = app_dir / "main.c"
    src.write_bytes((ROOT / "tests/sdk_gui_app.c").read_bytes())
    compat = app_dir / "compat.txt"
    compat.write_text("sdk=1\nabi=1\narch=aarch64\nrequires=gui,canvas,v7\n", encoding="ascii")
    desktop = app_dir / "desktop.txt"
    desktop.write_text(".note", encoding="ascii")
    elf = app_dir / "SDKGUI.ELF"
    subprocess.run([
        sys.executable, str(sdk_dir / "build.py"),
        "--target", "aarch64", "--cc", str(arm_gcc),
        "--check-compat", str(compat),
        "-o", str(elf), str(src),
    ], cwd=app_dir, check=True)
    openssl = REPO["default_openssl"]()
    key = work / "gui.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", str(key)], check=True)
    manifest = app_dir / "manifest.json"
    manifest.write_text(json.dumps({"packages": [
        {"name": "sdkgui", "version": "1", "arch": "aarch64",
         "files": {"main.elf": "SDKGUI.ELF", "compat.txt": "compat.txt", "desktop.txt": "desktop.txt"}}
    ]}), encoding="ascii")
    blob, pin = REPO["build"](manifest, key, openssl, force_v2=True)
    opr = work / "SDKGUI.OPR"
    opr.write_bytes(blob)
    return opr, pin, elf.stat().st_size


def verify(image, sdk_zip, arm_gcc, output):
    output.mkdir(parents=True, exist_ok=True)
    DEV["OUT"] = output
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        sdk_dir = work / "extracted-sdk"
        with ZipFile(sdk_zip) as archive:
            archive.extractall(sdk_dir)
        opr, pin, elf_size = build_package(sdk_dir, arm_gcc, work)
        print(f"Built external SDK GUI app: {elf_size} bytes, signed catalog: {opr.stat().st_size} bytes")

        disk = work / "gui-sdk.img"
        V7["format_copy"](image, disk, 32, path_cow=True, large_index=True)
        with disk.open("r+b") as media:
            fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
            fat.add_file(b"SDKGUI  OPR", opr.read_bytes())

        with socket.socket() as reserved:
            reserved.bind(("127.0.0.1", 0))
            port = reserved.getsockname()[1]
        audio = output / "mix.wav"
        args = [
            str(QEMU), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
            "-smp", "1", "-m", "128", "-display", "none", "-serial", "stdio", "-monitor", "none",
            "-net", "none", "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on", "-kernel", str(KERNEL),
            "-append", "ouros.startup=monitor ouros.ramfb=1280x800",
            "-global", "virtio-mmio.force-legacy=false", "-device", "ramfb",
            "-audiodev", f"wav,id=hda,path={audio},out.frequency=48000", "-device", "intel-hda",
            "-device", "hda-output,audiodev=hda",
            "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
            "-device", "virtio-rng-device",
            "-device", "qemu-xhci,id=xhci,p3=0",
            "-drive", f"file={disk},if=none,format=raw,id=boot",
            "-device", "usb-storage,bus=xhci.0,drive=boot",
        ]
        with (output / "qemu.stderr.log").open("wb") as err, subprocess.Popen(
            args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err
        ) as proc:
            try:
                sock = None
                for _ in range(100):
                    try:
                        sock = socket.create_connection(("127.0.0.1", port), timeout=1)
                        break
                    except OSError:
                        time.sleep(0.05)
                if not sock:
                    raise RuntimeError("QMP connection failed")
                guest = DEV["Guest"](proc, sock, (1280, 800))
                guest.wait("Kernel monitor ready", 45)
                for cmd, expected in (
                    ("storageinit", "/boot: FAT32"),
                    ("datainit", "/data: OurFS v7"),
                    ("datawrite on", "/data: OurFS v7 writable"),
                    ("irqinit", "GICv2 initialization: ok"),
                    ("timerstart", "Periodic physical timer started"),
                    (f"pkgtrust {pin}", "Package signing key pinned"),
                    ("pkginstall /boot/SDKGUI.OPR sdkgui 1", "Package ready sdkgui 1"),
                    ("cat /proc/desktop-apps", "sdkgui /data/.pkg/sdkgui-1/main.elf .note"),
                    ("write /data/hello.note external-sdk-ok", ">"),
                    ("desktop", "OurOS EL0 shell"),
                ):
                    guest.send(cmd)
                    guest.wait(expected)
                guest.send("bg 120 /boot/GUICOMP.ELF")
                guest.wait("guicomp: ready")
                # Wait until guicomp's OurGUI surface is rendered and accepting input.
                cx = min(1280 - 284, 866) + 8
                cy = min(800 - 192 - 26 - 36 - 28, 374) + 34
                apps_bg = bytes.fromhex("354557")
                guest.await_screen(
                    "guicomp-ready",
                    lambda view: DEV["pixel"](view, cx + 250, cy + 185, 1280) == apps_bg,
                    "guicomp Apps button did not render",
                )
                # Click Apps to focus canvas and open the launcher menu (4 built-in rows precede installed apps).
                guest.pointer(cx + 250, cy + 185, True)
                guest.pointer(cx + 250, cy + 185, False)
                menu_sel = bytes.fromhex("28569a")
                guest.await_screen(
                    "guicomp-menu",
                    lambda view: DEV["pixel"](view, cx + 240, cy + 170, 1280) == menu_sel or
                                 DEV["pixel"](view, cx + 240, cy + 100, 1280) == menu_sel or
                                 DEV["pixel"](view, cx + 240, cy + 130, 1280) == menu_sel,
                    "Launcher menu did not open after clicking Apps",
                )
                guest.keyboard(["down", "down", "down", "down", "ret"])
                guest.wait("sdkgui: window displayed")
                guest.screenshot("sdkgui-window")
                # Trigger gui_file_dialog via 'o', pick hello.note, verify preview + screenshot.
                guest.keyboard(["o"])
                time.sleep(0.4)
                guest.screenshot("sdkgui-file-dialog")
                # .pkg is entry 0 and hello.note is entry 1 in /data; navigate down to hello.note.
                guest.keyboard(["down", "ret"])
                guest.wait("sdkgui: opened /data/hello.note")
                guest.screenshot("sdkgui-opened")
                guest.keyboard(["q"])
                guest.wait("sdkgui: clean exit")
                guest.terminal_tab(0)
                guest.send("stopall")
                guest.send("waitall")
                for index in range(4):
                    guest.terminal_tab(index)
                    guest.send("exit")
                    time.sleep(0.2)
                guest.wait("App resources restored")
            finally:
                proc.kill()
                proc.wait(timeout=15)
    print("PASS: external SDK OurGUI app built out-of-tree, installed, launched from launcher, "
          "selected a file via gui_file_dialog, and exited cleanly.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--arm-gcc", type=Path, default=DEFAULT_ARM_GCC)
    parser.add_argument("--output", type=Path, default=ROOT / "build/sdk-gui-test")
    args = parser.parse_args()
    verify(args.image.resolve(), args.sdk.resolve(), args.arm_gcc.resolve(), args.output.resolve())


if __name__ == "__main__":
    main()
