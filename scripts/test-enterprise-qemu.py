"""Check RAID and media, FUSE, incremental backup, and audio on disposable QEMU fixtures."""
import argparse
from contextlib import ExitStack
from datetime import datetime, timezone
import io
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tarfile
import tempfile
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
memory = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
session, timer = memory["session"], memory["timer"]
SECTOR = 512
ISO_BLOCK = 2048
CONTENT = b"enterprise-storage-fixture\n"


def both(value, width):
    return value.to_bytes(width, "little") + value.to_bytes(width, "big")


def record(block, size, name, flags=0, system=b""):
    size_byte = 33 + len(name) + (len(name) % 2 == 0) + len(system)
    return bytes((size_byte, 0)) + both(block, 4) + both(size, 4) + bytes((126, 1, 1, 0, 0, 0, 0,
        flags, 0, 0)) + both(1, 2) + bytes((len(name),)) + name + b"\0" * (len(name) % 2 == 0) + system


def iso_fixture():
    image = bytearray(24 * ISO_BLOCK)
    pvd = memoryview(image)[16 * ISO_BLOCK:17 * ISO_BLOCK]
    pvd[:7] = b"\1CD001\1"
    pvd[80:88] = both(24, 4)
    pvd[120:124] = both(1, 2)
    pvd[124:128] = both(1, 2)
    pvd[128:132] = both(ISO_BLOCK, 2)
    pvd[156:190] = record(20, ISO_BLOCK, b"\0", 2)
    image[17 * ISO_BLOCK:17 * ISO_BLOCK + 7] = b"\xffCD001\1"
    named = b"Mixed-Case.txt"
    rr_name = b"NM" + bytes((len(named) + 5, 1, 0)) + named
    rr_link = b"SL" + bytes((len(named) + 7, 1, 0, 0, len(named))) + named
    continuation = b"CE\x1c\1" + both(22, 4) + both(60, 4) + both(len(rr_name), 4)
    directory = (record(20, ISO_BLOCK, b"\0", 2, b"SP\x07\1\xbe\xef\0")
        + record(20, ISO_BLOCK, b"\1", 2)
        + record(21, len(CONTENT), b"FILE.TXT;1", system=continuation)
        + record(21, 0, b"LINK.;1", system=rr_link))
    image[20 * ISO_BLOCK:20 * ISO_BLOCK + len(directory)] = directory
    image[21 * ISO_BLOCK:21 * ISO_BLOCK + len(CONTENT)] = CONTENT
    image[22 * ISO_BLOCK + 60:22 * ISO_BLOCK + 60 + len(rr_name)] = rr_name
    return bytes(image)


def certificates(temp, openssl):
    root_cert,root_key=temp/"root.pem",temp/"root.key"
    leaf_csr,leaf_key=temp/"leaf.csr",temp/"leaf.key"
    root_der,leaf_der=temp/"QTESTRCA.DER",temp/"leaf.der"
    def openssl_run(*args):
        subprocess.run([openssl,*args],check=True,capture_output=True)
    common=("-newkey","ec","-pkeyopt","ec_paramgen_curve:prime256v1","-nodes","-sha256")
    openssl_run("req","-new","-x509",*common,"-days","2","-subj","/CN=OurOS Backup Test Root",
                "-addext","basicConstraints=critical,CA:TRUE,pathlen:0",
                "-addext","keyUsage=critical,keyCertSign,cRLSign","-keyout",root_key,"-out",root_cert)
    openssl_run("req","-new",*common,"-subj","/CN=fixture.test","-keyout",leaf_key,"-out",leaf_csr)
    extensions=temp/"leaf.ext"
    extensions.write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
                          "subjectAltName=DNS:fixture.test\nextendedKeyUsage=serverAuth\n", encoding="ascii")
    openssl_run("x509","-req","-in",leaf_csr,"-CA",root_cert,"-CAkey",root_key,"-set_serial","2",
                "-extfile",extensions,"-days","2","-sha256","-outform","DER","-out",leaf_der)
    openssl_run("x509","-in",root_cert,"-outform","DER","-out",root_der)
    key=subprocess.check_output(["node","-e",
        "const f=require('node:fs');const c=require('node:crypto');"
        "process.stdout.write(Buffer.from(c.createPrivateKey(f.readFileSync(process.argv[1])).export({format:'jwk'}).d,'base64url'));",
        str(leaf_key)])
    bundle=temp/"QTESTWEB.BIN"
    bundle.write_bytes(leaf_der.read_bytes()+key)
    return root_der,bundle


