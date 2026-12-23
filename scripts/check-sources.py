"""Report kernel, driver, filesystem, network and library sources that no build uses.

Build file lists are maintained by hand (scripts/kernel-sources.psd1 for the
AArch64 kernel, scripts/build-x86_64.ps1, scripts/build-riscv64.ps1,
scripts/build-apps.ps1 and the host test scripts). A source that none of them
names is either dead code or a forgotten build entry; both should be decided
explicitly, so this check fails until the file is used or listed in UNUSED_OK.
"""

from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
COVERED = ("arch/", "boards/", "drivers/", "filesystem/", "kernel/", "lib/", "network/", "user/runtime/")
BUILD_INPUTS = ("*.ps1", "*.psd1", "*.py", "*.cmake", "*.sh", "Makefile", "*.yml", "*.json")
# Sources deliberately not built anywhere, with the reason.
UNUSED_OK = {
    "arch/riscv32/bringup.S": "built by scripts/test-riscv32-bringup.py through a templated path",
    "arch/riscv32/user.S": "built by scripts/test-riscv32-bringup.py through a templated path",
}


def git_files(*patterns):
    # Tracked files plus new ones not yet committed (ignored build output excluded),
    # so the check gives the same answer before and after a commit.
    out = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                          "--", *patterns],
                         capture_output=True, check=True).stdout.decode("utf-8")
    return [p for p in out.split("\0") if p]


def unused_sources():
    sources = [p for p in git_files("*.c", "*.S") if p.startswith(COVERED)]
    text = "\n".join((ROOT / p).read_text(encoding="utf-8", errors="replace") for p in git_files(*BUILD_INPUTS)
                     if (ROOT / p).is_file())
    # build-apps.ps1 names library sources by stem, for example 'crypto' for lib/crypto.c.
    stems = set(re.findall(r"'([A-Za-z0-9_]+)'", (ROOT / "scripts/build-apps.ps1").read_text(encoding="utf-8")))
    unused = []
    for source in sources:
        if source in UNUSED_OK or source in text:
            continue
        if source.startswith(("lib/", "user/runtime/")) and Path(source).stem in stems:
            continue
        unused.append(source)
    return unused


def main():
    unused = unused_sources()
    if unused:
        print("Sources that no build or test names (use them, delete them, or list them in UNUSED_OK):")
        for source in unused:
            print("  " + source)
        sys.exit(1)
    print("PASS: every kernel, driver, filesystem, network and library source is used by a build or test.")


if __name__ == "__main__":
    main()
