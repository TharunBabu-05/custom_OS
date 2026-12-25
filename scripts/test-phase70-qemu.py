"""Exercise Phase 70 in QEMU virt (hda-duplex, virtio-gpu-device, camera/media pipeline) and raspi3b (rpi_zero2w bring-up + BCM2836 timer + MMU + Arasan SDHCI FAT32)."""

from pathlib import Path
import argparse
import runpy
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
memory = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
diagnostics = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
session, timer = memory["session"], memory["timer"]
Console, QEMU = diagnostics["Console"], diagnostics["QEMU"]

DEFAULT_VIRT_KERNEL = ROOT / "build/handoff-test/kernel.elf"
DEFAULT_ZERO2W_KERNEL = ROOT / "build/rpi_zero2w/kernel.bin"


def check_clean_claims(guest) -> None:
    line = guest.check("resinfo", "Resource claims:")
    assert line.strip() == "Resource claims: 4/16", f"Leaked resource claims: {line}\n" + "\n".join(guest.recent)


def make_fat32_sd_image(path: Path) -> None:
    """Create a 64 MiB MBR + FAT32 card image (power-of-2 size required by QEMU raspi3b) for Arasan SDHCI mount."""
    total_sectors = 131072
    part_start = 2048
    part_sectors = total_sectors - part_start
    reserved_sectors = 32
    sectors_per_fat = 1008
    root_cluster = 2
    img = bytearray(total_sectors * 512)

    # MBR partition 1: type 0x0c (FAT32 LBA)
    mbr_entry = struct.pack("<BBBBBBBBII", 0x00, 0, 1, 0, 0x0c, 0xfe, 0xff, 0xff, part_start, part_sectors)
    img[446:462] = mbr_entry
    img[510:512] = b"\x55\xaa"

    # FAT32 BPB at partition LBA part_start
    p_off = part_start * 512
    bpb = bytearray(512)
    bpb[0:3] = b"\xeb\x58\x90"
    bpb[3:11] = b"OUROS70 "
    struct.pack_into("<HBHBHHBHHHII", bpb, 11,
                     512, 1, reserved_sectors, 2, 0, 0, 0xf8, 0, 63, 255, part_start, part_sectors)
    struct.pack_into("<IHHIHH", bpb, 36, sectors_per_fat, 0, 0, root_cluster, 1, 6)
    bpb[64] = 0x80
    bpb[66] = 0x29
    struct.pack_into("<I", bpb, 67, 0x20260070)
    bpb[71:82] = b"OUROSBOOT  "
    bpb[82:90] = b"FAT32   "
    bpb[510:512] = b"\x55\xaa"
    img[p_off:p_off + 512] = bpb

    # FSInfo at +1
    fsinfo_off = p_off + 512
    struct.pack_into("<II", img, fsinfo_off, 0x41615252, 0)
    struct.pack_into("<III", img, fsinfo_off + 484, 0x61417272, part_sectors - 1000, 3)
    img[fsinfo_off + 510:fsinfo_off + 512] = b"\x55\xaa"

    # Initialize both FAT tables (clusters 0, 1, 2=EOF, 3=EOF)
    for f_idx in range(2):
        fat_off = p_off + (reserved_sectors + f_idx * sectors_per_fat) * 512
        struct.pack_into("<IIII", img, fat_off, 0x0ffffff8, 0x0fffffff, 0x0fffffff, 0x0fffffff)

    # Root directory at cluster 2 (first sector of data region)
    data_start = part_start + reserved_sectors + 2 * sectors_per_fat
    root_off = data_start * 512
    # Volume label entry
    img[root_off:root_off + 11] = b"OUROSBOOT  "
    img[root_off + 11] = 0x08
    # HELLO.TXT file at cluster 3
    hello = b"Phase 70 Pi Zero 2 W SDHCI FAT32 test\n"
    d_entry = root_off + 32
    img[d_entry:d_entry + 11] = b"HELLO   TXT"
    img[d_entry + 11] = 0x20
    struct.pack_into("<HHHHI", img, d_entry + 20, 0, 0, 0, 3, len(hello))
    file_off = (data_start + 1) * 512
    img[file_off:file_off + len(hello)] = hello

    path.write_bytes(img)


