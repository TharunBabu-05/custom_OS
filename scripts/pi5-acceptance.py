"""Bind Pi 5 hardware evidence and an offline replay to one release archive."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import platform
import runpy
import shutil
import subprocess
import tempfile
from zipfile import BadZipFile

SCRIPTS = Path(__file__).resolve().parent
ROOT = SCRIPTS.parent
MANIFEST = runpy.run_path(str(SCRIPTS / "release-manifest.py"))
PROOF = runpy.run_path(str(SCRIPTS / "pi5-release-proof.py"))
PLATFORM = runpy.run_path(str(SCRIPTS / "verify-p2-platform.py"))
BOARD_REVISION = r"[0-9a-f]{4,8}"


def host_id():
    return hashlib.sha256(platform.node().strip().lower().encode()).hexdigest()


def identity(release):
    return {
        "archive": release["archive"],
        "image": {"name": release["disk"], "sha256": release["payloads"][release["disk"]]["sha256"]},
        "boot_kernels": release["boot_kernels"],
        "source": release["source"],
    }


def bind_uart(capture, release, revision, boots):
    """Require firmware and mounted-kernel evidence on every recorded boot."""
    body = "\n".join(PROOF["uart_lines"](capture))
    logs = re.split(r"(?m)^(?=OurOS: AArch64 kernel booted$)", body)
    if len(logs) != boots + 1:
        raise ValueError(f"expected {boots} complete kernel boots")
    result = []
    for index, (preamble, log) in enumerate(zip(logs, logs[1:]), 1):
        records = re.findall(rf"(?im)\bboardrev ({BOARD_REVISION})\b", preamble)
        if not records or records[-1].lower() != revision:
            raise ValueError(f"boot {index}: firmware board revision differs or is missing")
        source = release["source"]
        stamps = re.findall(r"(?m)^Build commit=([a-f0-9]{7,40})(-dirty)?$", log)
        if (len(stamps) != 1 or not source["revision"].startswith(stamps[0][0]) or
                bool(stamps[0][1]) != source["working_tree_modified"]):
            raise ValueError(f"boot {index}: build stamp differs")
        if (not re.search(r"(?m)^Board=rpi5-header entered EL[12] running EL1$", log) or
                "Firmware boot source: USB mass storage." not in log):
            raise ValueError(f"boot {index}: missing Pi 5 USB boot identity")
        blocks = PROOF["scan"](log)
        observed = []
        for partition, digest in release["boot_kernels"].items():
            try:
                at = PROOF["step"](blocks, -1, len(blocks), "bootslot",
                                   rf"^Firmware boot partition={partition} tryboot=[01]\b",
                                   rf"^Mounted /boot partition={partition} source=firmware$")
                PROOF["step"](blocks, at, len(blocks), rf"sha256 /boot/OUROS\.IMG {digest}",
                              rf"^{digest}  /boot/OUROS\.IMG$")
            except ValueError:
                continue
            observed.append({"partition": partition, "kernel_sha256": digest})
        if len(observed) != 1:
            raise ValueError(f"boot {index}: firmware partition and kernel hash do not identify the release")
        result.extend(observed)
    return result


def files(paths):
    return [{"name": path.name, "sha256": MANIFEST["sha"](path)} for path in paths]


def qualify(args, release):
    read = PROOF["read"]
    candidate = identity(release)
    readback = files([args.flash_readback])[0]
    if readback["sha256"] != candidate["image"]["sha256"]:
        raise ValueError("pre-boot flash readback differs from the release disk image")
    report = {"candidate": candidate, "flash_readback": readback, "board_revision": args.board_revision,
              "boot_transport": "USB mass storage", "peripherals": args.peripheral, "checks": {}}
    checks = report["checks"]
    if args.ab:
        capture = read(args.ab)
        boots = bind_uart(capture, release, args.board_revision, 5)
        sentinel = PROOF["verify_lifecycle"](capture, release, PROOF["SENTINEL"])
        checks["207"] = {"status": "PASS", "evidence": files([args.ab]), "boots": boots,
                         "sentinel_sha256": sentinel}
    if args.cut:
        first, second = map(read, (args.cut, args.reboot))
        boots = [*bind_uart(first, release, args.board_revision, 1),
                 *bind_uart(second, release, args.board_revision, 1)]
        PLATFORM["storage"](first, second, args.medium, require_cleanup=True)
        PLATFORM["offline_fsck"](args.spare_image, args.host_compiler)
        checks["208"] = {"status": "PASS", "medium": args.medium, "device": args.device,
                         "evidence": files([args.cut, args.reboot, args.spare_image]), "boots": boots}
    if args.hdmi:
        capture = read(args.hdmi)
        boots = bind_uart(capture, release, args.board_revision, 1)
        PLATFORM["hdmi"](capture, require_input=True)
        blocks = PROOF["scan"](capture)
        off = PROOF["step"](blocks, -1, len(blocks), "desktop off")
        PROOF["step"](blocks, off, len(blocks), "storagetest", r"^PASS: read-only storage sectors=512\b")
        if not args.visual.is_file() or not args.visual.stat().st_size:
            raise ValueError("missing HDMI recording")
        checks["209"] = {"status": "PASS" if args.reviewed_resize else "PENDING VISUAL REVIEW",
                         "evidence": files([args.hdmi, args.visual]), "boots": boots}
    checks["206"] = {"status": "PASS" if checks else "PENDING UART"}
    for task in ("207", "208", "209"):
        checks.setdefault(task, {"status": "PENDING HARDWARE"})
    report["verdict"] = ("PHYSICAL CHECKS PASSED" if all(row["status"] == "PASS" for row in checks.values())
                         else "PHYSICAL CHECKS INCOMPLETE")
    return report


def replay(args, output):
    """Use transported artifacts and a fresh directory, without rebuilding the release."""
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        work = Path(temporary)
        archive = Path(shutil.copy2(args.archive, work / args.archive.name))
        manifest = Path(shutil.copy2(args.manifest, work / args.manifest.name))
        release = MANIFEST["verify"](archive, manifest, "pi5", work)
        disk = work / release["disk"]
        ab = runpy.run_path(str(SCRIPTS / "image-rpi5-ab.py"))
        ab["verify_acceptance"](disk)
        backup = runpy.run_path(str(SCRIPTS / "backup-v7.py"))
        saved, restored = work / "backup.zip", work / "restored.img"
        backup["backup"](disk, saved, args.host_compiler)
        backup["restore"](saved, restored, args.host_compiler)
        candidate = identity(release)
        restored_sha = MANIFEST["sha"](restored)
        if restored_sha != candidate["image"]["sha256"]:
            raise ValueError("restored disk differs from the release disk")
        checks = {"archive": "PASS", "factory_image": "PASS", "backup_restore": "PASS"}
        if args.qemu_kernel:
            harness = runpy.run_path(str(SCRIPTS / "test-release-qemu.py"))
            qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
            harness["acceptance_suite"](archive, args.qemu_kernel.resolve(strict=True), qemu)
            checks["signed_install_qemu"] = "PASS"
    return {"candidate": candidate, "checks": checks, "restored_sha256": restored_sha,
            "verified_target": "pi5", "physical_acceptance": "PENDING SEPARATE REPORT",
            "verdict": "ARTIFACT REPLAY PASSED"}


def capture_kit(archive, manifest, output):
    with tempfile.TemporaryDirectory() as scratch:
        release = MANIFEST["verify"](archive, manifest, "pi5", Path(scratch))
    candidate = identity(release)
    sentinel = hashlib.sha256((PROOF["SENTINEL"]+"\n").encode()).hexdigest()
    output.mkdir(parents=True, exist_ok=False)
    candidate["image"]["bytes"] = release["payloads"][release["disk"]]["bytes"]
    candidate["manifest_sha256"] = MANIFEST["sha"](manifest)
    candidate["sentinel_sha256"] = sentinel
    candidate["captures"] = dict(ab="ab.txt", readback="flash-readback.img", cut="storage-cut.txt",
                                 reboot="storage-reboot.txt", spare="spare-readback.img",
                                 hdmi="hdmi.txt", video="hdmi.mp4")
    (output / "kit.json").write_text(json.dumps(candidate, indent=2)+"\n", encoding="utf-8")
    def quoted(path):
        return "'" + str(path.resolve()).replace("'", "''") + "'"
    commands = [
        "param([Parameter(Mandatory)][string]$Port)",
        f"& {quoted(SCRIPTS / 'serial-console.ps1')} -Port $Port -Log (Join-Path $PSScriptRoot 'ab.txt')",
    ]
    (output / "capture-ab.ps1").write_text("\n".join(commands)+"\n", encoding="utf-8")
    lines = ["# Pi 5 capture kit", "", f"Image `{release['disk']}`",
             f"Capture exactly {candidate['image']['bytes']} pre-boot readback bytes.",
             "See kit.json for artifact digests and capture names.", "",
             "Use docs/pi5-release-handoff.md for the physical sequence.", "",
             "## Commands after each boot", "", "```text", "bootslot", "osstatus", "datacheck", "appshell"]
    for part, digest in candidate["boot_kernels"].items():
        lines += [f"# Partition {part}", f"sha256 /boot/OUROS.IMG {digest}"]
    lines += [f"sha256 /data/acceptance.txt {sentinel}", "exit", "```", "",
              "## Verify A/B evidence", "",
              "The example records A/B only. Add the storage and HDMI evidence before final qualification.", "",
              "```powershell",
              f"$capture = {quoted(output)}",
              "$board = Read-Host 'Firmware board revision'",
              "$peripheral = Read-Host 'Attached peripherals'",
              f"python {quoted(SCRIPTS / 'pi5-acceptance.py')} physical {quoted(archive)} {quoted(manifest)} `",
              '  --report "$capture/physical.json" --flash-readback "$capture/flash-readback.img" `',
              '  --board-revision $board --peripheral $peripheral --ab "$capture/ab.txt"',
              "```", ""]
    (output / "README.md").write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    hardware = modes.add_parser("physical")
    offline = modes.add_parser("replay")
    kit = modes.add_parser("kit")
    kit.add_argument("archive", type=Path)
    kit.add_argument("manifest", type=Path)
    kit.add_argument("--output", type=Path, required=True)
    for mode in (hardware, offline):
        mode.add_argument("archive", type=Path)
        mode.add_argument("manifest", type=Path)
        mode.add_argument("--report", type=Path, required=True)
        mode.add_argument("--host-compiler", type=Path)
    hardware.add_argument("--flash-readback", type=Path, required=True)
    hardware.add_argument("--board-revision", required=True, type=str.lower)
    hardware.add_argument("--peripheral", action="append", required=True)
    hardware.add_argument("--ab", type=Path)
    hardware.add_argument("--medium", choices=("sd", "nvme"))
    hardware.add_argument("--device")
    for name in ("cut", "reboot", "spare-image", "hdmi", "visual"):
        hardware.add_argument("--" + name, type=Path)
    hardware.add_argument("--reviewed-resize", action="store_true")
    offline.add_argument("--qemu-kernel", type=Path)
    args = parser.parse_args()
    if args.mode == "kit":
        try:
            capture_kit(args.archive, args.manifest, args.output)
        except (OSError, ValueError, TypeError, KeyError, BadZipFile) as error:
            parser.exit(1, f"Pi 5 capture kit: {error}\n")
        print(f"Capture kit: {args.output}")
        return 0
    if args.mode == "physical":
        storage = (args.medium, args.device, args.cut, args.reboot, args.spare_image)
        if (any(storage) and not (all(storage) and args.host_compiler)) or bool(args.hdmi) != bool(args.visual):
            parser.error("supply all storage evidence and compiler together, or both HDMI capture and visual")
        if args.reviewed_resize and not args.visual:
            parser.error("--reviewed-resize requires HDMI visual evidence")
        if not re.fullmatch(BOARD_REVISION, args.board_revision):
            parser.error("provide the hexadecimal firmware board revision")
    elif not args.host_compiler:
        parser.error("replay requires --host-compiler")
    try:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        if args.mode == "replay":
            report = replay(args, args.report.parent)
        else:
            with tempfile.TemporaryDirectory(dir=args.report.parent) as scratch:
                release = MANIFEST["verify"](args.archive, args.manifest, "pi5", Path(scratch))
                report = qualify(args, release)
        report["release_manifest"] = files([args.manifest])[0]
        report["created_at"] = datetime.now(timezone.utc).isoformat()
        if args.mode == "replay":
            report["replay_host_id"] = host_id()
        with args.report.open("x", encoding="utf-8") as stream:
            json.dump(report, stream, indent=2)
            stream.write("\n")
    except (OSError, ValueError, TypeError, KeyError, RuntimeError, BadZipFile, subprocess.SubprocessError) as error:
        parser.exit(1, f"Pi 5 acceptance: {error}\n")
    print(f"{report['verdict']}. Report: {args.report}")
    return int(args.mode == "physical" and report["verdict"] != "PHYSICAL CHECKS PASSED")


if __name__ == "__main__":
    raise SystemExit(main())
