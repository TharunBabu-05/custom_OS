"""Exercise the QEMU-only devices using local files and QMP input."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import queue
import re
import runpy
import socket
import struct
import subprocess
import threading
import time
import tempfile
import wave
from ci_qemu import Evidence


ROOT = Path(__file__).resolve().parents[1]
OURGUI_GOLDENS = ROOT / "tests/fixtures/ourgui"
UPDATE_OURGUI_GOLDENS = False
KERNEL = ROOT / "build/handoff-test/kernel.bin"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
OUT = ROOT / "build/handoff-test/peripherals"


class Guest:
    def __init__(self, process, sock, mode=(1280, 800), evidence=None):
        self.process = process
        self.evidence = evidence
        self.qmp = sock.makefile("rwb", buffering=0)
        self.stdout = queue.Queue()
        self.log = []
        self.width, self.height = mode
        self.character_delay = 0.012
        threading.Thread(target=self.capture, daemon=True).start()
        self.qmp.readline()
        self.rpc("qmp_capabilities")

    def capture(self):
        def emit(line):
            self.stdout.put(line.decode("utf-8", errors="replace").rstrip("\r\n"))

        if self.evidence:
            self.evidence.capture(self.process.stdout, emit)
        else:
            for line in self.process.stdout:
                emit(line)
        self.stdout.put(None)

    def wait(self, marker, timeout=15, exact=False):
        deadline = time.monotonic() + timeout
        eof = False
        while time.monotonic() < deadline:
            try:
                line = self.stdout.get(timeout=max(deadline - time.monotonic(), 0))
            except queue.Empty:
                break
            if line is None:
                eof = True
                break
            self.log.append(line)
            matched = line == marker if exact else marker in line
            if matched:
                if self.evidence:
                    self.evidence.assertion(marker)
                return line
        if self.evidence:
            self.evidence.missing(eof)
        raise RuntimeError(f"Missing {marker!r}. Recent guest output:\n" + "\n".join(self.log[-35:]))

    def send(self, line):
        for byte in (line + "\r\n").encode("ascii"):
            self.process.stdin.write(bytes([byte]))
            self.process.stdin.flush()
            time.sleep(self.character_delay)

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
        expected = f"{self.width} {self.height}".encode("ascii")
        if (kind, dimensions, maximum) != (b"P6", expected, b"255") or len(pixels) != self.width * self.height * 3:
            raise RuntimeError("Unexpected ramfb screenshot geometry")
        return pixels

    def await_screen(self, name, good, error):
        until=time.monotonic()+4
        while time.monotonic()<until:
            view=self.screenshot(name)
            if good(view):
                if self.evidence:
                    self.evidence.assertion(name)
                return view
            time.sleep(0.10)
        raise RuntimeError(error)

    @staticmethod
    def key_event(key, down):
        return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}

    def keyboard(self, keys):
        for key in keys:
            self.rpc("input-send-event", events=[self.key_event(key, True), self.key_event(key, False)])
            time.sleep(0.035)

    def chord(self, *keys):
        self.rpc("input-send-event", events=[self.key_event(key, True) for key in keys] +
                 [self.key_event(key, False) for key in reversed(keys)])
        time.sleep(0.2)

    def pointer(self, x, y, down=None, settle=0.2):
        events = [
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // (self.width - 1)}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // (self.height - 1)}},
        ]
        if down is not None:
            events.append({"type": "btn", "data": {"button": "left", "down": down}})
        self.rpc("input-send-event", events=events)
        if settle:
            time.sleep(settle)

    def terminal_tab(self, index):
        x = 50 + 131 * index
        self.pointer(x, 780, True)
        self.pointer(x, 780, False)

    def wheel(self, down=True):
        button = "wheel-down" if down else "wheel-up"
        self.rpc("input-send-event", events=[
            {"type": "btn", "data": {"button": button, "down": True}},
            {"type": "btn", "data": {"button": button, "down": False}},
        ])
        time.sleep(0.25)

    def touch(self, kind, contacts):
        events = []
        for slot, x, y in contacts:
            contact = {"slot": slot, "tracking-id": -1 if kind == "end" else slot + 1}
            events.append({"type": "mtt", "data": dict(contact, type=kind, axis="x", value=0)})
            if kind != "end":
                for axis, coordinate, limit in (("x", x, self.width), ("y", y, self.height)):
                    events.append({"type": "mtt", "data": dict(contact, type="data", axis=axis,
                                                                 value=coordinate * 32767 // (limit - 1))})
        self.rpc("input-send-event", events=events)
        time.sleep(0.15)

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


def audio_pcm(path):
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
    return data


def read_audio(path):
    return list(struct.iter_unpack("<hh", audio_pcm(path)))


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

def pixel(data, x, y, width=1280):
    start = (y * width + x) * 3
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
    # PNG decoding happens in EL0; the kernel desktop reads only raw pixels.
    guest.send("imgview -raw /tmp/WALL.RAW /boot/QTESTWAL.BIN")
    guest.wait("imgview: raw image written")
    guest.wait("child exit=0")
    guest.send("exit")
    guest.wait("App resources restored")
    guest.send("audio off")
    guest.wait("HDA stream stopped")
    guest.send("desktop wallpaper /boot/QTESTIMG.BIN")
    guest.wait("Desktop wallpaper unavailable")
    guest.send("desktop wallpaper /tmp/WALL.RAW")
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
    if pixel(listing,232,140)!=bytes((50,102,162)) or pixel(listing,232,190)!=bytes((24,39,58)) or pixel(preview,232,140)!=bytes((24,39,58)):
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
    print("PASS: Unicode terminal, PTY resize, EL0 shell and editor, file browser, raw wallpaper from EL0 PNG decode, "
          "kernel PNG refusal, and BMP/PNG viewer.")


def hardening(guest):
    guest.send("pantest")
    guest.wait("PASS: PAN blocks EL1 reads and writes")
    guest.send("tcpwindow large")
    guest.wait("TCP new sockets: 128 KiB queues")
    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("appshell")
    guest.wait("OurOS EL0 shell")
    guest.send("contain --limit 256 80000 /boot /NSCHK.ELF limited")
    guest.wait("PASS: container quotas and inherited syscall filter.")
    guest.wait("child exit=0")
    guest.send("udbg /boot/QTESTWAT.BIN")
    guest.wait("entry pc=")
    guest.send("bt")
    guest.wait("_start+0x0 aarch64_watchpoint.S:5")
    guest.send("watch 0x2000002000")
    guest.wait("watchpoint armed")
    guest.send("cont")
    guest.wait("watchpoint pc=")
    guest.send("cont")
    guest.wait("debuggee exit=0")
    guest.wait("child exit=0")
    guest.send("exit")
    guest.wait("App resources restored")
    guest.send("fileinfo")
    guest.wait("Open files: 0/16")
    print("PASS: PAN, quota sandbox, ELF symbolization, and one-shot hardware write watchpoint.")


def ourgui_golden(name, screen, bounds):
    x1, y1, x2, y2 = bounds
    crop = region(screen, x1, y1, x2, y2)
    header = f"P6\n{x2 - x1} {y2 - y1}\n255\n".encode("ascii")
    path = OURGUI_GOLDENS / f"{name}.ppm"
    if UPDATE_OURGUI_GOLDENS:
        OURGUI_GOLDENS.mkdir(parents=True, exist_ok=True)
        path.write_bytes(header + crop)
        return
    expected = path.read_bytes()
    if not expected.startswith(header) or len(expected) != len(header) + len(crop):
        raise RuntimeError(f"Invalid OurGUI golden geometry {path}")
    wanted = expected[len(header):]
    pixels = len(crop) // 3
    mismatched = sum(any(abs(crop[i + j] - wanted[i + j]) > 2 for j in range(3)) for i in range(0, len(crop), 3))
    if mismatched * 100 > pixels:
        raise RuntimeError(f"OurGUI golden {name} differs at {mismatched} of {pixels} pixels")


def ourgui(guest):
    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send("bg 30 /boot/GUICOMP.ELF")
    guest.wait("guicomp: ready")
    guest.send("bg 20 /boot/UFM.ELF --gui /boot")
    guest.wait("ufm: window displayed")
    files=guest.await_screen("ourgui-file-window",
                       lambda screen: pixel(screen, 886, 420) == bytes((40, 86, 154)),
                       "EL0 window title did not appear in the canvas")
    guest.pointer(986, 423, True)
    guest.pointer(986, 423, False)
    guest.await_screen("ourgui-minimized",
                       lambda screen: pixel(screen, 886, 420) == bytes((20, 32, 44)),
                       "The file window did not minimize")
    guest.pointer(900, 590, True)
    guest.pointer(900, 590, False)
    guest.await_screen("ourgui-restored",
                       lambda screen: pixel(screen, 886, 420) == bytes((40, 86, 154)),
                       "The taskbar did not restore the file window")
    guest.pointer(955, 465, True)
    guest.pointer(955, 465, False)
    focused=guest.screenshot("ourgui-file-focus")
    guest.keyboard(["tab"])
    guest.await_screen("ourgui-file-tab-focus",
                       lambda screen: region(screen,887,455,984,489)!=region(focused,887,455,984,489),
                       "Tab did not select the next file-browser row")
    guest.chord("shift", "tab")
    guest.await_screen("ourgui-file-backtab-focus",
                       lambda screen: region(screen,887,455,984,489)==region(focused,887,455,984,489),
                       "Shift+Tab did not return to the previous file-browser row")
    guest.keyboard(["left"])
    guest.await_screen("ourgui-parent-directory",
                       lambda screen: region(screen,887,429,984,444)!=region(files,887,429,984,444),
                       "The file browser did not traverse to the parent directory")
    guest.terminal_tab(0)
    guest.send("bg 20 /boot/UTERM.ELF")
    guest.await_screen("ourgui-terminal-window",
                       lambda screen: pixel(screen, 920, 444) == bytes((40, 86, 154)) and
                           pixel(screen, 886, 420) == bytes((36, 48, 68)),
                       "Second EL0 window did not appear with exclusive title focus")
    guest.pointer(965, 460, True)
    guest.pointer(965, 460, False)
    guest.chord("ctrl", "g")
    empty = guest.await_screen("ourgui-empty-workspace",
                       lambda screen: pixel(screen, 920, 444) == pixel(screen, 886, 420) == bytes((20, 32, 44)),
                       "Switching to an empty workspace left a window visible")
    ourgui_golden("empty-workspace", empty, (880, 416, 912, 448))
    for _ in range(3):
        guest.chord("ctrl", "g")
    original = guest.await_screen("ourgui-original-workspace",
                       lambda screen: pixel(screen, 920, 444) == bytes((40, 86, 154)) and
                           pixel(screen, 886, 420) == bytes((36, 48, 68)),
                       "Returning to a workspace did not restore its focus and windows")
    ourgui_golden("workspace-focus", original, (908, 436, 940, 452))
    guest.pointer(899, 421, True)
    guest.pointer(954, 427)
    guest.pointer(954, 427, False)
    moved=guest.await_screen("ourgui-window-moved",
                       lambda screen: pixel(screen, 940, 425) == bytes((40, 86, 154)),
                       "The window did not move on a routed pointer drag")
    ourgui_golden("moved-window", moved, (928, 416, 951, 435))
    guest.pointer(954, 427, True, settle=0.04)
    started = time.monotonic()
    moves = 0
    while time.monotonic() - started < 1.5:
        guest.pointer(954 + (moves % 16), 427 + (moves % 4), settle=0.008)
        moves += 1
    guest.pointer(954, 427, settle=0.04)
    guest.pointer(954, 427, False)
    drag = guest.wait("guicomp: drag frames=")
    frames, elapsed = map(int, re.search(r"frames=(\d+) elapsed_ms=(\d+)", drag).groups())
    assert frames * 1000 >= elapsed * 30, f"Window drag fell below 30 FPS ({drag}, {moves} moves)"
    print(f"PASS: OurGUI drag rendered {1000 * frames / elapsed:.1f} FPS.", flush=True)
    guest.pointer(1053, 495, True)
    guest.pointer(1097, 520)
    guest.pointer(1097, 520, False)
    guest.await_screen("ourgui-window-resized",
                       lambda screen: region(screen,1070,447,1082,480)!=region(moved,1070,447,1082,480),
                       "The window did not expand when its resize corner was dragged")
    guest.chord("ctrl", "t")
    guest.await_screen("ourgui-moved-workspace-window",
                       lambda screen: pixel(screen, 940, 425) == bytes((40, 86, 154)) and
                           pixel(screen, 886, 420) == bytes((20, 32, 44)),
                       "Moving the focused window to the next workspace did not isolate it")
    guest.keyboard(["q"])
    guest.await_screen("ourgui-window-closed",
                       lambda screen: pixel(screen, 940, 425) != bytes((40, 86, 154)),
                       "The focused window did not receive the close key")
    guest.terminal_tab(0)
    guest.send("stopall")
    guest.send("waitall")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
        time.sleep(0.3)
    guest.wait("App resources restored")
    guest.send("fileinfo")
    guest.wait("Open files: 0/16")
    print("PASS: live EL0 compositor drew independent file and PTY windows, moved and resized a window, and routed keyboard input.")

    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send("bg 45 /boot/GUICOMP.ELF")
    guest.wait("guicomp: ready")
    guest.send("bg 20 /boot/IMGVIEW.ELF --gui /boot/CONFIG.TXT")
    guest.wait("imgview: text displayed")
    guest.await_screen("ourgui-viewer-open",
                       lambda screen: pixel(screen,886,420)==bytes((40,86,154)),
                       "The text viewer did not appear")
    def text_region(view):
        return region(view, 887, 430, 916, 484)

    def text_ready(view):
        crop = text_region(view)
        colors = {crop[i:i+3] for i in range(0, len(crop), 3)}
        return colors == {bytes.fromhex("f8fcf8"), bytes(3)}

    baseline = text_region(guest.await_screen("ourgui-viewer-baseline", text_ready,
                                             "The viewer did not replace its loading screen"))
    contacts = [(0, 885, 445), (1, 975, 445)]
    guest.touch("begin", contacts)
    guest.touch("update", [(0, 885, 472), (1, 975, 472)])
    guest.await_screen("ourgui-viewer-scroll", lambda view: text_region(view) != baseline,
                       "Two-finger scroll did not reach the document viewer")
    guest.touch("update", contacts)
    guest.await_screen("ourgui-viewer-scroll-back", lambda view: text_region(view) == baseline,
                       "Reverse scroll did not restore the document view")
    guest.touch("update", [(0, 795, 445), (1, 1065, 445)])
    guest.await_screen("ourgui-viewer-zoom", lambda view: text_region(view) != baseline,
                       "Pinch did not reach the document viewer")
    guest.touch("update", contacts)
    guest.await_screen("ourgui-viewer-zoom-back", lambda view: text_region(view) == baseline,
                       "Reverse pinch did not restore the document scale")
    guest.touch("end", contacts)
    guest.pointer(930, 450, True)
    guest.pointer(930, 450, False)
    guest.keyboard(["q"])
    guest.await_screen("ourgui-viewer-closed",
                       lambda screen: pixel(screen,886,420)==bytes((20,32,44)),
                       "The text viewer did not close")
    guest.terminal_tab(0)
    guest.send("write /tmp/note original && echo gesture-file-ready")
    guest.wait("gesture-file-ready", exact=True)
    guest.send("bg 20 /boot/EDIT.ELF --gui /tmp/note")
    editor = guest.await_screen("ourgui-editor-open",
                                lambda view: pixel(view, 886, 420) == bytes((40, 86, 154)),
                                "The editor did not open")
    guest.pointer(978, 470, True)
    guest.pointer(978, 470, False)
    guest.chord("ctrl", "a")

    def filename_row(view):
        return region(view, 886, 460, 952, 474)

    dialog = guest.await_screen("ourgui-save-dialog", lambda view: filename_row(view) != filename_row(editor),
                                "Save As did not display its filename")
    # Eight upward steps used to be mistaken for the Backspace key.
    guest.touch("begin", [(0, 940, 690), (1, 1020, 690)])
    guest.touch("update", [(0, 940, 470), (1, 1020, 470)])
    guest.touch("end", [(0, 940, 470), (1, 1020, 470)])
    after = guest.screenshot("ourgui-save-dialog-after-scroll")
    assert filename_row(dialog) == filename_row(after), "Scrolling edited the Save As filename"
    guest.keyboard(["esc"])
    guest.chord("ctrl", "q")
    guest.await_screen("ourgui-editor-closed", lambda view: pixel(view, 886, 420) == bytes((20, 32, 44)),
                       "The editor did not close")
    guest.terminal_tab(0)
    guest.send("stopall")
    guest.send("waitall")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
        time.sleep(0.3)
    guest.wait("App resources restored")
    guest.send("fileinfo")
    guest.wait("Open files: 0/16")
    print("PASS: the asynchronous text viewer scrolled and zoomed with multitouch, then closed.")
    print("PASS: touch scrolling preserved the filename in Save As.")


def desktop_v2(guest):
    guest.character_delay=0.035
    guest.send("desktop on")
    guest.wait("QEMU desktop active")
    def icon_visible(screen):
        icon=region(screen,550,773,570,793)
        return len({icon[i:i+3] for i in range(0,len(icon),3)})>=5
    guest.await_screen("desktop-vector-icons",icon_visible,"Taskbar vector icon lacks anti-aliased pixels")
    guest.send("desktop stats")
    before=guest.wait("Desktop frames=")
    guest.pointer(1100,620)
    guest.send("desktop stats")
    after=guest.wait("Desktop frames=")
    def painted(line):
        return int(re.search(r"\bpixels=(\d+)",line).group(1))
    if not 0<painted(after)-painted(before)<1280*800//2:
        raise RuntimeError(f"Cursor motion repainted too much: {before!r} to {after!r}")
    guest.send("desktop off")
    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send("cd /tmp")
    guest.chord("alt","tab")
    guest.wait("[OurOS VT 2]")
    guest.send("pwd")
    guest.wait("/",exact=True)
    guest.chord("alt","shift","tab")
    guest.wait("[OurOS VT 1]")
    guest.send("pwd")
    guest.wait("/tmp",exact=True)

    guest.send("cube3d 1")
    guest.wait("cube3d: presented 1 frames")
    time.sleep(0.2)
    first=region(guest.screenshot("desktop-cube"),874,408,1130,600)
    guest.send("cube3d 12")
    guest.wait("cube3d: presented 12 frames")
    time.sleep(0.2)
    second=region(guest.screenshot("desktop-cube-rotated"),874,408,1130,600)
    if first==second or len({second[i:i+3] for i in range(0,len(second),3)})<30:
        raise RuntimeError("Canvas frames lack rotation or interpolated shading")
    guest.pointer(675,782,True)
    guest.pointer(675,782,False)

    guest.send("write /tmp/paste.txt seed-")
    guest.send("clipd set clipboard-bridge && echo clip-set")
    guest.wait("clip-set",exact=True)
    guest.send("clipd get && echo :clip-end")
    guest.wait("clipboard-bridge:clip-end",exact=True)
    guest.send("edit /tmp/paste.txt")
    guest.wait("seed-\x1b[0m")
    guest.keyboard(["end"])
    guest.chord("ctrl","shift","v")
    guest.wait("seed-clipboard-bridge\x1b[0m")
    guest.chord("ctrl","s")
    guest.pointer(50,72,True)
    guest.pointer(75,72)
    guest.pointer(75,72,False)
    guest.chord("ctrl","shift","c")
    guest.screenshot("desktop-editor-selection")
    guest.chord("ctrl","x")
    guest.await_screen("desktop-editor-return",lambda view: not any(region(view,86,66,219,82)),
                       "Editor did not return to the desktop shell")
    guest.send("clipd get && echo :clip-end")
    guest.wait("seed:clip-end",exact=True)
    guest.send("cat /tmp/paste.txt")
    guest.wait("seed-clipboard-bridge")
    guest.send("clipd set-path /tmp/paste.txt && echo clip-path-set")
    guest.wait("clip-path-set",exact=True)
    guest.send("clipd type")
    guest.wait("file-path",exact=True)
    guest.send("clipd get && echo :clip-end")
    guest.wait("/tmp/paste.txt:clip-end",exact=True)
    guest.pointer(570,780,True)
    guest.pointer(570,780,False)
    guest.chord("ctrl","shift","v")
    guest.await_screen("desktop-clipboard-file",lambda view: pixel(view,460,140)==bytes((24,39,58)),
                       "File browser did not open the pasted path")
    guest.send("clipd set /tmp/absent.txt && echo missing-path-set")
    guest.wait("missing-path-set",exact=True)
    guest.chord("ctrl","shift","v")
    guest.await_screen("desktop-clipboard-dialog",lambda view: pixel(view,260,145)==bytes((38,84,138)),
                       "The invalid clipboard path did not trigger a modal")
    guest.pointer(460,200,True)
    guest.pointer(460,200,False)
    guest.await_screen("desktop-clipboard-dialog-dismissed",lambda view: pixel(view,260,145)!=bytes((38,84,138)),
                       "The file browser did not dismiss its modal")
    guest.send("clipd set /tmp/paste.txt && echo restored-path")
    guest.wait("restored-path",exact=True)
    guest.send("clipd clear && echo clip-cleared")
    guest.wait("clip-cleared",exact=True)
    guest.chord("ctrl","shift","c")
    guest.pointer(570,780,True)
    guest.pointer(570,780,False)
    guest.await_screen("desktop-file-browser-closed",lambda view: pixel(view,460,79)!=bytes((38,84,138)),
                       "File browser did not close")
    guest.send("clipd get && echo :clip-end")
    guest.wait("/tmp/paste.txt:clip-end",exact=True)
    print("PASS: clipboard descriptor/mmap, editor selection and paste, and file browser path exchange.")
    check_files_wheel(
        guest,
        lambda x, y: (guest.pointer(x, y, True), guest.pointer(x, y, False)),
        lambda x, y: guest.pointer(x, y),
        "desktop",
    )
    print("PASS: VirtIO pointer wheel scrolling paged and restored /boot.")

    guest.pointer(825,780,True)
    guest.pointer(825,780,False)
    def selected(x):
        return lambda view: pixel(view,x,196)==bytes((50,102,162))
    tasks=guest.await_screen("desktop-task-manager",selected(288),"Task Manager did not open")
    guest.pointer(574,188,True)
    guest.pointer(574,188,False)
    hex_view=guest.await_screen("desktop-hex-viewer",selected(500),"Hex Viewer tab did not open")
    guest.pointer(347,228,True)
    guest.pointer(347,228,False)
    guest.chord("ctrl","u")
    guest.chord("ctrl","shift","v")
    guest.keyboard(["ret"])
    rows=region(hex_view,275,260,882,482)
    guest.await_screen("desktop-hex-path",lambda view: rows!=region(view,275,260,882,482),
                       "Hex Viewer did not load the pasted file")
    guest.pointer(798,188,True)
    guest.pointer(798,188,False)
    settings=guest.await_screen("desktop-settings",selected(740),"System Settings tab did not open")
    guest.pointer(670,275,True)
    guest.pointer(670,275,False)
    changed=guest.await_screen("desktop-settings-changed",lambda view: pixel(view,634,280)==bytes((50,102,162)),
                              "Refresh setting did not change")
    for image in (tasks,hex_view,settings,changed):
        if pixel(image,400,140)!=bytes((38,84,138)):
            raise RuntimeError("Control Center panel is missing")
    if (region(tasks,275,215,902,505)==region(hex_view,275,215,902,505) or
            region(hex_view,275,215,902,505)==region(settings,275,215,902,505) or
            pixel(changed,634,280)==pixel(settings,634,280)):
        raise RuntimeError("Control Center tab or settings control failed")
    guest.keyboard(["esc"])
    guest.send("tty")
    guest.wait("Terminal 84x24 pseudo-terminal")
    guest.pointer(714,445,True)
    guest.pointer(505,358)
    guest.pointer(505,358,False)
    guest.send("tty")
    if "84x24" in guest.wait("pseudo-terminal"):
        raise RuntimeError("Desktop resize did not update the PTY")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
        time.sleep(0.3)
    guest.wait("App resources restored")
    guest.send("fileinfo")
    guest.wait("Open files: 0/16")
    print("PASS: clipped damage, Alt+Tab, rotating textured cube, scalable icons, and Control Center tabs.")


def region(screen,x1,y1,x2,y2):
    return b"".join(screen[(y*1280+x1)*3:(y*1280+x2)*3] for y in range(y1,y2))


def check_files_wheel(guest, click, move, tag):
    """Verify wheel-down/wheel-up paging in the desktop file browser over /boot."""
    click(570, 780)
    guest.await_screen(
        f"{tag}-wheel-open",
        lambda view: pixel(view, 250, 79) == bytes((38, 84, 138)),
        "File browser did not open for wheel check",
    )
    empty_prev = bytes((24, 39, 58)) * (64 * 8)
    label_color = bytes((241, 245, 255))
    list_box = lambda view: region(view, 270, 132, 450, 440)
    page0 = None
    for row in (3, 2, 1, 0, 4, 5):
        click(350, 142 + row * 23)
        move(500, 300)
        time.sleep(0.2)
        view = guest.screenshot(f"{tag}-wheel-page0")
        if label_color in region(view, 786, 505, 818, 513) and region(view, 232, 505, 296, 513) == empty_prev:
            page0 = view
            break
        click(245, 112)
    if page0 is None:
        raise RuntimeError("File browser did not open page 0 of /boot")
    guest.wheel(down=True)
    guest.await_screen(
        f"{tag}-wheel-page1",
        lambda view: label_color in region(view, 232, 505, 296, 513) and list_box(view) != list_box(page0),
        "Mouse wheel down did not advance the file browser page",
    )
    guest.wheel(down=False)
    guest.await_screen(
        f"{tag}-wheel-restored",
        lambda view: region(view, 232, 505, 296, 513) == empty_prev and list_box(view) == list_box(page0),
        "Mouse wheel up did not return the file browser to page 0",
    )
    click(570, 780)
    guest.await_screen(
        f"{tag}-wheel-closed",
        lambda view: pixel(view, 460, 79) != bytes((38, 84, 138)),
        "File browser did not close after wheel check",
    )


def usb_pointer(guest, behind_hub=False):
    guest.character_delay = 0.030

    def move(dx, dy):
        while dx or dy:
            x, y = max(-100, min(100, dx)), max(-100, min(100, dy))
            guest.rpc("input-send-event", events=[{"type": "rel", "data": {"axis": axis, "value": value}}
                                                   for axis, value in (("x", x), ("y", y)) if value])
            dx, dy = dx-x, dy-y
            time.sleep(0.06)

    def button(down):
        guest.rpc("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(0.1)

    def status(command, label, state):
        for _ in range(14):
            guest.send(command)
            if state in guest.wait(label):
                return
            time.sleep(0.22)
        raise RuntimeError(f"{label} did not reach {state}")

    def reconnect(command, label, driver, port, device):
        status(command, label, f"active port={port}")
        guest.rpc("device_del", id=device)
        status(command, label, "waiting")
        guest.rpc("device_add", driver=driver, bus="xhci.0", port=port, id=f"{device}-replacement")
        status(command, label, f"active port={port}")

    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("desktop on")
    guest.wait("QEMU desktop active")
    key_port, mouse_port = ("1.2", "1.3") if behind_hub else ("2", "3")
    guest.rpc("input-send-event", events=[guest.key_event("shift", True)])
    time.sleep(0.2)
    reconnect("usbkbd", "USB keyboard console=", "usb-kbd", key_port, "desktop-keyboard")
    guest.rpc("input-send-event", events=[guest.key_event("shift", False)])
    for key in ("e", "c", "h", "o", "spc", "h", "i", "ret"):
        guest.rpc("send-key", keys=[{"type": "qcode", "data": key}], **{"hold-time": 65})
        time.sleep(0.12)
    guest.wait("hi", exact=True)
    guest.send("cat /boot/CMDLINE.TXT")
    guest.wait("ouros.startup=")
    print("PASS: USB keyboard reconnect and console input.")

    status("usbmouse", "USB mouse=", f"active port={mouse_port}")
    move(74, 46)
    button(True)
    move(-60, -50)
    button(False)
    guest.await_screen("usb-mouse-resized",
                       lambda view: pixel(view, 649, 382) == bytes.fromhex("6689b3"),
                       "The USB mouse did not resize the terminal")
    move(-14, 4)
    button(True)
    reconnect("usbmouse", "USB mouse=", "usb-mouse", mouse_port, "desktop-mouse")
    before = guest.screenshot("usb-mouse-before")
    move(90, -120)
    guest.await_screen("usb-mouse-moved", lambda view: pixel(view, 730, 280) == b"\xff" * 3 and
                       pixel(before, 730, 280) != b"\xff" * 3, "USB mouse did not redraw the desktop cursor")
    move(-160, 500)
    guest.await_screen("usb-mouse-at-dock", lambda view: pixel(view, 570, 780) == b"\xff" * 3,
                       "USB mouse did not reach the file browser button")
    button(True)
    button(False)
    guest.await_screen("usb-file-window", lambda view: pixel(view, 250, 79) == bytes((38, 84, 138)),
                       "Mouse click did not open the file browser")
    print("PASS: USB boot mouse reconnect, pointer redraw and desktop click.")
    guest.wheel(down=True)
    guest.wheel(down=False)
    status("usbmouse", "USB mouse=", "wheel_events=2")
    print("PASS: USB wheel reports delivered after reconnect.")
    guest.send("storagetest")
    guest.wait("PASS: read-only storage sectors=512")


def desktop_modes(guest):
    guest.send("desktop on")
    guest.wait("QEMU desktop active")
    width, height = guest.width, guest.height
    title_color = bytes.fromhex("26548a")

    def at(view, x, y):
        offset = (y * width + x) * 3
        return view[offset:offset + 3]

    guest.await_screen("desktop-before", lambda view: at(view, 51, 43) == title_color,
                       "The initial terminal title bar is missing")
    guest.pointer(70, 50, True)
    guest.pointer(250, 154)
    guest.pointer(250, 154, False)
    guest.await_screen("desktop-after", lambda view: at(view, 236, 148) == title_color,
                       "The absolute pointer missed the moved terminal")
    tab_pitch = min(131, max(48, (width - 405) // 4))
    fourth_tab = 12 + tab_pitch * 3 + 4
    guest.pointer(fourth_tab + 8, height - 20, True)
    guest.pointer(fourth_tab + 8, height - 20, False)
    guest.await_screen("desktop-taskbar",
                       lambda view: at(view, fourth_tab, height - 27) == bytes.fromhex("2d5a94"),
                       "The fourth taskbar button did not receive focus")
    def painted_pixels():
        guest.send("desktop stats")
        return int(re.search(r"\bpixels=(\d+)", guest.wait("Desktop frames="))[1])

    before = painted_pixels()
    guest.pointer(width - 22, height - 62)
    if not 0 < painted_pixels() - before < width * height // 2:
        raise RuntimeError("Cursor movement fell outside the expected damage budget")
    files = 12 + tab_pitch * 4
    guest.pointer(files + 35, height - 20, True)
    guest.pointer(files + 35, height - 20, False)
    guest.chord("ctrl", "shift", "v")

    def dialog_visible(view):
        # The modal's solid header spans both title and right margin. The
        # title region must also contain the light-colored glyphs.
        return (at(view, 260, 145) == title_color
                and at(view, 465, 145) == title_color
                and len({at(view, x, y) for x in range(265, 405) for y in range(147, 164)}) > 2)

    guest.await_screen("desktop-file-dialog", dialog_visible,
                       "The modal header or caption is clipped")
    print(f"PASS: {width}x{height} scanout, title drag and fourth taskbar hit target.")


DEV_SOURCE = b'int main(void) { puts("desktop-dev-ok"); return 0; }\n'
DEV_PATH = "/data/dev.c"
DEV_WORKSPACE = "/data/desktop.workspace"
LARGE_DOCUMENT = (b"editor recovery record\n"*3000)
LARGE_PATH="/data/large.txt"
LARGE_CHECKPOINT="/data/.edit-"+hashlib.sha256(LARGE_PATH.encode()).hexdigest()[:24]


def large_checkpoint(guest, fault):
    if fault:
        for command, expected in (
            ("storageinit","/boot: FAT32"),("datainit","/data: OurFS v7"),
            ("datawrite on","/data: OurFS v7 writable"),("irqinit","GICv2 initialization: ok"),
            ("timerstart","Periodic physical timer started"),
        ):
            guest.send(command)
            guest.wait(expected)
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    if not fault:
        guest.send(f"cat /boot/QTESTED.BIN > {LARGE_PATH} && echo :seeded")
        guest.wait(":seeded",exact=True)
    guest.send("bg 120 /boot/GUICOMP.ELF")
    guest.wait("guicomp: ready")
    guest.send(f"bg 120 /boot/EDIT.ELF --gui {LARGE_PATH}")
    guest.await_screen("large-editor",lambda view: pixel(view,894,418)==bytes.fromhex("28569a"),
                       "The large editor document did not open")
    guest.chord("ctrl","l")
    guest.keyboard(["esc"])
    if fault:
        guest.keyboard(["r","z"])
        guest.wait("edit: recovery checkpoint write failed")
        return
    guest.keyboard(["spc"])
    time.sleep(1.5)
    guest.chord("ctrl","q")
    guest.terminal_tab(0)
    durable=b" "+LARGE_DOCUMENT
    encoded=(b"UOEDIT1\0"+hashlib.sha256(LARGE_DOCUMENT).digest()+
             hashlib.sha256(durable).digest()+struct.pack("<Q",len(durable))+durable)
    guest.send(f"sha256 {LARGE_CHECKPOINT}")
    guest.wait(hashlib.sha256(encoded).hexdigest()+"  "+LARGE_CHECKPOINT)
    guest.send("stopall")
    guest.send("waitall")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
    guest.wait("App resources restored")


def desktop_daily(guest, recover):
    guest.character_delay=0.035
    for command, expected in (
        ("storageinit", "/boot: FAT32"), ("datainit", "/data: OurFS v7"),
        ("datawrite on", "/data: OurFS v7 writable"), ("irqinit", "GICv2 initialization: ok"),
        ("timerstart", "Periodic physical timer started"), ("appshell", "OurOS EL0 shell"),
    ):
        guest.send(command)
        guest.wait(expected)
    if not recover:
        guest.send("echo 'OurGUI 1' > /data/desktop.workspace")
        guest.wait("child exit=0", exact=True)
        guest.send("echo '10 10 118 74 0 /boot/MISSING.ELF' >> /data/desktop.workspace")
        guest.wait("child exit=0", exact=True)
    guest.send("exit")
    guest.wait("App resources restored")
    if not recover:
        guest.send("accountadd desktopcheck 1091 1091 0")
        time.sleep(0.3)
        guest.send("desktopcheck42")
        time.sleep(0.3)
        guest.send("desktopcheck42")
        guest.wait("Account added.")
        guest.send("desktop lock-account desktopcheck")
        guest.wait("Desktop unlock account enrolled")
        if guest.width==1280:
            guest.send("svc start -n desktopcheck -r 0 /boot/CORECHK.ELF service-crash")
            guest.wait("Service started.")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    if not recover:
        desktop_session_controls(guest)
    guest.send("bg 120 /boot/GUICOMP.ELF workspace /data/desktop.workspace")
    if not recover:
        guest.wait("guicomp: cannot start /boot/MISSING.ELF")
    guest.wait("guicomp: ready")
    x = min(guest.width - 284, 866) + 8
    y = min(guest.height - 192 - 26 - 36 - 28, 374) + 34
    focused = bytes.fromhex("28569a")
    notice = bytes.fromhex("694626")
    def at(view, dx, dy):
        return pixel(view,x+dx,y+dy,guest.width)

    if not recover:
        guest.await_screen("launcher-missing", lambda view: at(view,220,4) == notice,
                           "The missing application notice was not displayed")
        guest.chord("ctrl", "l")
        guest.keyboard(["esc"])
        guest.await_screen("launcher-dismissed", lambda view: at(view,220,4) != notice,
                           "Escape did not dismiss the notice")
        guest.keyboard(["ret"])
        guest.wait("ufm: window displayed")
        guest.await_screen("launcher-keyboard", lambda view: at(view,20,10) == focused,
                           "Keyboard launch did not focus Files")
        guest.chord("ctrl", "l")
        guest.keyboard(["down", "ret"])
        guest.await_screen("launcher-modal",lambda view: at(view,145,34)==focused,
                           "The keyboard did not open the editor file picker")
        guest.keyboard(["tab","tab","ret"])
        guest.await_screen("launcher-modal-dismissed",lambda view: at(view,20,10)==focused,
                           "Cancelling the file picker did not restore the previous window focus")
        guest.pointer(x+240, y+185, True)
        guest.pointer(x+240, y+185, False)
        guest.pointer(x+175, y+140, True)
        guest.pointer(x+175, y+140, False)
        guest.await_screen("launcher-pointer", lambda view: at(view,145,34) == focused,
                           "Pointer launch did not focus the terminal")
        guest.chord("ctrl", "w")
        guest.await_screen("launcher-cycle", lambda view: at(view,20,10) == focused,
                           "Keyboard window cycling did not return focus to Files")
        guest.chord("ctrl", "l")
        guest.keyboard(["down", "down", "ret"])
        guest.await_screen("launcher-saved", lambda view: at(view,220,4) == notice,
                           "The workspace save notice did not appear")
        guest.keyboard(["esc"])
    else:
        guest.wait("ufm: window displayed")
        guest.await_screen("launcher-restored",
                           lambda view: at(view,20,10) == focused and
                           at(view,145,34) == bytes.fromhex("243044"),
                           "The saved workspace did not restore windows and focus")
    tab_pitch=min(131,max(48,(guest.width-405)//4))
    for index in range(4):
        guest.pointer(35+tab_pitch*index,guest.height-20,True)
        guest.pointer(35+tab_pitch*index,guest.height-20,False)
        if not index:
            guest.send("stopall")
            guest.send("waitall")
        guest.send("exit")
    guest.wait("App resources restored")
    if not recover and guest.width==1280:
        guest.send("svc status desktopcheck")
        status=guest.wait("Service name=desktopcheck")
        if "launches=2 restarts=1" not in status:
            raise RuntimeError(f"Graphical service restart failed: {status}")
    guest.send("desktop stats")
    metrics=guest.wait("Desktop frames=")
    if not recover:
        samples,p95=map(int,re.search(r"canvas_samples=(\d+) canvas_p95_ms=(\d+)",metrics).groups())
        if samples<3 or p95>500:
            raise RuntimeError(f"Launcher repaint missed its latency budget: {metrics}")
        print(f"PASS: {guest.width}x{guest.height} launcher controls and workspace save. {metrics}")


def desktop_session_controls(guest):
    width,height=guest.width,guest.height

    def locked(view):
        return pixel(view,10,height-16,width)==bytes.fromhex("111b29")

    guest.chord("ctrl","shift","l")
    guest.await_screen("session-locked",locked,"The lock shortcut did not hide the desktop")
    guest.keyboard(["x","ret"])
    guest.chord("alt","tab")
    guest.await_screen("session-denied",locked,"Invalid credentials or VT switching bypassed the lock")
    time.sleep(1)
    guest.send("desktopcheck42")
    guest.await_screen("session-unlocked",lambda view: not locked(view),"The enrolled account could not unlock")

    before=guest.screenshot("text-normal")
    guest.chord("ctrl","shift","z")
    def heading_pixels(view):
        return sum(pixel(view,x,y,width)==bytes.fromhex("f1f5ff")
                   for x in range(58,200) for y in range(48,62))

    guest.await_screen("text-enlarged",lambda view: heading_pixels(view)>heading_pixels(before),
                       "The scale shortcut did not enlarge the heading")
    guest.chord("ctrl","shift","z")

    files_x=min(width-632,220)
    files_y=min(height-502,75)
    def file_keys(*keys):
        for key in keys:
            guest.keyboard([key])
            time.sleep(0.15)

    def result_ready(view):
        return (pixel(view,files_x+8,files_y+38,width)!=bytes.fromhex("28569a") and
                pixel(view,files_x+9,files_y+58,width)==bytes.fromhex("3266a2"))

    guest.chord("ctrl","shift","f")
    file_keys("slash","d","a","t","ret")
    guest.await_screen("files-data-result",result_ready,"The Files search did not find /data")
    file_keys("ret","slash","k","ret")
    guest.await_screen("files-workspace-result",result_ready,"The OurFS search did not find the workspace")
    file_keys("ret")
    def preview(view):
        return any(pixel(view,files_x+x,files_y+y,width)==bytes.fromhex("f1f5ff")
                   for x in range(12,44) for y in range(62,70))
    guest.await_screen("files-selected-preview",preview,"The search result did not open the workspace preview")
    file_keys("slash","n","o","m","a","t","c","h")
    guest.await_screen("files-query",lambda view: pixel(view,files_x+8,files_y+38,width)==bytes.fromhex("28569a"),
                       "The Files shortcut did not open a focused search field")
    guest.keyboard(["esc"])
    guest.await_screen("files-search-cancelled",preview,"Escape did not restore the selected file preview")
    guest.chord("ctrl","shift","f")

    guest.chord("ctrl","shift","t")
    guest.keyboard(["tab"])
    if width==1280:
        guest.keyboard(["r"])
    guest.keyboard(["tab","tab"])
    offset=min(0,width-932)
    guest.await_screen("session-settings",lambda view: pixel(view,700+offset,178,width)==bytes.fromhex("3266a2"),
                       "Keyboard navigation did not focus System Settings")
    guest.pointer(580+offset,387)
    guest.rpc("input-send-event",events=[{"type":"btn","data":{"button":"left","down":True}}])
    guest.await_screen("session-pointer-lock",locked,"The System Settings lock button did not lock")
    guest.rpc("input-send-event",events=[{"type":"btn","data":{"button":"left","down":False}}])
    guest.send("desktopcheck42")
    guest.await_screen("session-pointer-unlock",lambda view: not locked(view),"The pointer-locked desktop stayed locked")
    guest.keyboard(["esc"])
    print(f"PASS: {width}x{height} desktop lock, unlock, Files search cancellation and text scaling.")


def desktop_file_transactions(guest, fault):
    for command, expected in (
        ("storageinit", "/boot: FAT32"), ("datainit", "/data: OurFS v7"),
        ("datawrite on", "/data: OurFS v7 writable"), ("irqinit", "GICv2 initialization: ok"),
        ("timerstart", "Periodic physical timer started"), ("desktop", "OurOS EL0 shell"),
    ):
        guest.send(command)
        guest.wait(expected)
    if not fault:
        guest.send("mkdir /data/ops")
        guest.send("echo source > /data/ops/a && echo :source")
        guest.wait(":source",exact=True)
        guest.send("echo original > /data/ops/b && echo :destination")
        guest.wait(":destination",exact=True)
    guest.send("bg 120 /boot/GUICOMP.ELF")
    guest.wait("guicomp: ready")
    guest.send("bg 120 /boot/UFM.ELF --gui /data/ops")
    guest.wait("ufm: window displayed")
    guest.pointer(900,451,True)
    guest.pointer(900,451,False)

    def copy_to_existing(choice):
        guest.chord("shift","c")
        guest.keyboard(["backspace","b","ret",choice])

    if not fault:
        copy_to_existing("esc")
        guest.terminal_tab(0)
        guest.send("sha256 /data/ops/b")
        guest.wait(hashlib.sha256(b"original\n").hexdigest()+"  /data/ops/b")
        guest.pointer(900,451,True)
        guest.pointer(900,451,False)
    copy_to_existing("r")
    guest.wait("ufm: copy failed" if fault else "ufm: copy complete")
    if fault:
        return
    guest.terminal_tab(0)
    guest.send("sha256 /data/ops/a")
    guest.wait(hashlib.sha256(b"source\n").hexdigest()+"  /data/ops/a")
    guest.send("sha256 /data/ops/b")
    guest.wait(hashlib.sha256(b"source\n").hexdigest()+"  /data/ops/b")
    if not fault:
        guest.pointer(900,451,True)
        guest.pointer(900,451,False)
        guest.keyboard(["r","backspace","c","ret"])
        guest.terminal_tab(0)
        guest.send("sha256 /data/ops/c")
        guest.wait(hashlib.sha256(b"source\n").hexdigest()+"  /data/ops/c")
        guest.send("mv /data/ops/c /data/ops/a && echo :reset")
        guest.wait(":reset",exact=True)
        guest.send("rm /data/ops/b && echo original > /data/ops/b && echo :destination")
        guest.wait(":destination",exact=True)
    guest.send("stopall")
    guest.send("waitall")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
    guest.wait("App resources restored")
    print("PASS: file manager kept, replaced, and renamed files with the expected hashes.")


def desktop_development(guest, recover):
    guest.character_delay = 0.035
    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("datainit")
    guest.wait("/data: OurFS v7")
    guest.send("datawrite on")
    guest.wait("/data: OurFS v7 writable")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("appshell")
    guest.wait("OurOS EL0 shell")
    if not recover:
        guest.send(f"echo '{DEV_SOURCE.decode().rstrip()}' > {DEV_PATH}")
        guest.wait("child exit=0", exact=True)
        guest.send(f"echo 'OurGUI 1' > {DEV_WORKSPACE}")
        guest.wait("child exit=0", exact=True)
        guest.send(f"echo '20 15 120 74 0 /boot/EDIT.ELF --gui {DEV_PATH}' >> {DEV_WORKSPACE}")
        guest.wait("child exit=0", exact=True)
    original = hashlib.sha256(DEV_SOURCE).hexdigest()
    guest.send(f"sha256 {DEV_PATH}")
    guest.wait(original + "  " + DEV_PATH)
    if recover:
        moved="/data/moved.c"
        recovered="/data/recovered.c"
        independent=b"independent edit"
        edited=hashlib.sha256(b" "+DEV_SOURCE).hexdigest()
        guest.send(f"mv {DEV_PATH} {moved} && echo :moved")
        guest.wait(":moved",exact=True)
        guest.send("exit")
        guest.wait("App resources restored")
        guest.send(f"write {moved} {independent.decode()}")
        guest.send("appshell")
        guest.wait("OurOS EL0 shell")
        guest.send(f"edit --recover {DEV_PATH} {recovered}")
        guest.wait("edit: recovered a separate copy")
        guest.wait("child exit=0",exact=True)
        guest.send(f"edit --recover {DEV_PATH} {moved}")
        guest.wait("edit: recovery copy failed")
        guest.wait("child exit=1",exact=True)
        guest.send(f"sha256 {moved}")
        guest.wait(hashlib.sha256(independent).hexdigest()+"  "+moved)
        guest.send(f"sha256 {recovered}")
        guest.wait(edited+"  "+recovered)
        guest.send(f"echo '{DEV_SOURCE.decode().rstrip()}' > {DEV_PATH}")
        guest.wait("child exit=0",exact=True)
    guest.send("exit")
    guest.wait("App resources restored")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send(f"bg 120 /boot/GUICOMP.ELF workspace {DEV_WORKSPACE}")
    guest.wait("guicomp: ready")
    x, y = (1017, 429) if recover else (896, 424)
    guest.await_screen("workspace", lambda view: pixel(view, x, y) == bytes.fromhex("28569a"),
                       "The workspace did not reopen the editor at the saved location")
    if not recover:
        guest.pointer(915, 426, True)
        guest.pointer(941, 430)
        guest.pointer(941, 430, False)
        guest.await_screen("workspace-moved",
                           lambda view: pixel(view, 1017, 429) == bytes.fromhex("28569a"),
                           "The workspace editor was not moved")
        guest.chord("ctrl", "o")
        guest.screenshot("workspace-open-dialog")
        guest.pointer(1027, 494, True)
        guest.pointer(1027, 494, False)
        guest.keyboard(["spc"])
        time.sleep(2)
        guest.screenshot("workspace-before-cut")
        return
    # The recovered edit must be applied explicitly. A missed checkpoint will
    # insert an r in the source instead, which fails the exact saved-file hash.
    guest.pointer(945, 457, True)
    guest.pointer(945, 457, False)
    guest.keyboard(["r"])
    guest.chord("ctrl", "s")
    guest.screenshot("workspace-recovered")
    guest.chord("ctrl", "q")
    guest.terminal_tab(0)
    edited = hashlib.sha256(b" " + DEV_SOURCE).hexdigest()
    guest.send(f"sha256 {DEV_PATH}")
    guest.wait(edited + "  " + DEV_PATH)
    guest.send(f"ucc {DEV_PATH} -o /data/DEV.ELF && echo :compiled")
    guest.wait(":compiled", exact=True)
    guest.send("run /data/DEV.ELF && echo :ran")
    guest.wait("desktop-dev-ok", exact=True)
    guest.wait(":ran", exact=True)
    guest.send("sha256 /data/DEV.ELF")
    binary_line = guest.wait("  /data/DEV.ELF")
    if not re.fullmatch(r"[0-9a-f]{64}  /data/DEV\.ELF", binary_line):
        raise RuntimeError(f"Missing compiled ELF checksum in {binary_line!r}")
    guest.screenshot("workspace-compiled")
    guest.send("stopall")
    guest.send("waitall")
    for index in range(4):
        guest.terminal_tab(index)
        guest.send("exit")
    guest.wait("App resources restored")
    guest.send("datacheck")
    guest.wait("PASS: OurFS v7 inode reachability")
    return binary_line


def run(image, focus, mode=(1280, 800), *, recover=False, block_debug=None):
    usb_input=focus in ("usb-pointer","usb-hub")
    OUT.mkdir(parents=True, exist_ok=True)
    disk = None
    development_digest = None
    if focus in ("all", "nvme", "nvme-4k"):
        disk = OUT / "nvme-scratch.img"
        contents = bytearray(8 * 1024 * 1024)
        label = b"OUROS NVME SCRATCH"
        contents[:len(label)] = label
        contents[-512:] = bytes(range(256)) * 2
        contents[-1024:-512] = bytes(reversed(range(256))) * 2
        disk.write_bytes(contents)
        original = hashlib.sha256(contents).digest()
    audio = OUT / "mix.wav"
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        port = reserved.getsockname()[1]
    nvme = "nvme,drive=nvme-test,serial=OUROS"
    if focus == "nvme-4k":
        nvme += ",logical_block_size=4096,physical_block_size=4096"
    arguments = [str(QEMU), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "max" if focus == "hardening" else "cortex-a76",
                 "-smp", "1", "-m", "128", "-display", "none", "-serial", "stdio", "-monitor", "none",
                 "-net", "none", "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on", "-kernel", str(KERNEL),
                 "-append", f"ouros.startup=monitor ouros.ramfb={mode[0]}x{mode[1]}", "-global", "virtio-mmio.force-legacy=false",
                 "-device", "ramfb",
                 "-audiodev", f"wav,id=hda,path={audio},out.frequency=48000", "-device", "intel-hda",
                 "-device", "hda-output,audiodev=hda"]
    if disk:
        arguments.extend(["-drive", f"file={disk},if=none,format=raw,id=nvme-test", "-device", nvme])
    if usb_input:
        behind_hub=focus=="usb-hub"
        disk_port,key_port,mouse_port=("1.1","1.2","1.3") if behind_hub else ("1","2","3")
        arguments.extend(["-device", "virtio-rng-device",
                          "-device", "qemu-xhci,id=xhci,p2=3,p3=0"])
        if behind_hub:
            arguments.extend(["-device","usb-hub,bus=xhci.0,port=1,id=desktop-hub,ports=4,port-power=on"])
        arguments.extend(["-device", f"usb-kbd,bus=xhci.0,port={key_port},id=desktop-keyboard",
                          "-device", f"usb-mouse,bus=xhci.0,port={mouse_port},id=desktop-mouse",
                          "-drive", f"file={image},if=none,format=raw,readonly=on,id=boot",
                          "-device", f"usb-storage,bus=xhci.0,port={disk_port},drive=boot"])
    else:
        arguments.extend(["-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"])
    if focus == "ourgui":
        arguments.extend(["-device", "virtio-multitouch-device"])
    if focus=="desktop-daily":
        arguments.extend(["-device","virtio-rng-device"])
    if focus in ("desktop-development", "desktop-daily", "desktop-files"):
        backing=f"blkdebug:{block_debug.relative_to(ROOT).as_posix()}:{image}" if block_debug else image
        arguments.extend(["-device", "qemu-xhci,id=xhci,p3=0",
                          "-drive", f"file={backing},if=none,format=raw,id=boot",
                          "-device", "usb-storage,bus=xhci.0,drive=boot"])
    elif image and not usb_input:
        arguments.extend(["-drive", f"file={image},if=none,format=raw,readonly=on,id=boot",
                          "-device", "virtio-blk-device,drive=boot"])
    evidence = Evidence(arguments, focus)
    with (OUT / "qemu.stderr.log").open("wb") as errors, evidence.start(
        arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors
    ) as process:
        guest = None
        failure = None
        try:
            for attempt in range(100):
                try:
                    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                    break
                except ConnectionRefusedError:
                    if process.poll() is not None or attempt == 99:
                        evidence.missing(process.poll() is not None)
                        raise RuntimeError("QEMU failed to start. See qemu.stderr.log")
                    time.sleep(0.1)
            with sock:
                guest = Guest(process, sock, mode, evidence)
                guest.wait("QEMU ramfb console ready")
                if not usb_input:
                    guest.wait("QEMU virtio input ready")
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                screen = guest.screenshot("console")
                if len(set(zip(screen[::3], screen[1::3], screen[2::3]))) < 2:
                    raise RuntimeError("ramfb console has no rendered glyphs")
                if usb_input:
                    usb_pointer(guest,behind_hub)
                if focus == "hardening":
                    hardening(guest)
                if focus == "ourgui":
                    ourgui(guest)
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
                if focus in ("all", "nvme", "nvme-4k"):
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
                if focus == "desktop":
                    desktop_v2(guest)
                if focus == "desktop-modes":
                    desktop_modes(guest)
                if focus == "desktop-development":
                    development_digest = desktop_development(guest, recover)
                    if not recover:
                        process.kill()
                        process.wait(timeout=10)
                        return
                if focus == "desktop-daily":
                    desktop_daily(guest, recover)
                if focus == "desktop-files":
                    if not recover:
                        desktop_file_transactions(guest, block_debug is not None)
                    if recover or block_debug is None:
                        large_checkpoint(guest, block_debug is not None)
                    if block_debug is not None:
                        process.kill()
                        process.wait(timeout=10)
                        return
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
        except BaseException as error:
            failure = error
            raise
        finally:
            killed = process.poll() is None
            if killed:
                process.kill()
                process.wait()
            evidence.finish(process, failure, killed)
            if guest:
                guest.close()
    if disk and hashlib.sha256(disk.read_bytes()).digest() != original:
        raise RuntimeError("NVMe scratch contents did not return to baseline")
    if focus in ("all", "audio"):
        check_audio(audio)
        print("PASS: QEMU HDA DMA produced a non-silent stereo WAV capture.")
    if focus == "media":
        check_audio_stream(audio)
    return development_digest


def audio_edf(image, seconds=0):
    helpers = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        audio = Path(directory) / "capture.wav"
        hardware = ["-device", "qemu-xhci,id=xhci,p3=0",
                    "-drive", f"file={image},if=none,format=raw,id=boot,readonly=on",
                    "-device", "usb-storage,bus=xhci.0,drive=boot",
                    "-audiodev", f"wav,id=hda,path={audio},out.frequency=48000",
                    "-device", "intel-hda", "-device", "hda-output,audiodev=hda"]
        with helpers["session"](KERNEL, hardware, ram=256) as guest:
            guest.check("storageinit", "/boot: FAT32")
            helpers["timer"](guest)
            guest.check("audio on", "HDA stream ready")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready.")
            guest.check("appsmpshell", "OurOS EL0 shell")
            server_seconds=seconds+8 if seconds else 7
            guest.check(f"bg {server_seconds+8} audiod serve-rt {server_seconds}", "audiod: ready EDF")
            first=seconds*1000 if seconds else 380
            second=seconds*1000 if seconds else 340
            guest.send(f"bg {seconds+9} audiod tone 523 24000 {first} 45; bg {seconds+9} audiod tone 733 32000 {second} 35")
            streams=[guest.wait("audiod: stream ",seconds+12),guest.wait("audiod: stream ",12)]
            summary=guest.wait("audiod: clients=2 peak=2",12)
            print(summary)
            blocks,late,pressure=map(int,re.search(r"blocks=(\d+) late=(\d+) backpressure=(\d+)",summary).groups())
            print(f"EDF blocks={blocks}, late={late}, backpressure={pressure}")
            guest.check("exit", "App resources restored")
            guest.check("smpirq off", "Secondary SGI routes released.")
            guest.check("smpstop", "Secondary CPU stacks released.")
            print(guest.check("audio info", "underruns="))
            guest.check("audio off", "HDA stream stopped")
            guest.send("poweroff")
            if guest.process.wait(timeout=15):
                raise RuntimeError("EDF test VM did not shut down cleanly")
        if any("audiod: stream drained" not in stream for stream in streams):
            raise RuntimeError("EDF audio clients did not drain: " + "; ".join(streams))
        if seconds and blocks<seconds*48000//128*95//100:
            raise RuntimeError(f"EDF mixer submitted too few blocks: {blocks}")
        nonzero=sum(left!=0 for left,_ in struct.iter_unpack("<hh",audio_pcm(audio)))
        minimum=seconds*24000 if seconds else 1000
        if nonzero<=minimum:
            raise RuntimeError("EDF audio did not produce a non-silent HDA capture")
    print("PASS: EDF admitted two resampled streams, drained them, and produced non-silent HDA PCM.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", type=lambda value: Path(value).resolve(strict=True))
    parser.add_argument("--only", choices=("all", "display", "audio", "audio-edf", "nvme", "nvme-4k", "forth", "media", "desktop", "desktop-modes", "desktop-development", "desktop-daily", "desktop-files", "ourgui", "hardening", "usb-pointer", "usb-hub"), default="all")
    parser.add_argument("--output", type=Path, default=OUT)
    parser.add_argument("--update-ourgui-goldens", action="store_true", help="Refresh the OurGUI golden screen crops")
    parser.add_argument("--edf-seconds", type=int, default=0, help="Run two concurrent EDF audio streams for 3–240 seconds.")
    options = parser.parse_args()
    if options.update_ourgui_goldens and options.only != "ourgui":
        parser.error("--update-ourgui-goldens requires --only ourgui")
    UPDATE_OURGUI_GOLDENS = options.update_ourgui_goldens
    if options.only in ("all", "audio-edf", "forth", "media", "desktop", "desktop-development", "desktop-daily", "desktop-files", "ourgui", "hardening", "usb-pointer", "usb-hub") and not options.image:
        parser.error("--image is required for the selected checks")
    if options.edf_seconds and (options.only!="audio-edf" or not 3<=options.edf_seconds<=240):
        parser.error("--edf-seconds requires --only audio-edf and a duration from 3 to 240 seconds")
    OUT = options.output / options.only
    if options.only == "audio-edf":
        audio_edf(options.image,options.edf_seconds)
    elif options.only == "desktop-modes":
        for mode in ((800, 600), (1280, 800), (1920, 1080)):
            OUT = options.output / options.only / f"{mode[0]}x{mode[1]}"
            run(options.image, options.only, mode)
    elif options.only == "desktop-daily":
        output=OUT
        output.mkdir(parents=True,exist_ok=True)
        format_v7=runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
        for width,height in ((800,600),(1280,800),(1920,1080)):
            mode=output/f"{width}x{height}"
            mode.mkdir(exist_ok=True)
            with tempfile.TemporaryDirectory(dir=mode) as scratch:
                disk=Path(scratch)/"desktop.img"
                format_v7(options.image,disk,32,data_mib=8,large_index=True)
                for phase in ("save","restore"):
                    OUT=mode/phase
                    run(disk,options.only,(width,height),recover=phase=="restore")
        print("PASS: keyboard and pointer launches, missing-app notice, and saved focus at three resolutions.")
    elif options.only == "desktop-development":
        output = OUT
        output.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=output) as scratch:
            disk = Path(scratch) / "desktop.img"
            format_v7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
            format_v7(options.image, disk, 32, data_mib=64, path_cow=True)
            for phase in ("edit", "recover"):
                OUT = output / phase
                binary_line = run(disk, options.only, recover=phase == "recover")
            release_guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
            with release_guest(QEMU, KERNEL, disk, 0, output / "reopen.log") as guest:
                guest.boot(data_expected="/data: OurFS v7")
                guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
                guest.expect("appshell", "OurOS EL0 shell")
                source_digest = hashlib.sha256(b" " + DEV_SOURCE).hexdigest()
                guest.expect(f"sha256 {DEV_PATH}", re.escape(source_digest + "  " + DEV_PATH))
                guest.expect("sha256 /data/DEV.ELF", re.escape(binary_line))
                guest.expect("exit", "App resources restored")
                guest.poweroff()
            print("PASS: desktop workspace, power-cut recovery, PTY compile, ELF execution and both SHA-256 hashes after reboot.")
    elif options.only == "desktop-files":
        output=OUT
        output.mkdir(parents=True,exist_ok=True)
        format_v7=runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
        with tempfile.TemporaryDirectory(dir=output) as scratch:
            disk=Path(scratch)/"desktop.img"
            config=Path(scratch)/"write-error.conf"
            config.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\n',encoding="ascii")
            format_v7(options.image,disk,32,data_mib=8,large_index=True)
            OUT=output/"normally"
            run(disk,options.only)
            OUT=output/"write-error"
            run(disk,options.only,block_debug=config.resolve())
            OUT=output/"checkpoint-error"
            run(disk,options.only,recover=True,block_debug=config.resolve())
            release_guest=runpy.run_path(str(ROOT/"scripts/test-release-qemu.py"))["ReleaseGuest"]
            with release_guest(QEMU,KERNEL,disk,0,output/"after-cut.log") as guest:
                guest.boot(data_expected="/data: OurFS v7")
                guest.expect("datacheck","PASS: OurFS v7 inode reachability")
                guest.expect("appshell","OurOS EL0 shell")
                guest.expect("sha256 /data/ops/a",hashlib.sha256(b"source\n").hexdigest())
                guest.expect("sha256 /data/ops/b",hashlib.sha256(b"original\n").hexdigest())
                durable=b" "+LARGE_DOCUMENT
                encoded=(b"UOEDIT1\0"+hashlib.sha256(LARGE_DOCUMENT).digest()+
                         hashlib.sha256(durable).digest()+struct.pack("<Q",len(durable))+durable)
                guest.expect(f"sha256 {LARGE_PATH}",hashlib.sha256(LARGE_DOCUMENT).hexdigest())
                guest.expect(f"sha256 {LARGE_CHECKPOINT}",hashlib.sha256(encoded).hexdigest())
                guest.expect("exit","App resources restored")
                guest.poweroff()
            print("PASS: source, destination and prior large editor checkpoint survived failed writes and hard stops.")
    else:
        run(options.image, options.only)
