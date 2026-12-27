
"""Run OurOS tunnel, discovery, routing, Raft, and web tests on disposable QEMU disks."""

import argparse
from contextlib import ExitStack
import http.client
import ipaddress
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


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
Guest = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))["Guest"]
KEY = "/boot/QTESTPSK.BIN"
NETWORK = "192.0.2."
PORT = 7440
FORWARD_PROBE = b"OurOS forwarding check"
FIXTURE_MAC = b"\x02\0\0\0\0\xee"
FIXTURE_ADDRESS = ipaddress.IPv6Address("fd42:b::ee").packed
WG_PORT = 51820
WIREGUARD = runpy.run_path(str(ROOT / "scripts/wireguard-reference.py"))


def wireguard_keys():
    """Fixed private keys for guests a and b, and their preshared key."""
    return bytes(range(33, 65)), bytes(range(65, 97)), bytes(range(97, 129))


def fixtures(path, openssl):
    path.mkdir(parents=True, exist_ok=True)
    (path / "QTESTPSK.BIN").write_bytes(bytes(range(1, 33)))
    a, b, psk = wireguard_keys()
    (path / "QTESTWGA.BIN").write_bytes(a + WIREGUARD["public"](b) + psk)
    (path / "QTESTWGB.BIN").write_bytes(b + WIREGUARD["public"](a) + psk)
    with tempfile.TemporaryDirectory(dir=path) as work:
        key = Path(work) / "leaf.key"
        subprocess.run([openssl, "req", "-new", "-x509", "-newkey", "ec", "-pkeyopt",
                        "ec_paramgen_curve:prime256v1", "-sha256", "-days", "2", "-nodes",
                        "-subj", "/CN=fixture.test", "-addext", "subjectAltName=DNS:fixture.test",
                        "-keyout", str(key), "-outform", "DER", "-out", str(path / "QTESTWEB.DER")],
                       check=True, capture_output=True)
        subprocess.run(["node", "-e", "const f=require('node:fs');"
                        "const k=require('node:crypto').createPrivateKey(f.readFileSync(process.argv[1]));"
                        "f.writeFileSync(process.argv[2],Buffer.from(k.export({format:'jwk'}).d,'base64url'));",
                        str(key), str(path / "QTESTWEB.BIN")], check=True)
        bundle=path/"QTESTWEB.BIN"
        bundle.write_bytes((path/"QTESTWEB.DER").read_bytes()+bundle.read_bytes())


def exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)


def checksum(data):
    if len(data) & 1:
        data += b"\0"
    value = sum(struct.unpack(f"!{len(data)//2}H", data))
    while value >> 16:
        value = (value & 65535) + (value >> 16)
    return (~value & 65535) or 65535


def option(tag, data):
    return struct.pack("!HH", tag, len(data)) + data


def dhcp6_reply(frame, lifetimes):
    if len(frame) < 66 or frame[12:14] != b"\x86\xdd" or frame[20] != 17:
        return None
    if frame[54:58] != struct.pack("!HH", 546, 547):
        return None
    request = frame[62:54 + struct.unpack_from("!H", frame, 18)[0]]
    if request[0] not in (1, 3, 5, 6):
        return None
    at = 4
    options = {}
    while at + 4 <= len(request):
        tag, size = struct.unpack_from("!HH", request, at)
        options[tag] = request[at + 4:at + 4 + size]
        at += 4 + size
    if 1 not in options or 3 not in options:
        return None
    address = ipaddress.IPv6Address("fd42:d::99").packed
    identity = b"\0\x03\0\x01\x02\0\0\0\0\xee"
    t1, t2, preferred, valid = lifetimes
    ia = options[3][:4] + struct.pack("!II", t1, t2) + option(5, address + struct.pack("!II", preferred, valid))
    response = bytes([2 if request[0] == 1 else 7]) + request[1:4]
    response += option(1, options[1]) + option(2, identity) + option(3, ia)
    response += option(23, ipaddress.IPv6Address("fd42:d::53").packed)
    source = ipaddress.IPv6Address("fe80::ee").packed
    destination = frame[22:38]
    udp = struct.pack("!HHHH", 547, 546, len(response) + 8, 0) + response
    check = checksum(source + destination + struct.pack("!I3xB", len(udp), 17) + udp)
    udp = udp[:6] + struct.pack("!H", check) + udp[8:]
    ipv6 = b"\x60\0\0\0" + struct.pack("!HBB", len(udp), 17, 64) + source + destination
    return request[0], frame[6:12] + identity[4:] + b"\x86\xdd" + ipv6 + udp


