"""Wire-level IPv4 fixtures for the RV64 and x86-64 QEMU network tests."""

import struct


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
