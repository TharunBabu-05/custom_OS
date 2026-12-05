"""Export a P-256 execution key or attach an OurOS signature to an AArch64 ELF."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess

MAGIC = b"OUROSSG1"
DOMAIN = b"OurOS signed ELF v1"
SPKI = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d03010703420004")


def find_openssl():
    native = shutil.which("openssl")
    if native:
        return native
    git = Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/usr/bin/openssl.exe"
    if git.is_file():
        return str(git)
    raise SystemExit("OpenSSL is required. Pass its executable with --openssl.")


def openssl(program, *arguments, data=None):
    return subprocess.run([program, *arguments], input=data, stdout=subprocess.PIPE, check=True).stdout


def public_key(program, key):
    der = openssl(program, "pkey", "-in", str(key), "-pubout", "-outform", "DER")
    if len(der) != len(SPKI) + 64 or not der.startswith(SPKI):
        raise ValueError("Expected an uncompressed P-256 public key")
    return der[len(SPKI):]


def signature_octets(der):
    if len(der) < 8 or len(der) > 72 or der[0] != 48 or der[1] != len(der) - 2:
        raise ValueError("Invalid ECDSA signature sequence")
    result = bytearray()
    at = 2
    for _ in range(2):
        if at + 2 > len(der) or der[at] != 2:
            raise ValueError("Invalid ECDSA signature integer")
        length = der[at + 1]
        at += 2
        number = der[at:at + length]
        if len(number) != length or not 1 <= length <= 33 or number[0] & 128:
            raise ValueError("Invalid ECDSA signature scalar")
        if length > 1 and number[0] == 0:
            if not number[1] & 128:
                raise ValueError("Noncanonical ECDSA signature scalar")
            number = number[1:]
        if len(number) > 32:
            raise ValueError("Oversized ECDSA signature scalar")
        result.extend(number.rjust(32, b"\0"))
        at += length
    if at != len(der):
        raise ValueError("Unexpected trailing ECDSA data")
    return bytes(result)


def sign(program, key, source, output, public=None):
    data = source.read_bytes()
    if (not 64 <= len(data) <= 16 * 1024 * 1024 or
            data[:7] != b"\x7fELF\x02\x01\x01" or data[18:20] != b"\xb7\x00"):
        raise ValueError(f"Not a supported AArch64 ELF: {source}")
    if data[-104:-96] == MAGIC:
        data = data[:-104]
    if public is None:
        public = public_key(program, key)
    message = DOMAIN + hashlib.sha256(data).digest()
    der = openssl(program, "dgst", "-sha256", "-sign", str(key), data=message)
    result = data + MAGIC + hashlib.sha256(public).digest() + signature_octets(der)
    staging = output.with_name(output.name + ".signing")
    with staging.open("xb") as stream:
        stream.write(result)
    os.replace(staging, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl")
    modes = parser.add_subparsers(dest="verb", required=True)
    export = modes.add_parser("public")
    export.add_argument("key", type=Path)
    export.add_argument("output", type=Path)
    attach = modes.add_parser("sign")
    attach.add_argument("key", type=Path)
    attach.add_argument("input", type=Path)
    attach.add_argument("output", type=Path)
    batch = modes.add_parser("directory")
    batch.add_argument("key", type=Path)
    batch.add_argument("input", type=Path)
    args = parser.parse_args()
    program = args.openssl or find_openssl()
    key = public_key(program, args.key)
    if args.verb == "public":
        args.output.write_bytes(key)
    elif args.verb == "sign":
        sign(program, args.key, args.input, args.output, key)
    else:
        for path in sorted(args.input.iterdir()):
            if path.is_file() and path.suffix.upper() in (".ELF", ".SO"):
                sign(program, args.key, path, path, key)


if __name__ == "__main__":
    main()
