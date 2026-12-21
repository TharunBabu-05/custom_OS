"""Verify IPv4 route failover with two VirtIO NICs and a local TCP peer."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import runpy
import socket
import struct
import subprocess
from tempfile import TemporaryDirectory
import time
from threading import Thread

ROOT = Path(__file__).resolve().parents[1]
PACKET = runpy.run_path(str(ROOT / "scripts/network-regression-report.py"))
PLATFORM = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))


def run(source, kernel, work, output):
    gcc = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"))
    app = work / "UPLINK.ELF"
    subprocess.run([gcc, "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
                    "-fno-stack-protector", "-fno-pie", "-fno-pic", "-mgeneral-regs-only", "-nostdlib",
                    "-Iinclude", "-Iuser/runtime", "-Wl,--build-id=none,-z,max-page-size=4096,-T,user/runtime/user.ld",
                    "user/runtime/start.S", "tests/qemu_uplink.c", "user/runtime/tcp_io.c",
                    "kernel/process/app_args.c", "lib/memory.c", "-o", app], cwd=ROOT, check=True)
    seed = work / "data.bin"
    with source.open("rb") as image:
        image.seek(470)
        start, sectors = struct.unpack("<II", image.read(8))
        image.seek(start*512)
        seed.write_bytes(image.read(sectors*512))
    disk = work / "uplinks.img"
    runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"](disk, seed, [app, *(ROOT / "build/apps" / app for app in ("TCPSRV.ELF", "FW.ELF"))])
    front, back = free_port(), free_port()
    capture = output / "primary.pcap"
    devices = ["-device", "qemu-xhci,id=xhci,p3=0", "-drive", f"file={disk},if=none,format=raw,id=disk",
               "-device", "usb-storage,bus=xhci.0,drive=disk", "-global", "virtio-mmio.force-legacy=false",
               "-device", "virtio-rng-device",
               "-netdev", f"user,id=back,hostfwd=tcp:127.0.0.1:{back}-10.0.2.16:7018",
               "-device", "virtio-net-device,netdev=back,mac=52:54:00:11:00:02",
               "-netdev", f"user,id=front,hostfwd=tcp:127.0.0.1:{front}-10.0.2.15:7018",
               "-device", "virtio-net-device,netdev=front,mac=52:54:00:11:00:01",
               "-object", f"filter-dump,id=trace,netdev=front,file={capture.as_posix()}"]
    with (socket.create_server(("127.0.0.1", 0)) as listener,
          resolver(11) as first, resolver(22) as second, PLATFORM["session"](kernel, devices) as guest):
        port = listener.getsockname()[1]
        listener.settimeout(12)
        PLATFORM["timer"](guest)
        guest.check("storageinit", "/boot: FAT32")
        guest.check("qnet static 10.0.2.15", "static /24 started")
        for _ in range(70):
            if "ready address=10.0.2.15" in guest.check("qnet", "virtio-net "):
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Primary VirtIO interface never became ready:\n" + "\n".join(guest.recent))
        guest.check("qnet backup 10.0.2.16 10.0.2.2", "virtio-net backup ready")
        baseline = guest.check("qnet", "tcp_handles=0 udp_handles=0")
        assert "ready address=" in baseline
        check_binding(guest, front, back)
        check_firewall(guest, front, back)
        check_dns(guest, first, second)
        primary = route_generation(guest, "primary", "10.0.2.15")
        guest.check(f"svc start -n lost /boot/UPLINK.ELF {port} d", "Service started")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            assert peer.recv(1)==b"d"
            start = time.monotonic()
            guest.check("qnet primary off", "primary paused")
            check_exited(guest, "lost")
            assert time.monotonic()-start<4
            route_generation(guest, "backup", "10.0.2.16")
        guest.check(f"svc start -n kept /boot/UPLINK.ELF {port} k", "Service started")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            assert peer.recv(1)==b"k"
            guest.check("qnet primary on", "primary restored")
            assert route_generation(guest, "primary", "10.0.2.15") > primary
            peer.sendall(b"k")
            check_exited(guest, "kept")
        check_exited(guest, "lost")
        guest.check(f"svc start -n silent /boot/UPLINK.ELF {port} s", "Service started")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            if peer.recv(1) != b"s":
                raise RuntimeError("silent-peer test did not start")
            check_exited(guest, "silent", timeout=5)
        guest.send(f"appterm 8 /boot/UPLINK.ELF {port} r")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            assert peer.recv(1)==b"r"
            peer.sendall(b"r")
            guest.wait("state=exited code=0")
        trace = trace_policy(guest, listener, port)
        guest.check("qnet", "tcp_handles=0 udp_handles=0")
        guest.check("qnet down", "virtio-net stopped")
        guest.check("fileinfo", "Open files: 0/16")
    correlate_trace(capture, trace, port, output)
    print("PASS: QEMU preferred route, backup during loss, retained backup socket and primary recovery.")
    check_mtu(kernel, devices[:8])


def free_port():
    with socket.create_server(("127.0.0.1", 0)) as listener:
        return listener.getsockname()[1]


def check_binding(guest, front, back):
    guest.check("svc start -n bound -b secondary 10.0.2.16 /boot/TCPSRV.ELF 7018 20", "Service started")
    deadline=time.monotonic()+5
    while time.monotonic()<deadline:
        if "tcp_handles=1 " in guest.check("qnet","tcp_handles="):
            break
        time.sleep(0.05)
    else:
        raise AssertionError("Bound listener did not start")
    with socket.create_connection(("127.0.0.1", front), 3) as rejected:
        rejected.sendall(b"wrong-link")
        try:
            assert rejected.recv(32)==b"", "Primary received a secondary-only service"
        except (ConnectionResetError, ConnectionAbortedError):
            pass
    with socket.create_connection(("127.0.0.1", back), 3) as allowed:
        allowed.sendall(b"bound")
        allowed.shutdown(socket.SHUT_WR)
        assert allowed.recv(32)==b"bound"
    check_exited(guest, "bound")
    guest.check("svc forget bound", "Service forgotten")


def check_firewall(guest, front, back):
    def fw(command):
        guest.send(f"appexec /boot/FW.ELF {command}")
        guest.wait("state=exited code=0")
        guest.wait("App resources restored")

    fw("profile deny")
    fw("service secondary in 4 http 7018")
    guest.check("svc start -n guarded /boot/TCPSRV.ELF 7018 20", "Service started")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if "tcp_handles=1 " in guest.check("qnet", "tcp_handles="):
            break
        time.sleep(0.05)
    else:
        raise AssertionError("Firewall fixture listener did not start")
    try:
        with socket.create_connection(("127.0.0.1", front), 1.5) as blocked:
            blocked.sendall(b"blocked")
            assert blocked.recv(32) == b"", "Primary ingress reached the protected listener"
    except (TimeoutError, ConnectionResetError, ConnectionAbortedError):
        pass
    with socket.create_connection(("127.0.0.1", back), 3) as allowed:
        allowed.sendall(b"guarded")
        allowed.shutdown(socket.SHUT_WR)
        assert allowed.recv(32) == b"guarded", "Secondary ingress was dropped"
    check_exited(guest, "guarded")
    guest.check("svc forget guarded", "Service forgotten")
    fw("clear")
    print("PASS: default-deny ingress permits the service only on the configured secondary NIC.")


@contextmanager
def resolver(address):
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as server:
        server.bind(("127.0.0.1",0))
        server.settimeout(0.2)
        requests = {}
        running = True

        def serve():
            while running:
                try:
                    packet, sender = server.recvfrom(1024)
                except TimeoutError:
                    continue
                name = packet[12:].split(b"\0",1)[0]
                requests[name] = requests.get(name,0)+1
                kind = struct.unpack("!H",packet[-4:-2])[0]
                missing = b"missing" in name
                negative = missing or (b"v4only" in name and kind==28)
                header = struct.pack("!HHHHH",0x8183 if missing else 0x8180,1,
                                     int(not negative),int(negative),0)
                if negative:
                    soa = b"\xc0\x0c\xc0\x0c"+struct.pack("!IIIII",1,60,60,60,2)
                    answer = b"\x04test\x00"+struct.pack("!HHIH",6,1,10,len(soa))+soa
                elif kind==28:
                    answer = b"\xc0\x0c"+struct.pack("!HHIH",28,1,8,16)+socket.inet_pton(socket.AF_INET6,f"2001:db8::{address:x}")
                else:
                    answer = b"\xc0\x0c"+struct.pack("!HHIHBBBB",1,1,8,4,192,0,2,address)
                server.sendto(packet[:2]+header+packet[12:]+answer,sender)

        worker = Thread(target=serve,daemon=True)
        worker.start()
        try:
            yield server.getsockname()[1],requests
        finally:
            running = False
            worker.join(1)


def check_dns(guest, first, second):
    def query(name, interface, outcome, sent, kind=4):
        guest.check(f"qnet {'dns6' if kind==6 else 'dns'} {name}", "DNS queued")
        deadline=time.monotonic()+10
        while time.monotonic()<deadline:
            row=guest.check("qnet dnsinfo", "DNS interface=")
            if outcome in row:
                assert f"interface={interface}" in row and f" sent={sent} " in row, row
                return
            time.sleep(0.05)
        raise AssertionError(row)

    guest.check(f"qnet resolver primary 10.0.2.2 {first[0]}", "Interface resolver configured")
    guest.check(f"qnet resolver secondary 10.0.2.2 {second[0]}", "Interface resolver configured")
    query("live.test","primary","address=192.0.2.11",1)
    query("live.test","primary","address=192.0.2.11",0)
    guest.check("qnet primary off","primary paused")
    query("live.test","secondary","address=192.0.2.22",1)
    query("live.test","secondary","address=192.0.2.22",0)
    query("missing.test","secondary","NXDOMAIN",1)
    query("missing.test","secondary","NXDOMAIN",0)
    time.sleep(2.1)
    query("missing.test","secondary","NXDOMAIN",1)
    query("live.test","secondary","address=192.0.2.22",0)
    time.sleep(6.1)
    query("live.test","secondary","address=192.0.2.22",1)
    guest.check("qnet primary on","primary restored")
    query("live.test","primary","address=192.0.2.11",1)
    assert sum(first[1].values())==2 and sum(second[1].values())==4, (first,second)
    query("live.test","primary","address=2001:0db8:0000:0000:0000:0000:0000:000b",1,6)
    query("live.test","primary","address=2001:0db8:0000:0000:0000:0000:0000:000b",0,6)
    query("live.test","primary","address=192.0.2.11",0)
    query("v4only.test","primary","no usable address",1,6)
    query("v4only.test","primary","no usable address",0,6)
    query("v4only.test","primary","address=192.0.2.11",1)
    query("missing.test","primary","NXDOMAIN",1,6)
    query("missing.test","primary","NXDOMAIN",0)
    assert sum(first[1].values())==6, first
    print("PASS: independent A and AAAA cache hits, type-specific NODATA and shared NXDOMAIN across query types.")


def trace_policy(guest, listener, port):
    def fw(command):
        guest.send(f"appexec /boot/FW.ELF {command}")
        guest.wait("state=exited code=0")
        guest.wait("App resources restored")

    guest.check(f"qnet trace on {port}","TCP trace enabled")
    fw(f"add out drop tcp4 any any 0,{port},new")
    guest.check(f"svc start -n retry /boot/UPLINK.ELF {port} t","Service started")
    guest.send("qnet trace show")
    guest.wait("TCP trace drop")
    guest.wait("TCP trace rows=")
    fw("clear")
    with listener.accept()[0] as peer:
        peer.settimeout(4)
        assert peer.recv(1)==b"t"
        peer.sendall(b"t")
    check_exited(guest,"retry")
    guest.check("qnet trace off", "TCP trace stopped")
    guest.send("qnet trace show")
    rows=[]
    while True:
        line=guest.wait("TCP trace")
        if "TCP trace rows=" in line:
            assert "overwritten=0" in line
            return rows
        label, fields=line.strip().split(" ",3)[2:]
        rows.append({"event":label, **dict(field.split("=",1) for field in fields.split())})


def correlate_trace(capture, trace, port, output):
    drop=next(row for row in trace if row["event"]=="drop" and row["flags"]=="2")
    retry=next(row for row in trace if row["event"]=="retry" and row["seq"]==drop["seq"])
    opened=next(row for row in trace if row["event"]=="open" and row["ports"]==retry["ports"])
    allowed=next(row for row in trace if row["event"]=="allow" and row["direction"]=="2"
                 and row["seq"]==retry["seq"] and row["ports"]==retry["ports"])
    for row in (retry,opened,allowed):
        assert row["generation"]==drop["generation"] and row["interface"]==drop["interface"]=="primary"
    for row, direction in ((retry,"tx"),(opened,"rx")):
        matches=[]
        for when, frame in PACKET["pcap"](capture):
            packet=PACKET["flow"](frame,socket.inet_aton(row["local"]))
            if not packet or packet[:3]!=(direction,row["peer"],6):
                continue
            segment=packet[3]
            source,target,seq,ack=struct.unpack_from("!HHII",segment)
            local,remote=(source,target) if direction=="tx" else (target,source)
            if (f"{local}/{remote}",str(seq),str(ack))==(row["ports"],row["seq"],row["ack"]):
                matches.append(when)
        assert matches,row
        row["capture_us"]=matches[0]
    assert int(retry["capture_us"])<=int(opened["capture_us"])
    refusals={}
    for when, frame in PACKET["pcap"](capture):
        packet=PACKET["flow"](frame,socket.inet_aton("10.0.2.15"))
        if not packet or packet[2]!=6:
            continue
        direction,remote,_,segment=packet
        sport,dport,seq,ack=struct.unpack_from("!HHII",segment)
        if direction=="rx" and dport==7018 and segment[13]==2:
            refusals[(remote,sport,(seq+1)&0xffffffff)]={"syn_sequence":seq,"syn_us":when}
        if direction=="tx" and sport==7018 and segment[13]==20:
            bound=refusals.get((remote,dport,ack))
            if bound is not None:
                bound.update({"interface":"primary","peer":remote,"peer_port":dport,
                              "reset_ack":ack,"reset_us":when,"application":"wrong-interface connection refused"})
                break
    else:
        raise AssertionError("Primary capture has no reset acknowledging the wrong-interface SYN")
    report={"port":port,"application":"echo returned and exited 0","bound_refusal":bound,
            "policy_refusal":drop,"policy_allow":allowed,"retransmission":retry,"connection":opened}
    (output/"route-correlation.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")


def route_generation(guest, interface, source):
    route = guest.check("qnet route 10.0.2.2", f"interface={interface} source={source}")
    return int(route.rsplit(" generation=", 1)[1].split()[0])


def check_exited(guest, service, timeout=1):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status = guest.check(f"svc status {service}", "Service name=")
        if "active=no" in status:
            assert "last_code=0 cleanup=ok" in status, status
            return
        time.sleep(0.1)
    raise RuntimeError(f"{service} did not exit")


def checksum(data):
    data+=b"\0"*(len(data)%2)
    count=sum(struct.unpack(f"!{len(data)//2}H",data))
    while count>>16:
        count=(count&0xffff)+(count>>16)
    return count^0xffff


def check_mtu(kernel, device_options):
    host_mac=bytes.fromhex("525400110099")
    guest_mac=bytes.fromhex("525400110001")
    host_ip=socket.inet_pton(socket.AF_INET6,"fe80::1")
    with socket.create_server(("127.0.0.1",0)) as listener:
        listener.settimeout(10)
        devices=[*device_options,"-device","virtio-rng-device","-netdev",
                 f"socket,id=raw,connect=127.0.0.1:{listener.getsockname()[1]}",
                 "-device","virtio-net-device,netdev=raw,mac=52:54:00:11:00:01"]
        with PLATFORM["session"](kernel,devices) as guest, listener.accept()[0] as stream:
            stream.settimeout(10)
            reader=stream.makefile("rb")

            def outgoing(protocol, select):
                while True:
                    length=reader.read(4)
                    if len(length)!=4:
                        raise RuntimeError("QEMU link closed before IPv6 test traffic")
                    wire=reader.read(struct.unpack("!I",length)[0])
                    if wire[12:14]==b"\x86\xdd" and wire[20]==protocol and select(wire):
                        return wire

            def incoming(protocol, to, message, hops=64):
                pseudo=host_ip+to+struct.pack("!I3xB",len(message),protocol)
                offset={6:16,17:6,58:2}[protocol]
                value=checksum(pseudo+message) or (0xffff if protocol==17 else 0)
                message=message[:offset]+struct.pack("!H",value)+message[offset+2:]
                header=struct.pack("!IHBB16s16s",0x60000000,len(message),protocol,hops,host_ip,to)
                frame=guest_mac+host_mac+b"\x86\xdd"+header+message
                stream.sendall(struct.pack("!I",len(frame))+frame)

            PLATFORM["timer"](guest)
            guest.check("storageinit", "/boot: FAT32")
            guest.check("qnet static 192.0.2.15", "static /24 started")
            for _ in range(70):
                if "ready address=192.0.2.15" in guest.check("qnet","virtio-net "):
                    break
                time.sleep(0.2)
            else:
                raise RuntimeError("IPv6 test interface never became ready")
            time.sleep(1.2)
            guest.send("appterm 12 /boot/UPLINK.ELF pmtu")
            ns=outgoing(58,lambda p:p[54]==135 and p[62:78]==host_ip)
            guest_ip=ns[22:38]
            incoming(58,guest_ip,b"\x88\0\0\0\x60\0\0\0"+host_ip+b"\x02\x01"+host_mac,255)
            large=outgoing(17,lambda p:p[40:54]==host_ip[2:])
            assert struct.unpack_from("!H",large,58)[0]==1408
            incoming(58,guest_ip,struct.pack("!BBHI",2,0,0,1280)+large[14:62])
            small=outgoing(17,lambda p:p[54:58]==large[54:58])
            assert struct.unpack_from("!H",small,58)[0]==1240
            incoming(17,guest_ip,struct.pack("!HHHH",7042,7043,9,0)+b"y")
            guest.wait("PASS: IPv6 UDP path MTU error and bounded retry.")
            syn=outgoing(6,lambda p:p[67]&0x12==2)
            port, _, seq=struct.unpack_from("!HHI",syn,54)
            def tcp(seq, ack, flags, payload=b""):
                incoming(6,guest_ip,struct.pack("!HHIIBBHHH",7042,port,seq,ack,0x50,flags,4096,0,0)+payload)
            tcp(1000,seq+1,0x12)
            data=outgoing(6,lambda p:p[67]&8 != 0)
            assert len(data)-14<=1280 and data[-512:]==b"y"+bytes(511)
            tcp(1001,seq+513,0x18,b"z")
            guest.wait("PASS: IPv6 TCP transferred on the 1280-byte path.")
            guest.wait("state=exited code=0")
            guest.wait("App resources restored")
            binding=socket.inet_ntop(socket.AF_INET6,guest_ip)
            guest.check(f"svc start -n six -b primary {binding} /boot/TCPSRV.ELF echo6 7044 15","Service started")
            segment=lambda seq,ack,flags,payload=b"": struct.pack("!HHIIBBHHH",7050,7044,seq,ack,0x50,flags,4096,0,0)+payload
            time.sleep(0.3)
            incoming(6,guest_ip,segment(5000,0,2))
            response=outgoing(6,lambda p: p[54:56]==struct.pack("!H",7044) and p[67]&0x12==0x12)
            isn=struct.unpack_from("!I",response,58)[0]
            incoming(6,guest_ip,segment(5001,isn+1,0x18,b"six"))
            echoed=outgoing(6,lambda p:p[54:56]==struct.pack("!H",7044) and p.endswith(b"six"))
            assert echoed[38:54]==host_ip
            incoming(6,guest_ip,segment(5004,isn+4,0x11))
            fin=outgoing(6,lambda p:p[54:56]==struct.pack("!H",7044) and p[67]&1)
            incoming(6,guest_ip,segment(5005,struct.unpack_from("!I",fin,58)[0]+1,0x10))
            check_exited(guest,"six")
            guest.check("qnet down","virtio-net stopped")
            reader.close()
    print("PASS: IPv6 UDP reported the reduced MTU and retried successfully, and TCP transferred on the same path.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    parser.add_argument("--output", type=Path, default=ROOT / "build/network-resilience")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=ROOT / "build") as directory:
        run(args.image, args.kernel, Path(directory), args.output.resolve())
