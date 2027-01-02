"""Build each release independently, reopen its ZIP and run acceptance checks."""
import argparse
from contextlib import ExitStack
from contextlib import redirect_stderr, redirect_stdout
from datetime import datetime, timezone
import hashlib
import json
import re
import statistics
import sys
import os
import time
from http.server import ThreadingHTTPServer
from threading import Thread
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import traceback
from zipfile import ZipFile
import release_diagnostics
from benchmark_profile import profile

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
               "Descriptor readiness", "Shared mapping durability", "Staged signed install",
               "Prior release upgrade", "I/O baseline", "Backup restore", "OurHV operations", "Physical Pi 5")


def powershell(script, args, log, *, source=None):
    env = os.environ.copy()
    if source is not None:
        env["OUROS_SOURCE_COMMIT"] = source["revision"][:12] + ("-dirty" if source["working_tree_modified"] else "")
    release_diagnostics.run(
        ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", f"scripts/{script}", *args],
        log, cwd=ROOT, env=env)
    return log.read_text(encoding="utf-8", errors="replace")


def native(command, log):
    release_diagnostics.run(command, log, cwd=ROOT)


def prepare_boot(target, disk, work, source):
    arch = "aarch64" if target == "pi5" else target
    sdk = runpy.run_path(str(ROOT / "scripts/build-sdk.py"))
    output = work / "bench-sdk"
    hashes = sdk["populate"](output, (arch,))
    if arch == "aarch64":
        cc = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"))
        linker = cc.with_name("aarch64-none-elf-ld.exe")
        profile = {"kernel": "handoff-test", "image": ["header", "DataVersion=5", "BuildOnly", "OurHVGuest"],
                   "compiler": "Gcc", "layout": "signed A/B" if target == "pi5" else "checked v7"}
    else:
        cc = Path(os.environ.get("OUROS_CLANG", ROOT / ".dist/msys-clang/clang64/bin/clang.exe"))
        linker = cc.with_name("ld.lld.exe")
        if not linker.is_file():
            linker = Path(shutil.which("ld.lld") or linker)
        profile = {"kernel": arch + "-virt", "compiler": "Clang", "layout": "checked v7"}
    probe = work / "ACCEPTIO.ELF"
    native([sys.executable, output / "build.py", "--target", arch, "--cc", cc, "-o", probe,
            ROOT / "tests/release_io.c"], work.parent / "probe-build.log")
    record = {
        "target": target, "source": source, "profile": profile,
        "toolchain": {role: {"name": tool.name, "sha256": MANIFEST["sha"](tool),
                             "version": subprocess.check_output([tool, "--version"], text=True).splitlines()[0]}
                      for role, tool in (("compiler", cc), ("linker", linker))},
        "sdk": {"architecture": arch, "version": MANIFEST["SDK_VERSION"],
                "syscall_abi": MANIFEST["SYSCALL_ABI"], "projection_sha256": MANIFEST["sdk_projection"](hashes, arch)},
    }
    add_boot_files(disk, {MANIFEST["SDK_MARKER"]: MANIFEST["sdk_marker"](arch),
                         MANIFEST["BUILD_RECORD"]: json.dumps(record, sort_keys=True).encode("ascii"),
                         b"ACCEPTIOELF": probe.read_bytes()})


def add_boot_files(disk, files):
    with disk.open("r+b") as stream:
        start, length = AB["struct"].unpack_from("<II", AB["read"](stream, 0), 454)
        boot = AB["Fat"](stream, start, length)
        for name, contents in files.items():
            boot.add_file(name, contents)


