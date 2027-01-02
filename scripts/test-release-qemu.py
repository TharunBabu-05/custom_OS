"""End-to-end Phase 67 QEMU verification: spare-drive install, user isolation, catalog refresh, signer rotation, refused/interrupted upgrades, and A/B recovery."""

import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import queue
import re
import runpy
import shutil
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
from zipfile import ZipFile
from release_diagnostics import GuestBootError, event
from ci_qemu import Evidence


ROOT = Path(__file__).resolve().parents[1]


class ReleaseGuest:
    def __init__(self, qemu, kernel, disk, port, log, *, nvme_disk=None, append="ouros.startup=monitor ouros.bootslot=auto",
                 command=None, block_debug=None, smp=1, network_args=None, extra_forwards=(), serial_socket=False,
                 virtio_storage=False, drive_cache=None, memory_mib=256, icount_shift=None):
        self.log = log
        self.booting = True
        self.output = queue.Queue()
        self.lines = []
        self.stderr = log.with_suffix(".stderr.log").open("wb")
        if command is None:
            backing = f"blkdebug:{block_debug}:{disk}" if block_debug is not None else disk
            cache = f",cache={drive_cache}" if drive_cache else ""
            forwards = ((port, 7018),) + tuple(extra_forwards) if port else tuple(extra_forwards)
            network = "user,id=lan" + "".join(f",hostfwd=tcp:127.0.0.1:{host}-:{guest}" for host, guest in forwards)
            command = [
                str(qemu), "-machine", "virt-9.2,virtualization=on,secure=off",
                "-cpu", "cortex-a76", "-accel", "tcg", "-m", str(memory_mib), "-smp", str(smp),
                "-display", "none", "-monitor", "none", "-serial", "stdio",
                "-kernel", str(kernel), "-append", append,
                "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
                "-device", "virtio-net-device,netdev=lan",
                "-netdev", network,
                "-drive", f"file={backing},if=none,format=raw,id=disk{cache}",
            ]
            if virtio_storage:
                command.extend(["-device", "virtio-blk-device,drive=disk"])
            else:
                command.extend(["-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=disk"])
            if network_args:
                command.extend(network_args)
            if icount_shift is not None:
                command.extend(["-icount", f"shift={icount_shift},sleep=on"])
        if nvme_disk is not None:
            command.extend([
                "-drive", f"file={nvme_disk},if=none,format=raw,id=nv0",
                "-device", "nvme,drive=nv0,serial=SPARE0",
            ])
        self.serial = None
        listener = None
        if serial_socket:
            command = list(command)
            index = command.index("-serial") + 1
            if command[index] != "stdio":
                raise ValueError("Socket serial requires a stdio serial argument to replace")
            listener = socket.socket()
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(0.2)
            command[index] = f"tcp:127.0.0.1:{listener.getsockname()[1]},nodelay=on"
        self.command = command
        event("start", command, uart=str(log), stderr=self.stderr.name)
        self.evidence = Evidence(command, log.stem)
        try:
            self.process = self.evidence.start(
                command, stdin=subprocess.DEVNULL if listener else subprocess.PIPE,
                stdout=subprocess.DEVNULL if listener else subprocess.PIPE, stderr=self.stderr)
            if listener:
                until = time.monotonic() + 15
                while True:
                    try:
                        self.serial, _ = listener.accept()
                        break
                    except TimeoutError:
                        if self.process.poll() is not None or time.monotonic() >= until:
                            if self.process.poll() is None:
                                self.process.kill()
                            self.process.wait()
                            error = GuestBootError(f"QEMU did not connect its serial socket. See {self.stderr.name}")
                            self.evidence.missing(True)
                            self.evidence.finish(self.process, error)
                            raise error
                self.serial_input = self.serial.makefile("rb")
        except (OSError, GuestBootError):
            self.stderr.close()
            raise
        finally:
            if listener:
                listener.close()
        self.capture_thread = threading.Thread(target=self.capture, daemon=True)
        self.capture_thread.start()

    def capture(self):
        stream = self.serial_input if self.serial else self.process.stdout
        try:
            self.evidence.capture(stream, lambda line: self.output.put(
                line.decode("utf-8", errors="replace").rstrip("\r\n")))
        except ConnectionResetError:
            if not self.serial:
                raise
        finally:
            self.output.put(None)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        killed = self.process.poll() is None
        if killed:
            self.process.kill()
        self.process.wait(timeout=10)
        event("exit", self.command, status=self.process.returncode, killed_by_harness=killed,
              uart=str(self.log), stderr=self.stderr.name)
        self.capture_thread.join(timeout=3)
        self.evidence.finish(self.process, _exc[1], killed)
        while not self.output.empty():
            line = self.output.get_nowait()
            if line is not None:
                self.lines.append(line)
        self.log.write_text("\n".join(self.lines) + "\n", encoding="utf-8")
        self.stderr.close()
        if self.serial:
            self.serial_input.close()
            self.serial.close()
        else:
            self.process.stdin.close()
            self.process.stdout.close()

    def wait(self, pattern, timeout=45):
        deadline = time.monotonic() + timeout
        eof = False
        while time.monotonic() < deadline:
            try:
                line = self.output.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                eof = True
                break
            self.lines.append(line)
            match = re.search(pattern, line)
            if match:
                self.evidence.assertion(pattern)
                if "Kernel monitor ready" in line or "OurOS EL0 shell" in line:
                    self.booting = False
                return match
        self.evidence.missing(eof)
        error = GuestBootError if self.booting else RuntimeError
        raise error(f"Missing {pattern!r}. See {self.log}\n" + "\n".join(self.lines[-20:]))

    def send(self, line):
        if self.serial:
            self.serial.sendall((line + "\r").encode("ascii"))
            return
        # QEMU's Windows stdio backend drops a byte the guest UART refuses. A
        # monitor command that writes the disk stops reading input for tens
        # of milliseconds, so type slowly enough that the 16-byte FIFO covers
        # 240 ms, as test-qemu-diagnostics.py does (a lost byte broke
        # test-network-services.py at 5 ms per byte).
        for byte in (line + "\r\n").encode("ascii"):
            self.process.stdin.write(bytes([byte]))
            self.process.stdin.flush()
            time.sleep(0.015)

    def expect(self, command, pattern, timeout=45):
        self.send(command)
        return self.wait(pattern, timeout)

    def expect_command(self, command, pattern, timeout=45):
        """Confirm a normal echoed command before accepting its result.

        Use for monitor and cooked shell commands. Hidden input and raw
        applications retain send()/expect(), since they may suppress echo.
        """
        if "\r" in command or "\n" in command:
            raise ValueError("Expected one serial command line")
        deadline = time.monotonic() + timeout
        self.send(command)
        self.wait(r"^(?:>\s*|user:[^\r\n]*\$\s*)?" + re.escape(command) + r"$",
                  max(0, deadline - time.monotonic()))
        return self.wait(pattern, max(0, deadline - time.monotonic()))

    def mount_exchange(self, *, writable=False):
        command = "exchange on" if writable else "exchange mount"
        expected = "FAT32 file writes enabled" if writable else "FAT32 mounted"
        result = self.expect(command, rf"{expected}|^storage I/O error$")
        if result.group() == "storage I/O error":
            self.expect("storageinfo", r"BOT last_opcode=")
            raise RuntimeError(f"Exchange volume returned a storage I/O error. See {self.log}")

    def enable_exchange(self):
        self.mount_exchange(writable=True)

    def app(self, command, pattern=None, status=0, timeout=45):
        self.send(command)
        res = self.wait(pattern, timeout) if pattern else None
        self.wait(rf"^child exit={status}$", timeout)
        return res

    def monitor_app(self, command, pattern=None, status=0, timeout=45):
        self.send(command)
        res = self.wait(pattern, timeout) if pattern else None
        self.wait(rf"\bstate=exited code={status}\b", timeout)
        self.wait(r"App resources restored", timeout)
        return res

    def boot(self, *, data_expected="/data: OurOS", enable_v7=True, net=False, data_timeout=45):
        self.wait("Kernel monitor ready", 60)
        time.sleep(0.3)
        self.expect("irqinit", "GICv2 initialization: ok")
        self.expect("timerstart", "Periodic physical timer started")
        self.expect("storageinit", "/boot: FAT32", 45)
        # Mounting v7 validates every extent and data-block seal, so it grows with the stored data.
        mount = self.expect("datainit", data_expected, data_timeout)
        if enable_v7 and "OurFS v7 read-only" in mount.string:
            self.expect("datawrite on", "/data: OurFS v7 writable")
        if net:
            self.expect("tcpwindow large", "128 KiB queues")
            self.expect("qnet up", "virtio-net DHCP started")
            for _ in range(45):
                state = self.expect("qnet", r"virtio-net (ready|down) address=([0-9.]+)")
                if state.groups() == ("ready", "10.0.2.15"):
                    break
                time.sleep(1.0)
            else:
                raise RuntimeError("QEMU networking did not acquire its lease")

    def poweroff(self):
        self.expect("poweroff", "Poweroff: storage synchronized", 30)
        rc = self.process.wait(timeout=15)
        if rc != 0:
            raise RuntimeError(f"QEMU exited with {rc} on poweroff")


