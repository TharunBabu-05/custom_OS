"""Resource group controls through cgctl (task 583).

On an OurFS v7 disk, CGCTL.ELF runs workloads in new groups: pids.max
refuses forks with EAGAIN, memory.max stops a process that touches past it,
memory.high lets one pass while counting events, invalid controls are
refused, two burners with cpu.weight 100 and 300 split one CPU in the
heavier one's favour, and two fsync loops with io.weight 100 and 400 share
the writeback queue the same way. GOVCHK's group cases still pass.
"""

import argparse
from pathlib import Path
import re
import runpy
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
CG = "/boot/CGCTL.ELF"


def lines_until(guest, pattern, timeout=180):
    out = []
    while True:
        line = guest.wait(r".*", timeout).string.strip()
        out.append(line)
        if re.search(pattern, line):
            return out


def run_one(guest, command):
    guest.send(command)
    return lines_until(guest, r"^child exit=")


def pair(guest, first, second, marker):
    guest.send(f"bg 60 {first}")
    guest.wait(r"^job pid=\d+$", 20)
    time.sleep(0.5)
    guest.send(f"bg 60 {second}")
    guest.wait(r"^job pid=\d+$", 20)
    time.sleep(0.5)
    guest.send("waitall")
    out = []
    while sum(bool(re.search(r"job pid=\d+ exit=", line)) for line in out) < 2:
        out.append(guest.wait(r".*", 120).string.strip())
    values = [int(m[1]) for line in out for m in [re.search(marker, line)] if m]
    return out, values


def field(lines, name):
    for line in lines:
        m = re.search(rf"\b{re.escape(name)}=(-?\d+)", line)
        if m:
            return int(m[1])
    raise AssertionError((name, lines))


def run(image, output):
    report = {}
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "cgroup.img"
        FORMAT(image, disk, 64)
        with GUEST(QEMU, KERNEL, disk, 0, output / "cgroup.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("proclimits 16 3", "Process capacity")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            hold = run_one(guest, f"{CG} pids.max=4 {CG} hold 8")
            alloc_max = run_one(guest, f"{CG} memory.max=400 {CG} alloc 4096")
            alloc_high = run_one(guest, f"{CG} memory.high=200 {CG} alloc 6144")
            below = run_one(guest, f"{CG} memory.max=1 /boot/HELLO.ELF")
            zero = run_one(guest, f"{CG} cpu.weight=0 /boot/HELLO.ELF")
            groups = run_one(guest, "/boot/GOVCHK.ELF groups")
            cpu_lines, cpu = pair(guest, f"{CG} cpu.weight=100 {CG} burn 6000", f"{CG} cpu.weight=300 {CG} burn 6000",
                                  r"window_cpu_us=(\d+)")
            io_lines, io = pair(guest, f"{CG} io.weight=100 {CG} sync 6000 /data/a",
                                f"{CG} io.weight=400 {CG} sync 6000 /data/b", r"syncs=(\d+)")
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
    assert "cgctl hold started=2 refused=6 other=0" in hold and field(hold, "pids.refused") == 6, hold
    progress = [int(m[1]) for line in alloc_max for m in [re.search(r"progress kib=(\d+)", line)] if m]
    assert alloc_max[-1] == "child exit=125" and max(progress) < 1700, alloc_max
    assert any("alloc kib=6144 of=6144" in line for line in alloc_high), alloc_high
    assert field(alloc_high, "memory.high_events") > 0, alloc_high
    assert any("memory.max=1 refused (-8)" in line for line in below), below
    assert any("cpu.weight=0 refused (-1)" in line for line in zero), zero
    assert groups[-1] == "child exit=0", groups
    # Each workload line names its own group's weight.
    burns = {int(m[2]): int(m[1]) for l in cpu_lines for m in [re.search(r"window_cpu_us=(\d+) cpu.weight=(\d+)", l)] if m}
    syncs = {int(m[2]): int(m[1]) for l in io_lines for m in [re.search(r"syncs=(\d+) io.weight=(\d+)", l)] if m}
    assert set(burns) == {100, 300} and set(syncs) == {100, 400}, (cpu_lines, io_lines)
    cpu_ratio = burns[300] / max(1, burns[100])
    io_ratio = syncs[400] / max(1, syncs[100])
    assert cpu_ratio >= 1.8, (burns, cpu_lines)  # 2.36x measured locally for 3x
    assert io_ratio >= 1.5, (syncs, io_lines)  # 2.13x measured locally for 4x
    print(f"PASS: pids.max refused 6 of 8 forks, memory.max stopped a process at {max(progress)} KiB, memory.high "
          f"counted {field(alloc_high, 'memory.high_events')} events, bad controls were refused, cpu.weight 300:100 "
          f"gave {cpu_ratio:.2f}x the CPU and io.weight 400:100 gave {io_ratio:.2f}x the fsyncs; GOVCHK groups "
          f"passes.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/cgroup")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
