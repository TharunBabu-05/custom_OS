#!/usr/bin/env python3
"""TCP, UDP, DNS and HTTP over IPv6 alone and over IPv4 alone (task 588).

Two QEMU boots on user networking. The host runs dual-stack echo, DNS and
HTTP servers that the guest reaches at the slirp host address:

- IPv6 only (ipv4=off): `qnet linklocal` takes an RFC 3927 IPv4 address so
  the link comes up without DHCPv4, and SLAAC gives a fec0:: address. TCP
  (tcpchk), UDP (udpchk), DNS over an IPv6 resolver and HTTP (httpget
  dns:[fec0::2]:PORT, AAAA) all go to fec0::2. A dual-stack listener
  (tcpsrv echo46) serves ::1 and 127.0.0.1.
- IPv4 only (ipv6=off): DHCPv4, no IPv6 global address, and the same four
  over 10.0.2.2 (the resolver answers only A).

    python scripts/test-ipv6-qemu.py [--image build/ci-fixture/work.img]
"""

import argparse
from contextlib import ExitStack
from pathlib import Path
import runpy
import shutil
import socket
import struct
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
Guest = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))["Guest"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
if not QEMU.exists():
    QEMU = Path(shutil.which("qemu-system-aarch64") or QEMU)
BODY = b"dual-stack-ok\n"


def dual_socket(kind):
    sock = socket.socket(socket.AF_INET6, kind)
    sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
    sock.bind(("::", 0))
    return sock


def serve_forever(target, *args):
    threading.Thread(target=target, args=args, daemon=True).start()


def tcp_echo(server):
    while True:
        try:
            client, _ = server.accept()
        except OSError:
            return

        def echo(connection):
            with connection:
                connection.settimeout(30)
                try:
                    while data := connection.recv(4096):
                        connection.sendall(data)
                except OSError:
                    pass

        serve_forever(echo, client)


def udp_echo(server):
    while True:
        try:
            data, peer = server.recvfrom(2048)
            server.sendto(data, peer)
        except OSError:
            return


def http(server):
    while True:
        try:
            client, _ = server.accept()
        except OSError:
            return
        with client:
            client.settimeout(30)
            request = b""
            try:
                while b"\r\n\r\n" not in request and (chunk := client.recv(4096)):
                    request += chunk
                client.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % len(BODY) + BODY)
            except OSError:
                pass


class Dns:
    """Answers A and AAAA for its names; other questions get no answers."""

    def __init__(self, records):
        self.records, self.questions = records, []
        self.socket = dual_socket(socket.SOCK_DGRAM)
        self.port = self.socket.getsockname()[1]
        serve_forever(self.run)

    def run(self):
        while True:
            try:
                query, peer = self.socket.recvfrom(512)
            except OSError:
                return
            if len(query) < 17:
                continue
            at, labels = 12, []
            while query[at]:
                labels.append(query[at + 1:at + 1 + query[at]].decode("ascii", "replace"))
                at += 1 + query[at]
            name, qtype = ".".join(labels).lower(), struct.unpack_from("!H", query, at + 1)[0]
            question = query[12:at + 5]
            self.questions.append((name, qtype))
            answers = [data for kind, data in self.records.get(name, []) if kind == qtype]
            reply = query[:2] + struct.pack("!HHHHH", 0x8180, 1, len(answers), 0, 0) + question
            for data in answers:
                reply += b"\xc0\x0c" + struct.pack("!HHIH", qtype, 1, 60, len(data)) + data
            self.socket.sendto(reply, peer)


def bring_up(guest, command, ready):
    guest.wait("Kernel monitor ready", 60)
    time.sleep(0.5)
    guest.expect("storageinit", "/boot: FAT32", 45)
    guest.expect("datainit", "/data: OurOS")
    guest.expect("irqinit", "GICv2 initialization: ok")
    guest.expect("timerstart", "Periodic physical timer started")
    guest.expect(command, "virtio-net")
    deadline = time.monotonic() + 60
    status = ""
    while time.monotonic() < deadline:
        guest.send("qnet")
        line = guest.wait(r"^virtio-net (ready|down) ", 10).string
        status = line
        if line.startswith("virtio-net ready"):
            v6 = guest.wait(r"^IPv6 link-local=", 10).string
            if ready(line, v6):
                return line, v6
        time.sleep(1)
    raise RuntimeError(f"The link did not come up: {status}")


def check(case):
    print(f"PASS: {case}.", flush=True)