def fixtures(temp, openssl):
    files = [temp / name for name in ("QTESTIS.BIN", "QTESTTA.BIN", "QTESTZI.BIN", "QTESTIM.BIN")]
    files[0].write_bytes(iso_fixture())
    with tarfile.open(files[1], "w", format=tarfile.USTAR_FORMAT) as tar:
        item = tarfile.TarInfo("nested/item")
        item.size = len(CONTENT)
        tar.addfile(item, io.BytesIO(CONTENT))
    with zipfile.ZipFile(files[2], "w", compression=zipfile.ZIP_DEFLATED) as zipped:
        zipped.writestr("nested/item", CONTENT)
    align, rate, blocks = 1024, 24000, 18
    frames = (align - 8) + 1
    stereo = struct.pack("<hBBhBB", 3500, 30, 0, -2100, 25, 0) + bytes(range(256)) * 3 + bytes(range(248))
    assert len(stereo) == align
    fmt = struct.pack("<HHIIHHHH", 17, 2, rate, rate * align // frames, align, 4, 2, frames)
    data = stereo * blocks
    riff = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"fact" + struct.pack("<II", 4, frames * blocks)
    riff += b"data" + struct.pack("<I", len(data)) + data
    files[3].write_bytes(b"RIFF" + struct.pack("<I", len(riff)) + riff)
    if openssl:
        files.extend(certificates(temp, openssl))
    return files


def test_image(temp, openssl):
    paths = fixtures(temp, openssl)
    cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
           "& './scripts/image-rpi5.ps1' -Console header -DataVersion 5 -BuildOnly -KeepBuildFiles "
           "-TestBootFile @(" + ",".join("'" + str(p) + "'" for p in paths) + ")"]
    result = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError("\n".join(result.stdout.splitlines()[-12:]) + "\n" + result.stderr)
    path = next((line[7:] for line in result.stdout.splitlines() if line.startswith("IMAGE: ")), None)
    if path is None:
        raise RuntimeError(result.stdout + result.stderr)
    source=Path(path).resolve()
    stage=ROOT / "build/rpi5-header"
    if source.name!="disk.img" or source.parent.parent!=stage or not source.parent.name.startswith("disk-stage-"):
        raise RuntimeError(f"Unexpected fixture output: {source}")
    return source.replace(temp / "boot-fixture.img")


def usb(disk):
    return ["-device", "qemu-xhci,id=xhci,p3=0",
            "-drive", f"file={disk},if=none,format=raw,id=usb",
            "-device", "usb-storage,bus=xhci.0,drive=usb"]


def nvme(a, b):
    args = []
    for n, disk in enumerate((a, b)):
        args.extend(["-drive", f"file={disk},if=none,format=raw,id=md{n}", "-device",
                     f"nvme,drive=md{n},serial=OUR{n}"])
    return args


