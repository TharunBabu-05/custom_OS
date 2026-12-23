"""Generate a local candidate handoff from a verified four-target release set."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import runpy

ROOT = Path(__file__).resolve().parents[1]
VERIFY = runpy.run_path(str(ROOT / "scripts/verify-release-set.py"))
PROMOTION = runpy.run_path(str(ROOT / "scripts/promote-release.py"))
PACKAGE = runpy.run_path(str(ROOT / "scripts/test-release-package.py"))
TOOLS = VERIFY["TOOLS"]


def handoff(directory, sdk, output):
    verified = VERIFY["verify_set"](directory, sdk)
    inventory = VERIFY["sdk_inventory"](sdk)
    targets = {}
    for target in TOOLS["TARGETS"]:
        sidecar, = (path for path in directory.rglob("*.manifest.json")
                    if json.loads(path.read_text(encoding="utf-8"))["target"] == target)
        manifest = json.loads(sidecar.read_text(encoding="utf-8"))
        row = {"archive": manifest["archive"], "manifest_sha256": TOOLS["sha"](sidecar),
               "payloads": manifest["payloads"], "image": manifest["disk"],
               "boot_kernels": manifest["boot_kernels"], "filesystem": manifest["filesystem"],
               "installation": PROMOTION["INSTALL"][target], "evidence": "PENDING"}
        result = sidecar.parent / "result.json"
        if result.is_file():
            evidence = json.loads(result.read_text(encoding="utf-8"))
            if (evidence.get("target") == target and evidence.get("archive") == row["archive"] and
                    evidence.get("manifest_sha256") == row["manifest_sha256"] and evidence.get("source") == verified["source"]):
                row["evidence"] = evidence["outcome"]
                row["checks"] = evidence["checks"]
        if target in PACKAGE["PRIOR"]:
            floor = ROOT / "image_files" / (PACKAGE["PRIOR"][target] + ".manifest.json")
            previous = json.loads(floor.read_text(encoding="utf-8"))
            row["migration_floor"] = {"archive": previous["archive"], "source": previous["source"],
                                      "manifest_sha256": TOOLS["sha"](floor)}
        else:
            row["migration_floor"] = {"status": "Pending real-version Pi 5 upgrade qualification"}
        targets[target] = row
    report = {"format": "OurOS-candidate-v1", "created_at": datetime.now(timezone.utc).isoformat(),
              "source": verified["source"], "sdk": {"name": sdk.name, "sha256": verified["sdk_sha256"],
              "version": inventory["sdk_version"], "syscall_abi": inventory["syscall_abi"],
              "syscall_abi_minor": inventory.get("syscall_abi_minor", 0)}, "targets": targets,
              "promotion": "BLOCKED", "required": ["Exact-revision hosted CI", "Reproducibility",
                  "Signed physical installation and boot", "Physical version upgrade and watchdog rollback",
                  "Physical recovery and multi-hour independent daily use", "Independent artifact replay"]}
    output.mkdir(parents=True, exist_ok=False)
    (output / "candidate.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    lines = ["# OurOS release candidate", "", f"Revision `{report['source']['revision']}`",
             f"Source inputs SHA-256 `{report['source']['inputs_sha256']}`",
             f"SDK {report['sdk']['version']}, syscall ABI {report['sdk']['syscall_abi']}.{report['sdk']['syscall_abi_minor']}",
             f"SDK SHA-256 `{report['sdk']['sha256']}`", "", "Promotion blocked pending qualification.", "",
             "## Compatibility and evidence", "", "| Target | Filesystem | Local evidence | Archive SHA-256 |",
             "| --- | --- | --- | --- |"]
    for name, row in targets.items():
        lines.append(f"| {name} | {row['filesystem']['format']} | {row['evidence']} | `{row['archive']['sha256']}` |")
    lines += ["", "## Installation and recovery", "", "- Pi 5 guided install and rollback procedures in docs/pi5-installation-and-acceptance.md.",
              "- QEMU target launch information in docs/riscv64.md, docs/x86_64.md and docs/pi5-disaster-recovery.md.",
              "- Keep the previous installation and its verified backup until the upgrade and recovery checks pass.",
              "", "## Changes in this candidate", "",
              "- Syscall ABI v1.1 (`UOS_ESTOPPED` unique error, `abi_minor` compatibility checks, and updated SDK metadata).",
              "- Kernel, storage, hypervisor, and networking stability fixes across AArch64, RV64, and x86_64.",
              "- Repository bloat controls with NUL-delimited status verification and consistent qualification report schemas.",
              "- Cross-platform script and SDK packaging updates; physical Pi 5 hardware qualification remains pending.",
              "", "## Promotion requirements", "", *[f"- {item}" for item in report["required"]], "",
              "Use scripts/promote-release.py --preview with matching reports before publishing."]
    (output / "handoff.md").write_text("\n".join(lines)+"\n", encoding="utf-8")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    handoff(args.directory, args.sdk, args.output)
    print("Candidate handoff generated. Promotion remains blocked pending qualification.")


if __name__ == "__main__":
    main()