class StaticTlsServer:
    def __init__(self, openssl_bin):
        self._temp = tempfile.TemporaryDirectory(dir=ROOT / "build/handoff-test")
        d = Path(self._temp.name)
        self.tls_key = d / "tls.key"
        cert = d / "tls.crt"
        cfg = d / "tls.cnf"
        cfg.write_text(
            "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=server\n"
            "[dn]\nCN=demo.ouros.test\n[server]\n"
            "subjectKeyIdentifier=none\nauthorityKeyIdentifier=none\n"
            "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
            "extendedKeyUsage=serverAuth\nsubjectAltName=DNS:demo.ouros.test\n",
            encoding="ascii",
        )
        subprocess.run([openssl_bin, "req", "-new", "-x509", "-newkey", "ec",
                        "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2",
                        "-config", str(cfg), "-keyout", str(self.tls_key), "-out", str(cert)],
                       check=True, capture_output=True)
        der_cert = ssl.PEM_cert_to_DER_cert(cert.read_text(encoding="ascii"))
        self.cert_pin = hashlib.sha256(der_cert).hexdigest()
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.minimum_version = self.context.maximum_version = ssl.TLSVersion.TLSv1_3
        self.context.num_tickets = 0
        self.context.load_cert_chain(cert, self.tls_key)
        self.routes = {}
        self.raw_responses = {}
        self.errors = []
        self._stop = threading.Event()
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.settimeout(0.5)
        self.listener.listen(4)
        self.port = self.listener.getsockname()[1]
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def _serve(self):
        while not self._stop.is_set():
            try:
                stream, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError as exc:
                if not self._stop.is_set():
                    self.errors.append(exc)
                break
            with stream:
                try:
                    stream.settimeout(45)
                    with self.context.wrap_socket(stream, server_side=True) as tls:
                        req = b""
                        while b"\r\n\r\n" not in req and len(req) < 2048:
                            chunk = tls.recv(2048)
                            if not chunk:
                                break
                            req += chunk
                        first = req.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
                        parts = first.split(" ")
                        path = parts[1] if len(parts) == 3 and parts[0] == "GET" else ""
                        payload = self.routes.get(path)
                        if path in self.raw_responses:
                            response = self.raw_responses[path]
                            tls.sendall(response(req) if callable(response) else response)
                        elif payload is None:
                            tls.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                            self.errors.append(AssertionError(f"Unexpected TLS GET {first!r}"))
                        else:
                            tls.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {len(payload)}\r\n\r\n".encode() + payload)
                        try:
                            tls.unwrap()
                        except (ssl.SSLEOFError, ConnectionResetError):
                            pass
                except (OSError, AssertionError) as exc:
                    self.errors.append(exc)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        self._stop.set()
        self.listener.close()
        self._thread.join(timeout=10)
        self._temp.cleanup()
        assert not self._thread.is_alive() and not self.errors, self.errors


def verify_distribution(source, spare):
    ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
    wanted = (b"OUROS   IMG", b"SHELL   ELF", b"SHELL   SYM", b"QTESTBIGBIN")
    open_volume = ab["Fat"]
    partition = ab["partition"]
    read = ab["read"]
    with source.open("rb") as original, spare.open("rb") as installed:
        boot = open_volume(original, *partition(read(original, 0), 0)[1:])
        expected = {name: hashlib.sha256(boot.contents(name)).digest() for name in wanted}
        root = b"".join(read(original, lba) for lba in boot.chain(2))
        root_entries = sum(1 for offset in range(0, len(root), 32)
                           if root[offset] not in (0, 0xe5) and root[offset + 11] == 32)
        if root_entries <= 256:
            raise RuntimeError("The distribution fixture must exceed the old installer directory limit")
        if len(boot.contents(wanted[-1])) <= 4*1024*1024:
            raise RuntimeError("The installation fixture must exceed the old whole-file buffer")
        mbr = read(installed, 0)
        for slot in (0, 3):
            volume = open_volume(installed, *partition(mbr, slot)[1:])
            for name, digest in expected.items():
                if hashlib.sha256(volume.contents(name)).digest() != digest:
                    raise RuntimeError(f"Installed FAT partition {slot+1} differs for {name!r}")
    print(f"PASS: installed {root_entries} root files and independently verified hashes in both slots.")


