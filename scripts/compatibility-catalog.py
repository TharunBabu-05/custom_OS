"""Generate the compatibility catalog from checked-in platform profiles."""
import argparse
import json
from pathlib import Path
import re
import runpy

ROOT = Path(__file__).resolve().parents[1]
VALIDATE = runpy.run_path(str(ROOT / "scripts/platform-profile.py"))["validate"]
CATALOG = ROOT / "docs/compatibility-catalog.md"
PI_BOARD = "proofs/pi5-cold-wifi-and-dma-preflight-2026-11-09.txt"
PI_UART = "proofs/pi5-preview-uart-2026-12-19.txt"
REFERENCE = "scripts/test-platform-foundations.py"
REFERENCE_MACHINES = {"aarch64-qemu-virt": ("aarch64", "virt-9_2", "firmware-fdt"),
                      "rv64-qemu-virt": ("riscv64", "virt", "sbi"),
                      "x86-64-qemu-pc": ("x86_64", "pc", "multiboot1")}


def link(path):
    return f"[{Path(path).name}](../{path})"


def generate(root):
    lines = ["# OurOS compatibility catalog", "",
             "Generated from the platform profiles. Firmware entries name supported handoff interfaces. "
             "Reference run artifacts record the QEMU executable version. "
             "The listed memory floors are profile requirements.", "",
             "| Profile | CPU architecture | Machine / board revision | Firmware | Coverage |",
             "| --- | --- | --- | --- | --- |"]
    details = []
    for path in sorted((root / "boards/profiles").glob("*.json")):
        row = VALIDATE(json.loads(path.read_text(encoding="utf-8")), root)
        name = row["id"]
        if name != path.stem:
            raise ValueError(f"profile ID differs from filename: {name}")
        for evidence in row["evidence"]:
            if not (root / evidence).is_file():
                raise ValueError(f"missing evidence: {evidence}")
        machine = row["machine"]
        firmware = ", ".join(row["firmware"])
        coverage = "Pending qualification"
        if name in REFERENCE_MACHINES:
            arch, reference_machine, interface = REFERENCE_MACHINES[name]
            if (row["architecture"], machine) != (arch, reference_machine) or (
                    REFERENCE not in row["evidence"] or interface not in row["firmware"]):
                raise ValueError(f"reference evidence does not cover the configuration: {name}")
            coverage = f"QEMU reference ({interface})"
        if name == "rpi5-header":
            board = (root / PI_BOARD).read_text(encoding="utf-8")
            uart = (root / PI_UART).read_text(encoding="utf-8")
            if machine != "bcm2712" or PI_UART not in row["evidence"] or (
                    not re.search(r"\bboardrev d04171 otp d04171\b", board) or
                    "physical Raspberry Pi 5 board d04171" not in uart or "Build commit=f385bb78c4a8" not in uart):
                raise ValueError("Pi 5 historical evidence does not identify the recorded board and build")
            machine += " / d04171"
            firmware += " (EEPROM revision unrecorded)"
            coverage = "Historical physical UART on f385bb78c4a8"
        lines.append(f"| [{name}](../boards/profiles/{path.name}) | {row['architecture']} | "
                     f"{machine} | {firmware} | {coverage} |")
        bindings = ", ".join(f"`{d['bus']} {d['vendor']:04x}:{d['device']:04x} {d['driver']}`" for d in row["devices"])
        evidence = row["evidence"] + ([PI_BOARD] if name == "rpi5-header" else [])
        details.extend(["", f"## {name}", "",
                        f"- Profile devices: {bindings or 'none declared'}.",
                        f"- Media: {', '.join(row['boot_media'])}. Minimum RAM: {row['minimum_ram_mib']} MiB.",
                        f"- Required checks: {', '.join(row['required_checks'])}.",
                        *(f"- {gap}" for gap in row["known_gaps"]),
                        f"- Evidence: {', '.join(map(link, evidence))}."])
    details.extend(["", "## Hardware onboarding", "",
                    "Record a board revision, firmware revision, UART settings, and enumerated device IDs. "
                    "Validate the profile with the platform profile tool and register the individual serial endpoint. "
                    "Run the candidate against the profile and attach the typed result and a filtered support bundle "
                    "to the compatibility issue. Update the catalog only once its evidence covers the claimed configuration. "
                    "[Hardware runner guide](platform-operations.md) · "
                    "[Open a compatibility issue](https://github.com/TharunBabu-05/custom_OS/issues/new)", ""])
    details.extend(["## Workload and architecture bring-up profiles", "",
                    "See [workload profiles](../boards/workload-profiles.json) for the headless and laptop classes. "
                    "The [new hardware class guide](new-hardware-classes.md) records the narrower RV32 emulator "
                    "bring-up, Zero 2 W SD and UEFI network-boot qualification scope.", ""])
    return "\n".join(lines + details)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        expected = generate(ROOT)
        if args.check:
            if CATALOG.read_text(encoding="utf-8") != expected:
                raise ValueError("compatibility catalog has drifted")
        else:
            CATALOG.write_text(expected, encoding="utf-8")
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"Compatibility catalog: {error}\n")


if __name__ == "__main__":
    main()
