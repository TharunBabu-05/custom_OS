#!/usr/bin/env python3
"""VirtIO sound and the mixing audio server on QEMU (task 601).

QEMU's virtio-sound-device writes its output to a WAV file. The guest
selects the VirtIO backend, starts audiod (EDF) and two `audiod tone`
clients at once: 523 Hz at 24 kHz, volume 45, and 733 Hz at 32 kHz, volume
35, both resampled to 48 kHz. The test then checks:

- the device stream: periods played, no errors;
- the WAV: both tones present (Goertzel) at their volume ratio, and no
  gap in the middle of the mix longer than one period (an underrun);
- capture (a second boot on the none backend, since the wav backend
  cannot record): input periods reach /dev/audio's FIFO at about 48 kHz.

    python scripts/test-virtio-snd-qemu.py [--seconds 20] [--rounds 1] [--image IMAGE]

The 10-minute run is --seconds 210 --rounds 3.
"""

import argparse
import math
from pathlib import Path
import re
import runpy
import struct
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
KERNEL = OUT / "kernel.elf"
MEMORY = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
DEVICES = runpy.run_path(str(ROOT / "scripts/test-qemu-devices.py"))


def goertzel(samples, rate, frequency):
    coefficient = 2 * math.cos(2 * math.pi * frequency / rate)
    s1 = s2 = 0.0
    for x in samples:
        s1, s2 = x + coefficient * s1 - s2, s1
    return math.sqrt(max(0.0, s1 * s1 + s2 * s2 - coefficient * s1 * s2)) / len(samples)


