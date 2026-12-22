"""Correlate a local Ethernet PCAP with OurOS NETSTAT counter snapshots."""

import argparse
from collections import Counter
import hashlib
import ipaddress
import json
from pathlib import Path
import re
import struct


def pcapng(file):
    """Read the bounded little-endian Ethernet capture format from UPCAP."""
    section = file.read(28)
    if len(section) != 28 or struct.unpack("<7I", section) != (
            0x0a0d0d0a, 28, 0x1a2b3c4d, 1, 0xffffffff, 0xffffffff, 28):
        raise ValueError("Unsupported PCAPng section")
    interface = file.read(20)
    if len(interface) != 20:
        raise ValueError("Incomplete PCAPng interface")
    kind, length, link, snaplen, end = struct.unpack("<5I", interface)
    if (kind, length, link, end) != (1, 20, 1, 20) or not 1 <= snaplen <= 262144:
        raise ValueError("Unsupported PCAPng interface")
    while header := file.read(28):
        if len(header) != 28:
            raise ValueError("Incomplete PCAPng packet")
        kind, total, index, high, low, captured, wire = struct.unpack("<7I", header)
        padded = (captured + 3) & ~3
        if kind != 6 or index or captured > min(snaplen, wire) or total != 32 + padded:
            raise ValueError("Invalid PCAPng packet")
        frame = file.read(padded)
        end = file.read(4)
        if len(frame) != padded or len(end) != 4 or struct.unpack("<I", end)[0] != total:
            raise ValueError("Truncated PCAPng packet")
        yield (high << 32) | low, frame[:captured]


def pcap(path):
    formats = {b"\xd4\xc3\xb2\xa1": ("<", 1), b"\xa1\xb2\xc3\xd4": (">", 1),
               b"\x4d\x3c\xb2\xa1": ("<", 1000), b"\xa1\xb2\x3c\x4d": (">", 1000)}
    with path.open("rb") as file:
        if file.read(4) == b"\x0a\x0d\x0d\x0a":
            file.seek(0)
            yield from pcapng(file)
            return
        file.seek(0)
        header = file.read(24)
        if len(header) != 24 or header[:4] not in formats:
            raise ValueError("Expected classic Ethernet PCAP")
        endian, units = formats[header[:4]]
        major, minor, _, _, snaplen, link = struct.unpack(endian + "HHIIII", header[4:])
        if (major, minor, link) != (2, 4, 1) or not 1 <= snaplen <= 262144:
            raise ValueError("Unsupported PCAP format")
        while record := file.read(16):
            if len(record) != 16:
                raise ValueError("Incomplete PCAP record")
            sec, fraction, captured, wire = struct.unpack(endian + "IIII", record)
            if captured > min(snaplen, wire) or fraction >= units * 1000000:
                raise ValueError("Invalid PCAP record")
            frame = file.read(captured)
            if len(frame) != captured:
                raise ValueError("Truncated Ethernet frame")
            yield sec * 1000000 + fraction // units, frame


def flow(frame, guest):
    if len(frame) < 14:
        return None
    kind = frame[12:14]
    ip = frame[14:]
    if kind == b"\x08\x00" and len(ip) >= 20 and ip[0] >> 4 == 4:
        offset = (ip[0] & 15) * 4
        length, _, fragment = struct.unpack_from("!HHH", ip, 2)
        if fragment & 0x3fff or not 20 <= offset <= length <= len(ip):
            return None
        source, target, protocol = ip[12:16], ip[16:20], ip[9]
    elif kind == b"\x86\xdd" and len(ip) >= 40 and ip[0] >> 4 == 6:
        offset = 40
        length = offset + struct.unpack_from("!H", ip, 4)[0]
        if length > len(ip):
            return None
        source, target, protocol = ip[8:24], ip[24:40], ip[6]
    else:
        return None
    if protocol not in (6, 17) or length - offset < (20 if protocol == 6 else 8):
        return None
    if source == guest:
        direction, remote = "tx", target
    elif target == guest:
        direction, remote = "rx", source
    else:
        return None
    return direction, str(ipaddress.ip_address(remote)), protocol, ip[offset:length]


def syn_options(options):
    result = {}
    at = 0
    while at < len(options):
        kind = options[at]
        if not kind:
            break
        if kind == 1:
            at += 1
            continue
        if at + 2 > len(options) or not 2 <= options[at + 1] <= len(options) - at:
            raise ValueError("Malformed TCP option")
        size = options[at + 1]
        value = options[at + 2:at + size]
        if kind == 2 and size == 4:
            result["mss"] = int.from_bytes(value, "big")
        if kind == 3 and size == 3:
            result["window_scale"] = value[0]
        if kind == 4 and size == 2:
            result["sack_permitted"] = True
        at += size
    return result


