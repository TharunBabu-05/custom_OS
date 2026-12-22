"""Check paired Pi UART and direct-cable DHCP fixture logs."""
import argparse
from dataclasses import dataclass
from pathlib import Path
import re


PROMPT = re.compile(r"^(> |user:[^$]*\$ )(.*)$")
CLEAN = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]|\x00")
LEASE = re.compile(r"^Ethernet DHCP state=(\w+) result=\d+\s*$", re.M)
COUNTERS = re.compile(r"^DHCP renewal=(\w+) requests=(\d+) rebroadcasts=(\d+) "
                      r"completed=(\d+) remaining_seconds=(\d+)\s*$", re.M)
DURATION = re.compile(r"^ACK address=192\.0\.2\.2 server=192\.0\.2\.1 lease_seconds=(\d+)"
                      r"[^\n]* renewal_seconds=(\d+) rebind_seconds=(\d+)\s*$", re.M)
EVENT = re.compile(r"^[ \t]*\d+[.,]\d+s xid=[a-f0-9]{8} ([^\r\n]+)\r?$", re.M)
ACTIVE = re.compile(r"^Lease active=(yes|no)\s*$", re.M)
TCPCHK = r"^(?:appterm \d+|run(?: -t \d+)?) /boot/TCPCHK\.ELF 192\.0\.2\.5 4041 half$"
NETSTAT = r"^(?:appterm \d+ /boot/NETSTAT\.ELF|netstat|run /boot/NETSTAT\.ELF)$"


def read(path):
    data = path.read_bytes()
    return data.decode("utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig")


@dataclass(frozen=True)
class Lease:
    state: str
    timers: tuple
    active: bool
    requests: int
    rebroadcasts: int
    completed: int
    remaining: int
    router: bool


def uart_lines(uart):
    for line in CLEAN.sub("", uart).splitlines():
        prompt = PROMPT.fullmatch(line)
        if not prompt or "\b" not in prompt[2]:
            yield line
            continue
        # PL011 echoes a deleted character as backspace, space, backspace.
        command = []
        cursor = 0
        for ch in prompt[2]:
            if ch == "\b":
                cursor = max(0, cursor - 1)
            else:
                command[cursor:cursor + 1] = ch
                cursor += 1
        yield prompt[1] + "".join(command).rstrip()


def scan(uart, operator_typo=None, *, board="rpi5-header"):
    lines = list(uart_lines(uart))
    if lines.count("OurOS: AArch64 kernel booted") != 1 or not any(
            line.startswith(f"Board={board} ") for line in lines):
        raise ValueError(f"capture one {board} UART boot and its test commands")
    commands = []
    for line in lines:
        if (line == "Unknown command. Type help." and operator_typo and commands and
                commands[-1] == (operator_typo, [])):
            commands[-1][1].append(line)
            operator_typo = None
            continue
        if re.match(r"^(?:FAIL:|FATAL|CPU halted\.|Kernel panic|Serial receive error|Unknown command\.)", line):
            raise ValueError(f"UART contains a failure: {line}")
        match = PROMPT.fullmatch(line)
        if match:
            commands.append((match[2].rstrip(), []))
        elif commands:
            commands[-1][1].append(line)
    return [(name, "\n".join(body)) for name, body in commands]


def leases(commands):
    for i, (name, body) in enumerate(commands):
        if name not in ("ethlease", "ethdhcp wait"):
            continue
        state, timings, info = LEASE.search(body), DURATION.search(body), COUNTERS.search(body)
        active = ACTIVE.search(body)
        if state and timings and info and active:
            stats = tuple(map(int, info.groups()[1:]))
            yield i, Lease(state[1], tuple(map(int, timings.groups())),
                           active[1] == "yes", *stats,
                           bool(re.search(r"\brouter=192\.0\.2\.1\b", body)))


def fixture(log, mode, activity):
    if not re.search(rf"Windows=192\.0\.2\.1 Pi=192\.0\.2\.2 mode={mode}\s*$", log, re.M):
        raise ValueError(f"missing direct-cable {mode} fixture header")
    match = re.search(r"^Lease (\d+)s\. T1 (\d+)s\. T2 (\d+)s\.", log, re.M)
    if not match:
        raise ValueError(f"missing {mode} fixture lease timers")
    events = EVENT.findall(log)
    pos = 0
    for event in ("DISCOVER -> OFFER", "REQUEST -> ACK", *activity):
        try:
            pos = events.index(event, pos)+1
        except ValueError:
            raise ValueError(f"{mode} fixture is missing {event}") from None
    if mode == "Silence" and any(e in ("RENEW -> ACK", "REBIND -> ACK") for e in events):
        raise ValueError("Silence fixture acknowledged a renewal")
    return tuple(map(int, match.groups()))


def progressing(commands, samples, timers, rebind):
    for i, before in samples:
        if (before.state != "bound" or not before.active or before.timers != timers or
                before.requests or before.completed or before.rebroadcasts):
            continue
        for j, current in samples:
            if j <= i:
                continue
            if any(name in ("ethdhcp up", "ethdown") for name, _ in commands[i+1:j]):
                break
            if current.state != "bound" or not current.active or current.requests < before.requests:
                break
            if (current.timers == timers and current.requests > before.requests and
                    current.completed > before.completed and current.remaining > before.remaining and
                    ((current.rebroadcasts > before.rebroadcasts) if rebind else not current.rebroadcasts)):
                return j
    raise ValueError("Pi lease did not show higher requests, completion and remaining time in one session")


