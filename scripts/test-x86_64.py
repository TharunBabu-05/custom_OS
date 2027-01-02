"""Verify the x86 kernel image and package the direct-boot artifacts."""
import argparse
from pathlib import Path
import runpy
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import json
import time

ROOT = Path(__file__).resolve().parents[1]
WASM = runpy.run_path(str(Path(__file__).with_name("wasm_fixtures.py")))
NETWORK = runpy.run_path(str(Path(__file__).with_name("riscv64_network_fixture.py")))


def verify_wasm(guest, writable):
    print(guest.check("run /boot/JITWX.ELF", "PASS: one-way JIT W^X", 45))
    guest.wait("child exit=0", 45)
    for mod in ("QTESTWLP.BIN", "QTESTWNM.BIN"):
        guest.check(f"uwasm /boot/{mod}", "child exit=0", 45)
    for trap_cmd in ("uwasm /boot/QTESTWNF.BIN", "uwasm --jit /boot/QTESTWOB.BIN"):
        guest.check(trap_cmd, "uwasm: execution trap or resource limit", 45)
        guest.wait("child exit=1", 45)
    lines = []
    for cmd in ("uwasm --profile /boot/QTESTJOP.BIN", "uwasm --jit /boot/QTESTJOP.BIN",
                "uwasm --profile /boot/QTESTJIT.BIN", "uwasm --jit /boot/QTESTJIT.BIN"):
        lines.append(guest.check(cmd, "uwasm: elapsed_us=", 45))
        guest.wait("child exit=0", 45)
    prof_us, jit_us = WASM["verify_jit_profiles"](lines)
    print(f"PASS: x86_64 Wasm JIT ops and speedup verified ({prof_us} us interpreted, {jit_us} us JIT).")
    if writable:
        guest.check("uwasm /boot/QTESTWIO.BIN /boot/QTESTIN.BIN /data/wasm-copy", "child exit=0", 45)
        guest.check("cat /data/wasm-copy", "cat /data/wasm-copy", 45)
        if guest.wait("wasmcopy", 45) != "wasmcopy":
            raise RuntimeError("Unexpected Wasm I/O output on /data")


def shell_command(guest, command, timeout=45):
    """Run a quiet shell builtin and wait until the next prompt reads from UART."""
    guest.check(command, command, timeout)
    guest.check("", "user:/$", timeout)
    if any("shell: " in line or "Invalid arguments:" in line for line in list(guest.recent)[-3:]):
        raise RuntimeError(f"Command {command!r} failed:\n" + "\n".join(guest.recent))


def verify_pipelines(guest, writable):
    for command, payload in (("pipe /boot/ECHO.ELF legacy-pipe -- /boot/CAT.ELF", "legacy-pipe"),
                             ("echo seven-stage | cat | cat | cat | cat | cat | cat", "seven-stage")):
        guest.check(command, command, 45)
        if guest.wait(payload, 45).strip() != payload:
            raise RuntimeError(f"Pipeline did not deliver {payload!r}")
        guest.wait("pipeline exit=0", 45)
    print(guest.check("run /boot/X86PIPE.ELF", "PASS: x86_64 pipeline streaming, EOF, status, and cleanup.", 45))
    guest.wait("child exit=0", 45)
    if writable:
        for operator in (">", ">>"):
            guest.check(f"cat < /boot/HELLO.ELF | cat {operator} /data/pipe-copy", "pipeline exit=0", 45)
        guest.check("run /boot/X86PIPE.ELF compare", "child exit=0", 45)
        guest.check("run /boot/X86PIPE.ELF conflict", "child exit=0", 45)
        print("PASS: x86_64 pipeline file redirection and append preserved binary bytes.")