def run_virt_media(kernel: Path) -> None:
    extra = [
        "-audiodev", "none,id=snd0",
        "-device", "intel-hda",
        "-device", "hda-duplex,audiodev=snd0",
        "-global", "virtio-mmio.force-legacy=false",
        "-device", "virtio-gpu-device",
    ]
    with session(kernel, extra) as guest:
        timer(guest)
        guest.send("ls /dev")
        guest.wait("f 0 audio")

        guest.check("mediacheck", "PASS: media YUYV/RGB888 conversion, PCM tone stats, and UAC1 descriptor validation passed.")
        guest.check("hdmiaudio pcmtest", "HDMI PCM formatted block hash=")
        guest.check("audiotest", "PASS: HDA played a stereo mix through the DMA ring.")
        guest.check("audiotest duplex", "PASS: HDA full-duplex playback and capture verified through TX/RX DMA rings.")

        guest.check("audio cap on", "HDA capture ready at 48000 Hz stereo PCM.")
        guest.check("audio info", "cap=on")
        guest.check("audio off", "HDA stream stopped.")
        check_clean_claims(guest)

        guest.check("gpuinfo", "VirtIO GPU ready base=")
        guest.check("gputest", "PASS: VirtIO GPU 2D scanout")
        check_clean_claims(guest)
        guest.check("gpu display 320 240", "GPU display mode active")
        guest.check("fbinfo", "Framebuffer: VirtIO GPU 320x240")
        guest.check("desktop on", "Framebuffer desktop active")
        row=guest.check("gpu display status", "GPU display active frames=")
        assert "frames=0 " not in row and "failed=no" in row, row
        guest.check("desktop off", "desktop off")
        guest.check("gpu display 400 256", "GPU display mode active")
        guest.check("fbtest", "Framebuffer test drawn")
        guest.check("gpu display 100 100", "Usage: gpu display")
        guest.check("fbinfo", "Framebuffer: VirtIO GPU 400x256")
        guest.check("gpu display off", "GPU display released")
        check_clean_claims(guest)
        guest.check("audio select null", "Audio output selected: null")
        guest.check("audio on", "Null audio stream ready")
        guest.check("suspend 1", "Cooperative resume: timer wake")
        line=guest.check("audio info", "Null stream up periods=")
        assert "underruns=0 " not in line and "periods=0 " not in line, line
        guest.check("audio select hda", "Audio output selected: hda")
        guest.check("audiotest", "PASS: HDA played a stereo mix")
        check_clean_claims(guest)
        guest.send("suspend 10")
        guest.wait("Cooperative suspend: timer or console input wakes")
        guest.send("")
        guest.wait("Cooperative resume: input wake")
    with session(kernel, ["-audiodev", "none,id=snd0", "-device", "qemu-xhci,id=xhci,p3=0",
                          "-device", "usb-audio,bus=xhci.0,audiodev=snd0"]) as guest:
        guest.check("usbenum", "Descriptors only; configuration/endpoints/storage are not activated.")
        guest.send("usbdevices")
        row=guest.wait("USB UAC1 playback interface=")
        assert "rate=48000 channels=2 bits=16" in row, row
    print("PASS: QEMU hda-duplex (playback + capture), /dev/audio, VirtIO GPU 2D scanout, and media checks verified.")


