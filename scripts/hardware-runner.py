"""Collect passive UART evidence from a registered platform or replay a fixture."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import time

PROFILE = runpy.run_path(str(Path(__file__).with_name("platform-profile.py")))
MAX_CAPTURE = 1024 * 1024


def registration(path, row):
    value = json.loads(path.read_text(encoding="utf-8"))
    fields = {"device", "profile", "port", "baud", "board_revision", "firmware_revision"}
    if not isinstance(value, dict) or set(value) != fields or value["profile"] != row["id"]:
        raise ValueError("registration does not identify the selected profile")
    for key in ("device", "board_revision", "firmware_revision"):
        if not isinstance(value[key], str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.+-]{0,79}", value[key]):
            raise ValueError(f"invalid registration {key}")
    if (not isinstance(value["port"], str) or not re.fullmatch(r"COM[1-9][0-9]*|/dev/[A-Za-z0-9_./-]+", value["port"]) or
            type(value["baud"]) is not int or not 1200 <= value["baud"] <= 1000000):
        raise ValueError("invalid serial endpoint")
    return value


def observe(raw, row, revision, dirty):
    body = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]|\x00", b"", raw).decode("ascii", errors="replace")
    lines = body.splitlines()
    expected_profile = "qemu_virt" if row["id"] == "aarch64-qemu-virt" else row["id"]
    boots = [line for line in lines if line.startswith("PLATFORM_BOOT_V1 ")]
    stamps = [line for line in lines if line.startswith("Build commit=")]
    stamp = re.fullmatch(r"Build commit=([a-f0-9]{7,40})(-dirty)?", stamps[0]) if len(stamps) == 1 else None
    match = re.fullmatch(r"PLATFORM_BOOT_V1 profile=(\S+) firmware=(\S+) console=\S+ media=(\S+) .+", boots[0]) if len(boots) == 1 else None
    if not stamp or not revision.startswith(stamp[1]) or bool(stamp[2]) != dirty:
        raise ValueError("UART candidate revision is missing, ambiguous or different")
    if not match or match[1] != expected_profile or match[2] not in row["firmware"]:
        raise ValueError("UART board or firmware differs from the registered profile")
    media = match[3]
    if media == "deferred":
        media = next((m[1] for line in lines if (m := re.fullmatch(r"PLATFORM_BOOT_MEDIA_V1 driver=(\S+) partition=\d+", line))), "unknown")
    devices = set()
    checks = {}
    for line in lines:
        device = re.fullmatch(r"PLATFORM_DEVICE_V1 bus=(\S+) address=0x[0-9a-f]+ vendor=(0x[0-9a-f]+) device=(0x[0-9a-f]+) driver=(\S+)", line)
        if device:
            devices.add((device[1], int(device[2], 16), int(device[3], 16), device[4]))
        check = re.fullmatch(r"PLATFORM_CHECK_V1 ([a-z-]+)=(PASS|FAIL|SKIP|REQUESTED)", line)
        if check and check[1] in row["required_checks"]:
            if checks.setdefault(check[1], check[2]) != check[2]:
                checks[check[1]] = "FAIL"
    missing = [check for check in row["required_checks"]
               if checks.get(check) != ("REQUESTED" if check == "shutdown" else "PASS")]
    bindings = [(d["bus"], d["vendor"], d["device"], d["driver"]) for d in row["devices"]]
    if missing or media not in row["boot_media"] or any(d not in devices for d in bindings):
        raise ValueError(f"UART checks, boot media or driver bindings incomplete: {', '.join(missing)}")
    return {"firmware": match[2], "boot_medium": media, "checks": checks}


def capture(port, baud, duration):
    try:
        import serial
        from serial.tools.list_ports import comports
    except ImportError:
        return None, "serial dependency unavailable"
    if port not in {device.device for device in comports()}:
        return None, "registered serial endpoint unavailable"
    uart = serial.Serial(baudrate=baud, timeout=0.2)
    uart.port = port
    uart.dtr = uart.rts = False
    uart.open()
    with uart:
        print("UART capture armed. Boot the registered device using the prepared candidate.", flush=True)
        deadline = time.monotonic() + duration
        raw = bytearray()
        while time.monotonic() < deadline:
            raw.extend(uart.read(1024))
            if len(raw) > MAX_CAPTURE:
                raise ValueError("UART capture exceeds its limit")
            if b"PLATFORM_CHECK_V1 shutdown=REQUESTED" in raw:
                break
        return bytes(raw), None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("profile", "registration", "kernel", "image", "output"):
        parser.add_argument(f"--{field}", type=Path, required=True)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--dirty", action="store_true")
    parser.add_argument("--replay", type=Path)
    parser.add_argument("--save-uart", type=Path)
    parser.add_argument("--seconds", type=int, default=90)
    args = parser.parse_args()
    try:
        row = PROFILE["validate"](json.loads(args.profile.read_text(encoding="utf-8")))
        device = registration(args.registration, row)
        if not re.fullmatch(PROFILE["REVISION"], args.revision) or not 1 <= args.seconds <= 600:
            raise ValueError("invalid revision or capture duration")
        if not args.kernel.is_file() or not args.image.is_file() or not args.image.stat().st_size:
            raise ValueError("candidate kernel and image must be regular files")
        if not 0 < args.kernel.stat().st_size <= 64 * 1024 * 1024:
            raise ValueError("candidate kernel exceeds the stamp inspection limit or is empty")
        stamp = re.search(rb"Build commit=([a-f0-9]{7,40})(-dirty)?\n", args.kernel.read_bytes())
        if not stamp or not args.revision.startswith(stamp[1].decode("ascii")) or bool(stamp[2]) != args.dirty:
            raise ValueError("candidate kernel was built from a different revision or tree state")
        report = {"schema": 1, "profile": row["id"], "profile_sha256": PROFILE["digest"](args.profile),
                  "device": device["device"], "board_revision": device["board_revision"],
                  "firmware_revision": device["firmware_revision"], "revision": args.revision,
                  "working_tree_modified": args.dirty,
                  "kernel_sha256": PROFILE["digest"](args.kernel), "image_sha256": PROFILE["digest"](args.image),
                  "mode": "replay" if args.replay else "hardware"}
        if args.output.exists() or (args.save_uart and (args.save_uart.exists() or args.save_uart.resolve() == args.output.resolve())):
            raise ValueError("result paths must be new and distinct")
        if args.replay:
            with args.replay.open("rb") as stream:
                raw, missing = stream.read(MAX_CAPTURE+1), None
        else:
            if "qemu" in row["id"]:
                raise ValueError("live hardware capture requires a physical board profile")
            raw, missing = capture(device["port"], device["baud"], args.seconds)
        if missing:
            report.update(status="pending", reason=missing)
        else:
            if len(raw) > MAX_CAPTURE:
                raise ValueError("UART capture exceeds its limit")
            report["uart_sha256"] = hashlib.sha256(raw).hexdigest()
            if args.save_uart:
                with args.save_uart.open("xb") as destination:
                    destination.write(raw)
            try:
                report.update(observe(raw, row, args.revision, args.dirty), status="pass")
            except ValueError as error:
                report.update(status="fail", reason=str(error))
        with args.output.open("x", encoding="utf-8") as stream:
            json.dump(report, stream, indent=2)
            stream.write("\n")
        print(f"{row['id']} {report['mode']}: {report['status']}")
        if report["status"] == "fail":
            parser.exit(1)
    except (OSError, TypeError, ValueError, KeyError) as error:
        parser.exit(1, f"Hardware runner: {error}\n")


if __name__ == "__main__":
    main()
