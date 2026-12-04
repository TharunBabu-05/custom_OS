"""Exercise the QEMU-only devices using local files and QMP input."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import queue
import socket
import struct
import subprocess
import threading
import time
import wave


ROOT = Path(__file__).resolve().parents[1]
KERNEL = ROOT / "build/handoff-test/kernel.bin"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
OUT = ROOT / "build/handoff-test/peripherals"


class Guest:
    def __init__(self, process, sock):
        self.process = process
        self.qmp = sock.makefile("rwb", buffering=0)
        self.stdout = queue.Queue()
        self.log = []
        threading.Thread(target=self.capture, daemon=True).start()
        self.qmp.readline()
        self.rpc("qmp_capabilities")

    def capture(self):
        for line in self.process.stdout:
            self.stdout.put(line.decode("utf-8", errors="replace").rstrip("\r\n"))
        self.stdout.put(None)

    def wait(self, marker, timeout=15, exact=False):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.stdout.get(timeout=max(deadline - time.monotonic(), 0))
            except queue.Empty:
                break
            if line is None:
                break
            self.log.append(line)
            matched = line == marker if exact else marker in line
            if matched:
                return line
        raise RuntimeError(f"Missing {marker!r}. Recent guest output:\n" + "\n".join(self.log[-15:]))

    def send(self, line):
        for byte in (line + "\r\n").encode("ascii"):
            self.process.stdin.write(bytes([byte]))
            self.process.stdin.flush()
            time.sleep(0.012)

    def rpc(self, name, **arguments):
        self.qmp.write(json.dumps({"execute": name, "arguments": arguments}).encode() + b"\n")
        while True:
            line = self.qmp.readline()
            if not line:
                raise RuntimeError("QMP disconnected")
            reply = json.loads(line)
            if "error" in reply:
                raise RuntimeError(f"QMP {name}: {reply['error']}")
            if "return" in reply:
                return reply["return"]

    def screenshot(self, name):
        path = OUT / (name + ".ppm")
        self.rpc("screendump", filename=str(path))
        kind, dimensions, maximum, pixels = path.read_bytes().split(b"\n", 3)
        if (kind, dimensions, maximum) != (b"P6", b"1280 800", b"255") or len(pixels) != 1280 * 800 * 3:
            raise RuntimeError("Unexpected ramfb screenshot geometry")
        return pixels

    @staticmethod
    def key_event(key, down):
        return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}

    def keyboard(self, keys):
        for key in keys:
            self.rpc("input-send-event", events=[self.key_event(key, True), self.key_event(key, False)])
            time.sleep(0.035)

    def pointer(self, x, y, down=None):
        events = [
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // 1279}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // 799}},
        ]
        if down is not None:
            events.append({"type": "btn", "data": {"button": "left", "down": down}})
        self.rpc("input-send-event", events=events)
        time.sleep(0.2)

    def terminal_tab(self, index):
        x = 50 + 131 * index
        self.pointer(x, 780, True)
        self.pointer(x, 780, False)

    def close(self):
        self.qmp.close()
        while True:
            try:
                line = self.stdout.get_nowait()
            except queue.Empty:
                break
            if line is not None:
                self.log.append(line)
        (OUT / "serial.log").write_text("\n".join(self.log) + "\n", encoding="utf-8")


def read_audio(path):
    raw = path.read_bytes()
    # Some QEMU builds leave the WAV length placeholders at zero on exit.
    # Preserve the captured PCM and publish a normal, playable RIFF file.
    if len(raw) > 44 and raw[:4] == b"RIFF" and raw[8:16] == b"WAVEfmt " and raw[36:40] == b"data":
        riff_size, data_size = struct.unpack_from("<I", raw, 4)[0], struct.unpack_from("<I", raw, 40)[0]
        if riff_size == data_size == 0 and (len(raw) - 44) % 4 == 0:
            fixed = bytearray(raw)
            struct.pack_into("<I", fixed, 4, len(raw) - 8)
            struct.pack_into("<I", fixed, 40, len(raw) - 44)
            path.write_bytes(fixed)
    with wave.open(str(path), "rb") as stream:
        if (stream.getnchannels(), stream.getsampwidth(), stream.getframerate()) != (2, 2, 48000):
            raise RuntimeError("Unexpected HDA capture format")
        data = stream.readframes(stream.getnframes())
    return list(struct.iter_unpack("<hh", data))


def check_audio(path):
    samples = read_audio(path)
    active = sum(abs(left) > 700 and abs(right) > 700 for left, right in samples)
    stereo = sum(abs(left - right) for left, right in samples)
    if active < 8000 or stereo < 20000000:
        raise RuntimeError(f"HDA WAV lacks the stereo mix ({active} samples, difference {stereo})")
    core = samples[4096:16096]
    for index, frequency in enumerate((440, 659)):
        angle = 2 * math.pi * frequency / 48000
        sine = sum(frame[index] * math.sin(i * angle) for i, frame in enumerate(core))
        cosine = sum(frame[index] * math.cos(i * angle) for i, frame in enumerate(core))
        if math.hypot(sine, cosine) / len(core) < 900:
            raise RuntimeError(f"HDA capture lacks the {frequency} Hz voice")

def check_audio_stream(path):
    stereo = read_audio(path)
    for start in range(0, len(stereo)-6000, 3000):
        core = stereo[start:start+6000]
        peaks = []
        for frequency in (523, 733):
            angle = 2 * math.pi * frequency / 48000
            sine = sum(frame[0] * math.sin(i * angle) for i, frame in enumerate(core))
            cosine = sum(frame[0] * math.cos(i * angle) for i, frame in enumerate(core))
            peaks.append(math.hypot(sine, cosine) / len(core))
        if min(peaks) > 900:
            print("PASS: HDA capture contains both simultaneous resampled clients.")
            return
    raise RuntimeError("The HDA capture did not contain both client voices together")

def pixel(data, x, y):
    start = (y * 1280 + x) * 3
    return data[start:start + 3]

def media(guest):
    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("fbfont 2")
    guest.wait("HDMI text columns=80 rows=25")
    guest.send("fbutf")
    time.sleep(0.3)
    guest.screenshot("terminal-utf8")
    guest.send("fbfont 1")
    guest.wait("HDMI text columns=160 rows=50")
    guest.send("audio on")
    guest.wait("HDA stream ready")
    guest.send("appshell")
    guest.wait("OurOS EL0 shell")
    guest.send("run /boot/PTYCHK.ELF")
    guest.wait("PASS: ptmx, canonical input, raw bytes, echo, and SIGWINCH.")
    guest.wait("child exit=0")
    for path in ("/boot/QTESTIMG.BIN", "/boot/QTESTBMP.BIN"):
        guest.send("imgview " + path)
        guest.wait("imgview: image displayed")
        guest.wait("child exit=0")
        view=guest.screenshot("viewer-" + Path(path).stem)
        if pixel(view,350,400)!=bytes((230,55,65)) or pixel(view,850,400)!=bytes((50,210,120)):
            raise RuntimeError("Framebuffer image pixels do not match the decoded fixture")
    guest.send("bg 10 /boot/AUDIOD.ELF serve 5")
    guest.wait("audiod: ready")
    guest.send("bg 5 /boot/AUDIOD.ELF tone 523 24000 1600 45")
    guest.send("bg 5 /boot/AUDIOD.ELF tone 733 32000 1400 35")
    guest.send("waitall")
    guest.wait("audiod: stream drained", timeout=12)
    guest.wait("audiod: stream drained", timeout=12)
    guest.wait("audiod: clients=2 peak=2", timeout=12)
    guest.send("exit")
    guest.wait("App resources restored")
    guest.send("audio off")
    guest.wait("HDA stream stopped")
    guest.send("desktop wallpaper /boot/QTESTIMG.BIN")
    guest.wait("Desktop wallpaper loaded")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send("tty")
    guest.wait("Terminal 84x24 pseudo-terminal")
    guest.pointer(714,445,True)
    guest.pointer(505,358)
    guest.pointer(505,358,False)
    guest.send("tty")
    changed=guest.wait("pseudo-terminal")
    if "84x24" in changed:
        raise RuntimeError("Desktop resize did not change the PTY dimensions")
    guest.send("run /boot/HELLO.ELF")
    guest.wait("Hello from an OurOS EL0 application.")
    guest.send("write /tmp/desktop.txt pane-proof")
    guest.send("edit /tmp/desktop.txt")
    time.sleep(0.4)
    guest.screenshot("desktop-editor")
    guest.rpc("input-send-event", events=[
        guest.key_event("ctrl", True), guest.key_event("x", True),
        guest.key_event("x", False), guest.key_event("ctrl", False)
    ])
    time.sleep(0.4)
    guest.send("echo tui-returned")
    guest.wait("tui-returned", exact=True)
    guest.pointer(565,780,True)
    guest.pointer(565,780,False)
    browser=guest.screenshot("desktop-files")
    if pixel(browser,250,79)!=bytes((38,84,138)) or pixel(browser,15,15)!=bytes((230,55,65)):
        raise RuntimeError("File browser or wallpaper was not composed")
    guest.pointer(370,187,True)
    guest.pointer(370,187,False)
    listing=guest.screenshot("desktop-files-tmp")
    guest.pointer(370,140,True)
    guest.pointer(370,140,False)
    preview=guest.screenshot("desktop-file-preview")
    if pixel(listing,232,140)!=bytes((32,53,75)) or pixel(preview,232,140)!=bytes((24,39,58)):
        raise RuntimeError("File browser did not navigate to /tmp and open the text preview")
    guest.pointer(565,780,True)
    guest.pointer(565,780,False)
    guest.screenshot("desktop-resized")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
        time.sleep(0.4)
    guest.wait("App resources restored")
    guest.send("desktop wallpaper off")
    print("PASS: Unicode terminal, PTY resize, EL0 shell and editor, file browser, wallpapers, and BMP/PNG viewer.")


def run(image, focus):
    OUT.mkdir(parents=True, exist_ok=True)
    disk = OUT / "nvme-scratch.img"
    contents = bytearray(8 * 1024 * 1024)
    label = b"OUROS NVME SCRATCH"
    contents[:len(label)] = label
    contents[-512:] = bytes(range(256)) * 2
    disk.write_bytes(contents)
    original = hashlib.sha256(contents).digest()
    audio = OUT / "mix.wav"
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        port = reserved.getsockname()[1]
    arguments = [str(QEMU), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
                 "-smp", "1", "-m", "128", "-display", "none", "-serial", "stdio", "-monitor", "none",
                 "-net", "none", "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on", "-kernel", str(KERNEL),
                 "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
                 "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                 "-drive", f"file={disk},if=none,format=raw,id=nvme-test", "-device", "nvme,drive=nvme-test,serial=OUROS",
                 "-audiodev", f"wav,id=hda,path={audio},out.frequency=48000", "-device", "intel-hda",
                 "-device", "hda-output,audiodev=hda"]
    if image:
        arguments.extend(["-drive", f"file={image},if=none,format=raw,readonly=on,id=boot",
                          "-device", "virtio-blk-device,drive=boot"])
    with (OUT / "qemu.stderr.log").open("wb") as errors, subprocess.Popen(
        arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors
    ) as process:
        guest = None
        try:
            for attempt in range(100):
                try:
                    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                    break
                except ConnectionRefusedError:
                    if process.poll() is not None or attempt == 99:
                        raise RuntimeError("QEMU failed to start. See qemu.stderr.log")
                    time.sleep(0.1)
            with sock:
                guest = Guest(process, sock)
                guest.wait("QEMU ramfb console ready")
                guest.wait("QEMU virtio input ready")
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                screen = guest.screenshot("console")
                if len(set(zip(screen[::3], screen[1::3], screen[2::3]))) < 2:
                    raise RuntimeError("ramfb console has no rendered glyphs")
                if focus in ("all", "display"):
                    guest.send("desktop on")
                    guest.wait("QEMU desktop active")
                    time.sleep(0.3)
                    before = guest.screenshot("desktop")
                    guest.pointer(70, 50, True)
                    guest.pointer(250, 154)
                    guest.pointer(250, 154, False)
                    after = guest.screenshot("desktop-drag")
                    if pixel(before, 51, 43) != b"\x26\x54\x8a" or pixel(after, 236, 148) != b"\x26\x54\x8a":
                        raise RuntimeError("Window title did not move with the virtio tablet")
                    guest.keyboard(["e", "c", "h", "o", "spc", "k", "b", "d", "ret"])
                    guest.wait("kbd", exact=True)
                    guest.send("desktop off")
                    print("PASS: ramfb screenshot, virtio keyboard and pointer-driven window drag.")
                if focus in ("all", "nvme"):
                    guest.send("nvmetest")
                    guest.wait("PASS: NVMe namespace reads")
                    guest.send("nvmetest write")
                    guest.wait("PASS: NVMe write, flush, readback, restore and queue wrap.")
                    print("PASS: QEMU NVMe queues and scratch write/read/flush.")
                if focus in ("all", "audio"):
                    guest.send("audiotest")
                    guest.wait("PASS: HDA played a stereo mix", 10)
                if focus == "media":
                    media(guest)
                if image and focus in ("all", "forth"):
                    guest.send("storageinit")
                    guest.wait("/boot: FAT32")
                    guest.send("irqinit")
                    guest.wait("GICv2 initialization: ok")
                    guest.send("timerstart")
                    guest.wait("Periodic physical timer started")
                    guest.send("appshell")
                    guest.wait("OurOS EL0 shell")
                    guest.send("write /tmp/calc.fth ': sq dup * ; : down begin 1 - dup 0 = until ; 3 down 0 = assert 9 sq . cr'")
                    guest.send("forth /tmp/calc.fth")
                    guest.wait("81 ")
                    guest.wait("child exit=0")
                    guest.send("write /tmp/bad.fth '1 0 /'")
                    guest.send("forth /tmp/bad.fth")
                    guest.wait("forth: cannot evaluate /")
                    guest.wait("child exit=1")
                    guest.send("forth")
                    guest.wait("OurOS Forth.")
                    time.sleep(0.3)
                    guest.send(": triple 3 * ;")
                    guest.send("7 triple . cr")
                    guest.wait("21 ")
                    guest.send("bye")
                    guest.wait("child exit=0")
                    guest.send("exit")
                    guest.wait("App resources restored")
                    print("PASS: EL0 Forth compiled and ran a source file and rejected division by zero.")
                    if focus == "all":
                        guest.send("desktop")
                        guest.wait("OurOS EL0 shell")
                        guest.send("cd /tmp")
                        guest.send("pwd")
                        guest.wait("/tmp", exact=True)
                        guest.terminal_tab(1)
                        guest.send("pwd")
                        guest.wait("/", exact=True)
                        guest.terminal_tab(0)
                        guest.send("pwd")
                        guest.wait("/tmp", exact=True)
                        time.sleep(0.3)
                        guest.screenshot("desktop-shells")
                        guest.rpc("screendump", filename=str(OUT / "desktop-shells.png"), format="png")
                        for index in range(4):
                            guest.terminal_tab(index)
                            guest.send("exit")
                            time.sleep(0.4)
                        guest.wait("App resources restored")
                        print("PASS: taskbar focus selects independent live terminal sessions.")
                guest.send("poweroff")
                process.wait(timeout=10)
                if process.returncode:
                    raise RuntimeError(f"QEMU exit code {process.returncode}")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            if guest:
                guest.close()
    if hashlib.sha256(disk.read_bytes()).digest() != original:
        raise RuntimeError("NVMe scratch contents did not return to baseline")
    if focus in ("all", "audio"):
        check_audio(audio)
        print("PASS: QEMU HDA DMA produced a non-silent stereo WAV capture.")
    if focus == "media":
        check_audio_stream(audio)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", type=lambda value: Path(value).resolve(strict=True))
    parser.add_argument("--only", choices=("all", "display", "audio", "nvme", "forth", "media"), default="all")
    options = parser.parse_args()
    if options.only in ("all", "forth", "media") and not options.image:
        parser.error("--image is required for the selected checks")
    OUT /= options.only
    run(options.image, options.only)
