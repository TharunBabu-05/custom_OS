"""Compare interrupt-driven and polled VirtIO-net in QEMU (kernel plan task 530).

Each phase boots the handoff-test kernel, selects `qnet irq off` or
`qnet irq on`, brings the link up with DHCP and runs TCPSRV.ELF echo servers
in the guest. The host then measures 200 small round trips and a 256 KiB
echo on one CPU, and four 256 KiB echo streams at once on four CPUs in the
multicore shell. With interrupts the round trip must be at least five times
shorter than with the 10 ms poll, every stream must echo exactly, and the
results are written to build/virtio-net-irq/results.json.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import runpy
import shutil
import socket
import statistics
import struct
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
STREAM = bytes(range(256)) * 1024


class Transcript:
    """Keeps every console line, because finished servers can share one."""

    def __init__(self):
        self.lines = []
        self.all_lines = []

    def capture(self, stream, emit):
        for line in stream:
            decoded = line.decode(errors="replace").rstrip()
            self.lines.append(decoded)
            self.all_lines.append(decoded)
            emit(line)

    def save(self, name):
        output = ROOT / "build/virtio-net-irq"
        output.mkdir(parents=True, exist_ok=True)
        (output / name).write_text("\n".join(self.all_lines) + "\n", encoding="utf-8")

    def assertion(self, marker):
        pass

    def missing(self, eof):
        pass

    def command(self, command):
        pass


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def boot(kernel, disk, cpus, ports, mq=False, wire_port=None):
    forwards = "".join(f",hostfwd=tcp:127.0.0.1:{host}-:{7000 + i}" for i, host in enumerate(ports))
    network = (f"socket,id=lan,connect=127.0.0.1:{wire_port}" if wire_port is not None
               else f"user,id=lan,restrict=off{forwards}")
    nic = "virtio-net-device,netdev=lan" + (",mq=on" if mq else "")
    if wire_port is not None:
        nic += ",mac=52:54:00:12:34:56"
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", str(cpus),
            "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false", "-device",
            "virtio-rng-device", "-device", nic, "-netdev",
            network, "-device", "qemu-xhci,id=xhci,p3=0", "-drive",
            f"file={disk},if=none,format=raw,id=media", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def echo(port, data, start_gate=None):
    """Send data and read the same bytes back; returns the seconds taken."""
    with socket.create_connection(("127.0.0.1", port), timeout=30) as connection:
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        received = bytearray()

        def reader():
            while len(received) < len(data):
                chunk = connection.recv(65536)
                if not chunk:
                    break
                received.extend(chunk)

        thread = threading.Thread(target=reader)
        if start_gate is not None:
            start_gate.wait(timeout=30)
        start = time.perf_counter()
        thread.start()
        connection.sendall(data)
        thread.join(90)
        elapsed = time.perf_counter() - start
        assert bytes(received) == data, f"port {port}: echoed {len(received)} of {len(data)} bytes"
        return elapsed


def round_trip(connection, message):
    start = time.perf_counter()
    connection.sendall(message)
    reply = b""
    while len(reply) < len(message):
        chunk = connection.recv(len(message) - len(reply))
        assert chunk, "connection closed during round trip"
        reply += chunk
    assert reply == message
    return (time.perf_counter() - start) * 1000


def round_trips(port, count=200):
    with socket.create_connection(("127.0.0.1", port), timeout=30) as connection:
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return [round_trip(connection, bytes([i % 251]) * 32) for i in range(count)]


def idle_connection(guest, port):
    guest.check("uartirq on", "UART RX IRQ buffering on.")
    guest.check("appterm 20 /boot/TCPSRV.ELF 7000 18", "tcpsrv: listening on port")
    with socket.create_connection(("127.0.0.1", port), timeout=10) as connection:
        guest.wait("tcpsrv: client connected")
        round_trip(connection, b"before idle")
        time.sleep(5)
        connection.settimeout(2)
        round_trip(connection, b"after idle")
        connection.shutdown(socket.SHUT_WR)
        assert connection.recv(1) == b"", "echo server did not close cleanly"
    timing = guest.wait("EL0 timing:")
    guest.wait("App resources restored")
    counters = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", timing)}
    assert counters["elapsed_ms"] >= 5000, timing
    return counters["boot_timer_interrupts"] * 1000 / counters["elapsed_ms"]


def link_up(guest, mode, scale=False, address=None):
    guest.wait("Kernel monitor ready")
    time.sleep(0.3)
    guest.check("irqinit", "GICv2 initialization")
    guest.check("timerstart", "Periodic physical timer started")
    guest.check("storageinit", "/boot: FAT32")
    if scale:
        guest.check("tcpscale on", "TCP slots allocated=4 limit=1024")
    guest.check(f"qnet irq {mode}", "virtio-net completions by")
    if address is None:
        guest.check("qnet up", "virtio-net DHCP started.")
    else:
        guest.check(f"qnet static {address}", "virtio-net static /24 started.")
    for _ in range(60):
        line = guest.check("qnet", "virtio-net ")
        if "virtio-net ready" in line:
            assert f"irq={mode}" in line, line
            return
        time.sleep(0.5)
    raise AssertionError("virtio-net did not become ready")


def servers(guest, count, cpus=None):
    # TCPSRV prints the port in a second write, so the shell prompt can land
    # inside the line; wait for the prefix once per server.
    for i in range(count):
        affinity = f" {1 << (i % cpus)}" if cpus else ""
        guest.send(f"bg 90 /boot/TCPSRV.ELF {7000 + i} 90{affinity}")
        guest.wait("tcpsrv: listening on port", 30)
        time.sleep(0.3)
    time.sleep(0.5)


def finish(guest, log, count):
    guest.send("waitall")
    guest.send("echo jobs-done")
    end = time.monotonic() + 90
    while guest.wait("jobs-done", max(1, end - time.monotonic())).strip() != "jobs-done":
        pass
    # Servers finishing together can print into one console line.
    echoed = sum(line.count("PASS: tcpsrv echoed ") for line in log.lines)
    assert echoed >= count, log.lines[-20:]
    log.lines.clear()
    guest.send("exit")
    guest.wait("App resources restored", 60)
    status = guest.check("qnet", "virtio-net ready")
    return int(status.split(" irqs=")[1].split()[0])


def single_cpu(kernel, image, directory, mode):
    disk = Path(directory) / f"single-{mode}.img"
    shutil.copyfile(image, disk)
    port = free_port()
    log = Transcript()
    with boot(kernel, disk, 1, [port]) as process:
        guest = Console(process, log)
        try:
            link_up(guest, mode)
            guest.check("appshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 1)
            times = round_trips(port)
            irqs = finish(guest, log, 1)
            guest.check("appshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 1)
            seconds = echo(port, STREAM)
            irqs = finish(guest, log, 1)
            idle_timer_irqs_per_s = idle_connection(guest, port)
        finally:
            process.kill()
            process.wait()
            log.save(f"single-{mode}.log")
    return {"median_ms": round(statistics.median(times), 3), "p90_ms": round(sorted(times)[179], 3),
            "stream_kib_s": round(len(STREAM) / seconds / 1024), "irqs": irqs,
            "idle_timer_irqs_per_s": round(idle_timer_irqs_per_s, 2)}


def four_streams(kernel, image, directory, mode, cpus=4, socket_counters=False):
    disk = Path(directory) / f"four-{mode}-{cpus}.img"
    shutil.copyfile(image, disk)
    ports = [free_port() for _ in range(4)]
    log = Transcript()
    with boot(kernel, disk, cpus, ports, mq=socket_counters) as process:
        guest = Console(process, log)
        try:
            link_up(guest, mode)
            if cpus == 4:
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
            if socket_counters:
                guest.check("kernellatency reset", "Kernel latency counters reset")
            guest.check("appsmpshell" if cpus == 4 else "appshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 4, cpus if socket_counters else None)
            blocks = [bytes((byte + i) % 256 for byte in range(256)) for i in range(4)]
            payloads = [block * (len(STREAM) // len(block)) for block in blocks]
            starts = []
            start_gate = threading.Barrier(4, action=lambda: starts.append(time.perf_counter()))
            with ThreadPoolExecutor(max_workers=4) as pool:
                streams = [pool.submit(echo, port, payload, start_gate) for port, payload in zip(ports, payloads)]
                for stream in streams:
                    stream.result(timeout=120)
            elapsed = time.perf_counter() - starts[0]
            irqs = finish(guest, log, 4)
            calls = {}
            if socket_counters:
                line = guest.check("kernellatency", "Raw socket data calls local=")
                calls = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
                line = guest.wait("Raw socket data CPUs", 15)
                lanes = [int(value) for value in re.findall(r"cpu\d+=(\d+)", line)]
                calls["cpu_calls"] = lanes
                assert sum(lanes) == calls["local"], calls
                if cpus == 4:
                    assert len(lanes) >= 4 and all(lanes[:4]), calls
                lifecycle = guest.wait("Raw TCP connection calls open_local=", 15)
                details = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", lifecycle)}
                calls["accept_local"] = details["accept_local"]
                calls["close_local"] = details["close_local"]
                if cpus == 4:
                    assert calls["accept_local"] > 0 and calls["close_local"] > 0, calls
                line = guest.check("qnet", "virtio-net ready")
                calls.update({key: int(value) for key, value in re.findall(r"(queue_pairs|offered_pairs|tx_peak)=(\d+)", line)})
                assert 1 <= calls["tx_peak"] <= 8 and 1 <= calls["queue_pairs"] <= calls["offered_pairs"], calls
                line = guest.wait("VirtIO TCP receive parallel_batches=", 15)
                calls["rx_parallel_batches"] = int(re.search(r"parallel_batches=(\d+)", line)[1])
                calls["rx_cpu_packets"] = [int(value) for value in re.findall(r"cpu\d+=(\d+)", line)]
                assert sum(calls["rx_cpu_packets"]) > 0, calls
                if cpus == 4:
                    assert calls["rx_parallel_batches"] > 0 and len(calls["rx_cpu_packets"]) >= 4, calls
                    assert all(calls["rx_cpu_packets"][:4]), calls
                else:
                    assert calls["rx_parallel_batches"] == 0 and not any(calls["rx_cpu_packets"][1:]), calls
                line = guest.check("appexec /boot/NETSTAT.ELF", "retransmissions=", 15)
                calls["retransmissions"] = int(re.search(r"retransmissions=(\d+)", line)[1])
                guest.wait("App resources restored", 15)
        finally:
            process.kill()
            process.wait()
            log.save(f"{'socket' if socket_counters else 'irq'}-four-{mode}-{cpus}.log")
    return {"total_kib_s": round(4 * len(STREAM) / elapsed / 1024), "seconds": round(elapsed, 2), "irqs": irqs,
            **calls}


def client_smp(kernel, image, directory):
    disk = Path(directory) / "clients.img"
    shutil.copyfile(image, disk)
    tcp_echo = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))["tcp_echo"]
    udp_echo = runpy.run_path(str(ROOT / "scripts/test-network-services.py"))["udp_echo"]
    log = Transcript()
    with boot(kernel, disk, 4, [], mq=True) as process:
        guest = Console(process, log)
        try:
            link_up(guest, "on")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.check("kernellatency reset", "Kernel latency counters reset")
            guest.check("appsmpshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            with tcp_echo(16384) as port:
                guest.check(f"run -t 35 /boot/TCPCHK.ELF 10.0.2.2 {port} echo", "PASS: TCP echoed 16384 bytes", 45)
                guest.wait("child exit=0", 20)
            with udp_echo() as port:
                guest.check(f"run /boot/UDPCHK.ELF 10.0.2.2 {port} pcap-fixture", "PASS: UDP echo matched", 30)
                guest.wait("child exit=0", 20)
            guest.check("exit", "App resources restored", 30)
            guest.send("kernellatency")
            line = guest.wait("Raw TCP connection calls open_local=", 15)
            calls = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
            assert calls["open_local"] > 0 and calls["close_local"] > 0, calls
        finally:
            process.kill()
            process.wait()
            log.save("socket-clients.log")
    print(f"PASS: raw TCP and UDP clients echoed data on multicore; {calls}", flush=True)
    return calls


class EthernetScalePeer:
    """A host-side TCP peer for a loss-free QEMU socket link."""

    host_mac = bytes.fromhex("525400334455")
    guest_mac = bytes.fromhex("525400123456")
    host_ip = socket.inet_aton("192.0.2.1")
    guest_ip = socket.inet_aton("192.0.2.2")
    port = 7000

    def __init__(self, connection, stream):
        self.connection = connection
        self.stream = stream
        self.checksum = runpy.run_path(str(ROOT / "scripts/test-qemu-uplink.py"))["checksum"]

    def send(self, source, seq, ack, flags, payload=b""):
        tcp = bytearray(struct.pack("!HHIIBBHHH", source, self.port, seq, ack, 5 << 4, flags, 8192, 0, 0) + payload)
        pseudo = self.host_ip + self.guest_ip + struct.pack("!BBH", 0, 6, len(tcp))
        struct.pack_into("!H", tcp, 16, self.checksum(pseudo + tcp))
        ip = bytearray(struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(tcp), 0, 0x4000, 64, 6, 0,
                                   self.host_ip, self.guest_ip))
        struct.pack_into("!H", ip, 10, self.checksum(ip))
        frame = (self.guest_mac + self.host_mac + b"\x08\x00" + bytes(ip) + bytes(tcp)).ljust(60, b"\0")
        self.connection.sendall(struct.pack("!I", len(frame)) + frame)

    def receive(self, target, flags, payload=b""):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            prefix = self.stream.read(4)
            if len(prefix) != 4:
                raise EOFError(f"QEMU socket closed while reading flow {target}")
            size, = struct.unpack("!I", prefix)
            if not 14 <= size <= 1514:
                raise RuntimeError(f"Invalid QEMU frame length {size}")
            frame = self.stream.read(size)
            if len(frame) < 54 or frame[:14] != self.host_mac + self.guest_mac + b"\x08\x00":
                continue
            if frame[14] != 0x45 or frame[23] != 6 or frame[26:34] != self.guest_ip + self.host_ip:
                continue
            total, = struct.unpack_from("!H", frame, 16)
            tcp = frame[34:14 + total]
            if len(tcp) < 20:
                continue
            source, dest, seq, ack, offset, actual = struct.unpack_from("!HHIIBB", tcp)
            body = tcp[(offset >> 4) * 4:]
            if (source, dest) != (self.port, target) or actual != flags or body != payload:
                continue
            pseudo = self.guest_ip + self.host_ip + struct.pack("!BBH", 0, 6, len(tcp))
            assert not self.checksum(frame[14:34]) and not self.checksum(pseudo + tcp), target
            return seq, ack
        raise TimeoutError(f"No TCP flags {flags:#x} with {payload!r} on flow {target}")

    def open(self, source):
        seq = source << 12
        self.send(source, seq, 0, 0x02)
        peer_seq, ack = self.receive(source, 0x12)
        assert ack == seq + 1, source
        self.send(source, seq + 1, (peer_seq + 1) & 0xffffffff, 0x10)
        data_seq, ack = self.receive(source, 0x18, b"A")
        assert ack == seq + 1 and data_seq == (peer_seq + 1) & 0xffffffff, source
        peer_next = (data_seq + 1) & 0xffffffff
        self.send(source, seq + 1, peer_next, 0x10)
        return seq + 1, peer_next

    def echo(self, source, state, payload):
        seq, peer_seq = state
        self.send(source, seq, peer_seq, 0x18, payload)
        echoed, ack = self.receive(source, 0x18, payload)
        assert ack == seq + len(payload) and echoed == peer_seq, source
        self.send(source, ack, (peer_seq + len(payload)) & 0xffffffff, 0x10)


def scale_ethernet(kernel, image, directory):
    disk = Path(directory) / "wire.img"
    shutil.copyfile(image, disk)
    log = Transcript()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.settimeout(30)
        listener.listen(1)
        with boot(kernel, disk, 4, [], wire_port=listener.getsockname()[1]) as process:
            try:
                connection, _ = listener.accept()
                with connection, connection.makefile("rb") as stream:
                    connection.settimeout(15)
                    peer = EthernetScalePeer(connection, stream)
                    guest = Console(process, log)
                    link_up(guest, "on", scale=True, address="192.0.2.2")
                    guest.check("appterm 120 /boot/TCPCHK.ELF scale-wire", "TCP scale: listening", 30)
                    flows = [peer.open(24000 + i) for i in range(256)]
                    guest.wait("TCP scale: 320 entries registered", 90)
                    for i, state in enumerate(flows):
                        peer.echo(24000 + i, state, bytes([i]))
                    guest.wait("PASS: TCP scale 256 connections and 64 timers in one event set.", 30)
                    guest.wait("App resources restored", 30)
                    guest.check("tcpscale", "TCP slots allocated=256 limit=1024")
                    guest.check("qnet down", "virtio-net stopped.")
                    guest.check("tcpscale", "TCP slots allocated=4 limit=1024")
            finally:
                process.kill()
                process.wait()
                log.save("tcp-scale-wire.log")
    print("PASS: 256 simultaneous host TCP streams over VirtIO and 64 timers with isolated echoes and released slots.",
          flush=True)


def scaled_connections(kernel, image, directory):
    disk = Path(directory) / "scale.img"
    shutil.copyfile(image, disk)
    port, log = free_port(), Transcript()
    connections = []
    external = 32
    with boot(kernel, disk, 4, [port]) as process:
        guest = Console(process, log)
        try:
            link_up(guest, "on", scale=True)
            guest.check("tcpscale off", "TCP capacity change refused while link is online")
            guest.check("appterm 120 /boot/TCPCHK.ELF scale", "TCP scale: listening", 30)
            for i in range(external):
                connection = socket.create_connection(("127.0.0.1", port), timeout=15)
                connections.append(connection)
                try:
                    assert connection.recv(1) == b"A", f"guest failed to accept connection {i}"
                except TimeoutError as error:
                    guest.wait("App resources restored", 15)
                    guest.check("tcpscale", "TCP slots allocated=")
                    guest.check("qnet", "virtio-net ready")
                    guest.check("heapinfo", "Kernel heap:")
                    raise RuntimeError(f"guest did not acknowledge connection {i}") from error
            guest.wait("TCP scale: 320 entries registered", 90)
            for i, connection in enumerate(connections):
                connection.sendall(bytes([i]))
            for i, connection in enumerate(connections):
                assert connection.recv(1) == bytes([i]), f"connection {i}: echo mismatch"
            guest.wait("PASS: TCP scale 256 connections and 64 timers in one event set.", 30)
            guest.wait("App resources restored", 30)
            guest.check("tcpscale", f"TCP slots allocated={512 - external} limit=1024")
            guest.check("qnet down", "virtio-net stopped.")
            guest.check("tcpscale", "TCP slots allocated=4 limit=1024")
        finally:
            for connection in connections:
                connection.close()
            process.kill()
            process.wait()
            log.save("tcp-scale.log")
    print(f"PASS: QEMU 256 simultaneous TCP streams ({external} forwarded, {256-external} loopback) "
          "and 64 timers, isolated echoes and released slots.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--socket-smp", action="store_true", help="Compare four identical streams on one and four CPUs")
    parser.add_argument("--tcp-scale", action="store_true", help="Exercise the expanded TCP table and a 320-entry event set")
    parser.add_argument("--tcp-scale-wire", action="store_true", help="Use 256 host TCP streams over an Ethernet socket link")
    parser.add_argument("--require-scaling", action="store_true", help="Require the Task 587 scaling target of 2.5x")
    options = parser.parse_args()
    if options.require_scaling and not options.socket_smp:
        parser.error("--require-scaling requires --socket-smp")
    kernel, image = options.kernel.resolve(), options.image.resolve()
    record = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        if options.tcp_scale or options.tcp_scale_wire:
            (scale_ethernet if options.tcp_scale_wire else scaled_connections)(kernel, image, directory)
            return
        if options.socket_smp:
            for cpus in (1, 4):
                record[str(cpus)] = four_streams(kernel, image, directory, "on", cpus, socket_counters=True)
                print(f"{cpus} CPU(s): {record[str(cpus)]}", flush=True)
            record["speedup"] = record["4"]["total_kib_s"] / record["1"]["total_kib_s"]
            record["clients"] = client_smp(kernel, image, directory)
            output = ROOT / "build/virtio-net-irq"
            output.mkdir(parents=True, exist_ok=True)
            (output / "socket-smp.json").write_text(json.dumps(record, indent=2) + "\n")
            local, brokered = record["4"]["local"], record["4"]["brokered"]
            # When a vCPU holding the table gate is descheduled, the bounded
            # lock wait may fall back to the broker. Require at least 99%
            # local calls to catch systematic per-packet brokering.
            assert local > 0 and 99 * brokered <= local, record
            print(f"PASS: four streams echoed byte for byte; multicore speedup {record['speedup']:.2f}x (target 2.5x); "
                  f"raw I/O local={record['4']['local']} brokered={record['4']['brokered']}.", flush=True)
            if options.require_scaling and record["speedup"] < 2.5:
                raise RuntimeError(f"Task 587 scaling target missed: {record['speedup']:.2f}x < 2.5x")
            return
        for mode in ("off", "on"):
            record[mode] = {"one_cpu": single_cpu(kernel, image, directory, mode),
                            "four_cpus": four_streams(kernel, image, directory, mode)}
    output = ROOT / "build/virtio-net-irq"
    output.mkdir(parents=True, exist_ok=True)
    (output / "results.json").write_text(json.dumps(record, indent=2) + "\n")
    polled, irq = record["off"], record["on"]
    assert polled["one_cpu"]["irqs"] == 0 and irq["one_cpu"]["irqs"] > 100, record
    assert polled["one_cpu"]["idle_timer_irqs_per_s"] > 50, record
    assert irq["one_cpu"]["idle_timer_irqs_per_s"] < 10, record
    assert irq["one_cpu"]["median_ms"] * 5 <= polled["one_cpu"]["median_ms"], record
    assert irq["four_cpus"]["irqs"] > 0, record
    print(f"PASS: an established idle TCP session used {irq['one_cpu']['idle_timer_irqs_per_s']} timer IRQ/s "
          f"(polled: {polled['one_cpu']['idle_timer_irqs_per_s']}); both connections echoed after idle.",
          flush=True)
    print(f"PASS: VirtIO-net by IRQ: round trip median {irq['one_cpu']['median_ms']} ms "
          f"(10 ms poll: {polled['one_cpu']['median_ms']} ms), one stream {irq['one_cpu']['stream_kib_s']} KiB/s "
          f"(poll {polled['one_cpu']['stream_kib_s']}), four streams on four CPUs "
          f"{irq['four_cpus']['total_kib_s']} KiB/s (poll {polled['four_cpus']['total_kib_s']}); "
          "build/virtio-net-irq/results.json.", flush=True)


if __name__ == "__main__":
    main()