def segment(left, first, last, seconds):
    """One mix: its length, no underrun gap inside, both tones at their ratio."""
    span = last - first
    if span < seconds * 48000 * 0.8:
        raise RuntimeError(f"A mix lasted {span / 48000:.2f} s, expected about {seconds} s")
    # Inside the mix (away from its edges), no run of zeros as long as a
    # 512-frame block (10.7 ms): that would be an underrun gap.
    inner = left[first + 4800:last - 4800]
    run = longest = 0
    for value in inner:
        run = run + 1 if value == 0 else 0
        longest = max(longest, run)
    if longest >= 512:
        raise RuntimeError(f"A {longest}-frame silent gap inside the mix (underrun)")
    ratios = []
    # The middle and the last quarter second before the mix ends: both
    # clients played throughout, at their volume ratio.
    for at in (len(inner) // 2, len(inner) - 12000):
        window = inner[at:at + 9600]
        a, b, off = goertzel(window, 48000, 523), goertzel(window, 48000, 733), goertzel(window, 48000, 1000)
        if a < 20 * off or b < 20 * off:
            raise RuntimeError(f"Tones missing: 523 Hz {a:.1f}, 733 Hz {b:.1f}, 1 kHz {off:.1f}")
        ratios.append(a / b)
        if not 1.0 < a / b < 1.8:
            raise RuntimeError(f"523/733 Hz amplitude ratio {a / b:.2f}, expected about 45/35")
    return span, longest, ratios[0]


def analyze(pcm, seconds, rounds):
    """The WAV holds one mix per round, separated by at least 0.5 s of silence."""
    left = [frame[0] for frame in struct.iter_unpack("<hh", pcm)]
    mixes, start, quiet = [], None, 0
    for i, value in enumerate(left):
        if value:
            if start is None:
                start = i
            last, quiet = i, 0
        elif start is not None:
            quiet += 1
            if quiet >= 24000:
                mixes.append((start, last))
                start = None
    if start is not None:
        mixes.append((start, last))
    if len(mixes) != rounds:
        raise RuntimeError(f"Found {len(mixes)} mixes in the output, expected {rounds}")
    results = [segment(left, first, end, seconds) for first, end in mixes]
    return sum(r[0] for r in results), max(r[1] for r in results), results[-1][2]


def capture_rate():
    """Boot 2: QEMU's none backend feeds timed silence into the input stream."""
    hardware = ["-audiodev", "none,id=snd", "-global", "virtio-mmio.force-legacy=false",
                "-device", "virtio-sound-device,audiodev=snd,streams=2"]
    with MEMORY["session"](KERNEL, hardware, ram=256) as guest:
        MEMORY["timer"](guest)
        guest.check("audio select virtio", "Audio output selected: virtio.")
        guest.check("audio on", "VirtIO sound stream ready at 48000 Hz stereo PCM.")
        guest.check("audio cap on", "VirtIO sound capture ready at 48000 Hz stereo PCM.")
        first = int(re.search(r"rx_periods=(\d+)", guest.check("audio info", "rx_periods=")).group(1))
        began = time.monotonic()
        time.sleep(3)
        info = guest.check("audio info", "rx_periods=")
        elapsed = time.monotonic() - began
        last = int(re.search(r"rx_periods=(\d+)", info).group(1))
        errors = int(re.search(r"errors=(\d+)", info).group(1))
        guest.check("audio cap off", "VirtIO sound capture stopped.")
        guest.check("audio off", "VirtIO sound stream stopped.")
    rate = (last - first) * 2044 / elapsed
    if errors or not 0.6 * 48000 < rate < 1.4 * 48000:
        raise RuntimeError(f"Capture delivered {last - first} periods in {elapsed:.1f} s ({rate:.0f} frames/s), "
                           f"errors={errors}")
    return last - first, rate


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--seconds", type=int, default=20, help="tone length per round, at most 280")
    cli.add_argument("--rounds", type=int, default=1, help="back-to-back mixes (3 x 210 s for the 10-minute run)")
    cli.add_argument("--image", type=Path, default=ROOT / "build/ci-fixture/work.img")
    args = cli.parse_args()
    seconds, rounds = args.seconds, args.rounds
    if not 3 <= seconds <= 280 or not 1 <= rounds <= 6:
        cli.error("--seconds must be 3..280 (the shell's 300 s job limit) and --rounds 1..6")
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        audio = Path(directory) / "virtio-snd.wav"
        hardware = ["-device", "qemu-xhci,id=xhci,p3=0",
                    "-drive", f"file={image},if=none,format=raw,id=boot,readonly=on",
                    "-device", "usb-storage,bus=xhci.0,drive=boot",
                    "-audiodev", f"wav,id=snd,path={audio},out.frequency=48000",
                    "-global", "virtio-mmio.force-legacy=false",
                    "-device", "virtio-sound-device,audiodev=snd,streams=2"]
        with MEMORY["session"](KERNEL, hardware, ram=256) as guest:
            guest.check("storageinit", "/boot: FAT32")
            MEMORY["timer"](guest)
            guest.check("audio devices", "Outputs: hda, null, virtio")
            guest.check("audio select virtio", "Audio output selected: virtio.")
            guest.check("audio on", "VirtIO sound stream ready at 48000 Hz stereo PCM.")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            guest.check("appsmpshell", "OurOS EL0 shell")
            streams, summaries = [], []
            for _ in range(rounds):
                guest.check(f"bg {seconds + 16} audiod serve-rt {seconds + 8}", "audiod: ready EDF")
                ms = seconds * 1000
                guest.send(f"bg {seconds + 9} audiod tone 523 24000 {ms} 45; "
                           f"bg {seconds + 9} audiod tone 733 32000 {ms} 35")
                # The clients and the server finish in any order.
                # A client's line can be lost on a long QEMU console; the WAV
                # check below proves both played to the end of each mix.
                summary = None
                while summary is None:
                    line = guest.wait("audiod: ", seconds + 30)  # substring match; lines can merge
                    if "audiod: clients=" in line:
                        summary = line
                    streams += re.findall(r"audiod: stream (?:drained|failed)", line)
                summaries.append(summary)
                guest.send("waitall")  # reap the three jobs: the shell holds four
                time.sleep(3)  # and leave a quiet gap between mixes
            guest.check("exit", "App resources restored")
            guest.check("smpirq off", "Secondary SGI routes released.")
            guest.check("smpstop", "Secondary CPU stacks released.")
            info = guest.check("audio info", "VirtIO stream up periods=")
            periods, errors = (int(v) for v in re.search(r"periods=(\d+) underruns=\d+ errors=(\d+)", info).groups())
            guest.check("audio off", "VirtIO sound stream stopped.")
            guest.send("poweroff")
            if guest.process.wait(timeout=15):
                raise RuntimeError("The VirtIO sound VM did not shut down cleanly")
        if not streams or any("failed" in stream for stream in streams):
            raise RuntimeError("Audio clients did not drain: " + "; ".join(streams) + " | " + "; ".join(summaries))
        if errors or periods < rounds * seconds * 48000 // 2044:
            raise RuntimeError(f"VirtIO stream periods={periods} errors={errors}")
        span, longest, ratio = analyze(DEVICES["audio_pcm"](audio), seconds, rounds)
    print(f"PASS: two resampled clients mixed for {span / 48000:.1f} s in {rounds} round(s) over virtio-snd, "
          f"longest silent run "
          f"{longest} frames, 523/733 Hz ratio {ratio:.2f} (45/35 = 1.29), {periods} periods. {summary}", flush=True)
    rx, rate = capture_rate()
    print(f"PASS: virtio-snd capture returned {rx} periods at {rate:.0f} frames/s.", flush=True)


if __name__ == "__main__":
    main()
