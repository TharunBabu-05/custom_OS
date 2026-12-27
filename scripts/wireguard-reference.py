#!/usr/bin/env python3
"""An independent WireGuard reference for tests/wireguard_host.c (task 589).

Implements X25519 (RFC 7748), ChaCha20-Poly1305 (RFC 8439) and the
Noise_IKpsk2 handshake from the WireGuard whitepaper in plain Python, using
only hashlib.blake2s and hmac from the standard library. For fixed keys,
indices, timestamp and packet it prints the initiation, response and first
transport messages as hex; the C host test pins the same values, so any
change to lib/wireguard.c that breaks wire compatibility fails there.

Usage: python scripts/wireguard-reference.py [--check FILE]
With --check, every printed vector must appear in FILE.
"""
import argparse
import hashlib
import hmac
import struct
import sys

CONSTRUCTION = b"Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s"
IDENTIFIER = b"WireGuard v1 zx2c4 Jason@zx2c4.com"
LABEL_MAC1 = b"mac1----"
MASK32 = 0xFFFFFFFF
P25519 = 2**255 - 19


def blake2s(data, key=b"", size=32):
    return hashlib.blake2s(data, digest_size=size, key=key).digest()


def mix(h, data):
    return blake2s(h + data)


def hmac_b2s(key, data):
    return hmac.new(key, data, hashlib.blake2s).digest()


def kdf(n, key, data):
    t0 = hmac_b2s(key, data)
    out, prev = [], b""
    for i in range(1, n + 1):
        prev = hmac_b2s(t0, prev + bytes([i]))
        out.append(prev)
    return out


def x25519(scalar, u):
    k = bytearray(scalar)
    k[0] &= 248
    k[31] = (k[31] & 127) | 64
    k = int.from_bytes(k, "little")
    x1 = int.from_bytes(u, "little") & ((1 << 255) - 1)
    x2, z2, x3, z3, swap = 1, 0, x1, 1, 0
    for t in reversed(range(255)):
        bit = (k >> t) & 1
        swap ^= bit
        if swap:
            x2, x3, z2, z3 = x3, x2, z3, z2
        swap = bit
        a, b = x2 + z2, x2 - z2
        aa, bb = a * a, b * b
        e = aa - bb
        c, d = x3 + z3, x3 - z3
        da, cb = d * a, c * b
        x3 = (da + cb) ** 2 % P25519
        z3 = x1 * (da - cb) ** 2 % P25519
        x2 = aa * bb % P25519
        z2 = e * (aa + 121665 * e) % P25519
    if swap:
        x2, z2 = x3, z3
    return (x2 * pow(z2, P25519 - 2, P25519) % P25519).to_bytes(32, "little")


def public(private):
    return x25519(private, (9).to_bytes(32, "little"))


def rotl(v, c):
    return ((v << c) & MASK32) | (v >> (32 - c))


def quarter(s, a, b, c, d):
    s[a] = (s[a] + s[b]) & MASK32
    s[d] = rotl(s[d] ^ s[a], 16)
    s[c] = (s[c] + s[d]) & MASK32
    s[b] = rotl(s[b] ^ s[c], 12)
    s[a] = (s[a] + s[b]) & MASK32
    s[d] = rotl(s[d] ^ s[a], 8)
    s[c] = (s[c] + s[d]) & MASK32
    s[b] = rotl(s[b] ^ s[c], 7)


def chacha_block(key, counter, nonce):
    state = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574]
    state += list(struct.unpack("<8I", key)) + [counter] + list(struct.unpack("<3I", nonce))
    w = state[:]
    for _ in range(10):
        quarter(w, 0, 4, 8, 12)
        quarter(w, 1, 5, 9, 13)
        quarter(w, 2, 6, 10, 14)
        quarter(w, 3, 7, 11, 15)
        quarter(w, 0, 5, 10, 15)
        quarter(w, 1, 6, 11, 12)
        quarter(w, 2, 7, 8, 13)
        quarter(w, 3, 4, 9, 14)
    return struct.pack("<16I", *[(x + y) & MASK32 for x, y in zip(w, state)])