def run_suite(source_image, kernel, qemu, distribution=False):
    repo_mod = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
    openssl = repo_mod["default_openssl"]()
    hello_elf = ROOT / "build/apps/HELLO.ELF"
    kernel_img = ROOT / "build/rpi5-header/ouros-rpi5.img"
    for req in (source_image, kernel, qemu, hello_elf, kernel_img):
        if not req.is_file():
            raise FileNotFoundError(req)

    logs = ROOT / "build/handoff-test/release-qemu"
    logs.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=logs))

    # Generate K1, K2, K3 P-256 signing keys and release fixtures.
    k1, k2, k3 = work / "k1.pem", work / "k2.pem", work / "k3.pem"
    for k in (k1, k2, k3):
        subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-out", str(k)], check=True, capture_output=True)

    app_v1 = work / "hello1.elf"
    app_v2 = work / "hello2.elf"
    shutil.copyfile(hello_elf, app_v1)
    shutil.copyfile(hello_elf, app_v2)

    m1 = work / "m1.json"
    m1.write_text(json.dumps({"packages": [
        {"name": "hello", "version": "1", "arch": "aarch64", "files": {"main.elf": str(app_v1)}},
    ]}), encoding="utf-8")
    m2 = work / "m2.json"
    m2.write_text(json.dumps({"packages": [
        {"name": "hello", "version": "2", "arch": "aarch64", "files": {"main.elf": str(app_v2)}},
    ]}), encoding="utf-8")

    cat1, pin1 = repo_mod["build"](m1, k1, openssl, force_v2=True)
    cat_bad, _ = repo_mod["build"](m1, k3, openssl, force_v2=True)
    cat2_k1, _ = repo_mod["build"](m2, k1, openssl, force_v2=True)
    cat2_k2, pin2 = repo_mod["build"](m2, k2, openssl, force_v2=True)

    (work / "cat1.opr").write_bytes(cat1)
    (work / "cat2_k1.opr").write_bytes(cat2_k1)
    (work / "cat2_k2.opr").write_bytes(cat2_k2)
    idx1, _ = repo_mod["build_discovery"]([f"aarch64:/cat1.opr:{work / 'cat1.opr'}"], k1, openssl)
    idx2_k1, _ = repo_mod["build_discovery"]([f"aarch64:/cat2_k1.opr:{work / 'cat2_k1.opr'}"], k1, openssl)
    idx2_k2, _ = repo_mod["build_discovery"]([f"aarch64:/cat2_k2.opr:{work / 'cat2_k2.opr'}"], k2, openssl)
    rot_good, rot_old, rot_new = repo_mod["build_rotation"](k1, k2, 1, True, openssl)
    assert rot_old == pin1 and rot_new == pin2
    rot_bad = bytearray(rot_good)
    rot_bad[-1] ^= 1
    rot_badhdr = bytearray(rot_good)
    rot_badhdr[8:12] = b"\x00\x00\x00\x00"

    cfg_v2 = work / "CONFIG_V2.TXT"
    cfg_v2.write_text("arm_64bit=1\n# trial-v2\n", encoding="ascii")
    cfg_v3 = work / "CONFIG_V3.TXT"
    cfg_v3.write_text("arm_64bit=1\n# rel-v3\n", encoding="ascii")
    stub_img = work / "STUB.IMG"
    sb = bytearray(128)
    sb[56:60] = b"ARM\x64"
    stub_img.write_bytes(bytes(sb))

    bad_k3_orb, _ = repo_mod["build_release"](
        [f"OUROS.IMG={stub_img}", f"CONFIG.TXT={cfg_v2}"], 2, "aarch64", k3, openssl)
    bad_k1_orb, _ = repo_mod["build_release"](
        [f"OUROS.IMG={stub_img}", f"CONFIG.TXT={cfg_v2}"], 2, "aarch64", k1, openssl)
    rel2_k2_orb, _ = repo_mod["build_release"](
        [f"OUROS.IMG={kernel_img}", f"CONFIG.TXT={cfg_v2}"], 2, "aarch64", k2, openssl)
    tamper_orb = bytearray(rel2_k2_orb)
    tamper_orb[len(tamper_orb) - 10] ^= 0xff
    rel3_k2_orb, _ = repo_mod["build_release"](
        [f"OUROS.IMG={kernel_img}", f"CONFIG.TXT={cfg_v3}"], 3, "aarch64", k2, openssl)
    rel4_k2_orb, _ = repo_mod["build_release"](
        [f"OUROS.IMG={kernel_img}", f"CONFIG.TXT={cfg_v2}"], 4, "aarch64", k2, openssl)
    for key in (k1, k2, k3):
        key.unlink()
    stub_img.unlink()

    source_copy = work / "source.img"
    shutil.copyfile(source_image, source_copy)
    spare_img = work / "spare.img"
    with spare_img.open("xb") as blank:
        blank.truncate(262144 * 512)  # 128 MiB blank drive

    if distribution:
        # This cut is past format and MBR publication but before the full boot copy.
        with ReleaseGuest(qemu, kernel, source_copy, 0, work / "00-install-cut.log",
                          nvme_disk=spare_img, append="ouros.startup=monitor") as g:
            g.boot(data_expected="/data: OurOS", enable_v7=False)
            g.expect("osinstall nvme0 cut 8000", "OS installer failed: storage I/O error", 240)
            g.process.kill()
        with source_image.open("rb") as original, source_copy.open("rb") as copied:
            assert hashlib.file_digest(original, "sha256").digest() == hashlib.file_digest(copied, "sha256").digest()
        ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
        with spare_img.open("rb") as interrupted:
            slot_a, _, exchange, _ = ab["image_partitions"](interrupted, ab["BOOT_LAYOUT"])
            boot, shared = (ab["Fat"](interrupted, *row[1:]) for row in (slot_a, exchange))
            root = ab["read"](interrupted, boot.first)
            assert any(root[off] not in (0, 0xe5) and root[off+11] != 8 for off in range(0, 512, 32))
            assert shared.find(b"SLOTSTATBIN") is None
            assert not any(ab["read"](interrupted, shared.start+2, 2))

    # 1. Install on spare NVMe drive from source USB drive.
    with ReleaseGuest(qemu, kernel, source_copy, 0, work / "01-install.log",
                      nvme_disk=spare_img, append="ouros.startup=monitor") as g:
        g.boot(data_expected="/data: OurOS", enable_v7=False)
        g.expect("osinstall boot", "refuses overwriting the active boot disk")
        g.wait("OS installer failed: root or current directory is busy")
        outcome = g.expect("osinstall nvme0", "(Spare drive installed: OS slots: state=steady active=A active_seq=1|OS installer failed:.*)", timeout=240)
        if outcome.group(1).startswith("OS installer failed"):
            raise RuntimeError(outcome.group(1))
        g.expect("osstatus nvme0", "OS slots: state=steady active=A active_seq=1")
        g.poweroff()
    print("PASS: Phase 67 step 1 — spare-drive A/B + OurFS v7 install on nvme0.")
    if distribution:
        verify_distribution(source_image, spare_img)
        print("PASS: interrupted full install preserved its source, left no release state, and passed on retry.")

    # 2. Boot directly off the spare drive: verify OurFS v7, user isolation, permissions, and catalog/rotation.
    with StaticTlsServer(openssl) as tls:
        tls.routes = {
            "/d1.sig": idx1,
            "/cat1.opr": cat1,
            "/bc.opr": cat_bad,
            "/rg.sig": rot_good,
            "/rb.sig": bytes(rot_bad),
            "/rbh.sig": bytes(rot_badhdr),
            "/d2k1.sig": idx2_k1,
            "/cat2_k1.opr": cat2_k1,
            "/d2k2.sig": idx2_k2,
            "/cat2_k2.opr": cat2_k2,
            "/b3.orb": bad_k3_orb,
            "/b1.orb": bad_k1_orb,
            "/tm.orb": bytes(tamper_orb),
            "/r2.orb": rel2_k2_orb,
            "/r3.orb": rel3_k2_orb,
            "/r4.orb": rel4_k2_orb,
        }
        tls.raw_responses = {
            "/short.opr": b"HTTP/1.1 200 OK\r\nContent-Length: 16\r\n\r\nshort",
            "/conflict.opr": (b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n"
                              b"Transfer-Encoding: chunked\r\n\r\n5\r\nshort\r\n0\r\n\r\n"),
        }
        with ReleaseGuest(qemu, kernel, spare_img, 0, work / "02-isolation-pkg.log") as g:
            g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True, net=True)
            if distribution:
                g.expect("ls /boot/LIB", "LIBC.SO")
                g.expect("ls /boot/SDK", "LIBUOS.A")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.expect("osstatus", "OS slots: state=steady active=A active_seq=1")
            g.send("write /data/acceptance.txt release-sentinel")
            g.expect("cat /data/acceptance.txt", r"^release-sentinel\s*$")

            # Provision alice (1001) & bob (1002) and private/sticky paths (>= 8 char passwords required).
            for name, uid, pw in (("alice", 1001, "alicepw123"), ("bob", 1002, "bobpw1234")):
                g.send(f"accountadd {name} {uid} {uid} 15")
                time.sleep(0.2)
                g.send(pw)
                time.sleep(0.2)
                g.expect(pw, "Account added.")
            g.send("mkdir /data/alice")
            g.send("write /data/alice/secret.txt alice-secret")
            g.send("mkdir /data/bob")
            g.send("write /data/bob/secret.txt bob-secret")
            g.send("write /tmp/bobtmp bob-temp")
            g.monitor_app("appexec /boot/OSCTL.ELF chown 1001 1001 /data/alice")
            g.monitor_app("appexec /boot/OSCTL.ELF chmod 700 /data/alice")
            g.monitor_app("appexec /boot/OSCTL.ELF chown 1001 1001 /data/alice/secret.txt")
            g.monitor_app("appexec /boot/OSCTL.ELF chmod 600 /data/alice/secret.txt")
            g.monitor_app("appexec /boot/OSCTL.ELF chown 1002 1002 /data/bob")
            g.monitor_app("appexec /boot/OSCTL.ELF chmod 700 /data/bob")
            g.monitor_app("appexec /boot/OSCTL.ELF chown 1002 1002 /data/bob/secret.txt")
            g.monitor_app("appexec /boot/OSCTL.ELF chmod 600 /data/bob/secret.txt")
            g.monitor_app("appexec /boot/OSCTL.ELF chown 1002 1002 /tmp/bobtmp")

            # Log in as alice and verify strict isolation + privilege refusal.
            g.send("appterm 120 /boot/LOGIN.ELF alice")
            time.sleep(0.4)
            g.expect("alicepw123", "Authenticated session.")
            time.sleep(0.3)
            g.app("run /boot/LOGIN.ELF", r"uid=1001 gid=1001")
            g.expect("run /boot/CAT.ELF /data/alice/secret.txt", r"alice-secret.*child exit=0")
            g.app("run /boot/CAT.ELF /data/bob/secret.txt", "cannot open", status=1)
            g.app("run /boot/LS.ELF /data/bob", r"ls: (path unavailable|directory read failed)", status=1)
            g.expect("rm /tmp/bobtmp", "shell: operation failed")
            g.expect("status", r"^1$")
            g.expect("run /boot/CAT.ELF /tmp/bobtmp", r"bob-temp.*child exit=0")
            g.expect("write /etc/hostname pwn", "shell: operation failed")
            g.expect("status", r"^1$")
            g.app("run /boot/CAT.ELF /data/.passwd", "cannot open", status=1)
            g.app("run /boot/CAT.ELF /data/.pkg/trust", "cannot open", status=1)
            g.app("run /boot/LS.ELF /data/.pkg", r"ls: (path unavailable|directory read failed)", status=1)
            g.app("run /boot/LS.ELF /data/.apps", r"ls: (path unavailable|directory read failed)", status=1)
            g.app("run /boot/OSCTL.ELF stat /data/.pkg/trust", r"EACCES", status=1)
            g.app("run /boot/OSCTL.ELF chown 1001 1001 /data/bob", r"EACCES", status=1)
            g.app("run /boot/OSCTL.ELF status", r"EACCES", status=1)
            g.app("run /boot/OSCTL.ELF trust list", r"EACCES", status=1)
            g.expect("exit", "App resources restored")
            audit = g.expect("auditinfo", r"Audit records=(\d+) pending=(\d+)")
            assert int(audit.group(1)) + int(audit.group(2)) > 0, audit.string
            print("PASS: Phase 67 step 2 — direct spare-drive boot, OurFS v7 isolation, sticky /tmp, and non-root syscall/path denials.")

            # Pin K1 trust, download catalogs/rotation/releases over TLS, test rotation and refusals.
            utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            g.expect(f"utc set {utc}", "UTC")
            g.expect(f"trustadd {tls.cert_pin}", "Anchor enrolled")
            g.expect(f"pkgtrust {pin1}", "Package signing key pinned.")
            g.expect("pkgtrust save", "Package trust store saved.")
            g.expect("cat /data/.pkg/trust", "denied|locked|failed|fs:")

            def fetch(args, pattern, expected_status=0):
                cmd = f"pkgget {args}"
                assert len(cmd) < 127, f"Line too long ({len(cmd)}): {cmd}"
                g.app(cmd, pattern, status=expected_status, timeout=60)

            rot_good_sha = hashlib.sha256(rot_good).hexdigest()
            rot_bad_sha = hashlib.sha256(bytes(rot_bad)).hexdigest()
            rot_badhdr_sha = hashlib.sha256(bytes(rot_badhdr)).hexdigest()
            cat_bad_sha = hashlib.sha256(cat_bad).hexdigest()
            cat2_k1_sha = hashlib.sha256(cat2_k1).hexdigest()

            g.expect("appterm 300 /boot/SHELL.ELF", "OurOS EL0 shell")
            fetch(f"refresh 10.0.2.2 {tls.port} {pin1} /d1.sig c1.OPR", "Saved /data/c1.OPR")
            malformed_hash = hashlib.sha256(b"short").hexdigest()
            for remote, local in (("short", "SHORT.OPR"), ("conflict", "CONFLCT.OPR")):
                fetch(f"10.0.2.2 {tls.port} {malformed_hash} {local} /{remote}.opr",
                      "HTTPS response format, size, or completeness rejected.", expected_status=1)
                g.expect(f"ls /data/{local}", "shell: operation failed")
                g.expect("status", r"^1$")
            fetch(f"10.0.2.2 {tls.port} {cat_bad_sha} bc.OPR /bc.opr", "Saved /data/bc.OPR")
            fetch(f"10.0.2.2 {tls.port} {rot_badhdr_sha} ROTATE.SIG /rbh.sig", "header rejected", expected_status=1)
            fetch(f"10.0.2.2 {tls.port} {rot_bad_sha} ROTATE.SIG /rb.sig", "key rotation record downloaded")
            g.expect("exit", "App resources restored")

            g.expect("pkgrefresh /data/c1.OPR /data/DISCOVER.SIG", "Repository catalog refreshed: 1 release")
            g.expect("pkglist available", r"hello 1 aarch64")
            g.expect("pkginstall @catalog hello 1", "Package ready hello 1")
            g.expect("pkgrefresh /data/bc.OPR", "Package operation failed:")
            g.expect("pkgrotate /data/ROTATE.SIG", "Package operation failed:")
            g.send("rm /data/ROTATE.SIG")
            g.expect("ls /data/ROTATE.SIG", "path not found")

            g.expect("appterm 300 /boot/SHELL.ELF", "OurOS EL0 shell")
            fetch(f"10.0.2.2 {tls.port} {rot_good_sha} ROTATE.SIG /rg.sig", "key rotation record downloaded")
            g.expect("exit", "App resources restored")
            g.expect("pkgrotate /data/ROTATE.SIG", "Package signing key rotated epoch=1")
            g.expect("pkgrotate /data/ROTATE.SIG", "Package operation failed:")

            def fetch_monitor(args, pattern, expected_status=0):
                cmd = f"appterm 120 /boot/PKGGET.ELF {args}"
                assert len(cmd) < 127, f"Line too long ({len(cmd)}): {cmd}"
                g.monitor_app(cmd, pattern, status=expected_status, timeout=130)

            g.expect("appterm 300 /boot/SHELL.ELF", "OurOS EL0 shell")
            fetch(f"10.0.2.2 {tls.port} {cat2_k1_sha} c2k1.OPR /cat2_k1.opr", "Saved /data/c2k1.OPR")
            fetch(f"10.0.2.2 {tls.port} {hashlib.sha256(bad_k3_orb).hexdigest()} b3.ORB /b3.orb", "Saved /data/b3.ORB")
            fetch(f"10.0.2.2 {tls.port} {hashlib.sha256(bad_k1_orb).hexdigest()} b1.ORB /b1.orb", "Saved /data/b1.ORB")
            fetch(f"refresh 10.0.2.2 {tls.port} {pin2} /d2k2.sig c2.OPR", "Saved /data/c2.OPR")
            g.expect("exit", "App resources restored")

            fetch_monitor(f"10.0.2.2 {tls.port} {hashlib.sha256(bytes(tamper_orb)).hexdigest()} tm.ORB /tm.orb", "Saved /data/tm.ORB")
            fetch_monitor(f"10.0.2.2 {tls.port} {hashlib.sha256(rel2_k2_orb).hexdigest()} r2.ORB /r2.orb", "Saved /data/r2.ORB")
            fetch_monitor(f"10.0.2.2 {tls.port} {hashlib.sha256(rel3_k2_orb).hexdigest()} r3.ORB /r3.orb", "Saved /data/r3.ORB")
            fetch_monitor(f"10.0.2.2 {tls.port} {hashlib.sha256(rel4_k2_orb).hexdigest()} r4.ORB /r4.orb", "Saved /data/r4.ORB")

            g.expect("pkgrefresh /data/c2k1.OPR", "Package operation failed:")
            g.expect("pkgrefresh /data/c2.OPR /data/DISCOVER.SIG", "Repository catalog refreshed: 1 release")
            g.expect("pkglist available", r"hello 2 aarch64")
            g.expect("pkginstall @catalog hello 2", "Package ready hello 2")
            print("PASS: Phase 67 step 3 — catalog refresh, signer rotation (K1 retired -> K2 active), and signature rejections.")
            g.poweroff()

    # 3. Verify trust store persistence, refused updates, interrupted cut recovery, trial fallback, and A/B commit/rollback across reboots!
    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "03-cut-and-recover.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("pkgtrust list", pin2)
        g.wait(r"Trust store epoch=1 persisted=yes")
        g.expect("pkgrefresh /data/c2k1.OPR", "Package operation failed:")
        g.expect("osupgrade boot /data/b3.ORB", "OS installer failed: file access mode denied")
        g.expect("osupgrade boot /data/b1.ORB", "OS installer failed: file access mode denied")
        g.expect("osupgrade boot /data/tm.ORB", "OS installer failed:")
        g.expect("osstatus", "OS slots: state=steady active=A active_seq=1")
        g.expect("osupgrade boot /data/r2.ORB cut 35", "OS installer failed: storage I/O error")
        g.expect("osstatus", "OS slots: state=staging active=A")
        # Poweroff without touching SLOTSTAT.BIN so next boot reconciles interrupted staging.
        g.poweroff()

    # Reboot after interrupted update -> auto-recovers known-good Slot A!
    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "04-after-cut-reboot.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("osstatus", r"OS slots: state=recovered active=A active_seq=1 gen=\d+ recovery=interrupted-staging")
        g.expect("cat /data/acceptance.txt", r"^release-sentinel\s*$")
        g.expect("osrecover boot sync", "OS boot recovered: OS slots: state=recovered active=A")
        # Stage rel2 -> enter TRIAL -> reboot once to Slot B WITHOUT committing!
        g.expect("osupgrade boot /data/r2.ORB", "OS slots: state=trial active=A .* pending=B attempts=1 staged_seq=2", timeout=90)
        g.poweroff()

    # First trial reboot -> mounts Slot B (# trial-v2), do NOT commit!
    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "05-trial-boot.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("cat /boot/CONFIG.TXT", "trial-v2")
        g.expect("osstatus", "OS slots: state=trial active=A .* pending=B attempts=0")
        g.poweroff()

    # Second reboot without commit -> automatic fallback back to known-good Slot A!
    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "06-trial-fallback.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("osstatus", r"OS slots: state=recovered active=A active_seq=1 gen=\d+ recovery=uncommitted-trial")
        # Stage rel3 (seq=3) and boot + commit Slot B!
        g.expect("osupgrade boot /data/r3.ORB", "OS slots: state=trial active=A .* pending=B attempts=1 staged_seq=3", timeout=90)
        g.poweroff()

    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "07-commit-b.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("cat /boot/CONFIG.TXT", "rel-v3")
        # Interrupt after the intent is durable but before the selector changes.
        g.expect("oscommit boot cut 2", "OS installer failed: storage I/O error")
        g.expect("osstatus", "OS slots: state=committing active=A")
        g.poweroff()

    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "08-replay-a-to-b.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("osstatus", "OS slots: state=steady active=B active_seq=3")
        g.expect("cat /data/acceptance.txt", r"^release-sentinel\s*$")
        g.poweroff()

    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "09-boot-b-and-stage-a.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("cat /boot/CONFIG.TXT", "rel-v3")
        g.expect("osstatus", "OS slots: state=steady active=B active_seq=3")
        g.expect("osupgrade boot /data/r4.ORB", "OS slots: state=trial active=B .* pending=A attempts=1 staged_seq=4", timeout=90)
        g.poweroff()

    # Mounting the pending slot by override gives no trial authorization.
    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "10-unobserved-slot.log",
                      append="ouros.startup=monitor ouros.bootslot=A") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("bootslot", r"Mounted /boot partition=1 source=qemu-override")
        g.expect("oscommit boot", "OS installer failed: file access mode denied")
        g.expect("osstatus", "OS slots: state=trial active=B .* pending=A attempts=1")
        g.poweroff()

    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "11-interrupt-b-to-a.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("cat /boot/CONFIG.TXT", "trial-v2")
        # The selector is now durable. Restart before publishing the final state.
        g.expect("oscommit boot cut 3", "OS installer failed: storage I/O error")
        g.expect("osstatus", "OS slots: state=committing active=B")
        g.poweroff()

    for name in ("12-replay-b-to-a.log", "13-reopen-a.log"):
        with ReleaseGuest(qemu, kernel, spare_img, 0, work / name) as g:
            g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
            g.expect("osstatus", "OS slots: state=steady active=A active_seq=4")
            g.expect("cat /data/acceptance.txt", r"^release-sentinel\s*$")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.poweroff()

    with ReleaseGuest(qemu, kernel, spare_img, 0, work / "14-rollback.log") as g:
        g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True)
        g.expect("osrollback boot", "OS boot slot rolled back: OS slots: state=recovered active=B active_seq=4")
        g.poweroff()

    source_copy.unlink()
    spare_img.unlink()
    print("PASS: release trial fallback, rejected manual slot, interrupted commits in both directions, repeated recovery and persistent /data.")


