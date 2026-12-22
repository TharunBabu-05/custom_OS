"""Replay the UART evidence for the P2 physical platform checks."""
import argparse
import hashlib
from ipaddress import IPv4Address
from pathlib import Path
import re
import runpy
import struct
import subprocess


helpers = runpy.run_path(str(Path(__file__).with_name("verify-wired-dhcp.py")))
read, uart_lines, scan, step = (helpers[name] for name in ("read", "uart_lines", "scan", "check_command"))
ECHO = r"^PASS: TCP echoed 16384 bytes\. SHA-256 ([0-9a-f]{64})$"
BUILD = r"^Build commit=([0-9a-f]{7,40}(?:-dirty)?)$"
CLAIMS = r"^Resource claims: (\d+/\d+)$"


def stamped(uart, board):
    body = "\n".join(uart_lines(uart))
    if len(re.findall(r"^OurOS: AArch64 kernel booted$", body, re.M)) != 1:
        raise ValueError("Expected one cold boot per UART transcript")
    if not re.search(rf"^Board={board} entered EL[12] running EL1$", body, re.M):
        raise ValueError(f"Missing boot identity for {board}")
    revisions = re.findall(BUILD, body, re.M)
    if len(revisions) != 1:
        raise ValueError("Missing a single build stamp")
    if re.search(r"^(?:FAIL:|FATAL|CPU halted\.|Kernel panic|Serial receive error|Unknown command\.)", body, re.M):
        raise ValueError("Capture contains a kernel or command failure")
    return revisions[0], body


def storage(first, second, medium, *, require_cleanup=False):
    build, before = stamped(first, "rpi5-header")
    reboot_build, after = stamped(second, "rpi5-header")
    if build != reboot_build or any("Firmware boot source: USB mass storage." not in s for s in (before, after)):
        raise ValueError("Use the same USB-booted Pi build for the cut and recovery")
    digest = hashlib.sha256(bytes((i * 29 + 7) & 255 for i in range(4096))).hexdigest()
    begin = scan(before)
    end = scan(after)
    step(begin, -1, len(begin), f"{medium}cut", rf"^CUT READY: {medium} sha256={digest}$",
         r"^Committed journal flushed\. Disconnect power now\.$")
    step(end, -1, len(end), f"{medium}cut recover", rf"^PASS: storage cut replayed {medium} sha256={digest}$")
    if require_cleanup:
        baseline = step(end, -1, len(end), "resinfo", CLAIMS)
        at = baseline
        if medium == "nvme":
            at = step(end, at, len(end), "pcienvme attach", r"^PASS: Pi 5 external NVMe attached read-only sectors=[1-9]\d*\b")
        at = step(end, at, len(end), f"{medium}cut recover", rf"^PASS: storage cut replayed {medium} sha256={digest}$")
        if medium == "nvme":
            at = step(end, at, len(end), "pcienvme detach", r"^Pi 5 external NVMe detached and claims restored\.$")
        final = step(end, at, len(end), "resinfo", CLAIMS)
        if re.search(CLAIMS, end[baseline][1], re.M)[1] != re.search(CLAIMS, end[final][1], re.M)[1]:
            raise ValueError("storage recovery changed the resource claim count")


def offline_fsck(image, compiler):
    # The spare fixture uses partition 1. The normal Pi USB image has a
    # different layout and must not be accepted as storage-cut evidence.
    if not image.is_file():
        raise ValueError("supply a regular disk image of the recovered spare medium")
    with image.open("rb") as disk:
        mbr = disk.read(512)
    if (len(mbr) != 512 or not mbr.startswith(b"OUROS-PI5-CUT-V1\0")
            or mbr[450] != 0xda or struct.unpack_from("<II", mbr, 454) != (2048, 2048)
            or mbr[462:512] != bytes(48) + b"\x55\xaa"):
        raise ValueError("image is missing the spare-media fixture partition")
    script = Path(__file__).with_name("fsck-v7.ps1").resolve()
    result = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script),
                             "-Image", str(image.resolve()), "-VolumeLba", "2048",
                             "-JournalLba", "2056", "-JournalSectors", "57", "-HomeFirstLba", "2128",
                             "-HomeSectors", "1968", "-HostCompiler", str(compiler.resolve())],
                            check=True, capture_output=True, text=True)
    if "Journal empty." not in result.stdout:
        raise ValueError("offline fsck found an unreplayed journal")
    print(result.stdout, end="")


