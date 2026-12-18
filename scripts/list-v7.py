"""List an offline OurFS v7 directory in bounded, resumable pages."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

SCRUB = runpy.run_path(str(Path(__file__).with_name("scrub-v7.py")))
TOOLS = SCRUB["TOOLS"]


class Restart(ValueError):
    pass


def list_pages(image, path, slots, resume, all_pages, helper):
    identity = [SCRUB["image_identity"](image), path]
    cursor = 2
    if resume:
        state = json.loads(resume)
        if state["identity"] != identity:
            raise Restart("image or directory changed. Start again without --resume")
        cursor = state["cursor"]
        if type(cursor) is not int or not 2 <= cursor <= 0xffffffff:
            raise ValueError("invalid cursor")
    first, sectors = TOOLS["geometry"](image)
    while True:
        start = time.monotonic()
        result = subprocess.run([str(helper), "page", str(image.resolve()), str(first), str(sectors),
                                 path, str(cursor), str(slots)], capture_output=True)
        if SCRUB["image_identity"](image) != identity[0]:
            raise Restart("image changed during directory enumeration. Restart from the first page")
        if result.returncode == 4:
            raise Restart("could not exclude a writer. Close the image and restart from the first page")
        if result.returncode:
            raise ValueError(result.stderr.decode(errors="replace").strip())
        rows = result.stdout.splitlines()
        marker, next_slot, done = rows.pop().split()
        if marker != b"P" or done not in (b"0", b"1"):
            raise ValueError("invalid directory page")
        cursor = int(next_slot)
        finished = done == b"1"
        entries = []
        for row in rows:
            kind, size, name = row.decode("ascii").split()
            entries.append({"name": bytes.fromhex(name).decode("utf-8", errors="surrogateescape"),
                            "kind": "directory" if kind == "D" else "file", "bytes": int(size)})
        print(json.dumps({"entries": entries, "done": finished, "helper_bytes": len(result.stdout),
                          "elapsed_ms": round((time.monotonic()-start)*1000, 2),
                          "resume": None if finished else json.dumps({"identity": identity, "cursor": cursor})}),
              flush=True)
        if finished or not all_pages:
            break


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("image", type=Path)
    cli.add_argument("directory")
    cli.add_argument("--slots", type=int, default=128)
    cli.add_argument("--resume", help="Resume token from the previous JSON page")
    cli.add_argument("--all", action="store_true")
    cli.add_argument("--host-compiler", type=Path, required=True)
    args = cli.parse_args()
    if not 1 <= args.slots <= 1024:
        cli.error("--slots must be between 1 and 1024")
    try:
        with tempfile.TemporaryDirectory() as temp:
            helper = TOOLS["compile_helper"](Path(temp), args.host_compiler)
            list_pages(args.image, args.directory, args.slots, args.resume, args.all, helper)
    except Restart as error:
        cli.exit(4, f"list-v7: {error}\n")
    except (KeyError, ValueError, OSError, subprocess.SubprocessError) as error:
        cli.exit(1, f"list-v7: {error}\n")


if __name__ == "__main__":
    main()
