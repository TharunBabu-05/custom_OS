"""Repeat named QEMU fixtures, retaining commands, input hashes and per-run evidence."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
GROUPS = {"usb": ("usb-pointer", "usb-hub"), "storage": ("snapshot",),
          "recovery": ("runtime-recovery",),
          "stream-timing": ("stream",), "tcp-timing": ("tcp-policy",)}
KERNEL = ROOT / "build/handoff-test/kernel.bin"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


@contextmanager
def contention(profile, seed):
    workers = []
    try:
        if profile == "contended":
            for index in range(min(2, os.cpu_count() or 1)):
                workers.append(subprocess.Popen([
                    sys.executable, "-c",
                    "import hashlib,sys; block=int(sys.argv[1]).to_bytes(8,'little')*8192\n"
                    "while True: hashlib.sha256(block).digest()",
                    str(seed + index),
                ]))
        yield len(workers)
    finally:
        for worker in workers:
            if worker.poll() is None:
                worker.kill()
            worker.wait()


@contextmanager
def process_job(child):
    if os.name != "nt":
        yield None
        return
    import ctypes
    from ctypes import wintypes

    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    api.CreateJobObjectW.restype = wintypes.HANDLE
    api.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    api.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    api.CloseHandle.argtypes = [wintypes.HANDLE]
    job = api.CreateJobObjectW(None, None)
    assigned = False
    try:
        if not job or not api.AssignProcessToJobObject(job, int(child._handle)):
            child.kill()
            raise ctypes.WinError(ctypes.get_last_error())
        assigned = True

        def terminate():
            if not api.TerminateJobObject(job, 1):
                raise ctypes.WinError(ctypes.get_last_error())

        yield terminate
    finally:
        if job:
            try:
                if assigned:
                    api.TerminateJobObject(job, 1)
            finally:
                api.CloseHandle(job)


def run_case(case, image, compiler, destination, timeout, profile, seed, fixture_hash):
    destination.mkdir()
    command = [sys.executable]
    if case == "snapshot":
        command += ["scripts/test-v7-capacity.py", str(image), "--snapshot-only",
                    "--host-compiler", str(compiler)]
    elif case == "stream":
        command += ["scripts/test-v7-maintenance.py", str(image), "--only", "large",
                    "--host-compiler", str(compiler)]
    elif case == "runtime-recovery":
        command += ["scripts/test-runtime-recovery.py", str(image), "--cycles", "2"]
    elif case == "tcp-policy":
        command += ["scripts/test-tls13-qemu.py", str(image), "--dns-only"]
    else:
        command += ["scripts/test-qemu-devices.py", "--only", case, "--image", str(image)]
    if case != "tcp-policy":
        command += ["--output", str(destination)]
    env = {**os.environ, "OUROS_QEMU_EVIDENCE": str(destination / "qemu"),
           "OUROS_FIXTURE_SHA256": fixture_hash}
    # Wait for job registration before a Windows test can spawn QEMU.
    launch = command
    if os.name == "nt":
        launch = [sys.executable, "-c",
                  "import runpy,sys; sys.stdin.buffer.read(1); sys.argv=sys.argv[1:]; "
                  "sys.path[0]='scripts'; runpy.run_path(sys.argv[0],run_name='__main__')",
                  *command[1:]]
    start = time.monotonic()
    with contention(profile, seed) as workers, (destination / "output.log").open("wb") as log, subprocess.Popen(
            launch, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, env=env,
            stdin=subprocess.PIPE if os.name == "nt" else None,
            start_new_session=os.name != "nt") as child, process_job(child) as terminate:
        if child.stdin:
            child.stdin.write(b"1")
            child.stdin.close()
        try:
            result = child.wait(timeout=timeout)
            state = "pass" if result == 0 else "fail"
        except subprocess.TimeoutExpired:
            if terminate:
                terminate()
            else:
                import signal
                os.killpg(child.pid, signal.SIGKILL)
            if child.poll() is None:
                child.kill()
            result = child.wait()
            state = "timeout"
    if state == "timeout":
        for path in (destination / "qemu").glob("*/result.json"):
            evidence = json.loads(path.read_text(encoding="utf-8"))
            if evidence["status"] in ("starting", "running"):
                evidence["status"] = "host timeout"
                path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    if case in GROUPS["usb"]:
        (destination / case / "nvme-scratch.img").unlink(missing_ok=True)
        if state == "pass":
            for screenshot in (destination / case).glob("*.ppm"):
                screenshot.unlink()
    record = {"case": case, "status": state, "exit_code": result, "argv": command,
              "timeout_seconds": timeout, "elapsed_seconds": round(time.monotonic() - start, 2),
              "profile": profile, "seed": seed, "contention_workers": workers,
              "evidence": str(destination)}
    (destination / "result.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    message = f"{state.upper()} {destination.name} (exit {result}, {record['elapsed_seconds']}s)"
    if state != "pass":
        tail = (destination / "output.log").read_text(encoding="utf-8", errors="replace").splitlines()[-55:]
        message += "\n" + "\n".join("  " + line for line in tail)
    print(message, flush=True)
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
    parser.add_argument("--seed", type=int, default=166)
    args = parser.parse_args()
    if min(args.runs, args.jobs, args.timeout) < 1:
        parser.error("runs, jobs and timeout must be positive")
    cases = GROUPS["usb"] + GROUPS["storage"] + GROUPS["recovery"] if args.group == "all" else GROUPS[args.group]
    timing = args.group.endswith("-timing")
    if timing and args.jobs != 1:
        parser.error("timing profiles require sequential execution")
    if args.seed < 0 or args.seed >= 2**64 - args.runs - 1:
        parser.error("seed is outside the supported range")
    if any(case in ("snapshot", "stream") for case in cases) and not args.host_compiler:
        parser.error("the storage group requires --host-compiler")
    image = args.image.resolve(strict=True)
    compiler = args.host_compiler.resolve(strict=True) if args.host_compiler else None
    def input_hash():
        if image.is_file():
            return sha(image)
        inventory = {item.name: sha(item) for item in sorted(image.iterdir()) if item.is_file()}
        return hashlib.sha256(json.dumps(inventory, sort_keys=True).encode()).hexdigest()

    original = input_hash()
    source_snapshot = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))["source_snapshot"]
    source = source_snapshot()
    settings = {"group": args.group, "runs": args.runs, "jobs": args.jobs, "timeout_seconds": args.timeout,
                "seed": args.seed if timing else None, "image_sha256": original, "kernel_sha256": sha(KERNEL),
                "qemu_version": subprocess.check_output([QEMU, "--version"], text=True).splitlines()[0],
                "compiler_sha256": sha(compiler) if compiler else None, "source": source,
                "qemu_sha256": sha(QEMU), "host_cpus": os.cpu_count()}
    if args.match and json.loads(args.match.read_text(encoding="utf-8"))["settings"] != settings:
        parser.error("replay inputs or settings differ from the saved report")
    output = args.output.resolve()
    output.mkdir(parents=True)
    profiles = ("idle", "contended") if timing else ("idle",)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = []
        for number in range(1, args.runs + 1):
            for case in cases:
                for profile in profiles:
                    destination = output / (f"{number:02d}-{case}-{profile}" if timing else f"{number:02d}-{case}")
                    future = pool.submit(run_case, case, image, compiler, destination,
                                         args.timeout, profile, args.seed + number - 1, original)
                    pending.append((future, case, profile, destination))
        results = []
        for future, case, profile, destination in pending:
            try:
                results.append(future.result())
            except Exception as error:
                record = {"case": case, "profile": profile, "status": "fail", "exit_code": None,
                          "error": str(error), "evidence": str(destination)}
                results.append(record)
                destination.mkdir(exist_ok=True)
                (destination / "result.json").write_text(json.dumps(record, indent=2)+"\n", encoding="utf-8")
    tally = {case: {state: sum(r["case"] == case and r["status"] == state for r in results)
                    for state in ("pass", "fail", "timeout")} for case in cases}
    profile_tally = {profile: {state: sum(r["profile"] == profile and r["status"] == state for r in results)
                               for state in ("pass", "fail", "timeout")} for profile in profiles}
    report = {"settings": settings, "tally": tally, "profile_tally": profile_tally, "results": results}
    report["fixture_intact"] = input_hash() == original
    report["source_intact"] = source_snapshot() == source and sha(KERNEL) == settings["kernel_sha256"] and sha(QEMU) == settings["qemu_sha256"]
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(tally, indent=2))
    return 0 if report["fixture_intact"] and report["source_intact"] and all(r["status"] == "pass" for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
