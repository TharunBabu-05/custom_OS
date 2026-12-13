"""Exercise stock TLS reference peers from AArch64 HTTPGET.ELF."""
from contextlib import ExitStack, contextmanager
from datetime import datetime, timezone
from pathlib import Path
import queue
import runpy
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
PLATFORM = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
write_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]


@contextmanager
def https_peer(fixture, key, chain, suite, group, signature):
    args = ["node", ROOT / "tests/tls13_stream_fixture.mjs", "https", key, chain, suite, group, signature]
    with subprocess.Popen(args, cwd=fixture, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, encoding="utf-8") as peer:
        output = queue.Queue()

        def collect():
            for line in peer.stdout:
                output.put(line.strip())

        Thread(target=collect, daemon=True).start()
        try:
            marker = output.get(timeout=10)
            if not marker.startswith("PORT "):
                raise RuntimeError(f"Reference HTTPS fixture did not report its port: {marker}")
            yield int(marker.split()[1]), output
        finally:
            peer.stdin.close()
            try:
                peer.wait(timeout=5)
            except subprocess.TimeoutExpired:
                peer.kill()
                peer.wait()


def verify(fixture, certs):
    ec_root, rsa_root = (certs / name for name in ("ECROOT.DER", "RSAROOT.DER"))
    shutil.copyfile(fixture / "root.der", ec_root)
    shutil.copyfile(fixture / "rsa-root.der", rsa_root)
    httpget = BUILD / "apps/HTTPGET.ELF"
    disk = certs / "tls-test.img"
    write_disk(disk, None, [httpget, ec_root, rsa_root])
    devices = ["-device", "qemu-xhci,id=xhci,p3=0",
               "-drive", f"file={disk},if=none,format=raw,readonly=on,id=media",
               "-device", "usb-storage,bus=xhci.0,drive=media",
               "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
               "-netdev", "user,id=lan", "-device", "virtio-net-device,netdev=lan"]
    profiles = [
        ("leaf.key", "chain.pem", "TLS_AES_128_GCM_SHA256", "prime256v1",
         "ecdsa_secp256r1_sha256", ec_root.name),
        ("leaf.key", "chain.pem", "TLS_AES_128_GCM_SHA256", "X25519",
         "ecdsa_secp256r1_sha256", ec_root.name),
        ("rsa-leaf.key", "rsa-chain.pem", "TLS_AES_256_GCM_SHA384", "X25519",
         "rsa_pss_rsae_sha256", rsa_root.name),
    ]
    with ExitStack() as stack:
        peers = [stack.enter_context(https_peer(fixture, *profile[:5])) for profile in profiles]
        guest = stack.enter_context(PLATFORM["session"](BUILD / "handoff-test/kernel.elf", devices))
        PLATFORM["timer"](guest)
        guest.check("storageinit", "/boot: FAT32")
        guest.check("qnet static 10.0.2.15", "virtio-net static /24 started")
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            state = guest.check("qnet", " address=")
            if "virtio-net ready address=10.0.2.15" in state:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError(f"QEMU link did not initialize: {state}")
        stamp = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        guest.check(f"utc set {stamp}", "source=operator")
        for profile, (port, output) in zip(profiles, peers):
            _, _, suite, group, signature, anchor = profile
            command = f"appterm 60 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test /check 1 /boot/{anchor}"
            guest.check(command, f"OurOS reference HTTPS {suite}", timeout=65)
            result = guest.wait("process=0 path=")
            if "state=exited code=0 " not in result:
                raise RuntimeError(result)
            guest.wait("App resources restored")
            if output.get(timeout=5) != f"HTTPS served {suite} fixture.test":
                raise RuntimeError("Reference peer did not complete the expected TLS exchange")
            print(f"PASS: AArch64 QEMU HTTPS {suite}, {group}, {signature}.", flush=True)
        guest.check("fileinfo", "Open files: 0/16")


if __name__ == "__main__":
    with TemporaryDirectory(dir=BUILD) as directory:
        verify(Path(sys.argv[1]).resolve(strict=True), Path(directory))
