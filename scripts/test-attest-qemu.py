#!/usr/bin/env python3
"""Remote attestation of a QEMU device over HTTPS (task 595).

The device creates its key with `attest provision` and prints the public key
on its console, where the verifier enrolls it. uhttpd then serves signed
documents at /attest/NONCE and scripts/attest-verify.py checks them.
Five boots of one disk:

1. known-good: learn the policy, accept a fresh document, and refuse a
   replayed document, an edited event log and an unexpected program;
2. reboot: the learned policy accepts the same software again;
3. different boot arguments: refused (firmware.bootargs);
4. a different kernel image (one byte of read-only data): refused;
5. a re-provisioned device key: refused (not the enrolled key).

    python scripts/test-attest-qemu.py [--image build/ci-fixture/work.img]
"""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import runpy
import shutil
import socket
import ssl
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
Guest = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))["Guest"]
VERIFY = runpy.run_path(str(ROOT / "scripts/attest-verify.py"))
FAT = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
if not QEMU.exists():
    QEMU = Path(shutil.which("qemu-system-aarch64") or QEMU)
BOOT_ARGS = "ouros.startup=monitor"
# One byte of kernel read-only data: a console message's capital letter.
PATCH = (b"Measured boot events=", b"Measured boot Events=")


def tls_identity(directory, openssl):
    """A P-256 certificate and its private scalar, as uhttpd's identity file."""
    key, der = directory / "leaf.key", directory / "leaf.der"
    subprocess.run([openssl, "req", "-new", "-x509", "-newkey", "ec", "-pkeyopt",
                    "ec_paramgen_curve:prime256v1", "-sha256", "-days", "2", "-nodes",
                    "-subj", "/CN=device.test", "-addext", "subjectAltName=DNS:device.test",
                    "-keyout", str(key), "-outform", "DER", "-out", str(der)],
                   check=True, capture_output=True)
    sec1 = subprocess.run([openssl, "ec", "-in", str(key), "-outform", "DER"],
                          check=True, capture_output=True).stdout
    # ECPrivateKey: SEQUENCE { INTEGER 1, OCTET STRING (32) d, ... }
    at = sec1.index(b"\x02\x01\x01\x04\x20") + 5
    certificate = der.read_bytes()
    ca = directory / "device.pem"
    ca.write_text(ssl.DER_cert_to_PEM_cert(certificate), encoding="ascii")
    return certificate + sec1[at:at + 32], ca


def add_boot_file(image, name, data):
    base, extension = name.split(".")
    key = base.ljust(8).encode() + extension.ljust(3).encode()
    with open(image, "r+b") as file:
        _kind, start, length = FAT["partition"](FAT["read"](file, 0), 0)
        fat = FAT["Fat"](file, start, length)
        if fat.find(key) is None:
            fat.add_file(key, data)


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


@contextmanager
def device(work, disk, tag, *, kernel=OUT / "kernel.bin", append=BOOT_ARGS):
    port = free_port()
    with Guest(QEMU, kernel, disk, port, OUT / f"attest-{tag}.log", append=append) as guest:
        guest.boot(net=True)
        guest.shell()
        yield guest, f"https://127.0.0.1:{port}"


def serve(guest):
    guest.send("bg 240 uhttpd https 7018 /data 230 /boot/QTESTATT.BIN")
    guest.wait("uhttpd: https port=7018")


def document(url, ca):
    nonce = os.urandom(32)
    return VERIFY["fetch"](url, nonce, ca), nonce


def expect_refused(reasons, prefix, case):
    if not any(reason.startswith(prefix) for reason in reasons):
        raise RuntimeError(f"{case}: expected a {prefix!r} refusal, got {reasons}")
    print(f"PASS: {case} refused: {reasons[0]}", flush=True)


