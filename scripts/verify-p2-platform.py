"""Replay the UART evidence for the P2 physical platform checks."""
import argparse
import hashlib
from ipaddress import IPv4Address
from pathlib import Path
import re
import runpy


helpers = runpy.run_path(str(Path(__file__).with_name("verify-wired-dhcp.py")))
read, uart_lines, scan, step = (helpers[name] for name in ("read", "uart_lines", "scan", "check_command"))
ECHO = r"^PASS: TCP echoed 16384 bytes\. SHA-256 ([0-9a-f]{64})$"
BUILD = r"^Build commit=([0-9a-f]{7,40}(?:-dirty)?)$"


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


def storage(first, second, medium):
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


def routes(uart, peer, port):
    stamped(uart, "rpi5-header")
    blocks = scan(uart)
    limit = len(blocks)
    at = step(blocks, -1, limit, "netinfo", r"^Session active=yes\b", r"^TCP sockets=\d+ enabled=yes$")
    at = step(blocks, at, limit, "ethlease", r"^Ethernet DHCP state=bound\b", r"^Lease active=yes$")
    route = f"netroute {re.escape(str(peer))}"
    tcp = rf"appterm \d+ /boot/TCPCHK\.ELF {re.escape(str(peer))} {port}"
    digests = []
    sources = []
    for phase, medium in enumerate(("ethernet", "wifi", "ethernet")):
        result = rf"^IPv4 route interface={medium} source=(\S+) next_hop=(\S+)$"
        at = step(blocks, at, limit, route, result)
        src, hop = map(IPv4Address, re.search(result, blocks[at][1], re.M).groups())
        if hop in (src, peer):
            raise ValueError("Choose a peer routed through both uplink gateways")
        sources.append(src)
        at = step(blocks, at, limit, f"{tcp} half", ECHO, r"^PASS: TCP write half-close", r"\bstate=exited code=0\b")
        digests.append(re.search(ECHO, blocks[at][1], re.M)[1])
        if phase == 0:
            at = step(blocks, at, limit, f"{tcp} hold", r"^TCP connected\. Disconnect the wired link now\.$",
                      r"^PASS: established TCP socket reported network down after link loss\.$", r"\bstate=exited code=0\b")
            at = step(blocks, at, limit, "ethstatus", r"^Ethernet state=waiting Mbps=0 losses=[1-9]\d*\b")
        if phase == 1:
            at = step(blocks, at, limit, "ethlease", r"^Ethernet DHCP state=bound\b", r"^Lease active=yes$")
    if len(set(digests)) != 1:
        raise ValueError("The route checks echoed different payloads")
    if sources[1] in (sources[0], sources[2]):
        raise ValueError("Wired and wireless routes need distinct source addresses")


def hdmi(uart):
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
    step(blocks, at, limit, "desktop stats", r"^Desktop frames=[1-9]\d* pixels=[1-9]\d*\b")


def zero2w(uart):
    _, body = stamped(uart, "rpi_zero2w")
    for expected in ("Kernel monitor ready", "/boot: FAT32 read-only", "Hello from an OurOS EL0 application.",
                     "App resources restored"):
        if expected not in body:
            raise ValueError(f"Missing Zero 2 W UART result {expected!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario", choices=("sd", "nvme", "routes", "hdmi", "zero2w"))
    parser.add_argument("uart", type=Path)
    parser.add_argument("reboot", type=Path, nargs="?")
    parser.add_argument("--peer", type=IPv4Address)
    parser.add_argument("--port", type=int, default=4041)
    args = parser.parse_args()
    if args.scenario in ("sd", "nvme") and not args.reboot:
        parser.error("Supply both the cut and reboot captures")
    if args.scenario == "routes" and args.peer is None:
        parser.error("Supply the echo peer IPv4 address")
    try:
        uart = read(args.uart)
        if args.scenario in ("sd", "nvme"):
            storage(uart, read(args.reboot), args.scenario)
        elif args.scenario == "routes":
            routes(uart, args.peer, args.port)
        elif args.scenario == "hdmi":
            hdmi(uart)
        else:
            zero2w(uart)
    except (OSError, ValueError) as error:
        parser.exit(1, f"P2 hardware evidence: {error}\n")
    print(f"PASS: P2 {args.scenario} UART evidence")


if __name__ == "__main__":
    main()
