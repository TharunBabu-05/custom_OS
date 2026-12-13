"""Verify one Pi 5 boot, mounted kernel, USB keyboard reconnect and cleanup capture."""
import argparse
import json
from pathlib import Path
import re

PROMPT = re.compile(r"^(?:> |user:[^$]*\$ )(.*)$")
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]|\x00")
DATA = r"^PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap\.$"
CLAIMS = r"^Resource claims: (\d+/\d+)$"
OPEN_FILES = r"^Open files: (0/\d+)\b"
ACTIVE = r"^USB keyboard console=active port=\d+\b"
WAITING = r"^USB keyboard console=waiting on storage controller USB2 root port$"


def verify(capture, manifest, slot, tryboot, sentinel):
    lines = ANSI.sub("", capture).splitlines()
    if lines.count("OurOS: AArch64 kernel booted") != 1:
        raise ValueError("expected exactly one complete kernel boot")
    if not any(line.startswith("Board=rpi5-header ") for line in lines):
        raise ValueError("capture does not identify the Pi 5 header UART build")
    if any(re.match(r"^(?:FAIL:|FATAL|CPU halted\.|Kernel panic|Serial receive error|Unknown command\.)", line)
           for line in lines):
        raise ValueError("capture contains a kernel or command failure")
    match = [re.fullmatch(r"Build commit=([a-f0-9]{7,40})(-dirty)?", line) for line in lines]
    stamps = [entry for entry in match if entry]
    source = manifest["source"]
    if (manifest["target"] != "pi5" or len(stamps) != 1 or
            not source["revision"].startswith(stamps[0][1]) or
            bool(stamps[0][2]) != source["working_tree_modified"]):
        raise ValueError("capture boot stamp differs from the release")
    partition = "1" if slot == "A" else "4"
    digest = manifest["boot_kernels"][partition]
    commands = []
    for line in lines:
        prompt = PROMPT.fullmatch(line)
        if prompt:
            commands.append((prompt[1], []))
        elif commands:
            commands[-1][1].append(line)
    index = 0

    def check(command, *patterns):
        nonlocal index
        while index < len(commands):
            name, response = commands[index]
            index += 1
            if name != command:
                continue
            body = "\n".join(response)
            matches = [re.search(pattern, body, re.M) for pattern in patterns]
            if all(matches):
                return matches
        raise ValueError(f"missing or invalid {command} response")

    check("bootslot", rf"^Firmware boot partition={partition} tryboot={tryboot}\b",
          rf"^Mounted /boot partition={partition} source=firmware\b")
    baseline_files, = check("fileinfo", OPEN_FILES)
    baseline_claims, = check("resinfo", CLAIMS)
    check("datacheck", DATA)
    check("cat /data/acceptance.txt", rf"^{re.escape(sentinel)}$")
    check("storagetest", r"^PASS: read-only storage sectors=512\b")
    check("pantest", r"^PASS: PAN blocks EL1 reads and writes")
    check("usbkbd", ACTIVE)
    check("usbkbd", WAITING)
    check("usbkbd", ACTIVE)
    check("echo usb-keyboard-reconnected", r"^usb-keyboard-reconnected$")
    check(f"sha256 /boot/OUROS.IMG {digest}", rf"^{digest}  /boot/OUROS\.IMG$")
    check("exit", r"\bcleanup=restored\b", r"^App resources restored")
    final_files, = check("fileinfo", OPEN_FILES)
    final_claims, = check("resinfo", CLAIMS)
    if baseline_claims[1] != final_claims[1] or baseline_files[1] != final_files[1]:
        raise ValueError("resource totals differ from the baseline")
    check("datacheck", DATA)
    check("cat /data/acceptance.txt", rf"^{re.escape(sentinel)}$")
    return digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--slot", choices=("A", "B"), required=True)
    parser.add_argument("--tryboot", choices=("0", "1"), required=True)
    parser.add_argument("--sentinel", default="ouros-release-acceptance-sentinel")
    args = parser.parse_args()
    try:
        result = verify(args.capture.read_text(encoding="utf-8-sig", errors="replace"),
                        json.loads(args.manifest.read_text(encoding="utf-8")),
                        args.slot, args.tryboot, args.sentinel)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"Pi release proof: {error}\n")
    print(f"PASS: Pi 5 slot {args.slot} tryboot={args.tryboot}, USB keyboard reconnect and v7 cleanup.")
    print(f"Mounted kernel SHA-256 {result}")


if __name__ == "__main__":
    main()