def provision(guest, replace=False):
    guest.send("attest provision replace" if replace else "attest provision")
    guest.wait(r"^attest: device key ready in /data/\.attest$")
    x = guest.wait(r"^attest: public x ([0-9a-f]{64})$").group(1)
    y = guest.wait(r"^attest: public y ([0-9a-f]{64})$").group(1)
    guest.wait(r"^child exit=0$")
    return bytes.fromhex(x + y)


def run(image, kernel, openssl, work):
    disk = work / "attest.img"
    shutil.copyfile(image, disk)
    identity, ca = tls_identity(work, openssl)
    add_boot_file(disk, "QTESTATT.BIN", identity)
    with device(work, disk, "learn", kernel=kernel) as (guest, url):
        public = provision(guest)
        serve(guest)
        text, nonce = document(url, ca)
        policy, offered = VERIFY["learn"](text)
        if offered != public:
            raise RuntimeError("The document names a key other than the one the console printed")
        reasons = VERIFY["verify"](text, nonce, public, policy)
        if reasons:
            raise RuntimeError(f"The known-good document was refused: {reasons}")
        programs = sorted(entry["label"] for entry in policy["programs"])
        print(f"PASS: known-good document accepted ({len(policy['boot'])} boot values, programs {programs}).",
              flush=True)
        _text, fresh = document(url, ca)
        expect_refused(VERIFY["verify"](text, fresh, public, policy), "nonce:", "replayed document")
        lines = text.split("\n")
        index = next(i for i, line in enumerate(lines) if line.startswith("event "))
        digit = 6 + 2 * 80  # first hex digit of the event's digest
        lines[index] = lines[index][:digit] + ("1" if lines[index][digit] == "0" else "0") + lines[index][digit + 1:]
        expect_refused(VERIFY["verify"]("\n".join(lines), nonce, public, policy), "signature:", "edited event log")
        guest.app("hello")
        text, nonce = document(url, ca)
        expect_refused(VERIFY["verify"](text, nonce, public, policy), "program:", "unexpected program")
    with device(work, disk, "reboot", kernel=kernel) as (guest, url):
        serve(guest)
        text, nonce = document(url, ca)
        reasons = VERIFY["verify"](text, nonce, public, policy)
        if reasons:
            raise RuntimeError(f"The same software was refused after a reboot: {reasons}")
        print("PASS: the learned policy accepted the same software after a reboot.", flush=True)
    with device(work, disk, "bootargs", kernel=kernel, append=BOOT_ARGS + " ouros.label=changed") as (guest, url):
        serve(guest)
        text, nonce = document(url, ca)
        expect_refused(VERIFY["verify"](text, nonce, public, policy), "boot: firmware.bootargs", "changed boot arguments")
    image_bytes = kernel.read_bytes()
    if image_bytes.count(PATCH[0]) != 1:
        raise RuntimeError("The kernel patch target is missing or not unique")
    changed = work / "kernel-changed.bin"
    changed.write_bytes(image_bytes.replace(*PATCH))
    with device(work, disk, "kernel", kernel=changed) as (guest, url):
        serve(guest)
        text, nonce = document(url, ca)
        expect_refused(VERIFY["verify"](text, nonce, public, policy), "boot: kernel.rodata", "different kernel image")
    with device(work, disk, "rekey", kernel=kernel) as (guest, url):
        if provision(guest, replace=True) == public:
            raise RuntimeError("attest provision replace kept the old key")
        serve(guest)
        text, nonce = document(url, ca)
        expect_refused(VERIFY["verify"](text, nonce, public, policy), "signature:", "re-provisioned device key")


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--image", type=Path, default=ROOT / "build/ci-fixture/work.img")
    cli.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    cli.add_argument("--openssl", default=shutil.which("openssl") or r"C:/Program Files/Git/usr/bin/openssl.exe")
    args = cli.parse_args()
    with tempfile.TemporaryDirectory(dir=OUT, prefix="attest-") as work:
        run(args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.openssl, Path(work))
    print("PASS: remote attestation accepted known-good software and refused six kinds of tampering.", flush=True)


if __name__ == "__main__":
    main()