def acceptance_suite(archive, kernel, qemu):
    logs = ROOT / "build/handoff-test/release-qemu"
    logs.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="acceptance-", dir=logs))
    with tempfile.TemporaryDirectory(dir=work) as raw:
        disk = Path(raw) / "acceptance.img"
        with ZipFile(archive) as package:
            (member,) = package.namelist()
            with package.open(member) as source, disk.open("xb") as output:
                shutil.copyfileobj(source, output)
        ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
        repository = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
        # Boot files use the large-file descriptor path needed by pkgbuild.
        with disk.open("r+b") as media:
            slot_a, _, exchange, _ = ab["image_partitions"](media, ab["BOOT_LAYOUT"])
            source = ab["Fat"](media, *exchange[1:])
            slot = ab["Fat"](media, *slot_a[1:])
            slot.add_file(b"REL2    ORB", source.contents(b"REL2    ORB", repository["RELEASE_MAX_BYTES"]))

        def check(guest, slot, status):
            guest.boot(data_expected="/data: OurFS v7 read-only", enable_v7=False)
            guest.expect("bootslot", rf"Mounted /boot partition={slot} source=qemu-override")
            guest.expect("osstatus", status)
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.expect("cat /data/acceptance.txt", r"^ouros-release-acceptance-sentinel\s*$")

        def cut_staging(guest, version, active):
            guest.expect(f"osupgrade boot /exchange/REL{version}.ORB cut 35",
                         "OS installer failed: storage I/O error", 90)
            guest.expect("osstatus", f"state=staging active={active}")
            guest.process.kill()

        def recover_and_retry(guest, slot, active, version, pin):
            status = rf"state=recovered active={active} active_seq={version-1} gen=(\d+) recovery=interrupted-staging"
            check(guest, slot, status)
            recovered = guest.expect("osstatus", status)
            generation = recovered.group(1)
            for _ in range(2):
                guest.expect("osrecover boot", status.replace(r"(\d+)", generation))
            guest.expect("exchange on", "FAT32 file writes enabled")
            guest.expect(f"pkgtrust {pin}", "Package signing key pinned.")
            pending = "B" if active == "A" else "A"
            guest.expect(f"osupgrade boot /exchange/REL{version}.ORB",
                         rf"state=trial active={active} .* pending={pending} attempts=1", 90)
            guest.poweroff()

        with ReleaseGuest(qemu, kernel, disk, 0, work / "01-cold-a.log") as g:
            check(g, 1, "state=steady active=A active_seq=1")
            g.expect("storagetest", "PASS: read-only storage")
            g.expect("pantest", "PASS: PAN blocks EL1 reads and writes")
            g.expect("appshell", "OurOS EL0 shell")
            g.app("run /boot/NSCHK.ELF")
            g.app("contain --limit 256 80000 /boot /NSCHK.ELF limited",
                  "PASS: container quotas and inherited syscall filter.")
            g.app("run /boot/FORKCHK.ELF")
            g.expect("exit", "App resources restored")
            g.expect("fileinfo", "Open files: 0/")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.monitor_app("appterm 30 /boot/PKGBUILD.ELF inspect /boot/REL2.ORB",
                          r"pkgbuild: OUROSOS1 seq=2 arch=aarch64 files=2", timeout=30)
            pin = g.expect("cat /exchange/TRUST.TXT", r"^([a-f0-9]{64})\s*$").group(1)
            g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
            cut_staging(g, 2, "A")

        with ReleaseGuest(qemu, kernel, disk, 0, work / "01-recover-a.log") as g:
            recover_and_retry(g, 1, "A", 2, pin)

        with ReleaseGuest(qemu, kernel, disk, 0, work / "02-commit-b.log") as g:
            check(g, 4, "state=trial active=A .* pending=B attempts=0")
            g.expect("cat /boot/CONFIG.TXT", "# Acceptance release 2")
            g.expect("oscommit boot", "state=steady active=B active_seq=2", 90)
            g.poweroff()

        with ReleaseGuest(qemu, kernel, disk, 0, work / "03-steady-b.log") as g:
            check(g, 4, "state=steady active=B active_seq=2")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
            cut_staging(g, 3, "B")

        with ReleaseGuest(qemu, kernel, disk, 0, work / "03-recover-b.log") as g:
            recover_and_retry(g, 4, "B", 3, pin)

        with ReleaseGuest(qemu, kernel, disk, 0, work / "04-uncommitted-a.log") as g:
            check(g, 1, "state=trial active=B .* pending=A attempts=0")
            g.expect("cat /boot/CONFIG.TXT", "# Acceptance release 3")
            g.poweroff()

        with ReleaseGuest(qemu, kernel, disk, 0, work / "05-fallback-b.log") as g:
            check(g, 4, "state=recovered active=B active_seq=2")
            g.poweroff()
    print(f"PASS: acceptance ZIP, interrupted staging in both directions, repeated recovery, signed commit, fallback and /data sentinel. Logs: {work}")


