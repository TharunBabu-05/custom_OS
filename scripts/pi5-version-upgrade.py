"""Prepare and verify a two-version Pi 5 signed upgrade and independent failed trial."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import runpy
import tempfile

SCRIPTS = Path(__file__).resolve().parent
PI = runpy.run_path(str(SCRIPTS / "pi5-acceptance.py"))
TRIAL = runpy.run_path(str(SCRIPTS / "prepare-pi5-release-trial.py"))
PROOF = PI["PROOF"]
SHA = PI["MANIFEST"]["sha"]
HEX = r"[0-9a-f]{64}"


def pair(old_archive, old_manifest, new_archive, new_manifest):
    releases = []
    for archive, manifest in ((old_archive, old_manifest), (new_archive, new_manifest)):
        with tempfile.TemporaryDirectory() as raw:
            row = PI["MANIFEST"]["verify"](archive, manifest, "pi5", Path(raw))
            releases.append(row)
    old, new = releases
    if (old["source"]["revision"] == new["source"]["revision"] or
            old["boot_kernels"]["1"] == new["boot_kernels"]["1"]):
        raise ValueError("upgrade requires distinct source revisions and kernel hashes")
    return old, new


def prepare(args, old, new):
    args.output.mkdir(parents=True, exist_ok=False)
    TRIAL["prepare"](args.new_archive, args.new_manifest, args.sequence + 1, args.output / "upgrade", signer=args.signer)
    TRIAL["prepare"](args.old_archive, args.old_manifest, args.sequence + 2, args.output / "failed-trial", signer=args.signer)
    pin = (args.output / "upgrade/TRIALKEY.TXT").read_text().strip()
    if pin != (args.output / "failed-trial/TRIALKEY.TXT").read_text().strip():
        raise ValueError("trial signer mismatch")
    plan = {"old": PI["identity"](old), "new": PI["identity"](new), "sequence": args.sequence,
            "signer_pin": pin, "upgrade_sha256": SHA(args.output / "upgrade/RELNEXT.ORB"),
            "failed_trial_sha256": SHA(args.output / "failed-trial/RELNEXT.ORB")}
    (args.output / "upgrade.json").write_text(json.dumps(plan, indent=2)+"\n", encoding="utf-8")
    return plan


def verify(captures, old, new, sequence, board, account, profile, files):
    if not re.fullmatch(r"[a-zA-Z0-9_-]{1,23}", account) or not profile or profile == "none":
        raise ValueError("an existing account and configured network profile are required")
    if not files or not all(path.startswith("/data/") and re.fullmatch(r"/data/[A-Za-z0-9_./-]+", path)
                            and ".." not in path.split("/") and re.fullmatch(HEX, digest)
                            for path, digest in files.items()):
        raise ValueError("supply canonical /data file paths and SHA-256 digests")
    if not any(path.endswith(".elf") for path in files):
        raise ValueError("include a persisted application ELF in the fixture files")
    if len(captures) != 5 or len({SHA(path) for path in captures}) != 5:
        raise ValueError("five distinct boot captures required")
    phases = ((old, "1", 0, rf"steady active=A active_seq={sequence}\b", "stage"),
              (new, "4", 1, rf"trial active=A active_seq={sequence}.*pending=B attempts=0 staged_seq={sequence+1}\b", "commit"),
              (new, "4", 0, rf"steady active=B active_seq={sequence+1}\b", "stage-failure"),
              (old, "1", 1, rf"trial active=B active_seq={sequence+1}.*pending=A attempts=0 staged_seq={sequence+2}\b", "watchdog"),
              (new, "4", 0, rf"recovered active=B active_seq={sequence+1}\b", "recovered"))
    results = []
    for capture, (release, partition, trial, state, action) in zip(captures, phases):
        body = PROOF["read"](capture)
        # A staged kernel always comes from slot one of its source release.
        expected = dict(release, boot_kernels={partition: release["boot_kernels"]["1"]})
        PI["bind_uart"](body, expected, board, 1)
        commands = PROOF["scan"](body)
        stop = len(commands)
        step = PROOF["step"]
        at = step(commands, -1, stop, "bootslot", rf"^Firmware boot partition={partition} tryboot={trial}\b",
                  rf"^Mounted /boot partition={partition} source=firmware$")
        at = step(commands, at, stop, "osstatus", "^OS slots: state=" + state)
        at = step(commands, at, stop, "datacheck", PROOF["DATA"])
        at = step(commands, at, stop, "netprofile show", "^Network profile: " + re.escape(profile) + "$")
        at = step(commands, at, stop, rf"appterm 120 /boot/LOGIN\.ELF {re.escape(account)}", r"Authenticated session\.")
        for path, digest in files.items():
            at = step(commands, at, stop, f"sha256 {re.escape(path)} {digest}", rf"^{digest}  {re.escape(path)}$")
        for path in files:
            if path.endswith(".elf"):
                at = step(commands, at, stop, "run " + re.escape(path), r"^child exit=0$")
        at = step(commands, at, stop, "exit", r"\bcleanup=restored\b")
        if action in ("stage", "stage-failure"):
            name, target, seq = (("UPGRADE", "B", sequence+1) if action == "stage" else ("FAIL", "A", sequence+2))
            at = step(commands, at, stop, rf"osupgrade boot /exchange/{name}\.ORB", rf"pending={target} attempts=1 staged_seq={seq}\b")
            step(commands, at, stop, "reboot tryboot", r"^Reboot: storage synchronized and idle\.")
        elif action == "commit":
            at = step(commands, at, stop, "oscommit boot", rf"^OS boot slot committed: OS slots: state=steady active=B active_seq={sequence+1}\b")
            step(commands, at, stop, "reboot", r"^Reboot: storage synchronized and idle\.")
        elif action == "watchdog":
            at = step(commands, at, stop, "sync", r"^Data cache flushed\.$")
            step(commands, at, stop, "watchdog arm 10000", r"^Watchdog armed\.$")
        results.append({"phase": action, "capture_sha256": SHA(capture), "partition": partition,
                        "kernel_sha256": release["boot_kernels"]["1"], "revision": release["source"]["revision"]})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("prepare", "verify"))
    for name in ("old-archive", "old-manifest", "new-archive", "new-manifest", "output"):
        parser.add_argument("--"+name, type=Path, required=True)
    parser.add_argument("--sequence", type=int, required=True)
    parser.add_argument("--signer", type=Path)
    parser.add_argument("--capture", type=Path, action="append", default=[])
    parser.add_argument("--board")
    parser.add_argument("--account")
    parser.add_argument("--profile")
    parser.add_argument("--file", action="append", default=[], metavar="PATH=SHA256")
    args = parser.parse_args()
    try:
        if not 1 <= args.sequence <= 0xfffffffd:
            raise ValueError("sequence must leave space for two trials")
        old, new = pair(args.old_archive, args.old_manifest, args.new_archive, args.new_manifest)
        if args.mode == "prepare":
            if not args.signer:
                raise ValueError("an explicit trial signing key is required")
            prepare(args, old, new)
        else:
            if not all((args.board, args.account, args.profile)) or not re.fullmatch(PI["BOARD_REVISION"], args.board):
                raise ValueError("board revision, fixture account and network profile are required")
            files = dict(item.split("=", 1) for item in args.file)
            if len(files) != len(args.file):
                raise ValueError("duplicate fixture path")
            boots = verify(args.capture, old, new, args.sequence, args.board, args.account, args.profile, files)
            report = {"verdict": "VERSION UPGRADE PASSED", "created_at": datetime.now(timezone.utc).isoformat(),
                      "candidate": PI["identity"](new), "old": PI["identity"](old),
                      "release_manifest": {"sha256": SHA(args.new_manifest)}, "board_revision": args.board,
                      "account": args.account, "profile": args.profile, "files": files, "boots": boots}
            with args.output.open("x", encoding="utf-8") as stream:
                json.dump(report, stream, indent=2)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"Version upgrade: {error}\n")


if __name__ == "__main__":
    main()
