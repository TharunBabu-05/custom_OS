"""Verify live VirtIO display reconnect with Linux QEMU's D-Bus backend.

Run in a private session with `dbus-run-session -- python3 scripts/test-display-hotplug.py`.
The kernel may be built on either Linux or Windows and run from WSL.
"""

import argparse
from pathlib import Path
import runpy
import subprocess


ROOT = Path(__file__).resolve().parents[1]
ReleaseGuest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]


def set_display(width, height):
    subprocess.run([
        "gdbus", "call", "--session", "--dest", "org.qemu",
        "--object-path", "/org/qemu/Display1/Console_1",
        "--method", "org.qemu.Display1.Console.SetUIInfo",
        "0", "0", "0", "0", str(width), str(height),
    ], check=True, timeout=10, stdout=subprocess.DEVNULL)


def status(guest):
    row = guest.expect("gpu display status", "GPU display active frames=").string
    fields = dict(word.split("=", 1) for word in row.split() if "=" in word)
    assert fields["failed"] == "no" and fields["scanout"] == "1", row
    assert fields["cursor"] == "ready", row
    return fields


def verify(kernel, output):
    output.mkdir(parents=True, exist_ok=True)
    qemu = "qemu-system-aarch64"
    command = [qemu, "-machine", "virt,virtualization=on,secure=off", "-cpu", "cortex-a76",
               "-smp", "1", "-m", "128", "-display", "dbus", "-monitor", "none", "-serial", "stdio",
               "-net", "none", "-kernel", str(kernel), "-append", "ouros.startup=monitor", "-global",
               "virtio-mmio.force-legacy=false", "-device", "virtio-gpu-device,max_outputs=2"]
    with ReleaseGuest(qemu, kernel, None, 0, output / "hotplug.log", command=command, serial_socket=True) as guest:
        guest.wait("Kernel monitor ready")
        guest.expect("irqinit", "GICv2 initialization")
        guest.expect("timerstart", "Periodic physical timer started")
        claims = guest.expect("resinfo", r"Resource claims: \d+/\d+").group(0)
        set_display(400, 256)
        guest.expect("gpu display 400 256 1", "GPU display mode active")
        guest.expect("desktop on", "Framebuffer desktop active")
        initial = status(guest)
        assert initial["connected"] == initial["cursor_visible"] == "yes", initial
        for _ in range(3):
            set_display(0, 0)
            guest.wait(r"GPU output=1 enabled=no")
            guest.wait("GPU scanout disconnected")
            unavailable = status(guest)
            assert unavailable["connected"] == unavailable["cursor_visible"] == "no", unavailable
            assert status(guest)["frames"] == unavailable["frames"], unavailable
            set_display(400, 256)
            guest.wait(r"GPU output=1 enabled=yes size=400x256 edid=valid")
            guest.wait("GPU scanout restored")
            restored = status(guest)
            assert restored["connected"] == restored["cursor_visible"] == "yes", restored
            assert restored["cursor_head"] == "1" and int(restored["frames"]) > int(unavailable["frames"]), restored
        guest.expect("desktop off", "desktop off")
        guest.expect("gpu display off", "GPU display released")
        assert guest.expect("resinfo", r"Resource claims: \d+/\d+").group(0) == claims
        guest.poweroff()
    print("PASS: three live display cycles stopped presentation and restored EDID, frames and the cursor.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/display-hotplug")
    options = parser.parse_args()
    verify(options.kernel.resolve(strict=True), options.output.resolve())