def snapshots(log):
    lines = log.read_text(encoding="utf-8")
    tcp = re.findall(r"segments_tx=(\d+) retransmissions=(\d+) bytes_tx=(\d+) bytes_rx=(\d+)", lines)
    udp = re.findall(r"datagrams_tx=(\d+) datagrams_rx=(\d+) bytes_tx=(\d+) bytes_rx=(\d+)", lines)
    if len(tcp) != 2 or len(udp) != 2:
        raise ValueError("Expected two complete NETSTAT snapshots")
    deltas = {}
    for key, rows, fields in (("tcp", tcp, ("segments_tx", "retransmissions", "bytes_tx", "bytes_rx")),
                              ("udp", udp, ("datagrams_tx", "datagrams_rx", "bytes_tx", "bytes_rx"))):
        delta = [int(b) - int(a) for a, b in zip(*rows)]
        if min(delta) < 0:
            raise ValueError("NETSTAT counters moved backwards")
        deltas[key] = dict(zip(fields, delta))
    return deltas


def report(capture, log, guest, tcp_port, udp_port):
    counts = Counter()
    for direction in ("tx","rx"):
        counts[f"tcp_retries_{direction}"] = 0
    seen = set()
    options = {}
    first = last = syn = synack = None
    for when, frame in pcap(capture):
        packet = flow(frame, ipaddress.ip_address(guest).packed)
        if packet is None:
            continue
        direction, remote, protocol, data = packet
        source, target = struct.unpack_from("!HH", data)
        port = target if direction == "tx" else source
        if protocol == 17 and port == udp_port:
            udp_bytes = struct.unpack_from("!H", data, 4)[0]
            if not 8 <= udp_bytes <= len(data):
                raise ValueError("Invalid UDP length")
            counts[f"udp_datagrams_{direction}"] += 1
            counts[f"udp_bytes_{direction}"] += udp_bytes - 8
        elif protocol == 6 and port == tcp_port:
            header = (data[12] >> 4) * 4
            if not 20 <= header <= len(data):
                raise ValueError("Invalid TCP data offset")
            flags = data[13]
            payload = len(data) - header
            identity = (direction, remote, source, target, data[4:8], payload, flags & 3)
            counts[f"tcp_segments_{direction}"] += 1
            if payload or flags & 3:
                if identity in seen:
                    counts[f"tcp_retries_{direction}"] += 1
                else:
                    seen.add(identity)
                    counts[f"tcp_bytes_{direction}"] += payload
            if flags & 2:
                options.setdefault(direction, syn_options(data[20:header]))
                if direction == "tx" and syn is None:
                    syn = when
                if direction == "rx" and flags & 16 and synack is None:
                    synack = when
        else:
            continue
        if first is None:
            first = when
        last = when
    if syn is None or synack is None or synack < syn:
        raise ValueError("Missing TCP handshake timing")
    sent, received = options["tx"], options["rx"]
    scaling = "window_scale" in sent and "window_scale" in received
    negotiated = {
        "mss_guest_advertised": sent.get("mss"), "mss_peer_advertised": received.get("mss"),
        "sack": bool(sent.get("sack_permitted") and received.get("sack_permitted")),
        "window_scaling": {"tx": sent["window_scale"], "rx": received["window_scale"]} if scaling else None,
    }
    with capture.open("rb") as file:
        capture_hash = hashlib.file_digest(file, "sha256").hexdigest()
    return {
        "version": 1, "pcap_sha256": capture_hash,
        "guest_log_sha256": hashlib.sha256(log.read_bytes()).hexdigest(),
        "guest": guest, "tcp_port": tcp_port, "udp_port": udp_port, "observed": dict(counts),
        "guest_counters": snapshots(log), "syn_options": options, "negotiated": negotiated,
        "syn_to_synack_us": synack - syn, "fixture_span_us": last - first,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pcap", type=Path)
    parser.add_argument("log", type=Path)
    parser.add_argument("--guest", default="10.0.2.15")
    parser.add_argument("--tcp-port", type=int, required=True)
    parser.add_argument("--udp-port", type=int, required=True)
    args = parser.parse_args()
    print(json.dumps(report(args.pcap, args.log, args.guest, args.tcp_port, args.udp_port), indent=2))
