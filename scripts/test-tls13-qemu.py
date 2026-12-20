"""Exercise stock TLS reference peers from AArch64 HTTPGET.ELF."""
from contextlib import ExitStack, contextmanager
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import queue
import runpy
import shutil
import socket
import socketserver
import struct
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
def https_peer(fixture, key, chain, suite, group, signature, address="127.0.0.1", mode="https"):
    args = ["node", ROOT / "tests/tls13_stream_fixture.mjs", mode, key, chain, suite, group, signature, address]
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


@contextmanager
def dns_peer():
    state = {"mode": "v4", "udp": 0, "tcp": 0}

    def response(query, flags, record=b""):
        return query[:2] + struct.pack("!5H", flags, 1, bool(record), 0, 0) + query[12:] + record

    class Datagram(socketserver.BaseRequestHandler):
        def handle(self):
            query, sock = self.request
            state["udp"] += 1
            sock.sendto(response(query, 0x8380), self.client_address)

    class Stream(socketserver.StreamRequestHandler):
        def handle(self):
            self.connection.settimeout(3)
            size = self.rfile.read(2)
            if len(size) != 2:
                return
            query = self.rfile.read(struct.unpack("!H", size)[0])
            state["tcp"] += 1
            if b"\x06badlen" in query:
                self.wfile.write(b"\x10\x01")
                return
            if b"\x06silent" in query:
                time.sleep(11)
                return
            qtype = struct.unpack("!H", query[-4:-2])[0]
            mode = state["mode"]
            address = None
            if qtype == 1 and mode != "v6":
                address = socket.inet_aton("10.0.2.99" if mode == "unreachable" else "10.0.2.2")
            elif qtype == 28 and mode != "v4":
                address = socket.inet_pton(socket.AF_INET6, "fec0::2" if mode == "v6" else "fec0::dead")
            record = b"\xc0\x0c" + struct.pack("!HHIH", qtype, 1, 5, len(address)) + address if address else b""
            correct = response(query, 0x8180, record)
            wrong = bytes([correct[0] ^ 1]) + correct[1:]
            try:
                for message in (wrong, correct):
                    wire = struct.pack("!H", len(message)) + message
                    for fragment in (wire[:1], wire[1:5], wire[5:]):
                        self.wfile.write(fragment)
                        time.sleep(0.015)
            except (ConnectionResetError, BrokenPipeError):
                return

    with socketserver.ThreadingTCPServer(("127.0.0.1", 0), Stream) as tcp:
        port = tcp.server_address[1]
        with socketserver.ThreadingUDPServer(("127.0.0.1", port), Datagram) as udp:
            for server in (tcp, udp):
                server.daemon_threads = True
                Thread(target=server.serve_forever, daemon=True).start()
            try:
                yield port, state
            finally:
                for server in (tcp, udp):
                    server.shutdown()


