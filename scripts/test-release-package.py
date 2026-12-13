"""Build each release independently, reopen its ZIP and run acceptance checks."""
import argparse
from contextlib import ExitStack
from contextlib import redirect_stderr, redirect_stdout
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import traceback
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))
CROSS = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
V7 = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
ARCHIVE = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["archive_image"]
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
PACKAGES = {
    "aarch64": "OurOS-QEMU-AArch64-release",
    "riscv64": "OurOS-QEMU-RV64-release",
    "x86_64": "OurOS-QEMU-x86_64-release",
    "pi5": "OurOS-Pi5-header-AB-release",
}
KERNELS = {"aarch64": "kernel.bin", "riscv64": "OurOS-QEMU-RV64.img", "x86_64": "OurOS-QEMU-x86_64.img"}
BASE_CHECKS = ("Build", "ZIP and manifest", *CROSS["CAPABILITIES"], "Offline fsck", "Signed A/B recovery",
               "Physical Pi 5")


def powershell(script, args, log, *, source=None):
    env = os.environ.copy()
    if source is not None:
        env["OUROS_SOURCE_COMMIT"] = source["revision"][:12] + ("-dirty" if source["working_tree_modified"] else "")
    completed = subprocess.run(
        ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", f"scripts/{script}", *args],
        cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    log.write_text(completed.stdout, encoding="utf-8")
    if completed.returncode:
        raise RuntimeError(f"{script} exited {completed.returncode}. See {log}")
    return completed.stdout


def native(command, log):
    with log.open("wb") as output:
        subprocess.run(command, cwd=ROOT, stdout=output, stderr=subprocess.STDOUT, check=True)


def build(target, work, output, checks):
    source_before = MANIFEST["source_snapshot"]()
    archive = output / f"{PACKAGES[target]}.zip"
    if target in ("pi5", "aarch64"):
        powershell("build.ps1", ["-Target", "handoff-test", "-KeepBuildFiles"], output / "kernel-build.log", source=source_before)
        log = powershell("image-rpi5.ps1", ["-Console", "header", "-DataVersion", "5", "-KeepBuildFiles",
                                            "-BuildOnly"], output / "image-build.log", source=source_before)
        source = Path(next(line.removeprefix("IMAGE: ") for line in log.splitlines() if line.startswith("IMAGE: ")))
        # Own this disposable image after the successful builder handoff.
        raw = work / source.name
        shutil.move(source, raw)
        binary = ROOT / "build/handoff-test/kernel.bin"
        elf = binary.with_suffix(".elf")
    else:
        script = "build-riscv64.ps1" if target == "riscv64" else "build-x86_64.ps1"
        powershell(script, ["-Test"], output / "kernel-build.log")
        raw = ROOT / CROSS["DISKS"][target]
        binary = raw.with_name(KERNELS[target])
        elf = raw.with_name("kernel.elf")
    checks["Build"] = "PASS"
    if target == "pi5":
        AB["package"](raw, archive, acceptance=True)
    else:
        disk = work / f"{PACKAGES[target]}-root.img"
        V7["WORKLOAD"]["format_v7"](raw, disk, 32, data_mib=64, path_cow=True)
        ARCHIVE(archive, [elf, binary, disk])
    if source_before != MANIFEST["source_snapshot"]():
        raise RuntimeError("Release inputs changed during the build")
    sidecar = archive.with_suffix(".manifest.json")
    MANIFEST["create"](archive, sidecar, target, source_before)
    return archive, sidecar, binary


def verify_package(target, archive, sidecar, output, compiler, checks, *, pi_test_kernel=None):
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        extracted = Path(scratch)
        record = MANIFEST["verify"](archive, sidecar, target, extracted)
        checks["ZIP and manifest"] = "PASS"
        disk = extracted / record["disk"]
        if target == "pi5":
            AB["verify_acceptance"](disk)
            V7["WORKLOAD"]["fsck"](disk, compiler)
            checks["Offline fsck"] = "PASS"
            if not pi_test_kernel:
                raise ValueError("Pi release checks require a separate AArch64 QEMU test kernel")
            uart = ROOT / "build/handoff-test/release-qemu"
            existing = set(uart.glob("*"))
            try:
                RELEASE["acceptance_suite"](archive, pi_test_kernel, QEMU)
                RELEASE["trial_health_suite"](archive, pi_test_kernel, QEMU)
                RELEASE["rotation_suite"](archive, pi_test_kernel, QEMU)
            finally:
                for directory in set(uart.glob("*")) - existing:
                    for log in directory.glob("*.log"):
                        dest = output / "uart" / directory.name / log.name
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(log, dest)
            checks["Signed A/B recovery"] = "PASS"
        else:
            CROSS["run"](target, disk, output, checks, kernel=extracted / KERNELS[target], v7=True)
            V7["WORKLOAD"]["fsck"](disk, compiler)
            checks["Offline fsck"] = "PASS"
            if target == "x86_64":
                native(["python", "scripts/test-x86-smp-repeat.py", extracted / KERNELS[target], disk,
                        "--logs", output / "smp-uart"],
                       output / "smp-repeat.log")
            elif target == "riscv64":
                native(["python", "scripts/test-riscv64-network.py", QEMU.with_name("qemu-system-riscv64.exe"),
                        extracted / KERNELS[target], ROOT / "build/riscv64-virt"], output / "network.log")


def run_target(args):
    output = args.directory / args.target
    output.mkdir(parents=True, exist_ok=False)
    checks = dict.fromkeys(BASE_CHECKS, "Not run")
    checks["Physical Pi 5"] = "Pending hardware" if args.target == "pi5" else "Not applicable"
    if args.target == "pi5":
        for check in CROSS["CAPABILITIES"]:
            checks[check] = "Requires Pi firmware"
    else:
        checks["Signed A/B recovery"] = "Not supported"
    success = False
    try:
        with (output / "acceptance.log").open("w", encoding="utf-8") as log:
            try:
                with redirect_stdout(log), redirect_stderr(log), tempfile.TemporaryDirectory(dir=output) as directory:
                    archive, manifest, kernel = build(args.target, Path(directory), output, checks)
                    verify_package(args.target, archive, manifest, output, args.host_compiler, checks,
                                   pi_test_kernel=kernel)
            except Exception:
                traceback.print_exc(file=log)
                raise
        success = True
    finally:
        (output / "result.json").write_text(json.dumps({
            "target": args.target, "outcome": "PASS" if success else "FAIL", "checks": checks
        }, indent=2)+"\n", encoding="utf-8")
    print(f"PASS: {args.target} release acceptance. Results in {output}")


def summarize(directory, report):
    columns = {}
    for target in PACKAGES:
        matches = list(directory.glob(f"**/{target}/result.json"))
        if len(matches) > 1:
            raise ValueError(f"duplicate result for {target}")
        columns[target] = json.loads(matches[0].read_text(encoding="utf-8")) if matches else {}
    lines = ["| Release check | " + " | ".join(columns) + " |",
             "| --- | " + " | ".join("---" for _ in columns) + " |"]
    for check in ("Outcome", *BASE_CHECKS):
        values = [r.get("outcome", "Missing") if check == "Outcome" else r.get("checks", {}).get(check, "Not run")
                  for r in columns.values()]
        lines.append(f"| {check} | " + " | ".join(values) + " |")
    text = "\n".join(lines)+"\n"
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(text, encoding="utf-8")
    print(text, end="")
    return all(col.get("outcome") == "PASS" for col in columns.values())


def handoff(directory, output, compiler):
    output.mkdir(parents=True, exist_ok=True)
    with ExitStack() as cleanup:
        packages = {}
        revisions = set()
        for arch, kernel in KERNELS.items():
            scratch = Path(cleanup.enter_context(tempfile.TemporaryDirectory(dir=output)))
            archives = list(directory.glob(f"**/{arch}/{PACKAGES[arch]}.zip"))
            if len(archives) != 1:
                raise ValueError(f"expected one archived {arch} release")
            zip_path = archives[0]
            record = MANIFEST["verify"](zip_path, zip_path.with_suffix(".manifest.json"), arch, scratch)
            revisions.add((record["source"]["revision"], record["source"]["inputs_sha256"]))
            packages[arch] = (scratch / record["disk"], scratch / kernel)
        if len(revisions) != 1:
            raise ValueError("cross-architecture archives came from different sources")
        work = Path(cleanup.enter_context(tempfile.TemporaryDirectory(dir=output)))
        V7["interchange"](packages["aarch64"][0], compiler, output, work, packages)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    target = commands.add_parser("target")
    target.add_argument("target", choices=PACKAGES)
    target.add_argument("--directory", type=Path, required=True)
    target.add_argument("--host-compiler", type=Path, required=True)
    matrix = commands.add_parser("matrix")
    matrix.add_argument("directory", type=Path)
    matrix.add_argument("report", type=Path)
    exchange = commands.add_parser("handoff")
    exchange.add_argument("directory", type=Path)
    exchange.add_argument("output", type=Path)
    exchange.add_argument("--host-compiler", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "target":
        args.directory = args.directory.resolve()
        args.host_compiler = args.host_compiler.resolve(strict=True)
        run_target(args)
    elif args.command == "handoff":
        handoff(args.directory, args.output.resolve(), args.host_compiler.resolve(strict=True))
    elif not summarize(args.directory, args.report):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