def run_raspi3b_zero2w(kernel: Path, image: Path | None = None, host_compiler: Path | None = None) -> None:
    assert kernel.exists(), f"Missing kernel image: {kernel}"
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        sd_path = Path(directory) / "sd_zero2w.img"
        if image:
            shutil.copyfile(image, sd_path)
        else:
            boot_path = Path(directory) / "boot-only.img"
            make_fat32_sd_image(boot_path)
            runpy.run_path(str(ROOT / "scripts/image-zero2w.py"))["add_data_partition"](boot_path, sd_path)
        with sd_path.open("rb") as disk:
            mbr = disk.read(512)
        has_data = mbr[466] == 0xDA
        args = [
            QEMU, "-M", "raspi3b",
            "-display", "none", "-monitor", "none",
            "-serial", "stdio",
            "-kernel", str(kernel),
            "-drive", f"file={sd_path},if=sd,format=raw",
        ]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            try:
                guest = Console(process)
                guest.wait("Board=rpi_zero2w")
                guest.wait("Kernel monitor ready")
                guest.check("meminfo", "Memory: ready")
                guest.check("pagetest", "PASS: four distinct pages written/read/freed; counters restored.")
                guest.check("heapinfo", "Kernel heap: ready")
                guest.check("heaptest", "PASS:")
                guest.check("mmutest", "PASS:")
                guest.check("irqinit", "BCM2836 local IRQ initialization: ready timer_INTID=30")
                guest.check("timerstart", "Periodic physical timer started: requested_hz=100")
                guest.check("timertest", "PASS: periodic timer IRQs delivered")
                guest.check("mediacheck", "PASS: media YUYV/RGB888 conversion")
                guest.check("storageinit", "/boot: FAT32")
                if image:
                    guest.check("cat /boot/CMDLINE.TXT", "ouros.startup=monitor")
                    guest.check("appexec /boot/HELLO.ELF", "Hello from an OurOS EL0 application.")
                    guest.wait("App resources restored")
                else:
                    guest.check("cat /boot/HELLO.TXT", "Phase 70 Pi Zero 2 W SDHCI FAT32 test")
                if has_data:
                    guest.check("datainit", "/data: OurFS v7 read-only", 180)
                    guest.check("datawrite on", "/data: OurFS v7 writable")
                    guest.send("write /data/zero2w.txt zero2w-persistent")
                    guest.check("cat /data/zero2w.txt", "zero2w-persistent")
                    guest.check("sync", "Data cache flushed.")
                    guest.check("datacheck", "PASS: OurFS v7 inode reachability")
                guest.check("resinfo", "owner=bcm283x-sdhci")
                guest.check("timerstop", "Periodic timer stopped")
            finally:
                if process.poll() is None:
                    process.kill()
                process.wait()
        if has_data:
            with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
                try:
                    guest = Console(process)
                    guest.wait("Kernel monitor ready")
                    guest.check("irqinit", "BCM2836 local IRQ initialization: ready timer_INTID=30")
                    guest.check("timerstart", "Periodic physical timer started: requested_hz=100")
                    guest.check("storageinit", "/boot: FAT32")
                    guest.check("datainit", "/data: OurFS v7 read-only", 180)
                    guest.check("cat /data/zero2w.txt", "zero2w-persistent")
                    guest.check("datacheck", "PASS: OurFS v7 inode reachability")
                finally:
                    if process.poll() is None:
                        process.kill()
                    process.wait()
            print("PASS: QEMU BCM283x SDHCI writable OurFS v7, persisted file and clean reboot.")
            read_file = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))["read_file"]
            observed, _ = read_file(sd_path, "zero2w.txt")
            assert observed in (b"zero2w-persistent", b"zero2w-persistent\n"), observed
            print("PASS: independent SD image extent and data checksum readback.")
            if image and host_compiler:
                runpy.run_path(str(ROOT / "scripts/verify-p2-platform.py"))["zero2w_fsck"](sd_path, host_compiler)
    print("PASS: QEMU raspi3b booted rpi_zero2w (MMU, heap, 100 Hz BCM2836 timer IRQs, Arasan SDHCI FAT32).")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--virt-kernel", type=Path, default=DEFAULT_VIRT_KERNEL)
    parser.add_argument("--zero2w-kernel", type=Path, default=DEFAULT_ZERO2W_KERNEL)
    parser.add_argument("--zero2w-image", type=Path, help="Use the extracted Zero 2 W boot SD image")
    parser.add_argument("--host-compiler", type=Path, help="Also verify the extracted Zero 2 W data partition offline")
    parser.add_argument("--suite", choices=["all", "virt", "raspi3b"], default="all")
    args = parser.parse_args()
    if args.suite in ("all", "virt"):
        run_virt_media(args.virt_kernel)
    if args.suite in ("all", "raspi3b"):
        run_raspi3b_zero2w(args.zero2w_kernel, args.zero2w_image, args.host_compiler)


if __name__ == "__main__":
    main()