def echo_request(destination_mac, source, target, hops=3):
    source = ipaddress.IPv6Address(source).packed
    target = ipaddress.IPv6Address(target).packed
    message = b"\x80\0\0\0\x12\x34\0\x01" + FORWARD_PROBE
    check = checksum(source + target + struct.pack("!I3xB", len(message), 58) + message)
    message = message[:2] + struct.pack("!H", check) + message[4:]
    header = b"\x60\0\0\0" + struct.pack("!HBB", len(message), 58, hops) + source + target
    return destination_mac + FIXTURE_MAC + b"\x86\xdd" + header + message


def neighbor_reply(frame):
    if len(frame)<78 or frame[12:14]!=b"\x86\xdd" or frame[20]!=58 or frame[54]!=135 or frame[62:78]!=FIXTURE_ADDRESS:
        return None
    destination = frame[22:38]
    body = b"\x88\0\0\0\x60\0\0\0" + FIXTURE_ADDRESS + b"\x02\x01" + FIXTURE_MAC
    check = checksum(FIXTURE_ADDRESS + destination + struct.pack("!I3xB",len(body),58) + body)
    header = b"\x60\0\0\0" + struct.pack("!HBB",len(body),58,255) + FIXTURE_ADDRESS + destination
    return frame[6:12] + FIXTURE_MAC + b"\x86\xdd" + header + body[:2] + struct.pack("!H",check) + body[4:]

def duplicate_dhcp6(frame):
    target=ipaddress.IPv6Address("fd42:d::99").packed
    if (len(frame)<78 or frame[12:14]!=b"\x86\xdd" or frame[20]!=58 or frame[54]!=135 or
            any(frame[22:38]) or frame[62:78]!=target):
        return None
    destination=ipaddress.IPv6Address("ff02::1").packed
    body=b"\x88\0\0\0\x20\0\0\0"+target+b"\x02\x01"+FIXTURE_MAC
    check=checksum(target+destination+struct.pack("!I3xB",len(body),58)+body)
    header=b"\x60\0\0\0"+struct.pack("!HBB",len(body),58,255)+target+destination
    return b"\x33\x33\0\0\0\x01"+FIXTURE_MAC+b"\x86\xdd"+header+body[:2]+struct.pack("!H",check)+body[4:]