def net_checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack(f">{len(data)//2}H", data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def net_socket_echo(connection):
    """Serve ARP, UDP echo (4040), and TCP active echo + half-close (4041) over QEMU socket."""
    host, guest = bytes.fromhex("525400334455"), bytes.fromhex("525400123456")
    src, dst = bytes((192, 0, 2, 1)), bytes((192, 0, 2, 2))

    def recv_exact(size):
        buf = bytearray()
        while len(buf) < size:
            part = connection.recv(size - len(buf))
            if not part:
                raise RuntimeError("short x86_64 Ethernet socket frame")
            buf += part
        return buf

    def recv_frame():
        size = struct.unpack(">I", recv_exact(4))[0]
        if not 60 <= size <= 1514:
            raise RuntimeError(f"invalid x86_64 Ethernet frame size {size}")
        return recv_exact(size)

    def send_frame(frame):
        padded = frame + bytes(max(0, 60 - len(frame)))
        connection.sendall(struct.pack(">I", len(padded)) + padded)

    def send_arp_reply():
        arp = bytes.fromhex("0001080006040002") + host + src + guest + dst
        send_frame(guest + host + b"\x08\x06" + arp)

    def send_tcp(sport, dport, seq, ack, flags, payload=b"", options=b""):
        hdr_len = 20 + len(options)
        seg = bytearray(struct.pack(">HHIIBBHHH", sport, dport, seq & 0xFFFFFFFF, ack & 0xFFFFFFFF,
                                    (hdr_len // 4) << 4, flags, 8192, 0, 0)) + options + payload
        pseudo = src + dst + struct.pack(">BBH", 0, 6, len(seg))
        struct.pack_into(">H", seg, 16, net_checksum(pseudo + seg))
        ip = bytearray.fromhex("450000000001400040060000") + src + dst
        struct.pack_into(">H", ip, 2, 20 + len(seg))
        struct.pack_into(">H", ip, 10, net_checksum(ip))
        send_frame(guest + host + b"\x08\x00" + ip + seg)

    udp_done = False
    tcp_done = False
    fin_sent = False
    peer_seq = 7000
    peer_ack = 0
    guest_port = 0

    while not (udp_done and tcp_done):
        pkt = recv_frame()
        if len(pkt) < 42:
            continue
        eth = pkt[12:14]
        if eth == b"\x08\x06":
            if pkt[6:42] == guest + b"\x08\x06" + bytes.fromhex("0001080006040001") + guest + dst + bytes(6) + src:
                send_arp_reply()
            continue
        if eth != b"\x08\x00" or pkt[:12] != host + guest or pkt[14] != 0x45 or net_checksum(pkt[14:34]):
            continue
        ip_total = struct.unpack_from(">H", pkt, 16)[0]
        if ip_total < 20 or 14 + ip_total > len(pkt) or pkt[26:34] != dst + src:
            continue
        proto = pkt[23]
        if proto == 17 and not udp_done:
            udp_len = struct.unpack_from(">H", pkt, 38)[0]
            udp = pkt[34:34 + udp_len]
            if len(udp) < 8 or udp[2:4] != struct.pack(">H", 4040):
                continue
            payload = bytes(udp[8:])
            if payload != b"x86_64-udp-datagram\0":
                raise RuntimeError(f"unexpected x86_64 UDP payload {payload!r}")
            reply = bytearray(udp[2:4] + udp[:2] + udp[4:6] + bytes(2) + payload)
            csum = net_checksum(src + dst + struct.pack(">BBH", 0, 17, len(reply)) + reply) or 65535
            struct.pack_into(">H", reply, 6, csum)
            ip = bytearray.fromhex("450000000001400040110000") + src + dst
            struct.pack_into(">H", ip, 2, 20 + len(reply))
            struct.pack_into(">H", ip, 10, net_checksum(ip))
            send_frame(guest + host + b"\x08\x00" + ip + reply)
            udp_done = True
            continue
        if proto == 6:
            seg = pkt[34:14 + ip_total]
            if len(seg) < 20 or net_checksum(dst + src + struct.pack(">BBH", 0, 6, len(seg)) + seg):
                continue
            sp, dp, seq, ack, doff_byte, flags = struct.unpack_from(">HHIIBB", seg, 0)
            hdr = (doff_byte >> 4) * 4
            if dp != 4041 or hdr < 20 or hdr > len(seg):
                continue
            payload = bytes(seg[hdr:])
            if (flags & 0x02) and not (flags & 0x10):  # SYN
                guest_port = sp
                peer_seq = 7000
                peer_ack = (seq + 1) & 0xFFFFFFFF
                send_tcp(4041, guest_port, peer_seq, peer_ack, 0x12, options=b"\x02\x04\x02\x00")
                peer_seq = (peer_seq + 1) & 0xFFFFFFFF
            elif guest_port == sp:
                if payload and seq == peer_ack:
                    peer_ack = (peer_ack + len(payload)) & 0xFFFFFFFF
                    for off in range(0, len(payload), 512):
                        chunk = payload[off:off + 512]
                        send_tcp(4041, guest_port, peer_seq, peer_ack, 0x18, payload=chunk)
                        peer_seq = (peer_seq + len(chunk)) & 0xFFFFFFFF
                elif payload:
                    send_tcp(4041, guest_port, peer_seq, peer_ack, 0x10)
                if (flags & 0x01) and not fin_sent and seq == peer_ack:  # FIN
                    peer_ack = (peer_ack + 1) & 0xFFFFFFFF
                    send_tcp(4041, guest_port, peer_seq, peer_ack, 0x10)
                    trailer = b"x86-fin-ok"
                    send_tcp(4041, guest_port, peer_seq, peer_ack, 0x18, payload=trailer)
                    peer_seq = (peer_seq + len(trailer)) & 0xFFFFFFFF
                    send_tcp(4041, guest_port, peer_seq, peer_ack, 0x11)
                    peer_seq = (peer_seq + 1) & 0xFFFFFFFF
                    fin_sent = True
                elif fin_sent and (flags & 0x10) and ack == peer_seq:
                    tcp_done = True


def boot(image, disk, check="readonly", firmware=(), *, intel=False, usb_keyboard=False):
    with socket.socket() as network:
        network.bind(("127.0.0.1", 0))
        network.listen(1)
        network.settimeout(30)
        boot_with_network(image, disk, network, check, firmware, intel, usb_keyboard)


def qmp_request(channel, command, arguments=None):
    channel.write(json.dumps({"execute": command, "arguments": arguments or {}}).encode()+b"\n")
    channel.flush()
    while True:
        response = json.loads(channel.readline())
        if "error" in response:
            raise RuntimeError(response)
        if "return" in response:
            return response["return"]


def boot_with_network(image, disk, network, check, firmware, intel=False, usb_keyboard=False):
    qemu = ROOT / ".dist/qemu/qemu-system-x86_64.exe"
    console = runpy.run_path(str(Path(__file__).with_name("test-qemu-diagnostics.py")))["Console"]
    entropy_test = check == "readonly" and not intel
    command = [
        qemu, "-machine", "pc,accel=tcg,i8042=off" if usb_keyboard else "pc,accel=tcg", "-cpu", "qemu64,+rdrand" if entropy_test else "qemu64", "-smp", "4", "-m", "256" if firmware else "128",
        "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-drive", f"file={disk},if=none,format=raw,id=boot,readonly={'on' if check in ('readonly', 'v7-readonly') else 'off'}",
        "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
        "-netdev", f"socket,id=lan,connect=127.0.0.1:{network.getsockname()[1]}",
        "-device", ("e1000" if intel else "virtio-net-pci,disable-modern=on,vectors=0") +
        ",id=eth0,netdev=lan,mac=52:54:00:12:34:56",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
    ]
    command += list(firmware) if firmware else ["-kernel", image]
    if usb_keyboard:
        command += ["-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-kbd,bus=xhci.0,port=1"]
    monitor_port = None
    if firmware or intel:
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            monitor_port = reservation.getsockname()[1]
        command += ["-qmp", f"tcp:127.0.0.1:{monitor_port},server=on,wait=off"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        guest = None
        try:
            guest = console(process)
            mode = {"readonly": "unavailable", "v7-readonly": "OurFS v7 read-only",
                    "v7-write": "OurFS v7 writable", "v7-reopen": "OurFS v7 writable"}.get(check, "writable")
            handoff = ("UEFI handoff: ExitBootServices and memory map verified", "UEFI GOP framebuffer handed off") \
                if firmware else ("Multiboot1 handoff",)
            for marker in (*handoff, "four-level paging", "IOAPIC UART IRQ and local APIC timer",
                           "INIT-SIPI-SIPI secondary CPUs",
                           "AP workers handled IPI-dispatched jobs",
                           "shared buddy PMM, slab heap, and RAMFS",
                           "private four-level user tables preserve kernel mappings and release all pages",
                           "shared user entry preserved RSP and FS base and returned to the kernel caller",
                           "shared architecture context switched 1000 times",
                           "cross-CPU LAPIC IPI TLB shootdown updated AP translations",
                           *(("xHCI keyboard controller initialized",) if usb_keyboard else ()),
                           "VirtIO block and shared FAT32 mounted",
                           "persistent /data: " + mode,
                           ("e1000" if intel else "VirtIO-net") + " ready at 192.0.2.2/24",
                           "Hello from an OurOS EL0 application.", "Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection",
                           "OurOS EL0 shell."):
                print(guest.wait(marker, 45))
            replay = "PASS: x86_64 replayed the OurFS v7 redo journal."
            if (replay in guest.recent) != (check == "v7-write"):
                raise RuntimeError("Unexpected v7 journal replay state")
            with network.accept()[0] as peer:
                peer.settimeout(20)
                NETWORK["net_check"](peer, "x86_64", model="e1000" if intel else "VirtIO-net")
                guest.send("run /boot/X86NET.ELF")
                net_socket_echo(peer)
                print(guest.wait("PASS: x86_64 EL0 UDP and TCP sockets verified.", 45))
                guest.wait("child exit=0", 45)
                if intel:
                    with socket.create_connection(("127.0.0.1", monitor_port), timeout=10) as monitor:
                        with monitor.makefile("rwb") as channel:
                            json.loads(channel.readline())
                            qmp_request(channel, "qmp_capabilities")
                            qmp_request(channel, "set_link", {"name": "eth0", "up": False})
                            guest.wait("e1000 link down", 10)
                            qmp_request(channel, "set_link", {"name": "eth0", "up": True})
                            guest.wait("e1000 link up", 10)
                    NETWORK["net_check"](peer, "x86_64", model="e1000 after link recovery")
            if monitor_port and check == "uefi":
                with socket.create_connection(("127.0.0.1", monitor_port), timeout=10) as monitor:
                    with monitor.makefile("rwb") as channel:
                        json.loads(channel.readline())
                        qmp_request(channel, "qmp_capabilities")
                        for key in ("e", "c", "h", "o", "spc", "k", "b", "d", "ret"):
                            qmp_request(channel, "human-monitor-command", {"command-line": f"sendkey {key}"})
                            time.sleep(0.16)
                if usb_keyboard:
                    guest.wait("PASS: x86_64 USB HID keyboard report reached the console.", 15)
                guest.wait("echo kbd", 15)
                if guest.wait("kbd", 15) != "kbd":
                    raise RuntimeError("Unexpected keyboard input")
                print("PASS: UEFI USB keyboard input reached the shell." if usb_keyboard else "PASS: UEFI PS/2 keyboard input reached the shell.")
            guest.check("echo x86-shell-ok", "echo x86-shell-ok", 45)
            if guest.wait("x86-shell-ok", 45) != "x86-shell-ok":
                raise RuntimeError("Unexpected shell echo output")
            if check == "readonly":
                for invalid in ("XMISS.ELF", "XREL.ELF"):
                    guest.check(f"run /boot/{invalid}", "shell: launch/wait failed", 45)
                print("PASS: x86_64 refused missing dependency and unsupported relocation.")
            layouts = set()
            for _ in range(4 if entropy_test else 2):
                print(guest.check("run /boot/XLIB.ELF", "PASS: x86_64 dependent PIE libraries and private relocation state.", 45))
                layout = guest.wait("X86_LIBRARY_LAYOUT_V1", 45)
                if "entropy=rdrand" in layout:
                    layouts.add(layout)
                guest.wait("child exit=0", 45)
            if entropy_test:
                if layouts and len(layouts) < 2:
                    raise RuntimeError("Hardware entropy was advertised but independent PIE layouts did not vary")
                if layouts:
                    print("PASS: x86_64 hardware-entropy PIE and library placement varied across launches.")
                else:
                    print("x86_64 RDRAND unavailable in this QEMU CPU profile; fixed layout exercised.")
            print(guest.check("run /boot/FORKCHK.ELF", "PASS: x86_64 waitpid reports child status", 45))
            print(guest.wait("PASS: x86_64 PID namespace IDs, nested visibility and teardown.", 45))
            print(guest.wait("PASS: x86_64 fork resumed a child", 45))
            print(guest.wait("PASS: x86_64 exec replaced a child image", 45))
            guest.wait("child exit=0", 45)
            print(guest.check("run /boot/X86SMP.ELF", "PASS: x86_64 weighted scheduling quantum and validation.", 45))
            print(guest.wait("PASS: x86_64 EDF admission, CPU pinning, budget throttle and release.", 45))
            print(guest.wait("PASS: x86_64 cpuset restriction and descendant inheritance.", 45))
            print(guest.wait("PASS: x86_64 AP preemptive Ring 3 scheduling and cross-CPU TLB shootdown verified.", 45))
            guest.wait("child exit=0", 45)
            if check in ("readonly", "write", "v7-write", "uefi"):
                verify_pipelines(guest, check in ("write", "v7-write"))
                print(guest.check("echo p | /boot/MIXPOLL.ELF",
                                  "PASS: descriptor mixed-file-pipe-socket and duplicate rows.", 45))
                for marker in ("PASS: descriptor timeout and TCP half-close.",
                               "PASS: descriptor close and clean slot reuse.",
                               "PASS: descriptor pipe EOF after writer teardown."):
                    print(guest.wait(marker, 45))
                guest.wait("pipeline exit=0", 45)
            if check in ("write", "v7-write"):
                # Needs a writable /data for the files it opens before restricting itself.
                print(guest.check("run /boot/POLICY.ELF",
                                  "PASS: sandbox permissions, filters, handle revocation and inheritance.", 45))
                guest.wait("child exit=0", 45)
            if check in ("readonly", "uefi"):
                guest.check("run -t 1 /boot/SPIN.ELF", "EL0 timeout test: infinite user loop.", 45)
                guest.wait("child exit=124", 45)
            if check in ("readonly", "write", "uefi"):
                verify_wasm(guest, check == "write")
            if check in ("write", "uefi"):
                shell_command(guest, "mkdir /data/x64")
                shell_command(guest, "write /data/x64/source persisted-x86")
                shell_command(guest, "mv /data/x64/source /data/x64/saved")
                shell_command(guest, "sync")
            if check in ("write", "reopen", "uefi", "uefi-reopen"):
                guest.check("cat /data/x64/saved", "cat /data/x64/saved", 45)
                if guest.wait("persisted-x86", 45) != "persisted-x86":
                    raise RuntimeError("Unexpected persistent file contents")
                print("PASS: x86_64 VirtIO writes and flush preserved /data contents.")
            if check.startswith("v7-"):
                if check != "v7-reopen":
                    guest.check("cat /data/docs/replay.txt", "v7-replayed-payload")
                if check == "v7-write":
                    for command in ("reflink /data/docs/replay.txt /data/clone",
                                    "snapshot /data/docs /data/checkpoint",
                                    "write /data/docs/replay.txt edited",
                                    "mv /data/docs/replay.txt /data/updated", "rmdir /data/docs", "sync"):
                        shell_command(guest, command)
                if check in ("v7-write", "v7-reopen"):
                    for path, payload in (("clone", "v7-replayed-payload"),
                                          ("checkpoint/replay.txt", "v7-replayed-payload"), ("updated", "edited")):
                        guest.check(f"cat /data/{path}", f"cat /data/{path}")
                        if guest.wait(payload) != payload:
                            raise RuntimeError(f"Unexpected OurFS v7 file contents for {path}")
                    print("PASS: x86_64 OurFS v7 clone and snapshot retained the original data.")
            print(guest.check("exit", "interactive shell exited cleanly", 45))
            if process.wait(timeout=30) != 33:
                raise RuntimeError(f"x86_64 boot failed with status {process.returncode}")
        except Exception:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)
            err = process.stderr.read() if process.stderr else b""
            lines = "\n".join(guest.recent) if guest else ""
            if lines:
                print(f"Recent x86_64 console output ({check}):\n{lines}", file=sys.stderr)
            if err:
                print(f"QEMU stderr ({check}):\n{err.decode(errors='replace')}", file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=30)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("data", type=Path)
    parser.add_argument("apps", nargs="+", type=Path)
    parser.add_argument("--test", action="store_true")
    parser.add_argument("--test-intel", action="store_true")
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--efi", type=Path, required=True)
    parser.add_argument("--library", action="append", type=Path, default=[])
    args = parser.parse_args()
    tools = runpy.run_path(str(Path(__file__).with_name("image-riscv64.py")))
    library_app = next(path for path in args.apps if path.name == "XLIB.ELF")
    original = library_app.read_bytes()
    missing = library_app.with_name("XMISS.ELF")
    if original.count(b"xwrap1.so\x00") != 1:
        raise ValueError("Expected one dynamic dependency")
    missing.write_bytes(original.replace(b"xwrap1.so\x00", b"xnone1.so\x00"))
    malformed = library_app.with_name("XREL.ELF")
    invalid = bytearray(original)
    sections, = struct.unpack_from("<Q", invalid, 40)
    stride, count = struct.unpack_from("<HH", invalid, 58)
    for index in range(count):
        offset = sections + index * stride
        if struct.unpack_from("<I", invalid, offset+4)[0] == 4:
            reloc, = struct.unpack_from("<Q", invalid, offset+24)
            struct.pack_into("<I", invalid, reloc+8, 0xffffffff)
            break
    else:
        raise ValueError("Missing RELA fixture")
    malformed.write_bytes(invalid)
    args.apps.extend((missing, malformed))
    disk = args.image.with_name("OurOS-QEMU-x86_64-root.img")
    tools["write_disk"](disk, args.data, args.apps, b"OUROSX64   ", args.efi, libraries=args.library)
    v7_disk = args.image.with_name("OurOS-QEMU-x86_64-v7.img")
    fixture = runpy.run_path(str(Path(__file__).with_name("test-ourfs-v7-qemu.py")))["fixture"]
    fixture(disk, v7_disk, checked=True, pending=False)
    if args.test or args.test_intel:
        boot(args.image, disk, intel=True)
    if args.test:
        boot(args.image, disk)
        with tempfile.TemporaryDirectory(dir=disk.parent, prefix="x86-storage-") as temp:
            scratch = Path(temp) / "persistence.img"
            shutil.copyfile(disk, scratch)
            boot(args.image, scratch, "write")
            boot(args.image, scratch, "reopen")
            boot(args.image, v7_disk, "v7-readonly")
            fixture(disk, scratch, checked=True)
            boot(args.image, scratch, "v7-write")
            boot(args.image, scratch, "v7-reopen")
            code = ROOT / ".dist/qemu/share/edk2-x86_64-code.fd"
            variables = Path(temp) / "vars.fd"
            shutil.copyfile(code.with_name("edk2-i386-vars.fd"), variables)
            firmware = ("-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={code}",
                        "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
                        "-boot", "order=c")
            shutil.copyfile(disk, scratch)
            boot(args.image, scratch, "uefi", firmware)
            boot(args.image, scratch, "uefi-reopen", firmware)
            shutil.copyfile(disk, scratch)
            boot(args.image, scratch, "uefi", firmware, usb_keyboard=True)
    if args.archive:
        tools["archive_image"](args.archive, [args.image, disk, v7_disk, args.efi, args.image.with_name("kernel.elf"),
                                             args.image.with_name("libuos.a"), *args.apps, *args.library])
        args.image.unlink()
        disk.unlink()
        v7_disk.unlink()