def tls_samples(target, disk, kernel, output):
    if target == "x86_64":
        return {"status": "No HTTPS client in this release"}
    fixture = runpy.run_path(str(ROOT / "scripts/test-riscv64-network.py"))
    qemu = QEMU.with_name(f"qemu-system-{target}.exe")
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        context, cert = fixture["certificates"](work)
        tls_disk = work / "tls-bench.img"
        shutil.copyfile(disk, tls_disk)
        add_boot_files(tls_disk, {b"QTESTRCADER": cert.read_bytes()})
        samples = []

        class TimedPeer(ThreadingHTTPServer):
            def get_request(self):
                stream, address = super().get_request()
                stream.settimeout(15)
                started = time.perf_counter_ns()
                try:
                    peer = context.wrap_socket(stream, server_side=True)
                except OSError:
                    stream.close()
                    raise
                samples.append((time.perf_counter_ns()-started)//1000)
                return peer, address

        with TimedPeer(("127.0.0.1", 0), fixture["Handler"]) as server:
            runner = Thread(target=server.serve_forever, daemon=True)
            runner.start()
            try:
                log = output / "tls-baseline.log"
                guest = (CROSS["start"](target, tls_disk, log, kernel) if target == "aarch64"
                         else fixture["guest"](qemu, kernel, tls_disk, log))
                with guest:
                    if target == "aarch64":
                        guest.boot(data_expected="/data: OurFS v7", net=True)
                        utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                        guest.expect(f"utc set {utc}", "UTC")
                        guest.expect("appshell", "OurOS EL0 shell")
                    else:
                        guest.wait("OurOS EL0 shell")
                    address = "10.0.2.2" if target == "aarch64" else fixture["GUEST_HOST"]
                    for _ in range(3):
                        guest.app(f"run /boot/HTTPGET.ELF {address} {server.server_port} "
                                  f"{fixture['NAME']} /check 1 /boot/QTESTRCA.DER",
                                  re.escape(fixture["BODY"].decode().strip()), timeout=40)
                    CROSS["stop"](guest, target)
            finally:
                server.shutdown()
                runner.join()
    if len(samples) != 3 or min(samples) <= 0:
        raise RuntimeError(f"expected three successful TLS handshakes, got {samples}")
    return {"operations": 3, "samples_us": samples, "median_us": statistics.median(samples),
            "spread_us": max(samples)-min(samples), "clock": "host TLS peer, accept through handshake"}


def benchmark(target, disk, output, kernel, record):
    counts = {"v7-positioned-write" if target == "aarch64" else "v7-whole-file-write":
              (24, 384 if target == "aarch64" else 12288),
              "v7-read": (64, 32768), "scheduler-child-roundtrip": (8, 0), "tcp-loopback": (64, 32768)}
    samples = {name: [] for name in counts}
    started = time.perf_counter_ns()
    with CROSS["start"](target, disk, output / "io-baseline.log", kernel, network=True) as guest:
        memory = guest.wait(r"^PLATFORM_MEMORY_V1 managed_bytes=(0x[0-9a-f]+) allocated_bytes=(0x[0-9a-f]+)$", 60)
        boot_us = (time.perf_counter_ns() - started) // 1000
        managed, allocated = (int(value, 16) for value in memory.groups())
        if not 0 < allocated <= managed:
            raise RuntimeError("invalid initial allocator footprint")
        environment = profile(guest.command, (ROOT / "tests/release_io.c", Path(__file__), ROOT / "scripts/test-cross-arch.py"))
        if target == "aarch64":
            guest.boot(data_expected="/data: OurFS v7", net=True)
            guest.expect("appshell", "OurOS EL0 shell")
        else:
            CROSS["shell"](guest, target, True)
        for _ in range(3):
            guest.send("run /boot/ACCEPTIO.ELF")
            for name, (count, amount) in counts.items():
                row = guest.wait(rf"^ACCEPTBENCH {name} (\d+) (\d+) (\d+)$")
                first, second, elapsed = map(int, row.groups())
                if (first, second) != (count, amount) or elapsed <= 0:
                    raise RuntimeError(f"invalid baseline counters: {row.string}")
                samples[name].append(elapsed)
            guest.wait(r"^child exit=0$")
        CROSS["stop"](guest, target)
    metrics = {name: {"operations": counts[name][0],
                      "bytes": counts[name][1],
                      "samples_us": values, "median_us": statistics.median(values),
                      "spread_us": max(values)-min(values)} for name, values in samples.items()}
    for metric in metrics.values():
        if metric["bytes"]:
            metric["bytes_per_second"] = round(metric["bytes"] * 1_000_000 / metric["median_us"])
    metrics["boot-to-platform-snapshot"] = {"median_us": boot_us, "samples_us": [boot_us],
                                            "clock": "host process launch to UART allocator snapshot"}
    metrics["idle-allocated-memory"] = {"median_bytes": allocated, "samples_bytes": [allocated],
                                        "managed_bytes": managed}
    metrics["power"] = {"status": "unavailable: QEMU reference has no physical power meter"}
    report = {"target": target, "benchmark_version": 3, "revision": record["source"]["revision"],
              "environment": environment,
              "archive_sha256": record["archive"]["sha256"],
              "inputs_sha256": record["source"]["inputs_sha256"], "cpus": 1 if target == "aarch64" else 2,
              "qemu": environment["qemu"], "metrics": metrics,
              "positioned_write": "supported" if target == "aarch64" else "unsupported; measured replacement",
              "tls_handshake": tls_samples(target, disk, kernel, output)}
    (output / "io-baseline.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")


PRIOR = {
    "aarch64": "OurOS-QEMU-AArch64-sdk-delivery",
    "riscv64": "OurOS-QEMU-RV64-release",
    "x86_64": "OurOS-QEMU-x86_64-release",
}


def prior_upgrade(target, candidate, kernel, output, compiler):
    previous = ROOT / "image_files" / (PRIOR[target] + ".zip")
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        record = MANIFEST["verify"](previous, previous.with_suffix(".manifest.json"), target, work)
        disk = work / record["disk"]
        rollback = work / "rollback-source.img"
        shutil.copyfile(disk, rollback)
        file_name = "upgrade-sentinel"
        content = f"prior-release-persistence-{target}"
        old_kernel = work / KERNELS[target]

        def verify_populated(guest):
            guest.send("appterm 30 /boot/LOGIN.ELF migration")
            time.sleep(1)
            guest.expect("migration-fixture", "Authenticated session.")
            guest.wait("OurOS EL0 shell")
            guest.app("run /data/ported.elf", "Hello from an OurOS EL0 application")
            guest.expect("cat /data/migration.cfg", "^saved-setting$")
            guest.expect("cat /data/net-profile", "^qemu$")
            guest.expect("exit", "App resources restored")
            guest.expect("appshell", "OurOS EL0 shell")

        # The immutable previous AArch64 kernel has a short USB flush deadline.
        # Keep write-through I/O and use instruction-count time for the
        # migration correctness check so host scheduling cannot consume that
        # guest deadline while QEMU is descheduled.
        transport = ({"drive_cache": "writethrough", "serial_socket": True, "icount_shift": 0}
                     if target == "aarch64" else {})
        with CROSS["start"](target, disk, output / "prior-boot.log", old_kernel, **transport) as guest:
            CROSS["shell"](guest, target, True)
            guest.expect(f"write /data/{file_name} {content} && echo prior-saved", r"^prior-saved$")
            if target == "aarch64":
                guest.app(f"run /boot/OSCTL.ELF chmod 640 /data/{file_name}")
                guest.app(f"run /boot/OSCTL.ELF chown 1234 456 /data/{file_name}")
                guest.expect("cp /boot/HELLO.ELF /data/ported.elf && echo installed", "^installed$")
                guest.expect("write /data/migration.cfg saved-setting && echo config-saved", "^config-saved$")
                guest.expect("write /data/net-profile qemu && echo network-saved", "^network-saved$")
                guest.expect("exit", "App resources restored")
                guest.send("accountadd migration 1250 1250 15")
                time.sleep(0.5)
                guest.send("migration-fixture")
                time.sleep(0.5)
                guest.expect("migration-fixture", "Account added.")
                verify_populated(guest)
            guest.expect("sync && echo durable", r"^durable$")
            CROSS["stop"](guest, target)
        original, ownership = V7["read_file"](disk, file_name)
        if original != content.encode("ascii") or (target == "aarch64" and ownership != (0o1640, 1234, 456)):
            raise RuntimeError("prior release did not persist expected data and ownership")
        expected = hashlib.sha256(original).hexdigest()
        V7["boot_partition"](candidate, disk)
        with CROSS["start"](target, disk, output / "upgraded-boot.log", kernel, **transport) as guest:
            CROSS["shell"](guest, target, True)
            guest.expect(f"cat /data/{file_name}", rf"^{content}(?:\s*user:.*)?$")
            if target == "aarch64":
                guest.expect(f"sha256 /data/{file_name}", rf"^{expected}  /data/{file_name}$")
                guest.expect("exit", "App resources restored")
                verify_populated(guest)
            CROSS["stop"](guest, target)
        V7["boot_partition"](rollback, disk)
        with CROSS["start"](target, disk, output / "rollback-boot.log", old_kernel, **transport) as guest:
            CROSS["shell"](guest, target, True)
            guest.expect(f"cat /data/{file_name}", rf"^{content}(?:\s*user:.*)?$")
            if target == "aarch64":
                guest.expect("exit", "App resources restored")
                verify_populated(guest)
            CROSS["stop"](guest, target)
        after, attrs = V7["read_file"](disk, file_name)
        if hashlib.sha256(after).hexdigest() != expected or attrs != ownership:
            raise RuntimeError("upgraded release changed prior data or ownership")
        V7["WORKLOAD"]["fsck"](disk, compiler)
    print(f"PASS: {target} upgrade and rollback to {previous.name} preserved prior data and ownership")


def aarch_capabilities(disk, kernel, output, checks):
    with CROSS["start"]("aarch64", disk, output / "capabilities.log", kernel) as guest:
        CROSS["shell"](guest, "aarch64", True)
        guest.app("run /boot/LOCALCHK.ELF poll", "PASS: mixed poll array")
        checks["Descriptor readiness"] = "PASS"
        guest.send("run /boot/FSCHK.ELF v7-map-msync")
        guest.wait("PASS: v7 mapped update durable")
        guest.process.kill()
    with CROSS["start"]("aarch64", disk, output / "capabilities-reopen.log", kernel) as guest:
        CROSS["shell"](guest, "aarch64", True)
        mapped = hashlib.sha256(b"durable".ljust(4096,b"\0")).hexdigest()
        guest.expect("sha256 /data/mapped", rf"^{mapped}  /data/mapped$")
        checks["Shared mapping durability"] = "PASS"
        CROSS["stop"](guest, "aarch64")
    with ZipFile(ROOT / "image_files/OurOS-inih-r62.zip") as archive:
        repo = archive.read("SDKREPO.OPR")
        pin = archive.read("TRUST.TXT").decode("ascii").strip()
    if not re.fullmatch(r"[0-9a-f]{64}", pin):
        raise ValueError("invalid deployment fixture pin")
    add_boot_files(disk, {b"SDKREPO OPR": repo})
    with CROSS["start"]("aarch64", disk, output / "staged-install.log", kernel) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect(f"pkgtrust {pin}", "Package signing key pinned")
        guest.expect("pkgtrust save", "Package trust store saved")
        guest.expect("pkginstall /boot/SDKREPO.OPR inidump 1", "Package ready inidump 1")
        guest.expect("pkginstallcut 2 /boot/SDKREPO.OPR inidump 2", "Package cut point 2")
        guest.process.kill()
    with CROSS["start"]("aarch64", disk, output / "staged-install-reopen.log", kernel) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("pkglist", r"^inidump 1$")
        guest.expect("pkginstall /boot/SDKREPO.OPR inidump 2", "Package ready inidump 2")
        guest.expect("pkglist", r"^inidump 2$")
        guest.poweroff()
    checks["Staged signed install"] = "PASS"


def build(target, work, output, checks, *, smoke=True):
    source_before = MANIFEST["source_snapshot"]()
    archive = output / f"{PACKAGES[target]}.zip"
    if target in ("pi5", "aarch64"):
        powershell("build.ps1", ["-Target", "handoff-test", "-KeepBuildFiles"], output / "kernel-build.log", source=source_before)
        log = powershell("image-rpi5.ps1", ["-Console", "header", "-DataVersion", "5", "-KeepBuildFiles",
                                            "-BuildOnly", "-OurHVGuest"], output / "image-build.log", source=source_before)
        source = Path(next(line.removeprefix("IMAGE: ") for line in log.splitlines() if line.startswith("IMAGE: ")))
        # Own this disposable image after the successful builder handoff.
        raw = work / source.name
        shutil.move(source, raw)
        binary = ROOT / "build/handoff-test/kernel.bin"
        elf = binary.with_suffix(".elf")
    else:
        script = "build-riscv64.ps1" if target == "riscv64" else "build-x86_64.ps1"
        powershell(script, ["-Test"] if smoke else [], output / "kernel-build.log", source=source_before)
        raw = ROOT / CROSS["DISKS"][target]
        binary = raw.with_name(KERNELS[target])
        elf = raw.with_name("kernel.elf")
    checks["Build"] = "PASS"
    if target == "pi5":
        prepare_boot(target, raw, work, source_before)
        AB["package"](raw, archive, acceptance=True)
    else:
        disk = work / f"{PACKAGES[target]}-root.img"
        V7["WORKLOAD"]["format_v7"](raw, disk, 32, data_mib=64, path_cow=True)
        prepare_boot(target, disk, work, source_before)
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
        if record["schema"] != 3:
            raise ValueError("new release requires boot SDK inventory")
        checks["ZIP and manifest"] = "PASS"
        disk = extracted / record["disk"]
        backups = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))
        saved, restored = extracted / "backup.zip", extracted / "restored.img"
        backups["backup"](disk, saved, compiler)
        backups["restore"](saved, restored, compiler)
        if MANIFEST["sha"](restored) != record["payloads"][record["disk"]]["sha256"]:
            raise RuntimeError("Backup restore did not reproduce the packaged disk")
        restored.unlink()
        saved.unlink()
        checks["Backup restore"] = "PASS"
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
            installer = runpy.run_path(str(ROOT / "scripts/test-pi5-installation.py"))
            installer["rehearsal"](archive, sidecar, compiler, pi_test_kernel, output / "guided-installation")
            checks["Signed A/B recovery"] = "PASS"
        else:
            kernel = extracted / KERNELS[target]
            marker = "OurOS: RV64 shared process, syscall and VFS core" if target == "riscv64" else None
            CROSS["run"](target, disk, output, checks, kernel=kernel, v7=True, boot_marker=marker)
            if target == "aarch64":
                aarch_capabilities(disk, kernel, output, checks)
                hv = runpy.run_path(str(ROOT / "scripts/test-ourhv-qemu.py"))
                hv["operations"](disk, kernel, QEMU, output / "ourhv-operations")
                checks["OurHV operations"] = "PASS"
            elif target == "riscv64":
                rv = runpy.run_path(str(ROOT / "scripts/test-riscv64-network.py"))
                qemu = QEMU.with_name("qemu-system-riscv64.exe")
                with rv["guest"](qemu, kernel, disk, output / "readiness.log") as guest:
                    guest.wait("OurOS EL0 shell")
                    guest.app("run /boot/RVMAP.ELF", "PASS: RV64 shared anonymous fork and private COW.")
                    guest.app("run /boot/RVSMP.ELF", "PASS: RV64 pipeline byte parity, backpressure, early close and timeout.")
                    guest.app("run /boot/RVTCP.ELF", "PASS: RV64 TCP loopback, numbered readiness")
                    guest.send("echo p | /boot/MIXPOLL.ELF")
                    for marker in ("PASS: descriptor mixed-file-pipe-socket and duplicate rows.",
                                   "PASS: descriptor timeout and TCP half-close.",
                                   "PASS: descriptor close and clean slot reuse.",
                                   "PASS: descriptor pipe EOF after writer teardown."):
                        guest.wait(marker)
                    guest.wait(r"^pipeline exit=0$")
                    CROSS["stop"](guest, target)
                checks["Descriptor readiness"] = "PASS (TCP, pipe, file)"
            else:
                wire = (output / "kernel-build.log").read_text(encoding="utf-8")
                if "PASS: x86_64 EL0 UDP and TCP sockets verified." not in wire:
                    raise RuntimeError("missing x86_64 socket readiness proof")
                checks["Descriptor readiness"] = "PASS (socket event smoke)"
            if target != "aarch64":
                checks["Shared mapping durability"] = "Not supported"
                checks["Staged signed install"] = "Not supported"
            benchmark(target, disk, output, kernel, record)
            checks["I/O baseline"] = "PASS"
            prior_upgrade(target, disk, kernel, output, compiler)
            checks["Prior release upgrade"] = "PASS"
            installation = runpy.run_path(str(ROOT / "scripts/test-platform-installation.py"))
            installation["rehearsal"](target, archive, sidecar, kernel, compiler, output / "guided-installation")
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
    if args.target != "aarch64":
        checks["OurHV operations"] = "QEMU AArch64 target only"
    if args.target == "pi5":
        checks["Prior release upgrade"] = "Covered by signed A/B recovery"
        checks["I/O baseline"] = "QEMU target only"
        for check in (*CROSS["CAPABILITIES"], "Descriptor readiness", "Shared mapping durability", "Staged signed install"):
            checks[check] = "Requires Pi firmware"
    else:
        checks["Signed A/B recovery"] = "Not supported"
    success = False
    evidence = {}
    stage = "build"
    os.environ["OUROS_RELEASE_COMMANDS"] = str(output / "commands.jsonl")
    try:
        with (output / "acceptance.log").open("w", encoding="utf-8") as log:
            try:
                with redirect_stdout(log), redirect_stderr(log), tempfile.TemporaryDirectory(dir=output) as directory:
                    archive, manifest, kernel = build(args.target, Path(directory), output, checks)
                    record = json.loads(manifest.read_text(encoding="utf-8"))
                    evidence = {"source": record["source"], "archive": record["archive"],
                                "manifest_sha256": MANIFEST["sha"](manifest)}
                    stage = "acceptance"
                    verify_package(args.target, archive, manifest, output, args.host_compiler, checks,
                                   pi_test_kernel=kernel)
            except Exception as error:
                traceback.print_exc(file=log)
                if isinstance(error, release_diagnostics.GuestBootError):
                    stage = "boot"
                release_diagnostics.failure(output, args.target, stage, error)
                raise
        success = True
    finally:
        os.environ.pop("OUROS_RELEASE_COMMANDS", None)
        (output / "result.json").write_text(json.dumps({
            "target": args.target, "outcome": "PASS" if success else "FAIL", "checks": checks, **evidence
        }, indent=2)+"\n", encoding="utf-8")
    print(f"PASS: {args.target} release acceptance. Results in {output}")