def check_fragment_delivery(disk):
    devices = ["-device", "qemu-xhci,id=xhci,p3=0",
               "-drive", f"file={disk},if=none,format=raw,id=media",
               "-device", "usb-storage,bus=xhci.0,drive=media",
               "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device"]
    guest_mac = bytes.fromhex("525400123456")
    host_mac = bytes.fromhex("525400123457")

    def checksum(wire):
        words = wire + b"\0"*(len(wire)%2)
        total = sum(struct.unpack(f"!{len(words)//2}H", words))
        while total > 0xffff:
            total = (total & 0xffff)+(total >> 16)
        return total ^ 0xffff

    def echo_fragments(family, identifier):
        payload = struct.pack("!HH", identifier, 1)+b"fragment payload"
        echo_type, reply_type = (8, 0) if family==4 else (128, 129)
        pseudo = b""
        if family==6:
            source = socket.inet_pton(socket.AF_INET6, "fe80::1")
            target = socket.inet_pton(socket.AF_INET6, "fe80::5054:ff:fe12:3456")
            pseudo = source+target+struct.pack("!I3xB", len(payload)+4, 58)
        echo = bytes([echo_type, 0])+b"\0\0"+payload
        echo = echo[:2]+struct.pack("!H", checksum(pseudo+echo))+echo[4:]
        frames = []
        for offset, fragment, more in ((16, echo[16:], False), (0, echo[:16], True)):
            if family==4:
                header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20+len(fragment), identifier,
                                     offset//8+(0x2000 if more else 0), 64, 1, 0,
                                     bytes([192, 0, 2, 2]), bytes([192, 0, 2, 15]))
                header = header[:10]+struct.pack("!H", checksum(header))+header[12:]
                ethertype = b"\x08\0"
            else:
                header = struct.pack("!IHBB16s16s", 0x60000000, 16+len(fragment), 60, 64, source, target)
                header += b"\x2c"+bytes(7)+struct.pack("!BBHI", 58, 0, offset+more, identifier)
                ethertype = b"\x86\xdd"
            frames.append(guest_mac+host_mac+ethertype+header+fragment)
        return frames, reply_type, payload

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(8)
        port = listener.getsockname()[1]
        devices += ["-netdev", f"socket,id=raw,connect=127.0.0.1:{port}",
                    "-device", "virtio-net-device,netdev=raw,mac=52:54:00:12:34:56"]
        with PLATFORM["session"](BUILD / "handoff-test/kernel.elf", devices) as guest:
            stream, _ = listener.accept()
            with stream:
                PLATFORM["timer"](guest)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("qnet static 192.0.2.15", "virtio-net static /24 started")
                for _ in range(45):
                    state = guest.check("qnet", " address=")
                    if "virtio-net ready" in state:
                        break
                    time.sleep(0.4)
                else:
                    raise RuntimeError(f"Raw QEMU network did not start: {state}")
                time.sleep(1.2)
                guest.check("appshell", "OurOS EL0 shell")
                guest.send("/boot/FW.ELF add in drop icmp6 any any 0,0,any")
                guest.wait("child exit=0")

                pending = bytearray()

                def probe(family, identifier, expected):
                    frames, reply_type, payload = echo_fragments(family, identifier)
                    for frame in frames:
                        stream.sendall(struct.pack("!I", len(frame))+frame)
                    limit = time.monotonic()+1.5
                    while time.monotonic()<limit:
                        try:
                            stream.settimeout(max(0.01, limit-time.monotonic()))
                            block = stream.recv(4096)
                        except TimeoutError:
                            break
                        if not block:
                            raise RuntimeError("QEMU raw link disconnected")
                        pending.extend(block)
                        while len(pending)>=4:
                            size = struct.unpack("!I", pending[:4])[0]
                            if len(pending)<4+size:
                                break
                            frame = pending[4:4+size]
                            del pending[:4+size]
                            at = 34 if family==4 else 54
                            if frame[:6]==host_mac and frame[at:at+1]==bytes([reply_type]) and frame[at+4:at+4+len(payload)]==payload:
                                assert expected, f"IPv{family} packet passed the deny rule"
                                return
                    assert not expected, f"IPv{family} reassembled echo reply missing"

                probe(4, 17, True)
                probe(6, 18, False)
                guest.send("/boot/FW.ELF delete 1")
                guest.wait("child exit=0")
                probe(6, 19, True)
                guest.check("exit", "App resources restored")
    print("PASS: out-of-order IPv4 and IPv6 fragments delivered through QEMU ingress and an IPv6 deny rule blocked completed traffic.")


