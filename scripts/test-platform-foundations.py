"""Run the same platform bring-up checks across the three QEMU architectures."""

import argparse
import json
from pathlib import Path
import re
import runpy
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROFILE = runpy.run_path(str(ROOT / "scripts/platform-profile.py"))
RELEASE = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))
project = runpy.run_path(str(ROOT / "scripts/read-support-bundle.py"))["project"]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
CROSS = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
PROFILES = {"aarch64": "aarch64-qemu-virt", "riscv64": "rv64-qemu-virt", "x86_64": "x86-64-qemu-pc"}
FLAT = {"aarch64": "build/handoff-test/kernel.bin",
        "riscv64": "build/riscv64-virt/OurOS-QEMU-RV64.img", "x86_64": "build/x86_64-virt/OurOS-QEMU-x86_64.img"}
DEVICE = re.compile(r"^PLATFORM_DEVICE_V1 bus=(\S+) address=(0x[0-9a-f]+) vendor=(0x[0-9a-f]+) "
                    r"device=(0x[0-9a-f]+) driver=(\S+)$", re.M)


def inspect(log, profile, source, ram, kernel, disk_sha):
    body = log.read_text(encoding="utf-8")
    stamps = re.findall(r"^Build commit=([0-9a-f]{7,40})(-dirty)?$", body, re.M)
    if (len(stamps) != 1 or not source["revision"].startswith(stamps[0][0]) or
            bool(stamps[0][1]) != source["working_tree_modified"]):
        raise ValueError(f"{log}: booted kernel stamp differs from the source snapshot")
    boots = re.findall(r"^PLATFORM_BOOT_V1 profile=(\S+) firmware=(\S+) .*? media=(\S+) ", body, re.M)
    if len(boots) != 1 or boots[0][0] not in (PROFILES[profile["architecture"]], "qemu_virt"):
        raise ValueError(f"{log}: missing or mismatched normalized boot context")
    _, firmware, medium = boots[0]
    if medium == "deferred":
        medium, = re.findall(r"^PLATFORM_BOOT_MEDIA_V1 driver=(\S+) partition=\d+$", body, re.M)
    observations = re.findall(r"^PLATFORM_CHECK_V1 ([a-z-]+)=(PASS|SKIP|FAIL|REQUESTED)$", body, re.M)
    checks = dict(observations)
    if len(checks) != len(observations) or checks.get("shutdown") != "REQUESTED":
        raise ValueError(f"{log}: incomplete or duplicate platform checks")
    # The caller waits for the expected QEMU exit status before inspecting.
    checks["shutdown"] = "PASS"
    devices = [{"bus": bus, "vendor": int(vendor, 16), "device": int(device, 16), "driver": driver}
               for bus, _, vendor, device, driver in dict.fromkeys(DEVICE.findall(body))]
    if not any(row["driver"] == "unbound" for row in devices):
        raise ValueError(f"{log}: no unbound device was reported")
    return {"schema": 1, "revision": source["revision"], "inputs_sha256": source["inputs_sha256"],
            "working_tree_modified": source["working_tree_modified"], "profile": profile["id"],
            "firmware": firmware, "boot_medium": medium, "ram_mib": ram, "checks": checks, "devices": devices,
            "kernel_sha256": PROFILE["digest"](kernel), "image_sha256": disk_sha,
            "uart": {"path": log.name, "sha256": PROFILE["digest"](log)}}


def run(profile_path, firmware_path, disk, output, source):
    profile = PROFILE["validate"](json.loads(profile_path.read_text(encoding="utf-8")))
    fixture = json.loads(firmware_path.read_text(encoding="utf-8"))
    arch = profile["architecture"]
    if fixture["machine"] != profile["machine"] or fixture["cpus"] != 2:
        raise ValueError("fixture machine or CPU count differs from the reference")
    kernel = ROOT / FLAT[arch]
    disk_sha = PROFILE["digest"](disk)
    log = output / (profile["id"] + ".log")
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        scratch = Path(temporary) / "disk.img"
        shutil.copyfile(disk, scratch)
        qemu = ROOT / f".dist/qemu/qemu-system-{arch}.exe"
        common = [qemu, "-display", "none", "-monitor", "none", "-serial", "stdio", "-m",
                  str(fixture["ram_mib"]), "-smp", str(fixture["cpus"]), "-kernel", kernel,
                  "-drive", f"file={scratch},if=none,format=raw,id=boot"]
        if arch in ("aarch64", "riscv64"):
            arm = arch == "aarch64"
            machine = fixture["machine"].replace("_", ".") + (",virtualization=on,secure=off" if arm else "")
            cpu = "cortex-a76" if arm else "rv64,h=false"
            common.extend(["-machine", machine, "-cpu", cpu, "-append", fixture["bootargs"],
                           "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-blk-device,drive=boot",
                           "-device", "virtio-balloon-device"])
        else:
            common.extend(["-machine", fixture["machine"], "-cpu", "qemu64",
                           "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
                           "-device", "isa-debug-exit,iobase=0xf4,iosize=4"])
        with Guest(qemu, kernel, scratch, 0, log, command=common) as guest:
            if arch == "aarch64":
                guest.wait("Kernel monitor ready", 60)
                guest.expect("mmuinit", "MMU (enabled|activation already attempted)")
                guest.expect("irqinit", "GICv2 initialization: ok")
                guest.expect("timerstart", "Periodic physical timer started")
                guest.expect("smpstart", "Secondary CPUs online=1")
                guest.expect("smpirq on", "Secondary SGI routes ready")
                guest.expect("storageinit", "/boot: FAT32")
                guest.expect("platformcheck", "^PLATFORM_CHECK_V1 ipi=PASS$")
                guest.expect("bootstats", "Boot timing origin=kernel_entry")
                guest.poweroff()
            else:
                guest.wait("OurOS EL0 shell", 60)
                CROSS["stop"](guest, arch)
    report = inspect(log, profile, source, fixture["ram_mib"], kernel, disk_sha)
    report["profile_sha256"] = PROFILE["digest"](profile_path)
    PROFILE["validate_evidence"](profile_path, report, output, source["revision"], source["inputs_sha256"])
    (output / (profile["id"] + ".json")).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    reference = json.loads((ROOT / "boards/profiles" / (PROFILES[arch] + ".json")).read_text(encoding="utf-8"))
    support = project(reference, log.read_text(encoding="utf-8").splitlines())
    (output / (profile["id"] + "-support.json")).write_text(json.dumps(support, indent=2) + "\n", encoding="utf-8")
    print(f"PASS: {profile['id']} boot context, driver bindings, bring-up, and shutdown")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="AArch64 reference fixture image")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = RELEASE["source_snapshot"]()
    paths = {arch: ROOT / f"boards/profiles/{name}.json" for arch, name in PROFILES.items()}
    for profile in sorted((ROOT / "boards/profiles").glob("*.json")):
        PROFILE["validate"](json.loads(profile.read_text(encoding="utf-8")))
    for arch, profile in paths.items():
        generated = out / (PROFILES[arch] + "-scaffold")
        PROFILE["scaffold"](profile, PROFILES[arch] + "-fixture", generated)
        disk = args.image.resolve() if arch == "aarch64" else ROOT / CROSS["DISKS"][arch]
        run(generated / "profile.json", generated / "firmware.json", disk, out, source)
    if source != RELEASE["source_snapshot"]():
        raise RuntimeError("source inputs changed during platform verification")


if __name__ == "__main__":
    main()