def routes(uart, peer, port, host=None):
    stamped(uart, "rpi5-header")
    blocks = scan(uart)
    limit = len(blocks)
    at = step(blocks, -1, limit, "netinfo", r"^Session active=yes\b", r"^TCP sockets=\d+ enabled=yes$")
    wifi_lease = None
    if host is not None:
        wifi_lease = re.search(r"^ACK address=(\S+) server=\S+ lease_seconds=[1-9]\d*\b", blocks[at][1], re.M)
        if wifi_lease is None:
            raise ValueError("missing Wi-Fi lease in netinfo")
    at = step(blocks, at, limit, "ethlease", r"^Ethernet DHCP state=bound\b", r"^Lease active=yes$")
    wired_lease = at
    route = f"netroute {re.escape(str(peer))}"
    tcp = rf"appterm \d+ /boot/TCPCHK\.ELF {re.escape(str(peer))} {port}"
    digests = []
    sources = []
    for phase, medium in enumerate(("ethernet", "wifi", "ethernet")):
        result = rf"^IPv4 route interface={medium} source=(\S+) next_hop=(\S+)(?: generation=\d+)?$"
        at = step(blocks, at, limit, route, result)
        src, hop = map(IPv4Address, re.search(result, blocks[at][1], re.M).groups())
        if hop in (src, peer):
            raise ValueError("Choose a peer routed through both uplink gateways")
        sources.append(src)
        if host is not None:
            lease = wifi_lease if medium == "wifi" else re.search(
                r"^ACK address=(\S+) server=\S+ lease_seconds=[1-9]\d*\b", blocks[wired_lease][1], re.M)
            if lease is None or str(src) != lease[1]:
                raise ValueError(f"{medium} TCP source differs from its lease")
        at = step(blocks, at, limit, f"{tcp} half", ECHO, r"^PASS: TCP write half-close", r"\bstate=exited code=0\b")
        digests.append(re.search(ECHO, blocks[at][1], re.M)[1])
        if phase == 0:
            at = step(blocks, at, limit, f"{tcp} hold", r"^TCP connected\. Disconnect the wired link now\.$",
                      r"^PASS: established TCP socket reported network down after link loss\.$", r"\bstate=exited code=0\b")
            at = step(blocks, at, limit, "ethstatus", r"^Ethernet state=waiting Mbps=0 losses=[1-9]\d*\b")
        if phase == 1:
            at = step(blocks, at, limit, "ethlease", r"^Ethernet DHCP state=bound\b", r"^Lease active=yes$")
            wired_lease = at
    if len(set(digests)) != 1:
        raise ValueError("The route checks echoed different payloads")
    if sources[1] in (sources[0], sources[2]):
        raise ValueError("Wired and wireless routes need distinct source addresses")
    if host is not None:
        evidence = re.findall(r"^Waiting for (\S+) on (\S+):([0-9]+)\s*\n"
                              r"Client FIN received\. Sent final reply and closed the server send side\.\s*\n"
                              r"Echoed 16384 bytes\. SHA-256 ([a-f0-9]{64})\s*$", host, re.M)
        expected = [(str(src), str(peer), str(port), digest) for src, digest in zip(sources, digests)]
        if evidence != expected:
            raise ValueError("host echo sources, peer, port, or hashes differ from the ordered UART runs")


def hdmi(uart, *, require_input=False):
    stamped(uart, "rpi5-header")
    blocks = scan(uart)
    limit = len(blocks)
    at = step(blocks, -1, limit, "fbinfo", r"^Framebuffer: firmware 1920x1080\b")
    at = step(blocks, at, limit, "fbtest", r"^Framebuffer test drawn\.")
    at = step(blocks, at, limit, "fbon", r"^OurOS HDMI console mirror on\.$")
    at = step(blocks, at, limit, "fbansi", r"^REDGREEN$")
    at = step(blocks, at, limit, "ls /boot", r"\.ELF\b")
    if len(re.findall(r"\.ELF\b", blocks[at][1])) < 67:
        raise ValueError("The boot directory listing did not fill a 1080p console")
    at = step(blocks, at, limit, "echo HDMI-mirror-ok", r"^HDMI-mirror-ok$")
    at = step(blocks, at, limit, "desktop on", r"^Framebuffer desktop active\.$")
    stats = r"^Desktop frames=([1-9]\d*) pixels=[1-9]\d*\b"
    at = step(blocks, at, limit, "desktop stats", stats)
    if require_input:
        before = int(re.search(stats, blocks[at][1], re.M)[1])
        active = r"active port=\d+(?:\.\d+)?$"
        waiting = r"waiting on (?:storage controller USB2 root port|USB2 root or hub port)$"
        for command, label in (("usbkbd", "USB keyboard console="), ("usbmouse", "USB mouse=")):
            for state in (active, waiting, active):
                at = step(blocks, at, limit, command, "^" + label + state)
        at = step(blocks, at, limit, "echo usb-keyboard-reconnected", r"^usb-keyboard-reconnected$")
        at = step(blocks, at, limit, "desktop stats", stats)
        if int(re.search(stats, blocks[at][1], re.M)[1]) <= before:
            raise ValueError("desktop did not draw new frames after HID reconnection")
        at = step(blocks, at, limit, "desktop off")
        step(blocks, at, limit, "datacheck", r"^PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap\.$")