class Hub:
    def __enter__(self):
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen()
        self.port = self.listener.getsockname()[1]
        self.clients = {}
        self.lock = threading.Lock()
        self.blocked = None
        self.dropped = 0
        self.tunnel = []
        self.wireguard = []
        self.drop_tunnel = True
        self.clear_segments = 0
        self.echoes = 0
        self.forwarded = []
        self.ipv4_mdns = True
        self.dhcp = []
        self.dhcp_lifetimes = (3,12,60,90)
        self.dhcp_silent = False
        self.dhcp_duplicate = False
        self.closed = False
        threading.Thread(target=self.accept, daemon=True).start()
        return self

    def accept(self):
        while not self.closed:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            with self.lock:
                self.clients[connection] = None
            threading.Thread(target=self.relay, args=(connection,), daemon=True).start()

    @staticmethod
    def send(connection, data):
        try:
            connection.sendall(struct.pack("!I", len(data)) + data)
        except OSError:
            pass

    def relay(self, connection):
        try:
            while True:
                prefix = exact(connection, 4)
                if prefix is None:
                    return
                size = struct.unpack("!I", prefix)[0]
                if not 14 <= size <= 1518:
                    return
                frame = exact(connection, size)
                if frame is None:
                    return
                with self.lock:
                    self.clients[connection] = frame[6:12]
                    if not self.ipv4_mdns and frame[12:14] == b"\x08\0" and frame[30:34] == b"\xe0\0\0\xfb":
                        continue
                    if self.blocked is not None and self.blocked in (frame[:6], frame[6:12]):
                        self.dropped += 1
                        continue
                    response = dhcp6_reply(frame, self.dhcp_lifetimes)
                    if response:
                        kind, payload = response
                        self.dhcp.append(kind)
                        if not self.dhcp_silent:
                            self.send(connection, payload)
                    neighbor=neighbor_reply(frame) or (duplicate_dhcp6(frame) if self.dhcp_duplicate else None)
                    if neighbor:
                        self.send(connection,neighbor)
                    if frame[12:14] == b"\x08\0" and frame[23] == 17 and frame[34:38] == struct.pack("!HH", 55045, 55045):
                        self.tunnel.append(frame[42:])
                        if self.drop_tunnel and frame[42:43] == b"\x03":
                            self.drop_tunnel = False
                            continue
                    if frame[12:14] == b"\x08\0" and frame[23] == 17 and frame[34:38] == struct.pack("!HH", WG_PORT, WG_PORT):
                        self.wireguard.append(frame[42:14 + struct.unpack_from("!H", frame, 16)[0]])
                    if frame[12:14] == b"\x86\xdd" and frame[20] == 6 and 7000 in struct.unpack_from("!HH",frame,54):
                        self.clear_segments += 1
                    if frame[12:14] == b"\x08\0" and frame[23] == 6 and {7001, 7002} & set(struct.unpack_from("!HH",frame,34)):
                        self.clear_segments += 1
                    if frame[12:14] == b"\x86\xdd" and frame[20] == 58 and frame[54] == 129 and frame.endswith(FORWARD_PROBE):
                        self.echoes += 1
                    if frame[:6]==FIXTURE_MAC and len(frame)>=62 and frame[54]==128 and frame.endswith(FORWARD_PROBE):
                        self.forwarded.append((frame[6:12],frame[21]))
                    for other in self.clients:
                        if other is not connection:
                            self.send(other, frame)
        except OSError:
            pass
        finally:
            with self.lock:
                self.clients.pop(connection, None)
            connection.close()

    def __exit__(self, *_):
        self.closed = True
        self.listener.close()
        for connection in list(self.clients):
            connection.close()

    def inject(self, node, frame):
        wanted = bytes.fromhex(mac(node).replace(":", ""))
        with self.lock:
            for connection, address in self.clients.items():
                if address == wanted:
                    self.send(connection, frame)
                    return
        raise RuntimeError("Guest MAC was unavailable for the injected fixture")


def ip(node):
    return NETWORK + str(10 + node)


def mac(node):
    return f"52:54:00:12:34:{node:02x}"


def guest(stack, image, directory, tag, port, *, hub=None, node=0):
    disk = directory / f"{tag}.img"
    shutil.copyfile(image, disk)
    network = f"socket,id=lan,connect=127.0.0.1:{hub.port}" if hub else None
    return stack.enter_context(Guest(ROOT / ".dist/qemu/qemu-system-aarch64.exe", OUT / "kernel.bin",
        disk, port, OUT / f"distributed-{tag}.log", netdev=network, mac=mac(node) if hub else None))


def static(guest, node):
    guest.boot()
    guest.expect(f"qnet static {ip(node)}", "static /24 started")
    poll(guest, "qnet", rf"virtio-net ready address={re.escape(ip(node))}")


def poll(guest, command, pattern, seconds=35):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        guest.send(command)
        # qnet output is either the desired result or a complete status line.
        line = guest.wait(rf"{pattern}|^mDNS host=|^DHCPv6 state=|^IPv6 link-local=|^virtio-net (?:ready|down)", 4).string
        if re.search(pattern, line):
            return line
        if line.startswith("virtio-net ready") and pattern.startswith("IPv6"):
            line = guest.wait("^IPv6 link-local=",4).string
            if re.search(pattern, line):
                return line
        time.sleep(0.35)
    raise RuntimeError(f"Missing {pattern!r}. See {guest.log}")