def trial_health_suite(archive, kernel, qemu):
    parent = ROOT / "build/handoff-test/release-qemu"
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="health-", dir=parent))
    config = "ouros.startup=monitor ouros.bootslot=auto ouros.trialhealth=auto"
    with tempfile.TemporaryDirectory(dir=work) as raw:
        disk = Path(raw) / "trial.img"
        with ZipFile(archive) as package:
            (member,) = package.namelist()
            with package.open(member) as source, disk.open("xb") as output:
                shutil.copyfileobj(source, output)
        with ReleaseGuest(qemu, kernel, disk, 0, work / "01-stage-b.log") as g:
            g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=False)
            g.mount_exchange()
            g.expect("write /exchange/READONLY.TXT rejected", "^fs: read-only filesystem$")
            pin = g.expect("cat /exchange/TRUST.TXT", r"^([a-f0-9]{64})\s*$").group(1)
            g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
            g.expect("osupgrade boot /exchange/REL2.ORB", "pending=B attempts=1", 90)
            g.poweroff()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "02-auto-commit-b.log", append=config) as g:
            g.wait("Trial health: PASS, signed slot committed.", 60)
            g.wait("Kernel monitor ready.")
            g.expect("osstatus", "state=steady active=B active_seq=2")
            g.mount_exchange()
            g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
            g.expect("osupgrade boot /exchange/REL3.ORB", "pending=A attempts=1", 90)
            g.poweroff()

        # Simulate a failed shell check without altering the signed kernel or selector.
        ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
        with disk.open("r+b") as media:
            start, length = ab["partition"](ab["read"](media, 0), 0)[1:]
            candidate = ab["Fat"](media, start, length)
            cluster, _ = candidate.find(b"HELLO   ELF")
            media.seek(candidate.cluster(cluster)*512)
            media.write(b"bad!")

        with ReleaseGuest(qemu, kernel, disk, 0, work / "03-auto-reject-a.log", append=config) as g:
            g.wait("Trial health: shell failed.", 60)
            g.wait("Trial health: known-good slot retained.")
            g.wait("Reboot: storage synchronized")
            g.wait("OurOS: AArch64 kernel booted", 60)
            g.boot(data_expected="/data: OurFS v7 read-only", enable_v7=False)
            g.expect("bootslot", "Mounted /boot partition=4")
            g.expect("osstatus", "state=recovered active=B active_seq=2")
            g.expect("cat /data/acceptance.txt", r"^ouros-release-acceptance-sentinel\s*$")
            g.poweroff()
        # Inspect the failed-trial result without mounting /data or replaying
        # installer state. Compare every sector after the diagnostics boot.
        def disk_hash():
            with disk.open("rb") as stream:
                return hashlib.file_digest(stream, "sha256").hexdigest()

        before = disk_hash()
        rescue = "ouros.startup=rescue ouros.bootslot=auto"
        with socket.socket() as reserved:
            reserved.bind(("127.0.0.1", 0))
            port = reserved.getsockname()[1]
        display = ["-device", "ramfb", "-device", "virtio-keyboard-device",
                   "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off"]
        with ReleaseGuest(qemu, kernel, disk, 0, work / "04-recovery-diagnostics.log",
                          append=rescue, network_args=display) as g:
            g.wait("QEMU ramfb console ready")
            g.wait("QEMU virtio input ready")
            g.wait("Recovery: D diagnostics")
            g.wait("Kernel monitor ready")
            with socket.create_connection(("127.0.0.1", port), timeout=10) as connection:
                with connection.makefile("rwb") as qmp:
                    json.loads(qmp.readline())

                    def request(command, **args):
                        qmp.write(json.dumps({"execute": command, "arguments": args}).encode()+b"\n")
                        qmp.flush()
                        while True:
                            response = json.loads(qmp.readline())
                            if "error" in response:
                                raise RuntimeError(f"QMP {command}: {response['error']}")
                            if "return" in response:
                                return

                    request("qmp_capabilities")
                    menu, diagnostics = work/"recovery-menu.ppm", work/"recovery-diagnostics.ppm"
                    request("screendump", filename=str(menu))
                    for key in ("d", "ret"):
                        request("input-send-event", events=[
                            {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}
                            for down in (True, False)])
                    g.wait("RECOVERY DIAGNOSTICS BEGIN")
                    g.wait(r"OS slots: state=recovered active=B active_seq=2 .*recovery=uncommitted-trial")
                    g.wait(r"Data partition format=OurFS v7 sectors=\d+ mounted=no")
                    g.wait("RECOVERY DIAGNOSTICS END")
                    request("screendump", filename=str(diagnostics))
                    if menu.read_bytes() == diagnostics.read_bytes():
                        raise RuntimeError("Recovery diagnostics did not update the framebuffer")
            g.poweroff()
        if before != disk_hash():
            raise RuntimeError("Recovery diagnostics changed the installed disk")
    print(f"PASS: startup service committed a healthy trial and rejected a failed shell trial. Logs: {work}")


