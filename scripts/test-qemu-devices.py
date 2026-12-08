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
        self.character_delay = 0.012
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
        if (kind, dimensions, maximum) != (b"P6", b"1280 800", b"255") or len(pixels) != 1280 * 800 * 3:
            raise RuntimeError("Unexpected ramfb screenshot geometry")
        return pixels

    def await_screen(self, name, good, error):
        until=time.monotonic()+4
        while time.monotonic()<until:
            view=self.screenshot(name)
            if good(view):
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

    def wheel(self, down=True):
        button = "wheel-down" if down else "wheel-up"
        self.rpc("input-send-event", events=[
            {"type": "btn", "data": {"button": button, "down": True}},
            {"type": "btn", "data": {"button": button, "down": False}},
        ])
        time.sleep(0.25)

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
    guest.keyboard(["left"])
    guest.await_screen("ourgui-parent-directory",
                       lambda screen: region(screen,887,429,984,444)!=region(files,887,429,984,444),
                       "The file browser did not traverse to the parent directory")
    guest.terminal_tab(0)
    guest.send("bg 20 /boot/UTERM.ELF")
    guest.await_screen("ourgui-terminal-window",
                       lambda screen: pixel(screen, 920, 444) == bytes((40, 86, 154)),
                       "Second EL0 window did not appear")
    guest.pointer(899, 421, True)
    guest.pointer(954, 427)
    guest.pointer(954, 427, False)
    moved=guest.await_screen("ourgui-window-moved",
                       lambda screen: pixel(screen, 940, 425) == bytes((40, 86, 154)),
                       "The window did not move on a routed pointer drag")
    guest.pointer(1053, 495, True)
    guest.pointer(1097, 520)
    guest.pointer(1097, 520, False)
    guest.await_screen("ourgui-window-resized",
                       lambda screen: region(screen,1070,447,1082,480)!=region(moved,1070,447,1082,480),
                       "The window did not expand when its resize corner was dragged")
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
    guest.send("clipd set /tmp/paste.txt && echo clip-path-set")
    guest.wait("clip-path-set",exact=True)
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

    def serial_keys(data):
        for byte in data:
            guest.process.stdin.write(bytes([byte]))
            guest.process.stdin.flush()
            time.sleep(0.08)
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

    def active(command, label, port):
        for _ in range(8):
            guest.send(command)
            if f"active port={port}" in guest.wait(label):
                return
            time.sleep(0.25)
        raise RuntimeError(f"{label} did not attach to USB port {port}")

    guest.send("storageinit")
    guest.wait("/boot: FAT32")
    guest.send("irqinit")
    guest.wait("GICv2 initialization: ok")
    guest.send("timerstart")
    guest.wait("Periodic physical timer started")
    guest.send("desktop on")
    guest.wait("QEMU desktop active")
    key_port,mouse_port=("1.2","1.3") if behind_hub else ("2","3")
    active("usbkbd", "USB keyboard console=", key_port)
    active("usbmouse", "USB mouse=", mouse_port)
    for key in ("e", "c", "h", "o", "spc", "h", "i", "ret"):
        guest.rpc("send-key", keys=[{"type": "qcode", "data": key}], **{"hold-time": 65})
        time.sleep(0.12)
    guest.wait("hi", exact=True)
    before = guest.screenshot("usb-mouse-before")
    move(90,-120)
    guest.await_screen("usb-mouse-moved", lambda view: pixel(view,730,280)==b"\xff\xff\xff" and
                       pixel(before,730,280)!=b"\xff\xff\xff", "USB mouse did not move the desktop cursor")
    button(True)
    guest.rpc("device_del", id="desktop-mouse")
    guest.send("usbmouse")
    guest.wait("USB mouse=")
    time.sleep(0.7)
    guest.rpc("device_add", driver="usb-mouse", bus="xhci.0", port=mouse_port, id="replacement-mouse")
    active("usbmouse", "USB mouse=", mouse_port)
    guest.send("storagetest")
    guest.wait("PASS: read-only storage sectors=512")

    guest.send("desktop off")
    guest.send("desktop")
    guest.wait("OurOS EL0 shell")
    guest.send("echo usb-desktop-shell")
    guest.wait("usb-desktop-shell", exact=True)
    guest.send("bg 120 umux serve")
    token = guest.wait("umux: attach with umux attach ").split()[-1]
    guest.send(f"umux attach {token}")
    guest.wait("umux  Ctrl+B")
    serial_keys(b"\x02%")
    guest.wait("pane 2")
    move(-140,-310)
    button(True)
    button(False)
    guest.wait("* pane 2")
    serial_keys(b"\x02q")
    guest.wait("umux: stop requested")
    pos = [500, 90]
    def move_usb(x, y):
        move(x - pos[0], y - pos[1])
        pos[0], pos[1] = x, y
    def click_usb(x, y):
        move_usb(x, y)
        button(True)
        button(False)
    check_files_wheel(
        guest,
        click_usb,
        move_usb,
        "usb-hub" if behind_hub else "usb-pointer",
    )
    for vt in range(4):
        guest.send("exit")
        if vt<3:
            guest.wait(f"[OurOS VT {vt+2}]")
    guest.wait("App resources restored")
    print("PASS: simultaneous USB storage, boot keyboard and mouse, pointer reconnect, wheel scrolling, and mouse-driven umux pane focus.")


def run(image, focus):
    usb_input=focus in ("usb-pointer","usb-hub")
    OUT.mkdir(parents=True, exist_ok=True)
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
                 "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
                 "-device", "ramfb",
                 "-drive", f"file={disk},if=none,format=raw,id=nvme-test", "-device", nvme,
                 "-audiodev", f"wav,id=hda,path={audio},out.frequency=48000", "-device", "intel-hda",
                 "-device", "hda-output,audiodev=hda"]
    if usb_input:
        behind_hub=focus=="usb-hub"
        disk_port,key_port,mouse_port=("1.1","1.2","1.3") if behind_hub else ("1","2","3")
        arguments.extend(["-device", "virtio-rng-device",
                          "-device", "qemu-xhci,id=xhci,p2=3,p3=0"])
        if behind_hub:
            arguments.extend(["-device","usb-hub,bus=xhci.0,port=1,id=desktop-hub,ports=4,port-power=on"])
        arguments.extend(["-device", f"usb-kbd,bus=xhci.0,port={key_port}",
                          "-device", f"usb-mouse,bus=xhci.0,port={mouse_port},id=desktop-mouse",
                          "-drive", f"file={image},if=none,format=raw,readonly=on,id=boot",
                          "-device", f"usb-storage,bus=xhci.0,port={disk_port},drive=boot"])
    else:
        arguments.extend(["-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"])
    if image and not usb_input:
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
    parser.add_argument("--only", choices=("all", "display", "audio", "audio-edf", "nvme", "nvme-4k", "forth", "media", "desktop", "ourgui", "hardening", "usb-pointer", "usb-hub"), default="all")
    parser.add_argument("--edf-seconds", type=int, default=0, help="Run two concurrent EDF audio streams for 3–240 seconds.")
    options = parser.parse_args()
    if options.only in ("all", "audio-edf", "forth", "media", "desktop", "ourgui", "hardening", "usb-pointer", "usb-hub") and not options.image:
        parser.error("--image is required for the selected checks")
    if options.edf_seconds and (options.only!="audio-edf" or not 3<=options.edf_seconds<=240):
        parser.error("--edf-seconds requires --only audio-edf and a duration from 3 to 240 seconds")
    OUT /= options.only
    if options.only == "audio-edf":
        audio_edf(options.image,options.edf_seconds)
    else:
        run(options.image, options.only)