def links(image, directory, multicast_only=False):
    with ExitStack() as stack:
        hub = stack.enter_context(Hub())
        if multicast_only:
            hub.dhcp_lifetimes = (3,7,12,16)
        a = guest(stack,image,directory,"link-a",0,hub=hub,node=1)
        b = guest(stack,image,directory,"link-b",0,hub=hub,node=2)
        static(a,1)
        static(b,2)
        a.expect("qnet mdns host alpha.local 7018","mDNS host configured")
        b.expect("qnet mdns host beta.local 7019","mDNS host configured")
        b.expect("qnet mdns resolve alpha.local","mDNS query queued")
        poll(b,"qnet mdns",r"status=resolved .*address=192\.0\.2\.11")
        hub.ipv4_mdns=False
        b.expect("qnet mdns browse","mDNS browse queued")
        poll(b,"qnet mdns",r"status=resolved instance=alpha\._ouros\._tcp\.local .*port=7018")
        hub.ipv4_mdns=True
        print("PASS: two guests resolved a .local name over IPv4 and browsed a DNS-SD service over IPv6.",flush=True)
        a.expect("qnet radvd fd42:b::","IPv6 router advertisements enabled")
        poll(b,"qnet",r"IPv6 link-local=.*global=fd42:000b:.* global_active=yes")
        b.expect("qnet dhcp6 up","DHCPv6 solicitation queued")
        poll(b,"qnet dhcp6",r"DHCPv6 state=3 address=fd42:000d:.* active=yes")
        b.expect("qnet dhcp6",r"DHCPv6 DNS=fd42:000d:0000:0000:0000:0000:0000:0053")
        b.expect("qnet ipv6 prefer slaac","IPv6 source preference=slaac")
        b.expect("qnet route6 fd42:b::1",r"source=fd42:000b:")
        b.expect("qnet ipv6 prefer dhcp","IPv6 source preference=dhcp")
        b.expect("qnet route6 fd42:b::1",r"source=fd42:000d:")
        limit=time.monotonic()+25
        while 5 not in hub.dhcp and time.monotonic()<limit:
            time.sleep(0.1)
        if not {1,3,5}.issubset(hub.dhcp):
            raise RuntimeError(f"DHCPv6 fixtures did not see SOLICIT, REQUEST and RENEW: {hub.dhcp}")
        print("PASS: peer router advertisement, SLAAC/DAD and DHCPv6 address assignment and renewal.",flush=True)
        if multicast_only:
            hub.dhcp_silent=True
            poll(b,"qnet dhcp6",r"DHCPv6 state=1 .* active=no",seconds=30)
            b.expect("qnet route6 fd42:b::1",r"source=fd42:000b:")
            b.expect("qnet route 192.0.2.11",r"IPv4 route .*source=192\.0\.2\.12")
            hub.dhcp_duplicate=True
            hub.dhcp_silent=False
            poll(b,"qnet dhcp6",r"DHCPv6 state=3 address=fd42:000d:.* active=no",seconds=25)
            time.sleep(1)
            b.expect("qnet ipv6",r"DHCPv6 address=fd42:000d:.* state=5 ")
            b.expect("qnet route6 fd42:b::1",r"source=fd42:000b:")
            print("PASS: lease expiry and duplicate DHCPv6 candidates fell back to SLAAC while IPv4 stayed available.",flush=True)
            return
        a.shell()
        b.shell()
        a6="fd42:b::1"
        b6="fd42:d::99"
        b.send(f"bg 90 utun listen-forward {ip(1)} 55045 {ip(1)},{a6} {KEY}")
        a.send(f"bg 90 utun dial-forward {ip(2)} 55045 {ip(2)},{b6} {KEY}")
        a.wait("utun: authenticated peer, tunnel ready",30)
        b.wait("utun: authenticated peer, tunnel ready",30)
        b.send("bg 30 tcpsrv echo6 7000 25")
        b.wait("tcpsrv: listening on port 7000")
        a.app(f"run -t 35 /boot/TCPCHK.ELF {b6} 7000 echo","PASS: TCP echoed 16384 bytes",timeout=60)
        b.wait("PASS: tcpsrv echoed 16384 bytes",20)
        b.send("bg 30 tcpsrv 7001 25")
        b.wait("tcpsrv: listening on port 7001")
        a.app(f"run -t 35 /boot/TCPCHK.ELF {ip(2)} 7001 echo","PASS: TCP echoed 16384 bytes",timeout=60)
        sealed = [packet for packet in hub.tunnel if packet[:1] == b"\x03"]
        if not sealed or hub.clear_segments or hub.drop_tunnel:
            raise RuntimeError("Tunnel data was missing or TCP escaped in plaintext")
        print("PASS: encrypted IPv4 and IPv6 TCP carried 32 KiB across two guests and recovered from a dropped tunnel fragment.",flush=True)
        physical_mac=bytes.fromhex(mac(1).replace(":",""))
        hub.inject(1,echo_request(physical_mac,"fd42:b::ee",b6,hops=1))
        time.sleep(0.25)
        if hub.echoes:
            raise RuntimeError("An expired hop limit was forwarded")
        hub.inject(1,echo_request(physical_mac,"fd42:b::ee",b6))
        deadline=time.monotonic()+8
        while not hub.echoes and time.monotonic()<deadline:
            time.sleep(0.05)
        if not hub.echoes or sum(packet[:1] == b"\x03" for packet in hub.tunnel)<=len(sealed):
            raise RuntimeError("The routed IPv6 probe did not traverse the tunnel")
        print("PASS: an IPv6 packet received on virtio-net was forwarded through the virtual interface.",flush=True)
        for g in (a,b):
            g.expect("stopall","job pid=.* exit=")
        b.send(f"bg 90 utun listen-forward {ip(1)} 55045 -,fd42:b::1 {KEY}")
        a.send(f"bg 90 utun dial-forward {ip(2)} 55045 -,fd42:b::ee {KEY}")
        a.wait("utun: authenticated peer, tunnel ready",30)
        b.wait("utun: authenticated peer, tunnel ready",30)
        hub.inject(1,echo_request(physical_mac,"fd42:b::cafe","fd42:b::ee"))
        wanted=(bytes.fromhex(mac(2).replace(":","")),1)
        deadline=time.monotonic()+8
        while wanted not in hub.forwarded and time.monotonic()<deadline:
            time.sleep(0.05)
        if wanted not in hub.forwarded:
            raise RuntimeError("The tunneled IPv6 packet was not forwarded back onto Ethernet with its hop limit decremented")
        print("PASS: the peer forwarded the received tunnel packet onto virtio-net after neighbor discovery.",flush=True)


