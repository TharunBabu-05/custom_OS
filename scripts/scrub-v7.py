"""Resume a sector-budgeted scrub of an offline OurFS v7 disk image."""
import argparse
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

TOOLS = runpy.run_path(str(Path(__file__).with_name("recover-pi5.py")))

class Corruption(ValueError):
    pass


def image_identity(path):
    info = path.stat()
    return [str(path.resolve()), info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns]


def sweep(image, checkpoint, budget, helper):
    if budget < 32:
        raise ValueError("Use a budget of at least 32 sector reads")
    if checkpoint.resolve() == image.resolve():
        raise ValueError("Checkpoint must be separate from the image")
    identity = image_identity(image)
    first, sectors = TOOLS["geometry"](image)
    with TOOLS["open_image"](image) as disk:
        if TOOLS["data_format"](disk, first)["format"] != "OurFS v7":
            raise ValueError("Scrub requires an unencrypted OurFS v7 image")
    cursor = "0:0:0:0"
    if checkpoint.exists():
        state = json.loads(checkpoint.read_text(encoding="utf-8"))
        if state["image"] != identity or state["version"] != 1:
            raise ValueError("Scrub checkpoint belongs to a different or modified image")
        cursor = state["cursor"]
    if cursor.endswith(":1"):
        return cursor, 0
    result = subprocess.run([str(helper), "scrub", str(image.resolve()), str(first), str(sectors),
                             str(budget), cursor], capture_output=True, text=True)
    if result.returncode:
        error = Corruption if result.returncode == 3 else ValueError
        raise error(result.stderr.strip())
    cursor, count = result.stdout.strip().split()
    if image_identity(image) != identity:
        raise ValueError("Image changed during scrub")
    with tempfile.TemporaryDirectory(dir=checkpoint.parent) as temporary:
        staged = Path(temporary) / "checkpoint.json"
        with staged.open("w", encoding="utf-8") as stream:
            json.dump({"version": 1, "image": identity, "cursor": cursor}, stream)
            stream.flush()
            os.fsync(stream.fileno())
        staged.replace(checkpoint)
    return cursor, int(count)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("image", type=Path)
    cli.add_argument("checkpoint", type=Path)
    cli.add_argument("--budget", type=int, default=128)
    cli.add_argument("--owners", type=int, help="Find all readable metadata references to a physical block")
    cli.add_argument("--host-compiler", type=Path, required=True)
    args = cli.parse_args()
    try:
        with tempfile.TemporaryDirectory(dir=args.checkpoint.parent) as temporary:
            helper = TOOLS["compile_helper"](Path(temporary), args.host_compiler)
            if args.owners is not None:
                first, sectors = TOOLS["geometry"](args.image)
                subprocess.run([str(helper), "owners", str(args.image.resolve()), str(first), str(sectors),
                                str(args.owners)], check=True)
                return
            cursor, reads = sweep(args.image, args.checkpoint, args.budget, helper)
    except Corruption as error:
        cli.exit(3, f"scrub-v7: {error}\n")
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        cli.exit(1, f"scrub-v7: {error}\n")
    print(f"Scrub cursor={cursor} sector_reads={reads} budget={args.budget}")


if __name__ == "__main__":
    main()
