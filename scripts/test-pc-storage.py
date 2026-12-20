"""Boot the same OurFS disk on native emulated UEFI storage and reopen it."""
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
Console = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))["Console"]
QEMU = ROOT / ".dist/qemu/qemu-system-x86_64.exe"


def boot(disk, firmware, variables, bus, write):
    device = (["-device", "ide-hd,bus=ide.0,drive=root,bootindex=0"] if bus == "ahci" else
              ["-device", "nvme,id=ctrl,serial=ouros", "-device",
               "nvme-ns,bus=ctrl,drive=root,nsid=7,bootindex=0"])
    args = [QEMU, "-M", "q35", "-m", "256", "-smp", "4", "-display", "none", "-serial", "stdio",
            "-monitor", "none", "-nic", "none", "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
            "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={firmware}",
            "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
            "-drive", f"if=none,format=raw,id=root,file={disk}", *device]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
        try:
            guest = Console(process)
            print(guest.wait("UEFI_HANDOFF_V1",55))
            guest.wait(f"PASS: x86_64 EFI {bus} and shared FAT32 mounted.", 55)
            guest.wait("persistent /data: OurFS v7 writable")
            guest.wait("OurOS EL0 shell.")
            if write:
                guest.check(f"write /data/native.txt {bus}-persisted && echo write-complete", "write-complete")
                guest.wait("write-complete")
                guest.check("sync && echo flush-complete", "flush-complete")
                guest.wait("flush-complete")
            guest.check("cat /data/native.txt", f"{bus}-persisted")
            guest.send("exit")
            assert process.wait(timeout=15) == 33
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


def main():
    original = ROOT / "build/x86_64-virt/OurOS-QEMU-x86_64-v7.img"
    code = QEMU.parent / "share/edk2-x86_64-code.fd"
    for bus in ("ahci", "nvme"):
        with tempfile.TemporaryDirectory(dir=ROOT / "build", prefix=f"pc-{bus}-") as raw:
            scratch = Path(raw)
            disk = scratch / "disk.img"
            shutil.copyfile(original, disk)
            for write in (True, False):
                variables = scratch / "vars.fd"
                shutil.copyfile(code.with_name("edk2-i386-vars.fd"), variables)
                boot(disk, code, variables, bus, write)
            print(f"PASS: x86_64 EFI {bus}, OurFS v7 write and flush, clean shutdown and cold reopen.")


if __name__ == "__main__":
    main()
