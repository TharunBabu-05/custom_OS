"""Profile a program with a known hot loop with uprof (task 606).

In the EL0 shell, `uprof` runs `/boot/UPROF.ELF burn 3000` (a 3 s loop in
uprof_hot_loop) as a profiled debug child. The kernel samples it at every
timer interrupt that preempts it in user mode. The hot function must hold
at least 80 % of the samples, the collapsed stacks must show the call path
_start;app_main;uprof_hot_loop, the Chrome/Perfetto trace must be valid
JSON naming the function, and the shell must keep working.
"""

import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
HOT = "uprof_hot_loop"


def collect(guest, until, timeout):
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(1, deadline - time.monotonic()))
        lines.append(line)
        if re.search(until, line):
            return lines
    raise RuntimeError(f"no {until!r}:\n" + "\n".join(lines))


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive",
            f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            guest.send("/boot/UPROF.ELF -o /tmp/p /boot/UPROF.ELF burn 3000")
            profile = collect(guest, r"^child exit=", 60)
            time.sleep(0.5)
            guest.send("cat /tmp/p.folded && echo end-folded")
            folded = collect(guest, r"^end-folded$", 20)
            time.sleep(0.5)
            guest.send("cat /tmp/p.json && echo end-trace")
            trace = collect(guest, r"^end-trace$", 20)
            time.sleep(0.5)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    text = "\n".join(profile)
    head = re.search(r"uprof: (\d+) samples of /boot/UPROF\.ELF, exit=0, symbols=yes", text)
    assert head and int(head[1]) >= 100, text
    total = int(head[1])
    top = re.search(r"uprof:\s+(\d+)\.(\d)%\s+(\d+) " + HOT + "$", text, re.M)
    assert top and int(top[3]) * 100 >= 80 * total, text
    assert "uprof: wrote /tmp/p.folded and /tmp/p.json" in text and "child exit=0" in text, text
    stacks = {line.rsplit(" ", 1)[0]: int(line.rsplit(" ", 1)[1]) for line in folded
              if re.match(r"^\S+ \d+$", line)}
    assert sum(stacks.values()) == total, (stacks, total)
    assert stacks.get(f"_start;app_main;{HOT}", 0) * 100 >= 80 * total, stacks
    body = "\n".join(line for line in trace if not line.startswith(("user:", "child exit=", "end-trace")))
    events = json.loads(body[body.index("{"):body.rindex("}") + 1])["traceEvents"]
    assert any(event["name"] == HOT and event["ph"] == "X" for event in events), events
    print(f"PASS: uprof took {total} samples of a 3 s hot loop; {HOT} held {int(top[3]) * 100 // total}% of them "
          f"with the full call path in the collapsed stacks, and the Perfetto trace parsed.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
