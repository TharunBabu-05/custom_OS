"""Exercise stock TLS reference peers from AArch64 HTTPGET.ELF."""
from contextlib import ExitStack, contextmanager
from datetime import datetime, timezone
import hashlib
import os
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
    bundle = certs / "ROOTS.BIN"
    subprocess.run([sys.executable, ROOT / "scripts/make-tls-bundle.py", bundle, ec_root, rsa_root], check=True)
    replacement = certs / "NEWROOT.BIN"
    subprocess.run([sys.executable, ROOT / "scripts/make-tls-bundle.py", replacement, rsa_root], check=True)
    corrupt = certs / "BADROOT.BIN"
    data = bytearray(bundle.read_bytes())
    data[-1] ^= 1
    corrupt.write_bytes(data)
    seed = certs / "data-v5.bin"
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
                    ". ./scripts/data-format.ps1; [IO.File]::WriteAllBytes($env:OUROS_TLS_TEST_SEED, "
                    "(New-OurOSDataPartition -Version 5))"],
                   cwd=ROOT, env={**os.environ, "OUROS_TLS_TEST_SEED": str(seed)}, check=True)
    write_disk(disk, seed, [httpget, ec_root, rsa_root, bundle, corrupt, replacement,
                            BUILD / "apps/SHELL.ELF", BUILD / "apps/WC.ELF"])
    devices = ["-device", "qemu-xhci,id=xhci,p3=0",
               "-drive", f"file={disk},if=none,format=raw,id=media",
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
    def prepare(guest, online=True):
        PLATFORM["timer"](guest)
        guest.check("storageinit", "/boot: FAT32")
        guest.check("datainit", "/data: OurOS extents v5")
        stamp = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        guest.check(f"utc set {stamp}", "source=operator")
        if not online:
            return
        guest.check("tcpwindow large", "128 KiB queues")
        guest.check("qnet static 10.0.2.15", "virtio-net static /24 started")
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            state = guest.check("qnet", " address=")
            if "virtio-net ready address=10.0.2.15" in state:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError(f"QEMU link did not initialize: {state}")

    def status(guest, code=0):
        result = guest.wait("process=0 path=")
        if f"state=exited code={code} " not in result:
            raise RuntimeError(result)
        guest.wait("App resources restored")

    def finish(guest, *, cut=False):
        if cut:
            guest.process.kill()
            guest.process.wait(timeout=15)
        else:
            guest.check("poweroff", "Poweroff: storage synchronized")
            assert guest.process.wait(timeout=15) == 0
        # Drain through EOF before the session closes the Windows pipe.
        while guest.output.get(timeout=5) is not None:
            pass

    with ExitStack() as stack:
        peers = [stack.enter_context(https_peer(fixture, *profile[:5])) for profile in profiles]
        guest = stack.enter_context(PLATFORM["session"](BUILD / "handoff-test/kernel.elf", devices))
        prepare(guest)
        for candidate, marker in ((bundle,"installed"),(corrupt,"rejected")):
            seal = hashlib.sha256(candidate.read_bytes()).hexdigest()
            guest.check(f"trustbundle /boot/{candidate.name} {seal}", f"TLS trust bundle {marker}.")
        for profile, (port, output) in zip(profiles, peers):
            _, _, suite, group, signature, anchor = profile
            command = f"appterm 60 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test /check 1 /boot/{anchor}"
            guest.check(command, f"OurOS reference HTTPS {suite}", timeout=65)
            status(guest)
            if output.get(timeout=5) != f"HTTPS served {suite} fixture.test":
                raise RuntimeError("Reference peer did not complete the expected TLS exchange")
            print(f"PASS: AArch64 QEMU HTTPS {suite}, {group}, {signature}.", flush=True)
        port, output = peers[0]
        next_port, next_output = peers[1]
        suite = profiles[0][2]
        command = f"appterm 60 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test"
        for route, options, expected_host, server_output in (
                ("/redirect", "", "fixture.test", output),
                (f"/cross?port={next_port}", " peer.fixture.test=10.0.2.2", "peer.fixture.test", next_output)):
            guest.check(f"{command} {route} 1 system{options}", f"OurOS reference HTTPS {suite}", 65)
            status(guest)
            assert server_output.get(timeout=5) == f"HTTPS served {suite} {expected_host}"
        for route in ("/loop", "/downgrade", f"/cross?port={next_port}", "/short", "/conflict"):
            guest.check(f"{command} {route} 1 system", "httpget: response incomplete or rejected.", 65)
            status(guest, 1)
        print("PASS: same-origin and configured cross-origin HTTPS redirects, loop limit, downgrade and unmapped host rejection.")
        guest.check(f"{command} /resume 2 system", "Full TLS", 65)
        guest.wait("Resumed TLS", 65)
        status(guest)
        print("PASS: OpenSSL observed a new HTTPS connection resume its TLS session.")
        guest.check("appterm 150 /boot/SHELL.ELF", "OurOS EL0 shell")
        guest.check(f"httpget 10.0.2.2 {port} fixture.test /large 2 system | wc", "0 1 2162688", 130)
        guest.wait("pipeline exit=0")
        first, second = output.get(timeout=5).split(), output.get(timeout=5).split()
        assert first[:4] == ["Large", "body", "served", "1"] and second[:4] == ["Large", "body", "served", "2"]
        assert first[-1] == second[-1]
        guest.check("exit", "App resources restored")
        print("PASS: 2 MiB fixed-length and 64 KiB chunked bodies streamed over one HTTPS connection.")
        guest.check("fileinfo", "Open files: 0/16")
        finish(guest)
        config = certs / "interrupted-write.cfg"
        config.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\n', encoding="ascii")
        fault = config.relative_to(ROOT).as_posix()
        fault_devices = [arg.replace(f"file={disk},", f"file=blkdebug:{fault}:{disk},") for arg in devices]
        with PLATFORM["session"](BUILD / "handoff-test/kernel.elf", fault_devices) as interrupted:
            prepare(interrupted, online=False)
            seal = hashlib.sha256(replacement.read_bytes()).hexdigest()
            interrupted.check(f"trustbundle /boot/{replacement.name} {seal}", "TLS trust bundle storage error.")
            finish(interrupted, cut=True)
        with PLATFORM["session"](BUILD / "handoff-test/kernel.elf", devices) as reboot:
            prepare(reboot)
            reboot.check(f"{command} /check 1 system", f"OurOS reference HTTPS {suite}", 65)
            status(reboot)
            assert output.get(timeout=5) == f"HTTPS served {suite} fixture.test"
            finish(reboot)
            print("PASS: accepted trust bundle retained after corrupt replacement, injected write failure and reboot.")


if __name__ == "__main__":
    fixture = Path(sys.argv[1]).resolve(strict=True)
    os.chdir(ROOT)
    with TemporaryDirectory(dir=BUILD) as directory:
        verify(fixture, Path(directory))
