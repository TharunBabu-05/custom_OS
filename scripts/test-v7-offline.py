"""Exercise staged growth, selected recovery, scrub and cursor invalidation."""
import argparse
from contextlib import redirect_stdout
import hashlib
from io import StringIO
import json
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tempfile
from unittest.mock import patch
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parent
LIST = runpy.run_path(str(ROOT / "list-v7.py"))
SCRUB = LIST["SCRUB"]
TOOLS = LIST["TOOLS"]


def rejects(action, error):
    try:
        action()
    except error:
        return
    raise AssertionError(f"expected {error.__name__}")


def interrupt(*_):
    raise InterruptedError("test interrupted before publishing")


def digest(path):
    with path.open("rb") as stream:
        return TOOLS["sha"](stream)


def change(path, offset, data):
    with path.open("r+b") as stream:
        stream.seek(offset)
        stream.write(data)


def transfer(helper, mode, image, path=None, records=None):
    bounds = list(map(str, TOOLS["geometry"](image)))
    return subprocess.run([str(helper), mode, str(image), *bounds, *([path] if path else [])],
                          input=records, stdout=subprocess.PIPE, check=True).stdout


def file_records(path, mode, data):
    blocks = [f"B {n} {data[n:n+4096].hex()}\n" for n in range(0, len(data), 4096)]
    return (f"F {mode} 1001 1002 {len(data)} {path.encode().hex()}\n" +
            "".join(blocks) + f"H {hashlib.sha256(data).hexdigest()}\n").encode()