def verify(fixture, certs, dns_only=False, download_only=False, h2_only=False):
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
    download_hash=certs / "DLHASH.TXT"
    download_hash.write_text(hashlib.sha256(b"A"*8192).hexdigest(),encoding="ascii")
    bad_hash=certs / "BADHASH.TXT"
    bad_hash.write_text("0"*64,encoding="ascii")
    write_disk(disk, seed, [httpget, ec_root, rsa_root, bundle, corrupt, replacement,download_hash,bad_hash,
                            *(BUILD / "apps" / name for name in ("SHELL.ELF", "WC.ELF", "FW.ELF", "TCPSRV.ELF"))])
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

    def http2_pair():
        key, chain, suite, group, signature, anchor = profiles[0]
        with https_peer(fixture, key, chain, suite, group, signature, mode="h2") as (port, messages):
            with PLATFORM["session"](BUILD / "handoff-test/kernel.elf", devices) as guest:
                prepare(guest)
                guest.send(f"appterm 90 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test h2:/one /two /boot/{anchor}")
                for stream, value in ((1,b"A"),(3,b"B")):
                    digest=hashlib.sha256(value*(80*1024)).hexdigest()
                    guest.wait(f"HTTP/2 stream {stream} SHA-256 {digest}", 85)
                status(guest)
                assert messages.get(timeout=5) == "H2 observed two streams on one TLS connection"
                guest.send(f"appterm 90 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test h2:/one /reset /boot/{anchor}")
                guest.wait("HTTP/2 response incomplete or rejected.", 85)
                status(guest, 1)
                finish(guest)
        print("PASS: Node HTTP/2 selected h2, multiplexed 160 KiB through flow control, and exercised stream reset rejection.")

    if h2_only:
        http2_pair()
        return

    def network_policy():
        key, chain, suite, group, signature, anchor = profiles[0]
        with socket.socket() as blocked, socket.socket() as allowed:
            for reservation in (blocked, allowed):
                reservation.bind(("127.0.0.1", 0))
            blocked_port, allowed_port = blocked.getsockname()[1], allowed.getsockname()[1]
        redirects = (f"hostfwd=tcp:127.0.0.1:{blocked_port}-:7018,"
                     f"hostfwd=tcp:127.0.0.1:{allowed_port}-:7019")
        options = [arg.replace("user,id=lan", f"user,id=lan,{redirects}")
                   for arg in devices]
        with ExitStack() as stack:
            v4, _ = stack.enter_context(https_peer(fixture, key, chain, suite, group, signature))
            v6, _ = stack.enter_context(https_peer(fixture, key, chain, suite, group, signature, "::1"))
            resolver, state = stack.enter_context(dns_peer())
            guest = stack.enter_context(PLATFORM["session"](BUILD / "handoff-test/kernel.elf", options))
            prepare(guest, online=False)
            guest.check("appshell", "OurOS EL0 shell")

            def fw(arguments, code=0):
                guest.send(f"run /boot/FW.ELF {arguments}")
                guest.wait(f"child exit={code}")

            fw("profile deny")
            fw("service eth out 4 dns 0", 1)
            for interface, family, service, port in (("qemu", 4, "dns", resolver), ("qemu", 4, "dns-tcp", resolver),
                                                      ("qemu", 4, "https", v4), ("qemu", 6, "https", v6),
                                                      ("qemu", 6, "https", v4)):
                fw(f"service {interface} out {family} {service} {port}")
            guest.check("run /boot/FW.ELF list", "Firewall rules=5")
            guest.wait("child exit=0")
            guest.check("exit", "App resources restored")
            guest.check("qnet up", "virtio-net DHCP started")
            for _ in range(45):
                state_line = guest.check("qnet", " address=")
                if "virtio-net ready address=10.0.2.15" in state_line:
                    break
                time.sleep(1)
            else:
                raise RuntimeError(f"DHCP did not complete under the policy: {state_line}")
            for _ in range(30):
                state_line = guest.check("qnet", "global_active=")
                if "global_active=yes" in state_line:
                    break
                time.sleep(0.5)
            else:
                raise RuntimeError(f"SLAAC did not complete under the policy: {state_line}")

            def monitor_dns(name, expected):
                guest.check(f"qnet dns {name} 10.0.2.2 {resolver}", "DNS queued")
                until = time.monotonic()+14
                while time.monotonic()<until:
                    line = guest.check("qnet", " dns=")
                    if expected in line:
                        return line
                    time.sleep(0.2)
                raise RuntimeError(f"Unexpected DNS state: {line}")

            assert "dns_sent=2" in monitor_dns("fallback.test", "answer=10.0.2.2")
            monitor_dns("badlen.test", "DNS TCP frame length rejected")
            monitor_dns("silent.test", "reply deadline expired")
            assert "dns_sent=2" in monitor_dns("recovered.test", "answer=10.0.2.2")
            for mode, port in (("v4", v4), ("v6", v6), ("dual", v4)):
                state["mode"] = mode
                start = time.monotonic()
                command = f"appterm 15 /boot/HTTPGET.ELF dns:10.0.2.2:{resolver} {port} fixture.test /check 1 /boot/{anchor}"
                guest.check(command, f"OurOS reference HTTPS {suite}", 14)
                status(guest)
                assert time.monotonic()-start<12, mode
            state["mode"] = "unreachable"
            start = time.monotonic()
            guest.check(f"appterm 12 /boot/HTTPGET.ELF dns:10.0.2.2:{resolver} {v4} fixture.test /check 1 /boot/{anchor}",
                        "state=exited code=1", 11)
            guest.wait("App resources restored")
            assert time.monotonic()-start<11
            print("PASS: both address families failed within the hostname connection deadline.")
            assert state["udp"]==state["tcp"] and state["tcp"]>=9, state
            guest.check("appterm 8 /boot/TCPSRV.ELF 7018 4", "listening on port 7018")
            with socket.create_connection(("127.0.0.1", blocked_port), timeout=2) as client:
                client.sendall(b"blocked")
                try:
                    assert client.recv(7)==b""
                except (TimeoutError, ConnectionResetError):
                    pass
            status(guest, 1)
            guest.check("appshell", "OurOS EL0 shell")
            guest.check("run /boot/FW.ELF list", "Firewall rules=5")
            inbound = guest.wait("in policy=drop")
            assert int(inbound.split("dropped=")[1])>0, inbound
            guest.wait("child exit=0")
            # SLIRP can keep retransmitting a filtered connection after the
            # host closes. Give the permitted probe a fresh guest listener.
            fw("service eth in 4 http 7018")
            fw("service qemu in 4 http 7019")
            guest.check("exit", "App resources restored")
            guest.check("appterm 20 /boot/TCPSRV.ELF 7019 15", "listening on port 7019")
            with socket.create_connection(("127.0.0.1", allowed_port), timeout=12) as client, client.makefile("rb") as reply:
                client.sendall(b"allowed")
                client.shutdown(socket.SHUT_WR)
                assert reply.read(7)==b"allowed"
                assert reply.read(1)==b""
            guest.wait("PASS: tcpsrv echoed 7 bytes")
            status(guest)
            guest.check("fileinfo", "Open files: 0/16")
            finish(guest)
        print("PASS: DNS UDP truncation, segmented TCP frames, wrong ID, invalid length, timeout, dual-stack HTTPS, DHCP/SLAAC and default-deny firewall.")

    if dns_only:
        network_policy()
        check_fragment_delivery(disk)
        return

    def download_tests(guest,port,output):
        for route,marker in (("/download","DOWNLOAD resumed"),("/changed","DOWNLOAD restarted")):
            command=f"appterm 75 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test download:{route} /boot/{ec_root.name} /data/dl @/boot/DLHASH.TXT"
            guest.check(command,"PASS: HTTPS download hash verified and published.",80)
            status(guest)
            assert output.get(timeout=5).startswith(marker)
        guest.check(f"appterm 30 /boot/HTTPGET.ELF 10.0.2.2 {port} fixture.test download:/download /boot/{ec_root.name} /data/dl @/boot/BADHASH.TXT",
                    "HTTPS download hash or publication failed.",35)
        status(guest,1)
        assert output.get(timeout=5)=="DOWNLOAD restarted"
        guest.check("appshell","OurOS EL0 shell")
        guest.check("sha256 /data/dl",download_hash.read_text())
        guest.check("exit","App resources restored")
        print("PASS: HTTPS range resumed after interruption and incompatible validator forced full restart.")

    if download_only:
        with https_peer(fixture,*profiles[0][:5]) as (port,output):
            with PLATFORM["session"](BUILD / "handoff-test/kernel.elf",devices) as guest:
                prepare(guest)
                download_tests(guest,port,output)
                finish(guest)
        return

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
        download_tests(guest,port,output)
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
    network_policy()
    check_fragment_delivery(disk)


if __name__ == "__main__":
    fixture = Path(sys.argv[1]).resolve(strict=True)
    os.chdir(ROOT)
    with TemporaryDirectory(dir=BUILD) as directory:
        verify(fixture, Path(directory), "--dns-only" in sys.argv[2:], "--download-only" in sys.argv[2:],
               "--h2-only" in sys.argv[2:])