def seen(guest, pattern, seconds):
    """Like guest.wait, but also accepts a line an earlier wait already read."""
    if not any(re.search(pattern, line) for line in guest.lines):
        guest.wait(pattern, seconds)


def wireguard(image, directory):
    a_private, b_private, _ = wireguard_keys()
    a_public = WIREGUARD["public"](a_private)
    with ExitStack() as stack:
        hub = stack.enter_context(Hub())
        a = guest(stack, image, directory, "wg-a", 0, hub=hub, node=1)
        b = guest(stack, image, directory, "wg-b", 0, hub=hub, node=2)
        static(a, 1)
        static(b, 2)
        a.shell()
        b.shell()
        b.send(f"bg 150 utun wg-listen {ip(1)} {WG_PORT} {ip(1)},- /boot/QTESTWGB.BIN")
        b.wait("utun: WireGuard interface up", 20)
        a.send("export UTUN_REKEY=15")
        time.sleep(1)
        a.send(f"bg 150 utun wg-dial {ip(2)} {WG_PORT} {ip(2)},- /boot/QTESTWGA.BIN")
        a.wait("utun: WireGuard handshake 1 complete", 30)
        seen(b, "utun: WireGuard handshake 1 complete", 30)
        b.send("bg 40 tcpsrv 7001 35")
        b.wait("tcpsrv: listening on port 7001")
        a.app(f"run -t 35 /boot/TCPCHK.ELF {ip(2)} 7001 echo", "PASS: TCP echoed 16384 bytes", timeout=60)
        seen(a, "utun: WireGuard handshake 2 complete", 40)
        seen(b, "utun: WireGuard handshake 2 complete", 30)
        b.send("bg 40 tcpsrv 7002 35")
        b.wait("tcpsrv: listening on port 7002")
        a.app(f"run -t 35 /boot/TCPCHK.ELF {ip(2)} 7002 echo", "PASS: TCP echoed 16384 bytes", timeout=60)
        for g in (a, b):
            g.expect("stopall", "job pid=.* exit=")
    with hub.lock:
        messages = list(hub.wireguard)
    initiations = [m for m in messages if m[:4] == b"\x01\0\0\0"]
    responses = [m for m in messages if m[:4] == b"\x02\0\0\0"]
    data = [m for m in messages if m[:4] == b"\x04\0\0\0"]
    if len(initiations) < 2 or not responses or len(data) < 20 or hub.clear_segments:
        raise RuntimeError(f"WireGuard traffic was incomplete or TCP escaped: {len(initiations)} initiations, "
                           f"{len(responses)} responses, {len(data)} data, {hub.clear_segments} clear segments")
    stamps = []
    for message in initiations:
        sender, stamp = WIREGUARD["consume_initiation"](message, b_private)
        if sender != a_public:
            raise RuntimeError("An initiation carried the wrong static key")
        stamps.append(stamp)
    if stamps != sorted(set(stamps)):
        raise RuntimeError("Initiation timestamps did not increase")
    if any(len(m) != 92 or not WIREGUARD["mac1_valid"](m, a_public) for m in responses):
        raise RuntimeError("A response failed the reference mac1 check")
    if any(len(m) < 32 or (len(m) - 32) % 16 for m in data):
        raise RuntimeError("A transport message was not padded to 16 bytes")
    print(f"PASS: WireGuard carried two TCP echoes between guests through {len(initiations)} handshakes, "
          f"checked against the Python reference.", flush=True)


