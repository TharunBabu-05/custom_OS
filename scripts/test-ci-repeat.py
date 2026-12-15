"""Repeat named QEMU fixtures, retaining commands, input hashes and per-run evidence."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
GROUPS = {"usb": ("usb-pointer", "usb-hub"), "storage": ("snapshot",)}
KERNEL = ROOT / "build/handoff-test/kernel.bin"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run_case(case, image, compiler, destination, timeout):
    destination.mkdir()
    command = [sys.executable]
    if case == "snapshot":
        command += ["scripts/test-v7-capacity.py", str(image), "--snapshot-only",
                    "--host-compiler", str(compiler)]
    else:
        command += ["scripts/test-qemu-devices.py", "--only", case, "--image", str(image)]
    command += ["--output", str(destination)]
    start = time.monotonic()
    with (destination / "output.log").open("wb") as log, subprocess.Popen(
            command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
            start_new_session=os.name != "nt") as child:
        try:
            result = child.wait(timeout=timeout)
            state = "pass" if result == 0 else "fail"
        except subprocess.TimeoutExpired:
            if os.name == "nt":
                subprocess.run(["taskkill", "/PID", str(child.pid), "/T", "/F"],
                               stdout=log, stderr=subprocess.STDOUT, check=False)
            else:
                import signal
                os.killpg(child.pid, signal.SIGKILL)
            if child.poll() is None:
                child.kill()
            result = child.wait()
            state = "timeout"
    if case != "snapshot":
        (destination / case / "nvme-scratch.img").unlink(missing_ok=True)
        if state == "pass":
            for screenshot in (destination / case).glob("*.ppm"):
                screenshot.unlink()
    record = {"case": case, "status": state, "exit_code": result, "argv": command,
              "timeout_seconds": timeout, "elapsed_seconds": round(time.monotonic() - start, 2),
              "evidence": str(destination)}
    (destination / "result.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(f"{state.upper()} {destination.name}", flush=True)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("group", choices=(*GROUPS, "all"))
    parser.add_argument("image", type=Path)
    parser.add_argument("--host-compiler", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=150)
    parser.add_argument("--match", type=Path, help="Require the same inputs and settings as a prior report")
    args = parser.parse_args()
    if min(args.runs, args.jobs, args.timeout) < 1:
        parser.error("runs, jobs and timeout must be positive")
    cases = GROUPS["usb"] + GROUPS["storage"] if args.group == "all" else GROUPS[args.group]
    if "snapshot" in cases and not args.host_compiler:
        parser.error("the storage group requires --host-compiler")
    image = args.image.resolve(strict=True)
    compiler = args.host_compiler.resolve(strict=True) if args.host_compiler else None
    settings = {"group": args.group, "runs": args.runs, "jobs": args.jobs, "timeout_seconds": args.timeout,
                "seed": None, "image_sha256": sha(image), "kernel_sha256": sha(KERNEL),
                "qemu_version": subprocess.check_output([QEMU, "--version"], text=True).splitlines()[0],
                "compiler_sha256": sha(compiler) if compiler else None}
    if args.match and json.loads(args.match.read_text(encoding="utf-8"))["settings"] != settings:
        parser.error("replay inputs or settings differ from the saved report")
    output = args.output.resolve()
    output.mkdir(parents=True)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = [pool.submit(run_case, case, image, compiler, output / f"{number:02d}-{case}", args.timeout)
                   for number in range(1, args.runs + 1) for case in cases]
        results = [future.result() for future in pending]
    tally = {case: {state: sum(r["case"] == case and r["status"] == state for r in results)
                    for state in ("pass", "fail", "timeout")} for case in cases}
    report = {"settings": settings, "tally": tally, "results": results}
    report["fixture_intact"] = sha(image) == settings["image_sha256"]
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(tally, indent=2))
    return 0 if report["fixture_intact"] and all(r["status"] == "pass" for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
