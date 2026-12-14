"""Verify IPv4 route failover with two VirtIO NICs and a local TCP peer."""
import argparse
from pathlib import Path
import runpy
import socket
import struct
import subprocess
from tempfile import TemporaryDirectory
import time

ROOT = Path(__file__).resolve().parents[1]
PLATFORM = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))


def run(source, kernel, work):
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
    runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"](disk, seed, [app])
    devices = ["-device", "qemu-xhci,id=xhci,p3=0", "-drive", f"file={disk},if=none,format=raw,id=disk",
               "-device", "usb-storage,bus=xhci.0,drive=disk", "-global", "virtio-mmio.force-legacy=false",
               "-device", "virtio-rng-device",
               "-netdev", "user,id=front", "-device", "virtio-net-device,netdev=front,mac=52:54:00:11:00:01",
               "-netdev", "user,id=back", "-device", "virtio-net-device,netdev=back,mac=52:54:00:11:00:02"]
    with socket.create_server(("127.0.0.1", 0)) as listener, PLATFORM["session"](kernel, devices) as guest:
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
        primary = route_generation(guest, "primary", "10.0.2.15")
        guest.check(f"svc start -n lost /boot/UPLINK.ELF {port} d", "Service started")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            assert peer.recv(1)==b"d"
            guest.check("qnet primary off", "primary paused")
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
        guest.send(f"appterm 8 /boot/UPLINK.ELF {port} r")
        with listener.accept()[0] as peer:
            peer.settimeout(8)
            assert peer.recv(1)==b"r"
            peer.sendall(b"r")
            guest.wait("state=exited code=0")
        guest.check("qnet down", "virtio-net stopped")
        guest.check("fileinfo", "Open files: 0/16")
    print("PASS: QEMU preferred route, backup during loss, retained backup socket and primary recovery.")
    check_mtu(kernel, devices[:8])


def route_generation(guest, interface, source):
    route = guest.check("qnet route 10.0.2.2", f"interface={interface} source={source}")
    return int(route.rsplit(" generation=", 1)[1].split()[0])


def check_exited(guest, service):
    for _ in range(10):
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
            guest.check("qnet down","virtio-net stopped")
            reader.close()
    print("PASS: IPv6 UDP reported the reduced MTU and retried successfully, and TCP transferred on the same path.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    args = parser.parse_args()
    with TemporaryDirectory(dir=ROOT / "build") as directory:
        run(args.image, args.kernel, Path(directory))