def get_leader(guests, *, after=None, exclude=0):
    positions = after or [0] * len(guests)
    end = time.monotonic() + 35
    while time.monotonic() < end:
        leaders = []
        for node, guest in enumerate(guests, 1):
            if node == exclude:
                continue
            while True:
                try:
                    line = guest.output.get_nowait()
                except queue.Empty:
                    break
                if line is None:
                    raise RuntimeError(f"Raft guest stopped. See {guest.log}")
                guest.lines.append(line)
            for line in guest.lines[positions[node-1]:]:
                match = re.search(r"uraft: leader node=(\d+) term=(\d+)", line)
                if match and int(match.group(1)) == node:
                    leaders.append((int(match.group(2)), node))
        if leaders:
            return max(leaders)[1]
        time.sleep(0.05)
    raise RuntimeError("No quorum elected a leader")


def await_replication(guest, index, value):
    # Inspect the durable local checkpoint. Status probes over TCP would
    # exhaust the guest's small socket table with TIME-WAIT connections.
    end = time.monotonic() + 30
    while time.monotonic() < end:
        start = len(guest.lines)
        guest.send("ukv /data/state list")
        guest.wait(r"^child exit=[01]$")
        rows = "\n".join(guest.lines[start:])
        state = re.search(r"^state\t\d+ \d+ \d+ (\d+)$", rows, re.M)
        entry = re.search(rf"^log{index-1:02d}\t\d+:color:{re.escape(value)}$", rows, re.M)
        if state and int(state.group(1)) >= index and entry:
            return int(state.group(1))
        time.sleep(0.25)
    raise RuntimeError(f"Raft guest did not commit {value!r} at index {index}. See {guest.log}")