def rotation_suite(archive, kernel, qemu):
    """Commit a K1 release, retire K1, then interrupt and retry a K2 release."""
    ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
    repo = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
    openssl = repo["default_openssl"]()
    logs = ROOT / "build/handoff-test/release-qemu"
    logs.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="rotation-", dir=logs))
    with tempfile.TemporaryDirectory(dir=work) as raw:
        fixture = Path(raw)
        disk = fixture / "rotation.img"
        with ZipFile(archive) as package:
            (member,) = package.namelist()
            with package.open(member) as source, disk.open("xb") as output:
                shutil.copyfileobj(source, output)
        with disk.open("r+b") as media:
            mbr = ab["read"](media, 0)
            boot = ab["Fat"](media, *ab["partition"](mbr, 0)[1:])
            exchange = ab["Fat"](media, *ab["partition"](mbr, 2)[1:])
            pi_image = fixture / "OUROS.IMG"
            pi_image.write_bytes(boot.contents(b"OUROS   IMG"))
            config = boot.contents(b"CONFIG  TXT")
            keys = [fixture / f"signer-{index}.pem" for index in (1, 2)]
            for key in keys:
                subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt",
                                "ec_paramgen_curve:prime256v1", "-out", str(key)],
                               check=True, capture_output=True)
            rotation, pin1, pin2 = repo["build_rotation"](*keys, 1, False, openssl)
            exchange.add_file(b"ROTATE  SIG", rotation)
            retirement, _, _ = repo["build_rotation"](*keys, 2, True, openssl)
            exchange.add_file(b"RETIRE  SIG", retirement)
            config_path = fixture / "CONFIG.TXT"
            for sequence, signer, name in ((2, keys[0], b"OLD2    ORB"), (3, keys[1], b"NEW3    ORB"),
                                           (4, keys[0], b"STALE4  ORB")):
                config_path.write_bytes(ab["acceptance_config"](config, sequence))
                bundle, _ = repo["build_release"]([f"OUROS.IMG={pi_image}", f"CONFIG.TXT={config_path}"],
                                                  sequence, "aarch64", signer, openssl)
                exchange.add_file(name, bundle)

        def check(guest, partition, state):
            guest.boot(data_expected="/data: OurFS v7 read-only")
            guest.expect("bootslot", rf"Mounted /boot partition={partition} source=qemu-override")
            guest.expect("osstatus", state)
            guest.expect("cat /data/acceptance.txt", r"^ouros-release-acceptance-sentinel\s*$")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")

        with ReleaseGuest(qemu, kernel, disk, 0, work / "01-stage-k1.log") as g:
            check(g, 1, "state=steady active=A active_seq=1")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect(f"pkgtrust {pin1}", "Package signing key pinned.")
            g.expect("pkgtrust save", "Package trust store saved.")
            g.expect("osupgrade boot /exchange/OLD2.ORB", "state=trial active=A .*pending=B", 90)
            g.poweroff()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "02-commit-k1.log") as g:
            check(g, 4, "state=trial active=A .*pending=B attempts=0")
            g.expect("oscommit boot", "state=steady active=B active_seq=2", 90)
            g.poweroff()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "03-stage-and-cut.log") as g:
            check(g, 4, "state=steady active=B active_seq=2")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect("pkgrotate stage /exchange/ROTATE.SIG", "Package rotation staged")
            g.expect("pkgrotate status", "Rotation staged epoch=1 action=overlap")
            g.process.kill()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "03-rotate-and-cut.log") as g:
            check(g, 4, "state=steady active=B active_seq=2")
            g.expect("pkgtrust list", pin1)
            g.wait("Trust store epoch=0 persisted=yes")
            g.expect("pkgrotate status", "Rotation staged epoch=1 action=overlap")
            g.expect("pkgrotate commit", "Package signing key rotated epoch=1")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect("osupgrade boot /exchange/NEW3.ORB cut 35", "OS installer failed: storage I/O error", 90)
            g.expect("osstatus", "state=staging active=B active_seq=2")
            g.process.kill()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "04-recover-and-retry.log") as g:
            state = r"state=recovered active=B active_seq=2 gen=\d+ recovery=interrupted-staging"
            check(g, 4, state)
            g.expect("osrecover boot", state)
            g.expect("pkgtrust list", pin2)
            g.wait("Trust store epoch=1 persisted=yes")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect("osupgrade boot /exchange/NEW3.ORB", "state=trial active=B .*pending=A", 90)
            g.poweroff()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "05-commit-k2.log") as g:
            check(g, 1, "state=trial active=B .*pending=A attempts=0")
            g.expect("oscommit boot", "state=steady active=A active_seq=3", 90)
            g.poweroff()
        with ReleaseGuest(qemu, kernel, disk, 0, work / "06-stale-signer.log") as g:
            check(g, 1, "state=steady active=A active_seq=3")
            g.expect("exchange on", "FAT32 file writes enabled")
            g.expect("pkgrotate stage /exchange/RETIRE.SIG", "Package rotation staged")
            g.expect("pkgrotate commit", "Package signing key rotated epoch=2")
            g.expect("osupgrade boot /exchange/STALE4.ORB", "OS installer failed: file access mode denied")
            g.expect("osstatus", "state=steady active=A active_seq=3")
            g.expect("cat /data/acceptance.txt", r"^ouros-release-acceptance-sentinel\s*$")
            g.monitor_app("appexec /boot/AUDITD.ELF verify", "PASS: audit chain")
            g.send("appexec /boot/AUDITD.ELF dump")
            for argument in ("101", "102", "201", "203"):
                g.wait(rf"(trust-rotation|unknown) uid=0 .*argument={argument}\b")
            g.wait("App resources restored")
            g.poweroff()
    print(f"PASS: K1 commit, persisted K2 rotation, interrupted staging recovery, K2 commit and stale K1 rejection. Logs: {work}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", type=Path, default=ROOT / "build/rpi5-header/OurOS-Pi5-header-experimental-sd-extents-v5.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--qemu", type=Path, default=ROOT / ".dist/qemu/qemu-system-aarch64.exe")
    parser.add_argument("--acceptance-zip", type=Path, help="Exercise the signed fixture releases in the dedicated Pi image")
    parser.add_argument("--distribution", action="store_true", help="Verify both installed slots from the full distribution fixture")
    parser.add_argument("--rotation-only", action="store_true", help="Run only the signed signer-rotation recovery scenario")
    args = parser.parse_args()
    if args.acceptance_zip:
        if not args.rotation_only:
            acceptance_suite(args.acceptance_zip, args.kernel, args.qemu)
            trial_health_suite(args.acceptance_zip, args.kernel, args.qemu)
        rotation_suite(args.acceptance_zip, args.kernel, args.qemu)
    elif args.rotation_only:
        parser.error("--rotation-only requires --acceptance-zip")
    else:
        run_suite(args.image, args.kernel, args.qemu, args.distribution)


if __name__ == "__main__":
    main()
