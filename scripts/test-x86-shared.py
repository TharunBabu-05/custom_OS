"""Smoke-test the x86-64 boot profile using the shared kernel runtime."""
import argparse
from pathlib import Path
import runpy
import shutil
from tempfile import TemporaryDirectory

CROSS = runpy.run_path(str(Path(__file__).with_name("test-cross-arch.py")))
MARKER = "OurOS: x86_64 shared process, syscall and VFS core"


def verify(build):
    kernel = build / "OurOS-QEMU-x86_64.img"
    source = build / "OurOS-QEMU-x86_64-v7.img"
    with TemporaryDirectory(dir=build) as temp:
        disk = Path(temp) / "shared.img"
        shutil.copyfile(source, disk)
        with CROSS["start"]("x86_64", disk, build / "shared-core.log", kernel, network=True) as guest:
            guest.wait(MARKER, 60)
            CROSS["shell"](guest, "x86_64")
            guest.app("run /boot/HELLO.ELF", r"^Hello from an OurOS EL0 application\.$")
            guest.app("run /boot/BADPTR.ELF", r"^PASS: EL0 syscall pointers rejected")
            guest.app("run /boot/FORKCHK.ELF", r"^PASS: .*fork (?:context|resumed)")
            guest.app("run -t 2 /boot/SPIN.ELF", "infinite user loop", status=124, timeout=15)
            guest.expect("echo shared-pipe | cat | cat", r"^shared-pipe$")
            guest.wait(r"^pipeline exit=0$")
            guest.app("run /boot/JITWX.ELF", r"PASS: one-way JIT W\^X")
            guest.app("run /boot/POLICY.ELF", "PASS: sandbox permissions, filters, handle revocation and inheritance.")
            guest.expect("write /data/shared-x86 marker && sync && echo saved", r"^saved$")
            CROSS["stop"](guest, "x86_64")
        with CROSS["start"]("x86_64", disk, build / "shared-reopen.log", kernel) as guest:
            guest.wait(MARKER, 60)
            CROSS["shell"](guest, "x86_64")
            guest.expect("cat /data/shared-x86", r"^marker(?:\s*user:.*)?$")
            CROSS["stop"](guest, "x86_64")
    print("PASS: x86 shared shell, fork, timer cancellation, pipeline, JIT, policy and v7 restart.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("build", type=Path)
    verify(cli.parse_args().build.resolve(strict=True))
