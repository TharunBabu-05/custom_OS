"""Verify the RV64 boot stages and drive the disk-loaded shell over UART."""

from pathlib import Path
from contextlib import ExitStack
import re
import runpy
import socket
import struct
import subprocess
import sys
import time


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack(f">{len(data)//2}H", data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def net_check(connection, target="RV64", *, model="VirtIO-net"):
    host = bytes.fromhex("525400334455")
    guest = bytes.fromhex("525400123456")
    src, dst = bytes((192, 0, 2, 1)), bytes((192, 0, 2, 2))

    def frame(packet, ethertype):
        connection.sendall(struct.pack(">I", len(packet)) + packet)
        with connection.makefile("rb", buffering=0) as incoming:
            def read_exact(length):
                data = bytearray()
                while len(data) < length:
                    part = incoming.read(length - len(data))
                    if not part:
                        raise RuntimeError(f"short {target} Ethernet reply")
                    data.extend(part)
                return data

            for _ in range(32):
                size = struct.unpack(">I", read_exact(4))[0]
                if not 60 <= size <= 1514:
                    raise RuntimeError(f"invalid {target} Ethernet frame size")
                data = read_exact(size)
                reply = data[20:22] == b"\x00\x02" if ethertype == b"\x08\x06" else data[23] == 1
                if data[12:14] == ethertype and reply:
                    break
            else:
                raise RuntimeError(f"missing {target} Ethernet reply of type {ethertype.hex()}")
        if data[:12] != host + guest:
            raise RuntimeError(f"incorrect {target} Ethernet reply addresses")
        return data

    arp = bytes.fromhex("0001080006040001") + host + src + bytes(6) + dst
    answered = frame(bytes([255]*6)+host+b"\x08\x06"+arp+bytes(18), b"\x08\x06")
    if answered[12:22] != bytes.fromhex("08060001080006040002") or answered[22:42] != guest+dst+host+src:
        raise RuntimeError(f"{target} ARP response did not match request")
    echo = bytearray.fromhex("0800000012340001") + b"ouros-rv"
    struct.pack_into(">H", echo, 2, checksum(echo))
    ip = bytearray.fromhex("450000000001400040010000") + src + dst
    struct.pack_into(">H", ip, 2, len(ip)+len(echo))
    struct.pack_into(">H", ip, 10, checksum(ip))
    answered = frame(guest+host+b"\x08\x00"+ip+echo+bytes(10), b"\x08\x00")
    if (answered[12:14] != b"\x08\x00" or answered[26:34] != dst+src or
            answered[34:36] != b"\0\0" or checksum(answered[14:34]) or
            checksum(answered[34:50]) or answered[38:50] != echo[4:]):
        raise RuntimeError(f"{target} ICMP echo response did not match")
    print(f"PASS: {target} {model} ARP and ICMP echo over the QEMU socket backend.")


def udp_echo(connection):
    host, guest = bytes.fromhex("525400334455"), bytes.fromhex("525400123456")
    src, dst = bytes((192, 0, 2, 1)), bytes((192, 0, 2, 2))

    def read(size):
        data = bytearray()
        while len(data) < size:
            part = connection.recv(size-len(data))
            if not part:
                raise RuntimeError("short Ethernet frame")
            data += part
        return data

    def receive():
        size = struct.unpack(">I", read(4))[0]
        if not 60 <= size <= 1514:
            raise RuntimeError("invalid Ethernet frame length")
        return read(size)

    def send(frame):
        frame += bytes(max(0,60-len(frame)))
        connection.sendall(struct.pack(">I",len(frame))+frame)

    packet = receive()
    if packet[6:42] != guest+b"\x08\x06"+bytes.fromhex("0001080006040001")+guest+dst+bytes(6)+src:
        raise RuntimeError("RV64 did not request the UDP peer's Ethernet address")
    arp = bytes.fromhex("0001080006040002")+host+src+guest+dst
    send(guest+host+b"\x08\x06"+arp)
    packet = receive()
    udp_length = struct.unpack_from(">H", packet, 38)[0]
    udp = packet[34:34+udp_length]
    payload = b"rv64-datagram\0"
    if (packet[:14] != host+guest+b"\x08\x00" or packet[23] != 17 or packet[26:34] != dst+src or
            udp[2:4] != struct.pack(">H",4040) or udp[8:] != payload or checksum(packet[14:34]) or
            checksum(dst+src+struct.pack(">BBH",0,17,udp_length)+udp)):
        raise RuntimeError("RV64 UDP payload or checksum mismatch")
    reply = bytearray(udp[2:4]+udp[:2]+udp[4:6]+bytes(2)+payload)
    struct.pack_into(">H",reply,6,checksum(src+dst+struct.pack(">BBH",0,17,len(reply))+reply) or 65535)
    ip = bytearray.fromhex("450000000001400040110000")+src+dst
    struct.pack_into(">H",ip,2,20+len(reply))
    struct.pack_into(">H",ip,10,checksum(ip))
    send(guest+host+b"\x08\x00"+ip+reply)


def main(qemu, kernel, disk, storage="readonly", harts="2"):
    label = "boot-single" if harts == "1" else "boot-image" if kernel.suffix == ".img" else "boot"
    capture = kernel.with_name(f"{label}.log")
    errors = kernel.with_name(f"{label}.stderr.log")
    selftest = kernel.suffix == ".elf"
    expected = {
        "PASS: Sv39 enabled",
        "PASS: RV64 private Sv39 tables have checked RX code, RW stack and supervisor mappings",
        "PASS: RV64 shared architecture context switched 1000 times",
        "PASS: PLIC claimed and completed UART receive interrupts",
        "PASS: three SBI supervisor timer interrupts",
        "PASS: RV64 VS guest, Sv39x4 translation, ECALL and isolated guest faults",
        "PASS: shared C run queue chose earliest deadline and dispatched both harts",
        "PASS: two harts started via SBI HSM and exchanged IPIs",
        "PASS: RV64 U-mode write and exit on separate Sv39 roots",
        "PASS: RV64 checked byte and word user copies, read-only pages and SUM restoration",
        "PASS: RV64 user entry preserved stack and restored thread pointer on both kernel stack paths",
        "PASS: RV64 Sv39 traps distinguished missing pages from denied reads and writes",
        "PASS: RV64 first FP use cleared registers and FCSR, and illegal instructions remained faults",
        "PASS: RV64 local and SBI remote fences updated a live mapping on both harts",
        "PASS: RV64 H multi-hart VS ping-pong and VU-mode stage-1 guest",
    } if selftest else {"PASS: Sv39 enabled"}
    expected.update({
        "PASS: RV64 VirtIO block mounted read-only FAT32 /boot",
        "PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized",
        "PASS: RV64 native shell exited and restored allocator baseline",
        "PASS: RV64 fork copied shared pages and promoted private pages on write",
        "PASS: one-way JIT W^X mapping executed and sealed.",
        "PASS: RV64 static PIE applied a relative relocation.",
        "PASS: RV64 shared resident library pages and released all mappings",
        "PASS: RV64 shared library calls and private globals.",
        "rv-pipeline",
        "rv-seven",
        "PASS: RV64 pipeline byte parity, backpressure, early close and timeout.",
    })
    if harts == "2":
        expected.update({
            "PASS: RV64 foreground children ran on the secondary hart",
            "PASS: RV64 pipeline user slices overlapped across harts",
            "PASS: RV64 timer preempted user execution on both harts",
        })
    interaction = [
        ("pwd", r"user:/$ pwd", "/"),
        ("ls /boot", r"user:/$ ls /boot", "SHELL.ELF"),
        ("cat /etc/hostname", r"user:/$ cat /etc/hostname", "ouros"),
        ("run /boot/HELLO.ELF", r"user:/$ run /boot/HELLO.ELF", "Hello from an OurOS EL0 application."),
        ("run /boot/RVPIE.ELF", "user:/$ run /boot/RVPIE.ELF", "child exit=0"),
        ("run /boot/RVPIE.ELF", "user:/$ run /boot/RVPIE.ELF", "child exit=0"),
        ("run /boot/RVPIE.ELF", "user:/$ run /boot/RVPIE.ELF", "child exit=0"),
        ("run /boot/RVBADPIE.ELF", "user:/$ run /boot/RVBADPIE.ELF", "shell: launch/wait failed"),
        ("run /boot/RVLIBA.ELF fault", "user:/$ run /boot/RVLIBA.ELF fault", "child exit=125"),
        ("/boot/RVLIBA.ELF | /boot/RVLIBB.ELF", "user:/$ /boot/RVLIBA.ELF | /boot/RVLIBB.ELF", "pipeline exit=0"),
        ("run /boot/FORKCHK.ELF", r"user:/$ run /boot/FORKCHK.ELF",
         "PASS: RV64 fork resumed a child with private stack and writable ELF data."),
        ("run -t 1 /boot/SPIN.ELF", r"user:/$ run -t 1 /boot/SPIN.ELF", "child exit=124"),
        ("run /boot/RVSMP.ELF", "user:/$ run /boot/RVSMP.ELF", "child exit=0"),
        ("echo rv-pipeline | cat | cat", "user:/$ echo rv-pipeline | cat | cat", "pipeline exit=0"),
        ("cat /boot/SHELL.ELF | cat | wc", "user:/$ cat /boot/SHELL.ELF | cat | wc", "pipeline exit=0"),
        ("echo rv-seven | cat | cat | cat | cat | cat | cat",
         "user:/$ echo rv-seven | cat | cat | cat | cat | cat | cat", "pipeline exit=0"),
        ("run /boot/JITWX.ELF", "user:/$ run /boot/JITWX.ELF", "child exit=0"),
        ("uwasm /boot/QTESTWLP.BIN", "user:/$ uwasm /boot/QTESTWLP.BIN", "child exit=0"),
        ("uwasm /boot/QTESTWNM.BIN", "user:/$ uwasm /boot/QTESTWNM.BIN", "child exit=0"),
        ("uwasm /boot/QTESTWNF.BIN", "user:/$ uwasm /boot/QTESTWNF.BIN", "child exit=1"),
        ("uwasm --jit /boot/QTESTWOB.BIN", "user:/$ uwasm --jit /boot/QTESTWOB.BIN", "child exit=1"),
        ("uwasm --profile /boot/QTESTJOP.BIN", "user:/$ uwasm --profile /boot/QTESTJOP.BIN", "child exit=0"),
        ("uwasm --jit /boot/QTESTJOP.BIN", "user:/$ uwasm --jit /boot/QTESTJOP.BIN", "child exit=0"),
        ("uwasm --profile /boot/QTESTJIT.BIN", "user:/$ uwasm --profile /boot/QTESTJIT.BIN", "child exit=0"),
        ("uwasm --jit /boot/QTESTJIT.BIN", "user:/$ uwasm --jit /boot/QTESTJIT.BIN", "child exit=0"),
    ]
    wasm_exits = 7
    expected.add("PASS: RV64 PID namespace IDs, nested visibility and teardown.")
    jit_lines = []
    trap_count = 0
    if selftest:
        interaction += [
            ("run /boot/RVHV.ELF check", "user:/$ run /boot/RVHV.ELF check",
             "PASS: RV64 H multi-hart SMP, VU-mode EL0 isolation, timer/IPI, and stage-2 fault containment."),
            ("run /boot/RVHV.ELF boot /boot/RVGUEST.BIN",
             "user:/$ run /boot/RVHV.ELF boot /boot/RVGUEST.BIN",
             "OurOS RV64 H guest shell"),
            ("vu hello interactive", "", "VU ECHO: HELLO INTERACTIVE"),
            ("cpusmp", "", "PASS: RV64 guest true SMP ping-pong and IPI."),
            ("quit", "", "child exit=0"),
        ]
        expected.add("PASS: RV64 H multi-hart SMP, VU-mode EL0 isolation, timer/IPI, and stage-2 fault containment.")
    else:
        interaction += [
            ("run /boot/RVHV.ELF check", "user:/$ run /boot/RVHV.ELF check",
             "rvhv: RV64 H-extension device unavailable"),
        ]
        expected.add("rvhv: RV64 H-extension device unavailable")
    if storage != "readonly":
        expected.add("RV64 persistent /data: writable")
        if storage == "write":
            expected.add("PASS: RV64 socket readiness parked on interrupts and deadlines")
            expected.add("PASS: RV64 TCP readiness resumed a parked pipeline stage.")
            expected.update(("PASS: descriptor mixed-file-pipe-socket and duplicate rows.",
                             "PASS: descriptor timeout and TCP half-close.",
                             "PASS: descriptor close and clean slot reuse.",
                             "PASS: descriptor pipe EOF after writer teardown."))
            interaction += [
                ("uwasm /boot/QTESTWIO.BIN /boot/QTESTIN.BIN /data/wasm-copy",
                 "user:/$ uwasm /boot/QTESTWIO.BIN /boot/QTESTIN.BIN /data/wasm-copy", "child exit=0"),
                ("cat /data/wasm-copy", "user:/$ cat /data/wasm-copy", "wasmcopy"),
                ("run /boot/RVUDP.ELF", "user:/$ run /boot/RVUDP.ELF",
                 "PASS: RV64 EL0 UDP payload and checksum verified."),
                ("run /boot/RVTCP.ELF", "user:/$ run /boot/RVTCP.ELF",
                 "PASS: RV64 TCP loopback, numbered readiness, short read, half-close and cleanup."),
                ("/boot/RVTCP.ELF s | /boot/RVTCP.ELF c",
                 "user:/$ /boot/RVTCP.ELF s | /boot/RVTCP.ELF c", "pipeline exit=0"),
                ("echo p | /boot/MIXPOLL.ELF", "user:/$ echo p | /boot/MIXPOLL.ELF", "pipeline exit=0"),
                ("run /boot/POLICY.ELF", "user:/$ run /boot/POLICY.ELF",
                 "PASS: sandbox permissions, filters, handle revocation and inheritance."),
                ("mkdir /data/rv64", "user:/$ mkdir /data/rv64", ""),
                ("echo rv-redirection > /data/rv64/input", "user:/$ echo rv-redirection > /data/rv64/input", "child exit=0"),
                ("cat < /data/rv64/input | cat > /data/rv64/output",
                 "user:/$ cat < /data/rv64/input | cat > /data/rv64/output", "pipeline exit=0"),
                ("echo appended | cat >> /data/rv64/output",
                 "user:/$ echo appended | cat >> /data/rv64/output", "pipeline exit=0"),
                ("write /data/rv64/original persistent-rv64", "user:/$ write /data/rv64/original persistent-rv64", ""),
                ("mv /data/rv64/original /data/rv64/saved", "user:/$ mv /data/rv64/original /data/rv64/saved", ""),
                ("sync", "user:/$ sync", ""),
            ]
        interaction += [
            ("cd /data/rv64", "user:/$ cd /data/rv64", ""),
            ("cat saved", "user:/data/rv64$ cat saved", "persistent-rv64"),
            ("cat output", "user:/data/rv64$ cat output", "appended"),
        ]
        expected.add("rv-redirection")
    with socket.socket() as listener, socket.socket() as network, errors.open("wb") as stderr, capture.open("w", encoding="utf-8") as log:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]
        command = [qemu, "-machine", "virt", "-smp", harts, "-m", "128M", "-display", "none",
                   "-monitor", "none", "-serial", f"tcp:127.0.0.1:{port}", "-kernel", kernel,
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", f"if=none,id=boot,file={disk},format=raw" + (",readonly=on" if storage=="readonly" else ""),
                   "-device", "virtio-blk-device,drive=boot"]
        if storage == "write":
            network.bind(("127.0.0.1", 0))
            network.listen(1)
            network.settimeout(10)
            endpoint=network.getsockname()[1]
            command += ["-netdev",f"socket,id=lan,connect=127.0.0.1:{endpoint}",
                        "-device","virtio-net-device,netdev=lan,mac=52:54:00:12:34:56",
                        "-device","virtio-rng-device"]
            expected.add("PASS: RV64 VirtIO-net PLIC interrupt acknowledged")
            expected.add("PASS: RV64 EL0 UDP payload and checksum verified.")
        command += ["-cpu", "rv64,h=true" if selftest else "rv64,h=false"]
        if selftest:
            command += ["-append", "ouros.rv64.selftest=1"]
        with subprocess.Popen(command, stdout=stderr, stderr=stderr) as guest:
            deadline = time.monotonic() + 60
            sent = False
            writes = 0
            step = 0
            confirmed = False
            exits = 0
            streamed = False
            pie_bases = []
            try:
                conn, _ = listener.accept()
                with conn, conn.makefile("rb") as serial, ExitStack() as sockets:
                    peer = None
                    def enter(text):
                        for byte in (text + "\r").encode("ascii"):
                            conn.sendall(bytes([byte]))
                            time.sleep(0.004)
                        if text == "run /boot/RVUDP.ELF":
                            udp_echo(peer)

                    while True:
                        remaining = deadline-time.monotonic()
                        if remaining <= 0:
                            raise TimeoutError
                        conn.settimeout(remaining)
                        try:
                            raw = serial.readline()
                        except ConnectionResetError:
                            break  # QEMU on Windows may reset the socket when it exits.
                        if not raw:
                            break
                        line = raw.decode("ascii", errors="replace").rstrip()
                        print(line)
                        print(line, file=log, flush=True)
                        if line.startswith("FAIL:"):
                            raise RuntimeError(line)
                        if line == "RV64 UART ready" and not sent:
                            conn.sendall(b"rx64")
                            sent = True
                        if line == "RV64 user ecall write":
                            writes += 1
                        if line.startswith("OurOS EL0 shell."):
                            if storage == "write":
                                peer,_=network.accept()
                                sockets.enter_context(peer)
                                peer.settimeout(8)
                                net_check(peer)
                            enter(interaction[0][0])
                        if step < len(interaction):
                            _, echo, marker = interaction[step]
                            confirmed |= (not echo or line == echo)
                            if confirmed and (not marker or line == marker or (step == 1 and line.endswith(marker)) or
                                              (marker == "persistent-rv64" and line.startswith(marker))):
                                step += 1
                                confirmed = False
                                enter(interaction[step][0] if step < len(interaction) else "exit")
                        if line == "child exit=0":
                            exits += 1
                        if re.fullmatch(r"400[0-9a-f]{2}000", line):
                            pie_bases.append(int(line, 16))
                        if line.startswith("uwasm: elapsed_us="):
                            jit_lines.append(line)
                        if "uwasm: execution trap or resource limit" in line:
                            trap_count += 1
                        fields = line.split()
                        if len(fields) == 3 and all(field.isascii() and field.isdecimal() for field in fields):
                            streamed |= int(fields[2])>32768
                        expected = {marker for marker in expected if not line.startswith(marker)}
                if (guest.wait(timeout=2) or sent != selftest or expected or writes != 2*selftest
                        or step != len(interaction) or exits != 6+wasm_exits+2*selftest+5*(storage == "write")
                        or not streamed or trap_count < 2):
                    raise RuntimeError(f"Missing RV64 checks {sorted(expected)}; step={step}, child exits={exits}, traps={trap_count}")
                if len(pie_bases) != 3 or (storage == "write" and
                        (len(set(pie_bases)) < 2 or min(pie_bases) <= 0x40000000 or max(pie_bases) >= 0x400C0000)) or (
                        storage != "write" and set(pie_bases) != {0x40000000}):
                    raise RuntimeError(f"RV64 PIE placement policy failed: {pie_bases}")
                wasm_mod = runpy.run_path(str(Path(__file__).with_name("wasm_fixtures.py")))
                prof_us, jit_us = wasm_mod["verify_jit_profiles"](jit_lines)
                print(f"PASS: RV64 Wasm JIT ops and speedup verified ({prof_us} us interpreted, {jit_us} us JIT).")
            except TimeoutError as error:
                raise RuntimeError(f"RV64 guest did not shut down. See {capture} and {errors}.") from error
            finally:
                if guest.poll() is None:
                    guest.kill()
                guest.wait(timeout=5)


if __name__ == "__main__":
    main(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:4]), *sys.argv[4:])