def raft(image,directory):
    with ExitStack() as stack:
        hub=stack.enter_context(Hub())
        guests=[guest(stack,image,directory,f"raft-{i}",0,hub=hub,node=i) for i in range(1,4)]
        for node,g in enumerate(guests,1):
            static(g,node)
            g.shell()
        for node,g in enumerate(guests,1):
            peers=",".join(f"{ip(i)}:{PORT}" for i in range(1,4) if i!=node)
            g.send(f"bg 90 uraft {node} {PORT} {peers} /data/state {KEY}")
            g.wait(rf"uraft: node={node} port={PORT} restored=0",35)
        first=get_leader(guests)
        clients=[i for i in range(1,4) if i!=first]
        blue=guests[clients[0]-1].app(f"uraft ctl {ip(first)} {PORT} {KEY} put color blue",
            r"commit=(\d+) leader=\d+ ok=1",timeout=30)
        for client in clients:
            await_replication(guests[client-1],int(blue.group(1)),"blue")
        positions=[len(g.lines) for g in guests]
        with hub.lock:
            hub.blocked=bytes.fromhex(mac(first).replace(":",""))
        second=get_leader(guests,after=positions,exclude=first)
        third=next(i for i in clients if i!=second)
        green=guests[third-1].app(f"uraft ctl {ip(second)} {PORT} {KEY} put color green",
            r"commit=(\d+) leader=\d+ ok=1",timeout=30)
        index=int(green.group(1))
        await_replication(guests[third-1],index,"green")
        with hub.lock:
            hub.blocked=None
        if first==second or not hub.dropped:
            raise RuntimeError("The test did not isolate the first leader")
        persisted=await_replication(guests[first-1],index,"green")
        print(f"PASS: three Raft guests replicated writes, replaced leader {first} with {second} under packet drops, and repaired the former leader.",flush=True)
        retired=guests[first-1]
        retired.send("stopall")
        retired.wait("job pid=.* exit=")
        retired.monitor()
        retired.expect("poweroff","Poweroff: storage synchronized and idle")
        retired.process.wait(10)
        disk=directory/f"raft-{first}.img"
        network=f"socket,id=lan,connect=127.0.0.1:{hub.port}"
        restarted=stack.enter_context(Guest(ROOT/".dist/qemu/qemu-system-aarch64.exe",OUT/"kernel.bin",
            disk,0,OUT/"distributed-raft-restart.log",netdev=network,mac=mac(first)))
        static(restarted,first)
        restarted.shell()
        peers=",".join(f"{ip(i)}:{PORT}" for i in range(1,4) if i!=first)
        restarted.send(f"bg 30 uraft {first} {PORT} {peers} /data/state {KEY}")
        restored=restarted.wait(rf"uraft: node={first} port={PORT} restored=(\d+)\b")
        if int(restored.group(1))<persisted:
            raise RuntimeError("Raft commit index regressed across restart")
        await_replication(restarted,index,"green")
        print("PASS: the former leader restored its committed B+Tree checkpoint after a QEMU poweroff.",flush=True)


def port():
    with socket.socket() as s:
        s.bind(("127.0.0.1",0))
        return s.getsockname()[1]


def get_http(client,path,status,body=None):
    client.request("GET",path)
    response=client.getresponse()
    result=response.read()
    if response.status!=status or (body is not None and result!=body):
        raise RuntimeError(f"Unexpected response {response.status}: {result!r}")
    return result