def raid(kernel, temp):
    a, b = temp / "member-a.raw", temp / "member-b.raw"
    iso = iso_fixture()
    a.write_bytes(iso)
    b.write_bytes(bytes(len(iso)))
    with session(kernel, nvme(a, b)) as g:
        g.check("md mirror", "md0 mirror assembled")
        g.check("md rebuild 1", "md0 rebuild flushed")
        g.check("md status", "online_mask=3")
        g.check("md fault 0", "member I/O fault armed")
        g.check("isomount md0", "ISO mounted read-only")
        g.check("md status", "online_mask=2")
        g.check("cat /mnt/iso/Mixed-Case.txt", CONTENT.decode().strip())
        g.check("cat /mnt/iso/LINK", CONTENT.decode().strip())
        g.check("md rebuild 0", "md0 rebuild flushed")
        g.check("md status", "online_mask=3")
        g.check("isounmount", "ISO unmounted.")
        g.check("md stop", "md0 stopped.")
        g.check("isomount nvme0", "ISO mounted read-only")
        g.check("cat /mnt/iso/LINK", CONTENT.decode().strip())
        g.check("isounmount", "ISO unmounted.")
        g.check("mkdir /tmp/disc", "> mkdir /tmp/disc")
        g.check("write /tmp/disc/retained original", "> write /tmp/disc/retained original")
        g.check("cd /tmp/disc", "> cd /tmp/disc")
        g.check("isomountat /tmp/disc nvme0", "ISO mount failed: root or current directory is busy")
        g.check("cd /", "> cd /")
        g.check("isomountat /tmp/disc nvme0", "ISO mounted read-only at /tmp/disc.")
        g.check("cat /tmp/disc/LINK", CONTENT.decode().strip())
        g.check("cd /tmp/disc", "> cd /tmp/disc")
        g.check("isounmount", "ISO is busy or unavailable.")
        g.check("cd /", "> cd /")
        g.check("isounmount", "ISO unmounted.")
        g.check("cat /tmp/disc/retained", "original")
    assert a.read_bytes() == b.read_bytes() == iso
    print("PASS: RAID-1 rebuild, automatic I/O failover, reverse rebuild and independent member readback.", flush=True)

    chunk = 8 * SECTOR
    a.write_bytes(b"".join(iso[at:at+chunk] for at in range(0, len(iso), chunk*2)))
    b.write_bytes(b"".join(iso[at:at+chunk] for at in range(chunk, len(iso), chunk*2)))
    with session(kernel, nvme(a, b)) as g:
        g.check("md stripe", "md0 stripe assembled.")
        g.check("isomount md0", "ISO mounted read-only")
        g.check("cat /mnt/iso/Mixed-Case.txt", CONTENT.decode().strip())
        g.check("isounmount", "ISO unmounted.")
        g.check("md stop", "md0 stopped.")
    print("PASS: RAID-0 stripe mapping and ISO-9660 with Rock Ridge continuation names and symlinks.", flush=True)


def shell(g):
    g.check("appshell", "OurOS EL0 shell.")


def app(g, command, marker, timeout=20):
    g.check(command, marker, timeout)
    g.wait("child exit=0", timeout)


