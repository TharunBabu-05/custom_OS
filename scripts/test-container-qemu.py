"""Container images (task 611).

CIMAGE.ELF builds an image from a recipe on the boot volume: each COPY or
WRITE is a content-addressed layer under /data/images/layers, the merged
root is an OurFS v7 snapshot. Building twice gives the same image ID, which
also matches one computed here from the same inputs, and a second image
FROM the first reuses its layers. CONTAIN.ELF run then starts containers
from one image: two at once see their own PID 1, their own root (writes
stay private), nothing outside it, a pledge without networking, and their
own page limits; under a small limit a memory hog is stopped while the same
hog finishes under a larger one.
"""

import argparse
import hashlib
from pathlib import Path
import re
import runpy
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
PLEDGE = "stdio,rpath,wpath,cpath,proc"
RECIPE = ("# task 611 demo image\r\nCOPY /boot/CBOX.ELF /bin/cbox.elf\r\nWRITE /etc/motd from the image\r\n"
          f"ENTRY /bin/cbox.elf\r\nLIMIT 256 100000\r\nPLEDGE {PLEDGE}\r\n")
RECIPE2 = "FROM demo\r\nWRITE /etc/extra a second image\r\n"


def expected_id(cbox):
    """The image ID, computed as cimage computes it."""
    def layer(dest, content):
        listing = f"OURLAYER1\n{dest}\t{hashlib.sha256(content).hexdigest()}\n".encode()
        return hashlib.sha256(listing).hexdigest()[:24]
    layers = [("/bin/cbox.elf", layer("/bin/cbox.elf", cbox)), ("/etc/motd", layer("/etc/motd", b"from the image\n"))]
    manifest = "OURIMG1\n" + "".join(f"layer {lid} {dest}\n" for dest, lid in layers)
    manifest += f"entry /bin/cbox.elf\nlimit 256 100000\npledge {PLEDGE}\n"
    return hashlib.sha256(manifest.encode()).hexdigest(), [lid for _, lid in layers]


def lines_until(guest, pattern, timeout=120):
    out = []
    while True:
        line = guest.wait(r".*", timeout).string.strip()
        out.append(line)
        if re.search(pattern, line):
            return out


def run_one(guest, command, timeout=120):
    guest.send(command)
    return lines_until(guest, r"^child exit=", timeout)


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "containers.img"
        FORMAT(image, disk, 128)
        with disk.open("r+b") as media:
            fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
            cbox = fat.contents(b"CBOX    ELF")
            fat.add_file(b"RECIPE  TXT", RECIPE.encode())
            fat.add_file(b"RECIPE2 TXT", RECIPE2.encode())
        want, want_layers = expected_id(cbox)
        with GUEST(QEMU, KERNEL, disk, 0, output / "containers.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            first = run_one(guest, "/boot/CIMAGE.ELF build /boot/RECIPE.TXT demo")
            again = run_one(guest, "/boot/CIMAGE.ELF build /boot/RECIPE.TXT demo")
            second = run_one(guest, "/boot/CIMAGE.ELF build /boot/RECIPE2.TXT demo2")
            layers = run_one(guest, "/boot/CIMAGE.ELF layers demo2")
            # Keep every line from the first start: either container may finish first.
            guest.send("bg 60 /boot/CONTAIN.ELF run --pages 128 demo alpha")
            pair = lines_until(guest, r"job pid=\d+$", 20)
            time.sleep(0.3)
            guest.send("bg 60 /boot/CONTAIN.ELF run --pages 384 demo beta")
            pair += lines_until(guest, r"job pid=\d+$", 20)
            time.sleep(0.3)
            guest.send("waitall")
            while sum(bool(re.search(r"job pid=\d+ exit=", line)) for line in pair) < 2:
                pair.append(guest.wait(r".*", 120).string.strip())
            time.sleep(0.5)
            small = run_one(guest, "/boot/CONTAIN.ELF run --pages 96 demo gamma hog 2048")
            large = run_one(guest, "/boot/CONTAIN.ELF run --pages 1024 demo delta hog 2048")
            alpha = guest.expect("cat /data/containers/alpha/owner.txt", r"^(alpha|beta)$", 30)[1]
            time.sleep(0.3)
            beta = guest.expect("cat /data/containers/beta/owner.txt", r"^(alpha|beta)$", 30)[1]
            time.sleep(0.3)
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
    built = [re.search(r"^image demo id=([0-9a-f]{64}) layers=2$", line) for line in first + again]
    ids = [m[1] for m in built if m]
    assert len(ids) == 2 and ids[0] == ids[1] == want, (ids, want, first, again)
    assert any(re.search(r"^image demo2 id=[0-9a-f]{64} layers=3$", line) for line in second), second
    rows = [m[1] for line in layers for m in [re.match(r"^layer \d (\w{24}) ", line)] if m]
    assert rows[:2] == want_layers and len(rows) == 3, (rows, want_layers)
    boxes = {m[1]: m for line in pair
             for m in [re.search(r"box (\w+) pid=(\d+) motd=(.*) owner=(\w+) sealed=(\w+) inet=(\w+) limit=(\d+)$",
                                 line)] if m}
    assert set(boxes) == {"alpha", "beta"}, pair
    for name, limit in (("alpha", "128"), ("beta", "384")):
        box = boxes[name]
        assert box.groups()[1:] == ("1", "from the image", "ok", "ok", "refused", limit), box.string
    assert any("container alpha exit=0" in line for line in pair) and any("container beta exit=0" in line
                                                                          for line in pair), pair
    assert not any(line.startswith("box gamma hog=") or "refused" in line for line in small), small
    assert any(re.match(r"^container gamma exit=(?!0$)\d+$", line) for line in small), small
    assert any(line == "box delta hog=2048 KiB ok" for line in large), large
    assert (alpha, beta) == ("alpha", "beta"), (alpha, beta)
    print(f"PASS: image demo built twice with ID {want[:16]}... (also computed here), demo2 reused its 2 layers, two "
          f"containers ran at once with PID 1, private roots, no outside paths, no networking and limits 128 and "
          f"384 pages, and a 2 MiB hog was stopped under 96 pages but finished under 1024.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/containers")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
