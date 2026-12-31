"""Build a signed OurOS repository from a JSON manifest and a P-256 key."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess


NAME = r"[a-z0-9][a-z0-9_-]{0,15}"
VERSION = r"[a-zA-Z0-9][a-zA-Z0-9_.+-]{0,14}"
FILE = r"[a-z0-9][a-z0-9_.-]{0,22}"
ARCH_MAP = {
    "any": 0,
    "aarch64": 1, "arm64": 1,
    "x86_64": 2, "amd64": 2,
    "riscv64": 3, "rv64": 3,
}
ARCH_MACHINE = {1: 183, 2: 62, 3: 243}
P256_SPKI = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d03010703420004")
RELEASE_MAX_BYTES = 4 * 1024 * 1024  # PACKAGE_RELEASE_MAX_BYTES in include/package_format.h


def parse_arch(name):
    if name not in ARCH_MAP:
        raise ValueError(f"Invalid repository architecture {name!r}")
    return ARCH_MAP[name]


def valid_discovery_path(path):
    if not isinstance(path, str) or not 2 <= len(path) < 56 or not path.startswith("/") or path.endswith("/"):
        return False
    if "//" in path or ".." in path:
        return False
    return re.fullmatch(r"/[A-Za-z0-9._/-]+", path) is not None


def public_key_xy(key, executable):
    public_der = openssl(executable, ["pkey", "-in", str(key), "-pubout", "-outform", "DER"])
    if len(public_der) != len(P256_SPKI) + 64 or not public_der.startswith(P256_SPKI):
        raise ValueError("Use an uncompressed P-256 signing key")
    return public_der[len(P256_SPKI):]


def field(value, pattern, width):
    if not isinstance(value, str) or not re.fullmatch(pattern, value):
        raise ValueError(f"Invalid repository label {value!r}")
    return value.encode("ascii").ljust(width, b"\0")


def identity(entry):
    return field(entry["name"], NAME, 17) + field(entry["version"], VERSION, 16)


def openssl(exe, args, data=None):
    return subprocess.run([exe, *args], input=data, stdout=subprocess.PIPE,
                          check=True).stdout


def compact_signature(der):
    if len(der) < 8 or der[0] != 0x30 or der[1] != len(der) - 2:
        raise ValueError("Unexpected ECDSA signature encoding")
    offset = 2
    parts = []
    for _ in range(2):
        if offset + 2 > len(der) or der[offset] != 2:
            raise ValueError("Missing ECDSA signature scalar")
        size = der[offset + 1]
        offset += 2
        if not 1 <= size <= 33 or offset + size > len(der):
            raise ValueError("Invalid ECDSA signature scalar length")
        scalar = der[offset:offset + size]
        offset += size
        if scalar[0] & 0x80 or (size == 33 and scalar[0] != 0):
            raise ValueError("Invalid ECDSA signature scalar")
        parts.append(scalar.lstrip(b"\0").rjust(32, b"\0"))
    if offset != len(der):
        raise ValueError("Trailing ECDSA signature data")
    return b"".join(parts)


def encode_delta(base, data, minimum=16):
    """Task 607: COPY/ADD operations that rebuild data from base."""
    import difflib
    out, at = bytearray(), 0
    matcher = difflib.SequenceMatcher(None, base, data, autojunk=False)
    for block in matcher.get_matching_blocks():
        if block.size < minimum and block.size:
            continue
        if block.b > at:
            out += bytes([2]) + struct.pack("<I", block.b - at) + data[at:block.b]
        if block.size:
            out += bytes([1]) + struct.pack("<II", block.a, block.size)
        at = block.b + block.size
    if at < len(data):
        out += bytes([2]) + struct.pack("<I", len(data) - at) + data[at:]
    return bytes(out)


def apply_delta(base, delta):
    """The reference decoder, matching lib/package_delta.c."""
    out, at = bytearray(), 0
    while at < len(delta):
        op = delta[at]
        if op == 1:
            offset, length = struct.unpack_from("<II", delta, at + 1)
            out += base[offset:offset + length]
            at += 9
        elif op == 2:
            (length,) = struct.unpack_from("<I", delta, at + 1)
            out += delta[at + 5:at + 5 + length]
            at += 5 + length
        else:
            raise ValueError("bad delta")
    return bytes(out)


def build(manifest_path, key, executable, force_v2=False):
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    entries = manifest["packages"]
    v3 = manifest.get("format") == 3 or any(isinstance(source, dict) for entry in entries
                                            for source in entry.get("files", {}).values())
    v2 = v3 or force_v2 or manifest.get("format") == 2 or any("arch" in entry for entry in entries) or len(entries) > 8
    limit = 16 if v2 else 8
    if not isinstance(entries, list) or not 1 <= len(entries) <= limit:
        raise ValueError(f"A repository contains one to {limit} releases")
    public_key = public_key_xy(key, executable)
    magic = b"OUROSRP3" if v3 else b"OUROSRP2" if v2 else b"OUROSRP1"
    body = bytearray(magic + bytes([len(entries)]) + bytes(7) + public_key)
    seen = set()
    for entry in entries:
        ident = identity(entry)
        arch = parse_arch(entry["arch"]) if "arch" in entry else 0
        key_id = (ident, arch) if v2 else ident
        if key_id in seen:
            raise ValueError("Duplicate package name, version and architecture")
        seen.add(key_id)
        files = entry["files"]
        deps = entry.get("requires", [])
        if not isinstance(files, dict) or not 1 <= len(files) <= 4:
            raise ValueError("A release contains one to four files")
        if not isinstance(deps, list) or len(deps) > 3:
            raise ValueError("A release declares up to three dependencies")
        dep_names = {dep["name"] for dep in deps}
        if len(dep_names) != len(deps) or entry["name"] in dep_names:
            raise ValueError("Duplicate or self dependency")
        meta = bytes([arch, len(files), len(deps)]) if v2 else bytes([len(files), len(deps)])
        body.extend(ident + meta)
        for dep in deps:
            body.extend(identity(dep))
        for name, source in sorted(files.items()):
            delta_from = None
            if isinstance(source, dict):
                delta_from = source.get("delta_from")
                source = source["source"]
            member = manifest_path.parent / source
            member_limit = 49152 if v2 else 32768
            if member.stat().st_size > member_limit:
                raise ValueError(f"Package member exceeds {member_limit} bytes: {member}")
            data = member.read_bytes()
            if len(data) > member_limit:
                raise ValueError(f"Package member exceeds {member_limit} bytes: {member}")
            if name == "main.elf" and arch in ARCH_MACHINE:
                if len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01" or struct.unpack_from("<H", data, 18)[0] != ARCH_MACHINE[arch]:
                    raise ValueError(f"{member} e_machine does not match declared arch")
            body.extend(field(name, FILE, 24) + struct.pack("<I", len(data)))
            if not v3:
                body.extend(hashlib.sha256(data).digest() + data)
                continue
            if delta_from:
                if name == "compat.txt":
                    raise ValueError("compat.txt cannot be a delta")
                base = (manifest_path.parent / delta_from).read_bytes()
                payload = encode_delta(base, data)
                if apply_delta(base, payload) != data:
                    raise AssertionError("delta does not rebuild the member")
                record = bytes([1]) + hashlib.sha256(base).digest() + struct.pack("<I", len(payload))
            else:
                payload, record = data, bytes([0]) + bytes(32) + struct.pack("<I", len(data))
            body.extend(hashlib.sha256(data).digest() + record + payload)
    if len(body) + 64 > 65536:
        raise ValueError("Signed repository exceeds 64 KiB")
    signature = openssl(executable, ["dgst", "-sha256", "-sign", str(key)], body)
    return bytes(body) + compact_signature(signature), hashlib.sha256(public_key).hexdigest()


def build_discovery(entries, key, executable):
    if not 1 <= len(entries) <= 8:
        raise ValueError("Discovery index accepts one to eight rows")
    public_key = public_key_xy(key, executable)
    body = bytearray(b"OUROSIX2" + bytes([len(entries)]) + bytes(7) + public_key)
    for spec in entries:
        parts = spec.split(":", 2)
        if len(parts) != 3:
            raise ValueError(f"Expected ARCH:/http/path:LOCAL_FILE, got {spec!r}")
        arch = parse_arch(parts[0])
        http_path = parts[1]
        if not valid_discovery_path(http_path):
            raise ValueError(f"Invalid discovery path {http_path!r}")
        payload = Path(parts[2]).read_bytes()
        if not 144 <= len(payload) <= 65536:
            raise ValueError(f"Catalog size out of range: {parts[2]}")
        row = bytearray(96)
        row[0] = arch
        row[1] = 1
        struct.pack_into("<I", row, 4, len(payload))
        row[8:40] = hashlib.sha256(payload).digest()
        encoded_path = http_path.encode("ascii")
        row[40:40 + len(encoded_path)] = encoded_path
        body.extend(row)
    signature = openssl(executable, ["dgst", "-sha256", "-sign", str(key)], body)
    return bytes(body) + compact_signature(signature), hashlib.sha256(public_key).hexdigest()


def build_rotation(old_key, new_key, sequence, retire, executable):
    if not 1 <= sequence <= 0xFFFFFFFF:
        raise ValueError("Rotation sequence must be in 1..2^32-1")
    old_pub = public_key_xy(old_key, executable)
    new_pub = public_key_xy(new_key, executable)
    if old_pub == new_pub:
        raise ValueError("Rotation requires two distinct signing keys")
    flags = 1 if retire else 0
    body = struct.pack("<8sII", b"OUROSKR1", sequence, flags) + old_pub + new_pub
    old_sig = compact_signature(openssl(executable, ["dgst", "-sha256", "-sign", str(old_key)], body))
    new_sig = compact_signature(openssl(executable, ["dgst", "-sha256", "-sign", str(new_key)], body))
    return (body + old_sig + new_sig,
            hashlib.sha256(old_pub).hexdigest(),
            hashlib.sha256(new_pub).hexdigest())

def build_freshness(catalog, arch, sequence, not_before, expires, key, executable):
    payload = catalog.read_bytes()
    target = parse_arch(arch)
    if not target or not 1 <= sequence < 2**64 or not 0 < not_before < expires < 2**64:
        raise ValueError("Fresh metadata requires a target, positive sequence and ordered UTC validity")
    if not 144 <= len(payload) <= 65536:
        raise ValueError("Catalog size out of range")
    public = public_key_xy(key, executable)
    body = struct.pack("<8sB7xQQQII", b"OUROSFR1", target, sequence, not_before, expires, len(payload), 0)
    body += hashlib.sha256(payload).digest() + public
    signature = compact_signature(openssl(executable, ["dgst", "-sha256", "-sign", str(key)], body))
    return body + signature, hashlib.sha256(public).hexdigest()

def build_sandbox(root, mask, address, port, interface):
    import ipaddress
    if not root.startswith("/data/") or not 6 < len(root) < 96:
        raise ValueError("Sandbox root must be a canonical directory below /data")
    if not re.fullmatch(r"/[A-Za-z0-9._/-]+", root) or "//" in root or ".." in root or root.endswith("/"):
        raise ValueError("Invalid sandbox root")
    if not 0 <= mask <= 15 or not 0 <= port <= 65535 or interface not in (0, 1):
        raise ValueError("Invalid sandbox policy")
    peer = ipaddress.IPv4Address(address).packed
    if (not port and (any(peer) or interface)) or (port and (not mask & 2 or not peer[0] or peer[0]>=224)):
        raise ValueError("Invalid sandbox network endpoint")
    return struct.pack("<8sI96s4sHBB", b"OUROSSB1", mask, root.encode("ascii"), peer, port, interface, 0)


def valid_release_path(path):
    if not isinstance(path, str) or not path or path.startswith("/") or path.endswith("/") or "\\" in path or ".." in path:
        return False
    parts = path.split("/")
    if len(parts) > 2 or any(not 1 <= len(seg) <= 12 for seg in parts):
        return False
    return re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*(/[A-Za-z0-9][A-Za-z0-9._-]*)?", path) is not None


def build_release(entries, sequence, arch_name, key, executable):
    if not 1 <= sequence <= 0xFFFFFFFF:
        raise ValueError("Release sequence must be >= 1")
    if not 1 <= len(entries) <= 12:
        raise ValueError("Release accepts 1..12 files")
    arch = parse_arch(arch_name)
    public_key = public_key_xy(key, executable)
    body = bytearray(struct.pack("<8sIBB2x", b"OUROSOS1", sequence, arch, len(entries)) + public_key)
    row = struct.Struct("<24sI32s")
    signature_bytes = 64
    seen = set()
    for spec in entries:
        rel_path, src = spec.split("=", 1)
        if not valid_release_path(rel_path) or rel_path.upper() in seen:
            raise ValueError(f"Invalid or duplicate release path {rel_path!r}")
        seen.add(rel_path.upper())
        remaining = RELEASE_MAX_BYTES - len(body) - row.size - signature_bytes
        if remaining <= 0:
            raise ValueError("Signed release exceeds 4 MiB limit")
        with Path(src).open("rb") as member:
            data = member.read(remaining + 1)
        if len(data) > remaining:
            raise ValueError("Signed release exceeds 4 MiB limit")
        if not data:
            raise ValueError(f"Release member size out of bounds: {src}")
        if rel_path.upper() == "OUROS.IMG" and arch == 1 and (len(data) < 64 or data[56:60] != b"ARM\x64"):
            raise ValueError("OUROS.IMG must carry an AArch64 Image header")
        body.extend(row.pack(rel_path.encode("ascii"), len(data), hashlib.sha256(data).digest()))
        body.extend(data)
    signature = compact_signature(openssl(executable, ["dgst", "-sha256", "-sign", str(key)], body))
    return bytes(body) + signature, hashlib.sha256(public_key).hexdigest()


def default_openssl():
    for candidate in ("C:/msys64/usr/bin/openssl.exe", shutil.which("openssl"),
                      "C:/Program Files/Git/usr/bin/openssl.exe"):
        try:
            if candidate and Path(candidate).is_file():
                return candidate
        except OSError:
            continue
    return "openssl"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--key", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--v2", action="store_true")
    parser.add_argument("--discovery-out", type=Path)
    parser.add_argument("--discovery-entry", action="append", default=[])
    parser.add_argument("--discovery-path", default="/repo.opkg")
    parser.add_argument("--rotate-out", type=Path)
    parser.add_argument("--new-key", type=Path)
    parser.add_argument("--seq", type=int, default=1)
    parser.add_argument("--keep-old", action="store_true")
    parser.add_argument("--release-out", type=Path)
    parser.add_argument("--release-arch", default="aarch64")
    parser.add_argument("--release-file", action="append", default=[])
    parser.add_argument("--fresh-out", type=Path)
    parser.add_argument("--fresh-catalog", type=Path)
    parser.add_argument("--fresh-arch", default="aarch64")
    parser.add_argument("--not-before", type=int)
    parser.add_argument("--expires", type=int)
    parser.add_argument("--sandbox-out", type=Path)
    parser.add_argument("--sandbox-root")
    parser.add_argument("--sandbox-mask", type=int, default=0)
    parser.add_argument("--sandbox-peer", default="0.0.0.0")
    parser.add_argument("--sandbox-port", type=int, default=0)
    parser.add_argument("--sandbox-interface", type=int, default=0)
    parser.add_argument("--openssl", default=default_openssl())
    args = parser.parse_args()
    try:
        if not args.manifest and not args.discovery_out and not args.rotate_out and not args.release_out and not args.fresh_out and not args.sandbox_out:
            raise ValueError("Provide --manifest, --discovery-out, --rotate-out, or --release-out")
        if (args.manifest or args.discovery_out or args.rotate_out or args.release_out or args.fresh_out) and not args.key:
            raise ValueError("Signed output requires --key")
        if args.sandbox_out:
            if not args.sandbox_root:
                raise ValueError("Sandbox policy requires --sandbox-root")
            with args.sandbox_out.open("xb") as out:
                out.write(build_sandbox(args.sandbox_root,args.sandbox_mask,args.sandbox_peer,args.sandbox_port,args.sandbox_interface))
            print(f"Sandbox policy {args.sandbox_out}; include it as sandbox.bin in the signed repository")
        if args.manifest:
            if not args.output:
                raise ValueError("--output is required with --manifest")
            data, pin = build(args.manifest, args.key, args.openssl, force_v2=args.v2)
            with args.output.open("xb") as output:
                output.write(data)
            print(f"pkgtrust {pin}")
            print(f"Signed repository {args.output} ({len(data)} bytes)")
        if args.discovery_out:
            specs = list(args.discovery_entry)
            if not specs:
                if not args.output:
                    raise ValueError("Provide --discovery-entry or --output")
                specs = [f"any:{args.discovery_path}:{args.output}"]
            idx_data, idx_pin = build_discovery(specs, args.key, args.openssl)
            with args.discovery_out.open("xb") as idx_file:
                idx_file.write(idx_data)
            print(f"pkgtrust {idx_pin}")
            print(f"Signed discovery index {args.discovery_out} ({len(idx_data)} bytes)")
        if args.rotate_out:
            if not args.new_key:
                raise ValueError("--new-key is required with --rotate-out")
            rot, old_pin, new_pin = build_rotation(args.key, args.new_key, args.seq, not args.keep_old, args.openssl)
            with args.rotate_out.open("xb") as rot_file:
                rot_file.write(rot)
            print(f"pkgtrust_old {old_pin}")
            print(f"pkgtrust_new {new_pin}")
            print(f"Signed rotation {args.rotate_out} ({len(rot)} bytes)")
        if args.release_out:
            if not args.release_file:
                raise ValueError("--release-file NAME=PATH is required with --release-out")
            rel, pin = build_release(args.release_file, args.seq, args.release_arch, args.key, args.openssl)
            with args.release_out.open("xb") as rel_file:
                rel_file.write(rel)
            print(f"pkgtrust {pin}")
            print(f"Signed release {args.release_out} ({len(rel)} bytes)")
        if args.fresh_out:
            catalog = args.fresh_catalog or args.output
            if not catalog or args.not_before is None or args.expires is None:
                raise ValueError("Fresh metadata requires a catalog and UTC validity bounds")
            metadata, pin = build_freshness(catalog, args.fresh_arch, args.seq, args.not_before, args.expires, args.key, args.openssl)
            with args.fresh_out.open("xb") as out:
                out.write(metadata)
            print(f"Signed freshness metadata {args.fresh_out} ({len(metadata)} bytes); pin {pin}")
    except (ValueError, KeyError, TypeError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Repository build failed: {error}\n")


if __name__ == "__main__":
    main()