def users(kernel, image, temp):
    audio = temp / "hda.wav"
    extras = ["-audiodev", f"wav,id=hda,path={audio},out.frequency=48000", "-device",
              "intel-hda", "-device", "hda-output,audiodev=hda"]
    with session(kernel, [*usb(image), *extras]) as g:
        g.check("storageinit", "/boot: FAT32")
        g.check("datainit", "/data: OurOS extents v5")
        g.check("isomount /boot/QTESTIS.BIN", "ISO mounted read-only")
        g.check("cat /mnt/iso/LINK", CONTENT.decode().strip())
        timer(g)
        g.check("cd /mnt/iso", "> cd /mnt/iso")
        g.check("svc start -n mountcwd /boot/DOZER.ELF", "Service started.")
        g.check("cd /", "> cd /")
        g.check("isounmount", "ISO is busy or unavailable.")
        g.check("svc stop mountcwd", "active=no")
        g.check("svc forget mountcwd", "Service forgotten.")
        g.check("isounmount", "ISO unmounted.")
        g.check("audio on", "HDA stream ready")
        shell(g)
        for mode, source in (("tar", "TA"), ("zip", "ZI")):
            g.check(f"bg 30 /boot/UFUSE.ELF {mode} /boot/QTEST{source}.BIN 25", "ufuse: mounted")
            g.check("ls /mnt/fuse", "nested/")
            app(g, "run /boot/CAT.ELF /mnt/fuse/nested/item", CONTENT.decode().strip())
            g.check("stopall", "exit=")
        g.send("mkdir /tmp/mirror")
        g.check("echo seed > /tmp/mirror/write", "child exit=0")
        g.check("bg 30 /boot/UFUSE.ELF rwdir /tmp/mirror 25", "ufuse: mounted")
        app(g, "run /boot/CAT.ELF /mnt/fuse/write", "seed")
        # A foreground program opens without truncation and overwrites through the ring.
        app(g, "run /boot/FSCHK.ELF fuse", "PASS: FUSE read and write")
        app(g, "run /boot/CAT.ELF /tmp/mirror/write", "live")
        g.check("stopall", "exit=")
        g.send("mkdir /tmp/snap-source")
        g.check("echo shared > /tmp/snap-source/a", "child exit=0")
        g.check("echo shared > /tmp/snap-source/b", "child exit=0")
        app(g, "run /boot/UBACKUP.ELF create /data/ub /tmp/snap-source base", "ubackup: complete")
        g.check("echo unique > /tmp/next-value", "child exit=0")
        g.send("replace /tmp/next-value /tmp/snap-source/a")
        app(g, "run /boot/UBACKUP.ELF create /data/ub /tmp/snap-source next", "ubackup: complete")
        app(g, "run /boot/UBACKUP.ELF diff /data/ub base next", "1 new chunks of 2")
        app(g, "run /boot/UBACKUP.ELF verify /data/ub next", "ubackup: complete")
        app(g, "run /boot/UBACKUP.ELF restore /data/ub next /tmp/restored", "ubackup: complete")
        app(g, "run /boot/CAT.ELF /tmp/restored/a", "unique")
        app(g, "run /boot/CAT.ELF /tmp/restored/b", "shared")
        print("PASS: TAR, ZIP, FUSE writes and daemon teardown; backup dedup, incremental diff, verify and restore.", flush=True)
        g.check("bg 30 /boot/AUDIOD.ELF serve 18", "audiod: ready")
        app(g, "run /boot/USYNTH.ELF play /boot/QTESTIM.BIN", "usynth: stream drained")
        app(g, "run /boot/USYNTH.ELF fm 900 330 440 554", "usynth: stream drained")
        g.check("exit", "App resources restored")
        g.check("audio off", "HDA stream stopped")
        g.send("poweroff")
        assert g.process.wait(timeout=15) == 0
    read_audio=runpy.run_path(str(ROOT / "scripts/test-qemu-devices.py"))["read_audio"]
    samples=read_audio(audio)
    assert len(samples)>=48000 and sum(left!=right for left,right in samples)>1000
    assert len({left for left,_ in samples})>100
    print("PASS: stereo IMA ADPCM and three-voice FM drained through audiod and produced PCM in the HDA capture.", flush=True)



