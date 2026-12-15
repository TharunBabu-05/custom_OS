"""Verify Pi 5 USB release and keyboard acceptance captures."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy

U = runpy.run_path(str(Path(__file__).with_name("verify-wired-dhcp.py")))
read, uart_lines, scan, step = (U[name] for name in
                                ("read", "uart_lines", "scan", "check_command"))

PROMPT = re.compile(r"^(?:> |user:[^$]*\$ )(.*)$")
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]|\x00")
DATA = r"^PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap\.$"
CLAIMS = r"^Resource claims: (\d+/\d+)$"
OPEN_FILES = r"^Open files: (0/\d+)\b"
ACTIVE = r"^USB keyboard console=active port=\d+\b"
WAITING = r"^USB keyboard console=waiting on storage controller USB2 root port$"
BOOT = "OurOS: AArch64 kernel booted"
SENTINEL = "ouros-release-acceptance-sentinel"


def verify_lifecycle(capture, manifest, sentinel):
    """Check the five boots of the factory A/B release in one ordered log."""
    logs = re.split(rf"(?m)^(?={re.escape(BOOT)}$)", "\n".join(uart_lines(capture)))
    if len(logs) != 6 or manifest["target"] != "pi5":
        raise ValueError("expected five consecutive Pi USB release boots")
    digest = hashlib.sha256((sentinel + "\n").encode("utf-8")).hexdigest()
    source = manifest["source"]
    trial_b = r"trial active=A active_seq=1 gen=\d+ pending=B attempts=0 staged_seq=2\b"
    trial_a = r"trial active=B active_seq=2 gen=\d+ pending=A attempts=0 staged_seq=3\b"
    steady_b = r"steady active=B active_seq=2\b"
    phases = (
        ("1", 0, r"steady active=A active_seq=1\b", (
            (r"osupgrade boot /exchange/REL2\.ORB", r"state=trial active=A .*pending=B attempts=1 staged_seq=2\b"),
            ("reboot tryboot", r"^Reboot: storage synchronized and idle\."))),
        ("4", 1, trial_b, (("oscommit boot", r"^OS boot slot committed: OS slots: state=" + steady_b),
                          ("reboot", r"^Reboot: storage synchronized and idle\."))),
        ("4", 0, steady_b, (
            (r"osupgrade boot /exchange/REL3\.ORB", r"state=trial active=B .*pending=A attempts=1 staged_seq=3\b"),
            ("reboot tryboot", r"^Reboot: storage synchronized and idle\."))),
        ("1", 1, trial_a, (("sync", r"^Data cache flushed\.$"),
                          ("watchdog arm 10000", r"^Watchdog armed\.$"))),
        ("4", 0, r"recovered active=B active_seq=2\b", ()),
    )

    for number, (log, (partition, tryboot, status, ending)) in enumerate(zip(logs[1:], phases), 1):
        stamps = re.findall(r"(?m)^Build commit=([0-9a-f]{7,40})(-dirty)?$", log)
        if (len(stamps) != 1 or not source["revision"].startswith(stamps[0][0])
                or bool(stamps[0][1]) != source["working_tree_modified"]):
            raise ValueError(f"boot {number} stamp differs from the release")
        if "Firmware boot source: USB mass storage." not in log:
            raise ValueError(f"boot {number} is missing USB boot evidence")
        blocks = scan(log)
        limit = len(blocks)
        try:
            at = step(blocks, -1, limit, "bootslot", rf"^Firmware boot partition={partition} tryboot={tryboot}\b",
                      rf"^Mounted /boot partition={partition} source=firmware$")
            at = step(blocks, at, limit, "osstatus", "^OS slots: state=" + status)
            at = step(blocks, at, limit, "datacheck", DATA)
            for file, expected in (("/boot/OUROS.IMG", manifest["boot_kernels"][partition]),
                                   ("/data/acceptance.txt", digest)):
                at = step(blocks, at, limit, f"sha256 {re.escape(file)} {expected}",
                          rf"^{expected}  {re.escape(file)}$")
            at = step(blocks, at, limit, "exit", r"\bcleanup=restored\b")
            if number == 2:
                at = step(blocks, at, limit, r"appterm 10 /boot/HELLO\.ELF",
                          r"^Hello from an OurOS EL0 application\.", r"\bstate=exited code=0\b")
            for command, result in ending:
                at = step(blocks, at, limit, command, result)
            if ending and any(name and not name.startswith("RP1_UART ")
                              for name, _ in blocks[at+1:]):
                raise ValueError("unexpected command after reboot or watchdog arm")
        except ValueError as error:
            raise ValueError(f"boot {number}: {error}") from error
    return digest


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
    parser.add_argument("--slot", choices=("A", "B"))
    parser.add_argument("--tryboot", choices=("0", "1"))
    parser.add_argument("--lifecycle", action="store_true", help="Verify the factory five-boot A/B sequence")
    parser.add_argument("--sentinel", default=SENTINEL)
    args = parser.parse_args()
    if (args.lifecycle and (args.slot or args.tryboot)) or (not args.lifecycle and not (args.slot and args.tryboot)):
        parser.error("use --lifecycle or supply both --slot and --tryboot")
    try:
        capture = read(args.capture)
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        if args.lifecycle:
            result = verify_lifecycle(capture, manifest, args.sentinel)
            print(f"PASS: Pi 5 USB cold boot, signed trial commit, watchdog fallback and v7 sentinel {result}.")
            return
        result = verify(capture, manifest, args.slot, args.tryboot, args.sentinel)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"Pi release proof: {error}\n")
    print(f"PASS: Pi 5 slot {args.slot} tryboot={args.tryboot}, USB keyboard reconnect and v7 cleanup.")
    print(f"Mounted kernel SHA-256 {result}")


if __name__ == "__main__":
    main()