def zero2w(uart, reboot=None):
    build, body = stamped(uart, "rpi_zero2w")
    for expected in ("Kernel monitor ready", "/boot: FAT32 read-only", "Hello from an OurOS EL0 application.",
                     "App resources restored"):
        if expected not in body:
            raise ValueError(f"Missing Zero 2 W UART result {expected!r}")
    if reboot is not None:
        next_build, after = stamped(reboot, "rpi_zero2w")
        if next_build != build:
            raise ValueError("Zero 2 W persistence captures must use the same build")
        before_blocks, after_blocks = scan(body,board="rpi_zero2w"), scan(after,board="rpi_zero2w")
        at = step(before_blocks, -1, len(before_blocks), "datainit", r"^/data: OurFS v7 read-only\b")
        at = step(before_blocks, at, len(before_blocks), "datawrite on", r"^/data: OurFS v7 writable\b")
        at = step(before_blocks, at, len(before_blocks), "write /data/zero2w.txt zero2w-persistent")
        for blocks, previous in ((before_blocks, at), (after_blocks, -1)):
            if previous == -1:
                previous = step(blocks, previous, len(blocks), "datainit", r"^/data: OurFS v7 read-only\b")
            previous = step(blocks, previous, len(blocks), "cat /data/zero2w.txt", r"^zero2w-persistent$")
            if blocks is before_blocks:
                previous = step(blocks, previous, len(blocks), "sync", r"^Data cache flushed\.$")
            step(blocks, previous, len(blocks), "datacheck", r"^PASS: OurFS v7 inode reachability")


def zero2w_fsck(image, compiler):
    with image.open("rb") as disk:
        mbr = disk.read(512)
        start, sectors = runpy.run_path(str(Path(__file__).with_name("mkfs-v7.py")))["data_partition"](
            mbr, image.stat().st_size // 512)
        disk.seek(2048 * 512 + 71)
        if disk.read(11) != b"OUROSZERO2W" or start != 131072 or sectors != 131072:
            raise ValueError("Expected the Zero 2 W v7 release image layout")
    script = Path(__file__).with_name("fsck-v7.ps1").resolve()
    result = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script),
                             "-Image", str(image.resolve()), "-VolumeLba", str(start),
                             "-JournalLba", str(start+8), "-JournalSectors", "57", "-HomeFirstLba", str(start+80),
                             "-HomeSectors", str(sectors-80), "-HostCompiler", str(compiler.resolve())],
                            check=True, capture_output=True, text=True)
    if "Journal empty." not in result.stdout:
        raise ValueError("Zero 2 W readback contains an unreplayed journal")
    read_file = runpy.run_path(str(Path(__file__).with_name("test-v7-scale.py")))["read_file"]
    payload, _ = read_file(image, "zero2w.txt")
    if payload not in (b"zero2w-persistent", b"zero2w-persistent\n"):
        raise ValueError("Zero 2 W readback sentinel differs")
    print(result.stdout, end="")
    print(f"PASS: Zero 2 W SD readback SHA-256 {hashlib.sha256(payload).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario", choices=("sd", "nvme", "routes", "hdmi", "zero2w"))
    parser.add_argument("uart", type=Path)
    parser.add_argument("reboot", type=Path, nargs="?")
    parser.add_argument("--peer", type=IPv4Address)
    parser.add_argument("--port", type=int, default=4041)
    parser.add_argument("--host", type=Path, help="Host echo log for all three route phases")
    parser.add_argument("--disk", type=Path, help="Readback image of the recovered spare medium")
    parser.add_argument("--host-compiler", type=Path, help="Compiler for the offline v7 checker")
    parser.add_argument("--visual", type=Path, help="Photo or video of the HDMI and USB input test")
    args = parser.parse_args()
    if args.scenario in ("sd", "nvme") and not args.reboot:
        parser.error("Supply both the cut and reboot captures")
    if args.scenario == "routes" and args.peer is None:
        parser.error("Supply the echo peer IPv4 address")
    if args.disk and not args.host_compiler:
        parser.error("--disk requires --host-compiler")
    if args.scenario == "zero2w" and args.disk and not args.reboot:
        parser.error("Zero 2 W readback requires the persistence and reboot captures")
    try:
        uart = read(args.uart)
        if args.scenario in ("sd", "nvme"):
            storage(uart, read(args.reboot), args.scenario, require_cleanup=bool(args.disk))
            if args.disk:
                offline_fsck(args.disk, args.host_compiler)
        elif args.scenario == "routes":
            routes(uart, args.peer, args.port, read(args.host) if args.host else None)
        elif args.scenario == "hdmi":
            hdmi(uart, require_input=bool(args.visual))
            if args.visual:
                if not args.visual.is_file() or not args.visual.stat().st_size:
                    raise ValueError("missing visual evidence file")
                print(f"Review recorded HDMI and pointer behavior in {args.visual}.")
        else:
            zero2w(uart, read(args.reboot) if args.reboot else None)
            if args.disk:
                zero2w_fsck(args.disk, args.host_compiler)
    except subprocess.CalledProcessError as error:
        parser.exit(1, f"P2 offline fsck failed:\n{error.stdout}{error.stderr}")
    except (OSError, ValueError) as error:
        parser.exit(1, f"P2 hardware evidence: {error}\n")
    print(f"PASS: P2 {args.scenario} UART evidence")


if __name__ == "__main__":
    main()
