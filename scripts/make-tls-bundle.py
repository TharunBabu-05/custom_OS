"""Pack up to four explicitly selected DER trust anchors for OurOS."""
import argparse
import hashlib
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("roots", nargs="+", type=Path)
    args = parser.parse_args()
    if len(args.roots) > 4:
        parser.error("provide at most four trust anchors")
    content = bytearray(b"OUROSCA\x01")
    for path in args.roots:
        with path.open("rb") as stream:
            der = stream.read(2049)
        if not 1 <= len(der) <= 2048:
            parser.error(f"invalid DER size for {path}")
        content += struct.pack(">H", len(der)) + der
    content += hashlib.sha256(content).digest()
    with args.output.open("xb") as stream:
        stream.write(content)
    print(hashlib.sha256(content).hexdigest())


if __name__ == "__main__":
    main()