def check_command(commands, start, stop, name, *patterns):
    for i in range(start+1, stop):
        command, body = commands[i]
        if re.fullmatch(name, command) and all(re.search(pattern, body, re.M) for pattern in patterns):
            return i
    raise ValueError(f"missing UART response for {name}")


def restart_between(commands, before, after):
    return check_command(commands, before, after, "ethdhcp up", r"Ethernet DHCP activation started")


def verify(uart, scenario, logs, operator_typo=None):
    commands = scan(uart, operator_typo)
    samples = list(leases(commands))
    if scenario == "renewal":
        timers = fixture(logs[0], "Ack", ("RENEW -> ACK",))
        progressing(commands, samples, timers, False)
        return
    if scenario in ("rebind", "rebind-nak", "nak"):
        rebind = -1
        if scenario != "nak":
            timers = fixture(logs[0], "Rebind", ("RENEW -> deliberately unanswered", "REBIND -> ACK"))
            rebind = progressing(commands, samples, timers, True)
            if scenario == "rebind":
                return
        timers = fixture(logs[-1], "Nak", ("RENEW -> NAK",))
        for i, sample in samples:
            if i > rebind and sample.state == "nak" and sample.timers == timers:
                if sample.active or sample.remaining or not sample.requests or sample.completed:
                    raise ValueError("NAK did not invalidate the wired lease")
                start = restart_between(commands, rebind, i)
                if not any(start < at < i and earlier.active and earlier.state == "bound" and
                           earlier.timers == timers and not earlier.completed for at, earlier in samples):
                    raise ValueError("NAK has no matching initial bound lease on the Pi")
                check_command(commands, i, len(commands), "ethaddr ip", r"^No active Ethernet IPv4 address\.")
                return
        raise ValueError("Pi did not record an inactive NAK result")

    timers = fixture(logs[0], "Silence", ("RENEW -> deliberately unanswered", "REBIND -> deliberately unanswered"))
    recovered_timers = fixture(logs[1], "Ack", ())
    if any("Advertised router=192.0.2.1" not in log.splitlines() for log in logs):
        raise ValueError("expiry test requires a DHCP router in both fixtures")
    expired = next(((i, s) for i, s in samples if s.state == "expired" and s.timers == timers), None)
    if expired is None:
        raise ValueError("Pi did not record an expired lease")
    cut, down = expired
    if down.active or down.remaining or not down.rebroadcasts or down.completed:
        raise ValueError("expired lease counters or live state are inconsistent")
    recovery = next((i for i, s in samples if i > cut and s.timers == recovered_timers and
                     s.state == "bound" and s.active and s.router), None)
    if recovery is None:
        raise ValueError("Pi did not acquire a fresh routed lease")
    before = next((i for i, s in samples if i < cut and s.timers == timers and s.state == "bound" and
                   s.active and s.router), None)
    if before is None:
        raise ValueError("Pi did not start with a routed lease")
    success = r"^PASS: TCP echoed 16384 bytes\. SHA-256 ([0-9a-fA-F]{64})\s*$"
    baseline_echo = check_command(commands, before, cut, TCPCHK, success, r"^PASS: TCP write half-close")
    restart = restart_between(commands, cut, recovery)
    check_command(commands, cut, restart, "ethprobe", r"\blink=up\b")
    check_command(commands, cut, restart, "ethaddr ip", r"^No active Ethernet IPv4 address\.")
    check_command(commands, cut, restart, "ethstatus", r"^Ethernet state=down Mbps=0\b.* dma=0 phy=0\s*$")
    check_command(commands, cut, restart, NETSTAT, r"^TCP session=down .*slots=0/\d+\s*$",
                  r"^UDP session=down .*slots=0/\d+\s*$")
    check_command(commands, cut, restart, TCPCHK,
                  r"^TCP requires an active TCP network session\.$", r"(?:\bstate=exited code=1\b|^child exit=1$)")
    recovered_echo = check_command(commands, recovery, len(commands), TCPCHK, success, r"^PASS: TCP write half-close")
    if (re.search(success, commands[baseline_echo][1], re.M)[1].lower() !=
            re.search(success, commands[recovered_echo][1], re.M)[1].lower()):
        raise ValueError("TCP echo SHA-256 changed after lease recovery")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario", choices=("renewal", "rebind", "nak", "rebind-nak", "expiry"))
    parser.add_argument("uart", type=Path)
    parser.add_argument("fixture", type=Path, nargs="+", help="Ack, Rebind, Nak, Rebind then Nak, or Silence then Ack")
    parser.add_argument("--operator-typo", help="Exact mistyped monitor command permitted to produce one Unknown command line")
    args = parser.parse_args()
    expected = 1 if args.scenario in ("renewal", "rebind", "nak") else 2
    if len(args.fixture) != expected:
        parser.error(f"{args.scenario} requires {expected} fixture log(s)")
    try:
        verify(read(args.uart), args.scenario, [read(path) for path in args.fixture], args.operator_typo)
    except (OSError, ValueError) as error:
        parser.exit(1, f"Wired DHCP evidence: {error}\n")
    print(f"PASS: Pi 5 wired DHCP {args.scenario} evidence")


if __name__ == "__main__":
    main()