def verify(source, compiler, work):
    helper = TOOLS["compile_helper"](work, compiler)
    image, grown, selected, archive = (work / name for name in ("old.img", "grown.img", "selected.img", "backup.zip"))
    first, _ = TOOLS["FORMAT"]["format_copy"](
        source, image, 32, (b"sentinel", b"original"), data_mib=1, path_cow=True)
    tree = b"D 488 1001 1002 0 2f74726565\n" + file_records("/tree/a", 0o640, b"example")
    transfer(helper, "import", image, records=tree)
    with image.open("r+b") as stream:
        stream.truncate((first+8192)*512)
    original = digest(image)
    # Place another valid MBR partition just after /data to exercise overlap refusal.
    blocked = work / "overlap.img"
    shutil.copyfile(image, blocked)
    change(blocked, 478, struct.pack("<4sB3sII", b"\0"*4, 0x0c, b"\0"*3, first+2048, 2048))
    grow = TOOLS["grow"]
    rejects(lambda: grow(blocked, grown, 4, compiler), ValueError)
    with patch.dict(grow.__globals__, {"publish": interrupt}):
        rejects(lambda: grow(image, grown, 4, compiler), InterruptedError)
    assert not grown.exists() and digest(image) == original
    assert grow(image, grown, 4, compiler) == {"old_blocks": 256, "grown_blocks": 1024}
    assert transfer(helper, "export", image) == transfer(helper, "export", grown)

    upgrade = TOOLS["upgrade_wide_files"]
    path_cow_copy = work / "wide.img"
    with patch.dict(upgrade.__globals__, {"publish": interrupt}):
        rejects(lambda: upgrade(image, path_cow_copy, compiler), InterruptedError)
    assert not path_cow_copy.exists() and digest(image) == original
    assert upgrade(image, path_cow_copy, compiler) == {"previous_features": 7, "features": 39, "volume_lba": first}
    expected_hash = digest(path_cow_copy)
    rejects(lambda: upgrade(image, path_cow_copy, compiler), ValueError)
    rejects(lambda: upgrade(path_cow_copy, work / "already-wide.img", compiler), ValueError)
    assert digest(path_cow_copy) == expected_hash and digest(image) == original
    change(path_cow_copy, first * 512 + 64, struct.pack("<Q", 7))
    assert digest(path_cow_copy) == original
    plain, plain_wide = work / "checked.img", work / "checked-wide.img"
    TOOLS["FORMAT"]["format_copy"](source, plain, 32, (b"sentinel", b"older checked v7"), data_mib=1)
    assert upgrade(plain, plain_wide, compiler)["features"] == 39
    assert transfer(helper, "export", plain) == transfer(helper, "export", plain_wide)
    change(plain, first * 512 + 8 * 512, b"invalid journal")
    damaged_hash = digest(plain)
    rejected = work / "invalid-wide.img"
    rejects(lambda: upgrade(plain, rejected, compiler), subprocess.CalledProcessError)
    assert not rejected.exists() and digest(plain) == damaged_hash
    print("PASS: checked v7 upgrade preserves all bytes except the feature word and publishes only a verified copy.")
    payload = bytes(range(256))*4608
    records = file_records("/large", 0o600, payload)
    transfer(helper, "import", grown, records=records)
    assert transfer(helper, "export-path", grown, "/large") == records

    TOOLS["backup"](image, archive, compiler)
    TOOLS["selected_restore"](archive, grown, selected, compiler, "/tree", "/copied")
    expected = b"D 488 1001 1002 0 2f636f70696564\n" + file_records("/copied/a", 0o640, b"example")
    assert transfer(helper, "export-path", selected, "/copied") == expected
    assert transfer(helper, "export-path", selected, "/large") == records
    selected_hash = digest(selected)
    with ZipFile(archive) as zipped, ZipFile(work / "bad.zip", "w") as damaged:
        damaged.writestr("manifest.json", zipped.read("manifest.json"))
        damaged.writestr("files.v7", zipped.read("files.v7").replace(b"6f726967696e616c", b"6f726967696e616d"))
    rejects(lambda: TOOLS["selected_restore"](work / "bad.zip", grown, selected, compiler, "/tree", "/again"),
            ValueError)
    restore = TOOLS["selected_restore"]
    interrupted = work / "interrupted.img"
    template_hash = digest(grown)
    with patch.dict(restore.__globals__, {"publish": interrupt}):
        rejects(lambda: restore(archive, grown, interrupted, compiler, "/tree", "/again"), InterruptedError)
    assert not interrupted.exists() and digest(grown) == template_hash
    assert digest(selected) == selected_hash and digest(image) == original

    for name, relative, data in (("metadata", (10+1)*4096+8, b"\xff"),
                                 ("data", (43+1)*4096, b"Z")):
        damaged = work / f"{name}.img"
        shutil.copyfile(image, damaged)
        change(damaged, first*512+relative, data)
        before = digest(damaged)
        checkpoint = work / f"{name}.json"
        rejects(lambda: SCRUB["sweep"](damaged, checkpoint, 512, helper), SCRUB["Corruption"])
        assert digest(damaged) == before

    with redirect_stdout(StringIO()) as page:
        LIST["list_pages"](image, "/", 1, None, False, helper)
    token = json.loads(page.getvalue())["resume"]
    assert token and json.loads(page.getvalue())["entries"][0]["name"] == "sentinel"
    with image.open("r+b"):
        rejects(lambda: LIST["list_pages"](image, "/", 1, token, False, helper), LIST["Restart"])
    renamed = work / "renamed.img"
    shutil.copyfile(image, renamed)
    with redirect_stdout(StringIO()) as page:
        LIST["list_pages"](renamed, "/", 1, None, False, helper)
    token = json.loads(page.getvalue())["resume"]
    change(renamed, first*512+(10+1)*4096+32, b"renamed\0")
    rejects(lambda: LIST["list_pages"](renamed, "/", 1, token, False, helper), LIST["Restart"])
    with redirect_stdout(StringIO()) as pages:
        LIST["list_pages"](renamed, "/", 7, None, True, helper)
    entries = [entry["name"] for line in pages.getvalue().splitlines() for entry in json.loads(line)["entries"]]
    assert sorted(entries) == ["renamed", "tree"]
    print("PASS: v7 offline growth, selective restore, corruption reporting and bounded cursor restart.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("image", type=Path)
    cli.add_argument("--host-compiler", type=Path, required=True)
    args = cli.parse_args()
    with tempfile.TemporaryDirectory() as temporary:
        verify(args.image, args.host_compiler, Path(temporary))