def ipv6_only(image, work, servers, dns, http_port):
    disk = work / "v6.img"
    shutil.copyfile(image, disk)
    with Guest(QEMU, OUT / "kernel.bin", disk, 0, OUT / "ipv6-only.log",
               netdev="user,id=lan,ipv4=off,ipv6=on") as guest:
        v4, v6 = bring_up(guest, "qnet linklocal", lambda v4, v6: "global=fec0" in v6 and "global_active=yes" in v6)
        if " address=169.254." not in v4:
            raise RuntimeError(f"No IPv4 link-local address: {v4}")
        check("IPv6-only network: IPv4 link-local claimed and a SLAAC fec0:: address active")
        guest.shell()
        guest.app(f"tcpchk fec0::2 {servers['tcp']} echo", None, 0, timeout=60)
        check("TCP over IPv6 alone echoed 16 KiB")
        guest.app(f"udpchk fec0::2 {servers['udp']} v6-datagram", None, 0, timeout=60)
        check("UDP over IPv6 alone echoed")
        guest.app(f"httpget dns:[fec0::2]:{dns.port} {http_port} www.dual.test /index.txt", r"^dual-stack-ok$", 0,
                  timeout=60)
        if ("www.dual.test", 28) not in dns.questions:
            raise RuntimeError(f"The resolver saw no AAAA question: {dns.questions}")
        check("DNS over an IPv6 resolver (AAAA) and HTTP over IPv6 alone")
        for port, client in ((7600, "::1"), (7601, "127.0.0.1")):
            guest.send(f"bg 30 tcpsrv echo46 {port} 25")
            guest.wait(f"tcpsrv: listening on port {port}", 30)
            start = len(guest.lines)
            guest.app(f"tcpchk {client} {port} echo", None, 0, timeout=60)
            if not any("PASS: tcpsrv echoed 16384 bytes" in line for line in guest.lines[start:]):
                guest.wait(r"PASS: tcpsrv echoed 16384 bytes", 30)
        check("a dual-stack listener (tcpsrv echo46) served ::1 and 127.0.0.1")


def ipv4_only(image, work, servers, dns, http_port):
    disk = work / "v4.img"
    shutil.copyfile(image, disk)
    with Guest(QEMU, OUT / "kernel.bin", disk, 0, OUT / "ipv4-only.log", netdev="user,id=lan,ipv6=off") as guest:
        v4, v6 = bring_up(guest, "qnet up", lambda v4, v6: " address=10.0.2.15 " in v4)
        if "global_active=yes" in v6:
            raise RuntimeError(f"An IPv6 global address appeared without IPv6: {v6}")
        check("IPv4-only network: DHCPv4 lease and no IPv6 global address")
        guest.shell()
        guest.app(f"tcpchk 10.0.2.2 {servers['tcp']} echo", None, 0, timeout=60)
        check("TCP over IPv4 alone echoed 16 KiB")
        guest.app(f"udpchk 10.0.2.2 {servers['udp']} v4-datagram", None, 0, timeout=60)
        check("UDP over IPv4 alone echoed")
        guest.app(f"httpget dns:10.0.2.2:{dns.port} {http_port} www.dual.test /index.txt", r"^dual-stack-ok$", 0,
                  timeout=60)
        check("DNS (A after an empty AAAA) and HTTP over IPv4 alone")


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--image", type=Path, default=ROOT / "build/ci-fixture/work.img")
    args = cli.parse_args()
    image = args.image.resolve(strict=True)
    with ExitStack() as stack, tempfile.TemporaryDirectory(dir=OUT, prefix="ipv6-") as raw:
        tcp, udp, web = dual_socket(socket.SOCK_STREAM), dual_socket(socket.SOCK_DGRAM), dual_socket(socket.SOCK_STREAM)
        for sock in (tcp, udp, web):
            stack.callback(sock.close)
        tcp.listen(8)
        web.listen(8)
        serve_forever(tcp_echo, tcp)
        serve_forever(udp_echo, udp)
        serve_forever(http, web)
        servers = {"tcp": tcp.getsockname()[1], "udp": udp.getsockname()[1]}
        # slirp's host address in each family
        v6 = socket.inet_pton(socket.AF_INET6, "fec0::2")
        dns = Dns({"www.dual.test": [(28, v6), (1, socket.inet_aton("10.0.2.2"))]})
        stack.callback(dns.socket.close)
        ipv6_only(image, Path(raw), servers, dns, web.getsockname()[1])
        dns.records = {"www.dual.test": [(1, socket.inet_aton("10.0.2.2"))]}
        ipv4_only(image, Path(raw), servers, dns, web.getsockname()[1])
    print("PASS: TCP, UDP, DNS and HTTP over IPv6 alone and over IPv4 alone, with a dual-stack listener.", flush=True)


if __name__ == "__main__":
    main()