def network(kernel, image, temp, tls):
    hub_type = runpy.run_path(str(ROOT / "scripts/test-distributed-qemu.py"))["Hub"]
    with ExitStack() as stack:
        hub = stack.enter_context(hub_type())
        guests = []
        for i in (1, 2):
            disk = temp / f"net-{i}.img"
            shutil.copyfile(image, disk)
            devices = [*usb(disk), "-global", "virtio-mmio.force-legacy=false",
                       "-device", "virtio-rng-device", "-netdev", f"socket,id=lan,connect=127.0.0.1:{hub.port}",
                       "-device", f"virtio-net-device,netdev=lan,mac=52:54:00:12:34:{i:02x}"]
            g = stack.enter_context(session(kernel, devices))
            guests.append(g)
            g.check("storageinit", "/boot: FAT32")
            g.check("datainit", "/data: OurOS extents v5")
            timer(g)
            g.check(f"qnet static 192.0.2.{i}", "static /24 started")
            deadline=time.monotonic()+16
            while time.monotonic()<deadline:
                status=g.check("qnet", "virtio-net ", 5)
                if f"virtio-net ready address=192.0.2.{i}" in status:
                    break
                time.sleep(0.2)
            else:
                raise RuntimeError(f"IPv4 address claim did not finish: {status}")
            if tls:
                now = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                g.check(f"utc set {now}", "source=operator")
            shell(g)
        a, b = guests
        a.send("mkdir /tmp/source")
        a.check("echo base > /tmp/source/file", "child exit=0")
        a.check("echo base > /tmp/source/retained", "child exit=0")
        app(a, "run /boot/UBACKUP.ELF create /data/ub /tmp/source base", "ubackup: complete")
        b.check("bg 30 /boot/UBACKUP.ELF receive /data/ub base 7001", "ubackup: listening")
        app(a, "run /boot/UBACKUP.ELF send /data/ub - base 192.0.2.2:7001", "sent 1 new chunks")
        b.wait("received 1 chunks")
        b.check("waitall", "exit=0")
        a.check("echo delta > /tmp/next-value", "child exit=0")
        a.send("replace /tmp/next-value /tmp/source/file")
        app(a, "run /boot/UBACKUP.ELF create /data/ub /tmp/source next", "ubackup: complete")
        mode = " /boot/QTESTWEB.BIN" if tls else ""
        b.check("bg 30 /boot/UBACKUP.ELF receive /data/ub next 7002" + mode, "ubackup: listening")
        mode = " fixture.test /boot/QTESTRCA.DER" if tls else ""
        app(a, "/boot/UBACKUP.ELF send-resume /data/ub - next 192.0.2.2:7002" + mode, "sent 1 new chunks")
        b.wait("received 1 chunks")
        b.check("waitall", "exit=0")
        receive_mode = " /boot/QTESTWEB.BIN" if tls else ""
        b.check("bg 30 /boot/UBACKUP.ELF receive /data/ub resumed 7003" + receive_mode, "ubackup: listening")
        app(a, "/boot/UBACKUP.ELF send-resume /data/ub - next 192.0.2.2:7003" + mode, "sent 0 new chunks")
        b.wait("received 0 chunks")
        b.check("waitall", "exit=0")
        app(b, "run /boot/UBACKUP.ELF verify /data/ub resumed", "ubackup: complete")
        app(b, "run /boot/UBACKUP.ELF restore /data/ub next /tmp/remote", "ubackup: complete")
        app(b, "run /boot/CAT.ELF /tmp/remote/file", "delta")
        app(b, "run /boot/CAT.ELF /tmp/remote/retained", "base")
        print(f"PASS: TCP backup and {'TLS 1.3' if tls else 'TCP'} resumable transfer between QEMU guests.", flush=True)
        b.check("echo http-backed > /data/web.txt", "child exit=0")
        b.check("bg 30 /boot/UHTTPD.ELF http 7018 /data 24", "uhttpd: http port=7018")
        a.check("bg 30 /boot/UFUSE.ELF http 192.0.2.2:7018 fixture.test /web.txt 24", "ufuse: mounted")
        app(a, "run /boot/CAT.ELF /mnt/fuse/body", "http-backed")
        print("PASS: HTTP-backed userspace filesystem reads across QEMU guests.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    parser.add_argument("--image", type=Path, help="A boot fixture containing the generated test files")
    parser.add_argument("--raid-only", action="store_true")
    parser.add_argument("--network", action="store_true", help="Run the two-guest backup and HTTP checks")
    parser.add_argument("--openssl", help="OpenSSL executable for the network TLS certificate fixture")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="enterprise-", dir=ROOT / "build") as directory:
        temp = Path(directory)
        if args.raid_only:
            raid(args.kernel.resolve(), temp)
        else:
            image = args.image.resolve() if args.image else test_image(temp, args.openssl)
            raid(args.kernel.resolve(), temp)
            scratch=temp / "scratch.img"
            shutil.copyfile(image, scratch)
            users(args.kernel.resolve(), scratch, temp)
            if args.network:
                network(args.kernel.resolve(), image, temp, bool(args.openssl))
