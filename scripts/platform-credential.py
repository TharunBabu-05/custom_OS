"""Seal named OurOS deployment credentials on a Linux provisioning host with TPM2."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess


def capability():
    tool = shutil.which("systemd-creds")
    if not tool:
        return None, "unavailable"
    probe = subprocess.run([tool, "has-tpm2"], capture_output=True, text=True, timeout=10)
    state = probe.stdout.splitlines()[0].strip() if probe.stdout else "unavailable"
    return (tool, "available") if not probe.returncode and state == "yes" else (None, state if state in ("no", "partial") else "unavailable")


def credential(tool, mode, name, source, destination):
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]{0,63}", name):
        raise ValueError("invalid credential name")
    if not source.is_file() or source.stat().st_size > 1024 * 1024:
        raise ValueError("credential input must be a regular file of at most 1 MiB")
    options = [f"--name={name}"]
    if mode == "seal":
        options.extend(("--with-key=tpm2", "--tpm2-pcrs=7"))
    action = "encrypt" if mode == "seal" else "decrypt"
    result = subprocess.run([tool, *options, action, str(source.resolve()), "-"],
                            capture_output=True, timeout=30)
    if result.returncode or not result.stdout:
        raise ValueError(f"TPM credential {mode} failed")
    fd = os.open(destination, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), 0o600)
    with os.fdopen(fd, "wb") as stream:
        stream.write(result.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("status", "seal", "unseal"))
    parser.add_argument("--name")
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        tool, status = capability()
        if args.mode == "status":
            print(json.dumps({"backend": "linux-host-tpm2", "status": status, "pcr": 7,
                              "software_fallback": False, "ouros_guest_backend": False}))
            return
        if not tool:
            raise ValueError("TPM2-backed credential service unavailable")
        if not all((args.name, args.input, args.output)):
            parser.error("name, input and output are required")
        credential(tool, args.mode, args.name, args.input, args.output)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Platform credential: {error}\n")


if __name__ == "__main__":
    main()