def web(image,directory,fixture_dir):
    with ExitStack() as stack:
        local=port()
        instance=guest(stack,image,directory,"web",local)
        instance.boot(net=True)
        instance.shell()
        instance.app("echo web-data > /data/index.txt")
        instance.send("bg 25 uhttpd http 7018 /data 20 /boot/HELLO.ELF")
        instance.wait("uhttpd: http port=7018 workers=2")
        # Keep one worker reading a partial header while the other serves a second connection.
        partial=stack.enter_context(socket.create_connection(("127.0.0.1",local),5))
        partial.sendall(b"GET /ws HTTP/1.1\r\nHost: fixture.test\r\n")
        client=http.client.HTTPConnection("127.0.0.1",local,timeout=5)
        stack.callback(client.close)
        get_http(client,"/index.txt",200,b"web-data\n")
        get_http(client,"/cgi",200,b"Hello from an OurOS EL0 application.\n")
        get_http(client,"/../etc/hostname",404,b"")
        partial.sendall(b"Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                        b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
        reader=stack.enter_context(partial.makefile("rb"))
        if not reader.readline().startswith(b"HTTP/1.1 101"):
            raise RuntimeError("WebSocket upgrade failed")
        while reader.readline().strip():
            pass
        if reader.read(7)!=b"\x81\x05OurOS":
            raise RuntimeError("WebSocket frame did not match")
        reader.close()
        partial.close()
        client.close()
        with socket.create_connection(("127.0.0.1",local),5) as half:
            half.sendall(b"GET /index.txt HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n")
            half.shutdown(socket.SHUT_WR)
            with half.makefile("rb") as stream:
                response=stream.read()
            if not response.startswith(b"HTTP/1.1 200 ") or not response.endswith(b"\r\n\r\nweb-data\n"):
                raise RuntimeError(f"Half-closed HTTP client lost its response: {response!r}")
        print("PASS: two HTTP workers, keep-alive, confined static reads, sandbox CGI and WebSocket upgrade.",flush=True)
    with ExitStack() as stack:
        local=port()
        instance=guest(stack,image,directory,"https",local)
        instance.boot(net=True)
        instance.shell()
        instance.app("echo tls-body > /data/index.txt")
        instance.send("bg 30 uhttpd https 7018 /data 25 /boot/QTESTWEB.BIN")
        instance.wait("uhttpd: https port=7018 workers=2")
        der=(fixture_dir/"QTESTWEB.DER").read_bytes()
        trust=directory/"trust.pem"
        trust.write_text(ssl.DER_cert_to_PEM_cert(der),encoding="ascii")
        tls=ssl.create_default_context(cafile=str(trust))
        tls.minimum_version=tls.maximum_version=ssl.TLSVersion.TLSv1_3
        tls.set_ecdh_curve("prime256v1")
        slow=stack.enter_context(tls.wrap_socket(socket.create_connection(("127.0.0.1",local),5),
                                                  server_hostname="fixture.test"))
        slow.sendall(b"GET /index.txt HTTP/1.1\r\nHost: fixture.test\r\n")
        node = """
const fs=require('node:fs'), tls=require('node:tls');
const socket=tls.connect({host:'127.0.0.1',port:+process.argv[1],servername:'fixture.test',
  ca:fs.readFileSync(process.argv[2]),minVersion:'TLSv1.3',maxVersion:'TLSv1.3',
  ciphers:'TLS_AES_128_GCM_SHA256',ecdhCurve:'prime256v1'},()=>{
    if (!socket.authorized || socket.getProtocol()!=='TLSv1.3') process.exit(1);
    socket.write('GET /index.txt HTTP/1.1\\r\\nHost: fixture.test\\r\\nConnection: close\\r\\n\\r\\n');
});
socket.pipe(process.stdout);
socket.on('error',e=>{ console.error(e.message); process.exitCode=1; });
"""
        result=subprocess.run(["node","-e",node,str(local),str(trust)],capture_output=True,timeout=30)
        if result.returncode or not result.stdout.startswith(b"HTTP/1.1 200 ") or not result.stdout.endswith(b"\r\n\r\ntls-body\n"):
            raise RuntimeError(f"The TLS web response did not match: {result.stdout!r} {result.stderr!r}")
        slow.settimeout(5)
        if slow.recv(1)!=b"":
            raise RuntimeError("Incomplete HTTPS header received a response")
        instance.expect("stopall", r"job pid=\d+ exit=")
        instance.monitor()
        instance.expect("fileinfo", "Open files: 0/16")
        print("PASS: host TLS authenticated the guest certificate and fetched a static file.",flush=True)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--image",type=Path)
    cli.add_argument("--fixtures",required=True,type=Path)
    cli.add_argument("--openssl",default=r"C:/Program Files/Git/usr/bin/openssl.exe")
    cli.add_argument("--only",choices=("links","multicast","raft","web","wireguard"))
    args=cli.parse_args()
    if not args.image:
        fixtures(args.fixtures.resolve(),args.openssl)
    else:
        with tempfile.TemporaryDirectory(dir=OUT,prefix="distributed-") as work:
            path=Path(work)
            image=args.image.resolve(strict=True)
            if args.only in (None,"links","multicast"):
                links(image,path,args.only=="multicast")
            if args.only in (None,"wireguard"):
                wireguard(image,path)
            if args.only in (None,"raft"):
                raft(image,path)
            if args.only in (None,"web"):
                web(image,path,args.fixtures.resolve(strict=True))