def summarize(directory, report, require_qualification=False):
    columns = {}
    for target in PACKAGES:
        matches = list(directory.glob(f"**/{target}/result.json"))
        if len(matches) > 1:
            raise ValueError(f"duplicate result for {target}")
        columns[target] = json.loads(matches[0].read_text(encoding="utf-8")) if matches else {}
    lines = ["| Release check | " + " | ".join(columns) + " |",
             "| --- | " + " | ".join("---" for _ in columns) + " |"]
    for check in ("Image acceptance", *BASE_CHECKS):
        values = [r.get("outcome", "Missing") if check == "Image acceptance" else r.get("checks", {}).get(check, "Not run")
                  for r in columns.values()]
        lines.append(f"| {check} | " + " | ".join(values) + " |")
    qualified = {target: row.get("outcome") == "PASS" for target, row in columns.items()}
    if require_qualification:
        paths = list(directory.glob("**/aarch64/qualification.json"))
        if len(paths) > 1:
            raise ValueError("duplicate AArch64 application qualification")
        checks = json.loads(paths[0].read_text(encoding="utf-8")) if paths else {}
        for name in ("SDK build", "Signed application delivery", "zlib build", "Signed zlib service",
                     "Three-target SDK contract", "Portable application profile"):
            state = checks.get(name) or "missing"
            qualified["aarch64"] &= state == "success"
            lines.append(f"| {name} | {state} | Not required | Not required | Not required |")
        lines.append("| Release qualification | " + " | ".join(
            "PASS" if result else "Unqualified" for result in qualified.values()) + " |")
    text = "\n".join(lines)+"\n"
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(text, encoding="utf-8")
    print(text, end="")
    return all(qualified.values())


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
    package = commands.add_parser("package")
    package.add_argument("target", choices=PACKAGES)
    package.add_argument("--directory", type=Path, required=True)
    migration = commands.add_parser("migration")
    migration.add_argument("target", choices=PRIOR)
    migration.add_argument("disk", type=Path)
    migration.add_argument("kernel", type=Path)
    migration.add_argument("--host-compiler", type=Path, required=True)
    migration.add_argument("--output", type=Path, required=True)
    matrix = commands.add_parser("matrix")
    matrix.add_argument("directory", type=Path)
    matrix.add_argument("report", type=Path)
    matrix.add_argument("--require-qualification", action="store_true")
    exchange = commands.add_parser("handoff")
    exchange.add_argument("directory", type=Path)
    exchange.add_argument("output", type=Path)
    exchange.add_argument("--host-compiler", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "target":
        args.directory = args.directory.resolve()
        args.host_compiler = args.host_compiler.resolve(strict=True)
        run_target(args)
    elif args.command == "package":
        output = (args.directory / args.target).resolve()
        output.mkdir(parents=True, exist_ok=False)
        with tempfile.TemporaryDirectory(dir=output) as tmp:
            archive, manifest, _ = build(args.target, Path(tmp), output, {}, smoke=False)
        with tempfile.TemporaryDirectory(dir=output) as tmp:
            MANIFEST["verify"](archive, manifest, args.target, Path(tmp))
    elif args.command == "migration":
        args.output.mkdir(parents=True, exist_ok=True)
        prior_upgrade(args.target, args.disk.resolve(), args.kernel.resolve(), args.output.resolve(),
                      args.host_compiler.resolve(strict=True))
    elif args.command == "handoff":
        handoff(args.directory, args.output.resolve(), args.host_compiler.resolve(strict=True))
    elif not summarize(args.directory, args.report, args.require_qualification):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