def chacha20(key, counter, nonce, data):
    out = bytearray()
    for i in range(0, len(data), 64):
        stream = chacha_block(key, counter + i // 64, nonce)
        out += bytes(x ^ y for x, y in zip(data[i : i + 64], stream))
    return bytes(out)


def poly1305(key, message):
    r = int.from_bytes(key[:16], "little") & 0x0FFFFFFC0FFFFFFC0FFFFFFC0FFFFFFF
    s = int.from_bytes(key[16:], "little")
    acc, p = 0, (1 << 130) - 5
    for i in range(0, len(message), 16):
        acc = (acc + int.from_bytes(message[i : i + 16] + b"\x01", "little")) * r % p
    return ((acc + s) & ((1 << 128) - 1)).to_bytes(16, "little")


def pad16(data):
    return b"\x00" * (-len(data) % 16)


def aead_seal(key, nonce, plain, aad):
    one_time = chacha_block(key, 0, nonce)[:32]
    text = chacha20(key, 1, nonce, plain)
    mac = aad + pad16(aad) + text + pad16(text) + struct.pack("<QQ", len(aad), len(text))
    return text + poly1305(one_time, mac)


def seal(key, counter, plain, aad):
    return aead_seal(key, b"\x00" * 4 + struct.pack("<Q", counter), plain, aad)


def self_check():
    scalar = bytes.fromhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4")
    u = bytes.fromhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c")
    want = "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"
    assert x25519(scalar, u).hex() == want, "RFC 7748 vector"
    key = bytes(range(0x80, 0xA0))
    nonce = bytes.fromhex("070000004041424344454647")
    aad = bytes.fromhex("50515253c0c1c2c3c4c5c6c7")
    plain = (
        b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
        b"sunscreen would be it."
    )
    assert aead_seal(key, nonce, plain, aad)[-16:].hex() == "1ae10b594f09e26a7e902ecbd0600691", "RFC 8439 vector"


def aead_open(key, counter, sealed, aad):
    nonce = b"\x00" * 4 + struct.pack("<Q", counter)
    plain = chacha20(key, 1, nonce, sealed[:-16])
    if aead_seal(key, nonce, plain, aad) != sealed:
        raise ValueError("AEAD tag mismatch")
    return plain


def mac1_valid(message, receiver_public):
    """mac1 covers everything before it, keyed by the receiver's public key."""
    return blake2s(message[:-32], key=blake2s(LABEL_MAC1 + receiver_public), size=16) == message[-32:-16]


def consume_initiation(message, responder_private):
    """Check an initiation as its responder would: return (initiator public key, TAI64N)."""
    if len(message) != 148 or message[:4] != b"\x01\x00\x00\x00":
        raise ValueError("not a WireGuard initiation")
    r_pub = public(responder_private)
    if not mac1_valid(message, r_pub):
        raise ValueError("initiation mac1 mismatch")
    c = blake2s(CONSTRUCTION)
    h = mix(mix(c, IDENTIFIER), r_pub)
    e_pub = message[8:40]
    (c,) = kdf(1, c, e_pub)
    h = mix(h, e_pub)
    c, k = kdf(2, c, x25519(responder_private, e_pub))
    i_pub = aead_open(k, 0, message[40:88], h)
    h = mix(h, message[40:88])
    c, k = kdf(2, c, x25519(responder_private, i_pub))
    return i_pub, aead_open(k, 0, message[88:116], h)


def pattern(mul, add):
    return bytes((i * mul + add) & 0xFF for i in range(32))


def tai64n(seconds, nanoseconds):
    return struct.pack(">QI", 0x400000000000000A + seconds, nanoseconds)


def vectors():
    i_static, r_static = pattern(7, 1), pattern(11, 3)
    i_eph, r_eph, psk = pattern(13, 5), pattern(17, 9), pattern(19, 2)
    i_pub, r_pub = public(i_static), public(r_static)
    i_index, r_index = 0x11223344, 0x55667788
    stamp = tai64n(1798761600, 123456789)

    c = blake2s(CONSTRUCTION)
    h = mix(mix(c, IDENTIFIER), r_pub)
    e_pub = public(i_eph)
    (c,) = kdf(1, c, e_pub)
    h = mix(h, e_pub)
    c, k = kdf(2, c, x25519(i_eph, r_pub))
    enc_static = seal(k, 0, i_pub, h)
    h = mix(h, enc_static)
    c, k = kdf(2, c, x25519(i_static, r_pub))
    enc_time = seal(k, 0, stamp, h)
    h = mix(h, enc_time)
    initiation = struct.pack("<I", 1) + struct.pack("<I", i_index) + e_pub + enc_static + enc_time
    initiation += blake2s(initiation, key=blake2s(LABEL_MAC1 + r_pub), size=16) + b"\x00" * 16

    re_pub = public(r_eph)
    (c,) = kdf(1, c, re_pub)
    h = mix(h, re_pub)
    (c,) = kdf(1, c, x25519(r_eph, e_pub))
    (c,) = kdf(1, c, x25519(r_eph, i_pub))
    c, tau, k = kdf(3, c, psk)
    h = mix(h, tau)
    enc_nothing = seal(k, 0, b"", h)
    response = struct.pack("<I", 2) + struct.pack("<II", r_index, i_index) + re_pub + enc_nothing
    response += blake2s(response, key=blake2s(LABEL_MAC1 + i_pub), size=16) + b"\x00" * 16

    send_i, recv_i = kdf(2, c, b"")
    packet = b"OurOS WireGuard test"
    padded = packet + pad16(packet)
    data_i = struct.pack("<IIQ", 4, r_index, 0) + seal(send_i, 0, padded, b"")
    data_r = struct.pack("<IIQ", 4, i_index, 1) + seal(recv_i, 1, padded, b"")
    return {
        "initiator_public": i_pub,
        "responder_public": r_pub,
        "timestamp": stamp,
        "initiation": initiation,
        "response": response,
        "data_initiator": data_i,
        "data_responder": data_r,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", help="file that must contain every vector")
    args = parser.parse_args()
    self_check()
    found = vectors()
    responder = pattern(11, 3)
    assert consume_initiation(found["initiation"], responder) == (found["initiator_public"], found["timestamp"])
    assert mac1_valid(found["response"], found["initiator_public"])
    text = open(args.check, encoding="utf-8").read().replace('"\n    "', "") if args.check else ""
    missing = 0
    for name, value in found.items():
        print(f"{name} {value.hex()}")
        if args.check and value.hex() not in text:
            print(f"FAIL: {name} not in {args.check}", file=sys.stderr)
            missing += 1
    if args.check and not missing:
        print(f"PASS: {len(found)} WireGuard vectors match {args.check}")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
