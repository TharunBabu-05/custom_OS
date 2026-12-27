#!/usr/bin/env python3
"""Verify an OurOS attestation document (task 595).

A device serves its document at https://HOST:PORT/attest/NONCE (uhttpd)
or prints it with `attest quote HEX`; see user/runtime/attest_doc.h. This
verifier checks, in order:

1. the signature: ECDSA P-256 over SHA-256 of every line before
   "signature", by the enrolled device public key (pure Python);
2. freshness: the nonce is the one sent, and the quote's binding is
   SHA-256("OurOS software quote v1" || nonce || quote fields);
3. the measurement chain: each event's chain value extends the previous one
   (from the quote's base) and the last equals the quote's tip;
4. the policy: every boot measurement (kernel, DTB properties, boot
   configuration) matches a known-good value, and every program the device
   ran (ELF measurements) is allowed.

    python scripts/attest-verify.py --url https://127.0.0.1:7018 --ca CERT.pem \\
        --key XHEXYHEX --policy policy.json [--learn]

--key is the enrolled public key: the x and y hex that `attest provision`
printed on the device console, joined, or a file of those 64 bytes. --learn
writes the policy from this document (run it on a known-good device). Exit
status 0 means accepted. As a module, fetch() and verify()
are used by scripts/test-attest-qemu.py.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import ssl
import struct
import sys
import urllib.request

P = 2**256 - 2**224 + 2**192 + 2**96 - 1
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
A = P - 3
G = (0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
     0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5)
B = 0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B
EVENT_BYTES, QUOTE_BYTES, CHAIN_AT, BINDING_AT = 144, 152, 112, 120
KIND_ELF = 8
# Firmware (QEMU and the Pi's) writes a fresh rng-seed into the DTB on every
# boot, so its digest changes; the boot arguments in it are measured
# separately as firmware.bootargs.
VOLATILE = {"firmware.dtb"}


def add(p, q):
    if p is None:
        return q
    if q is None:
        return p
    if p[0] == q[0] and (p[1] + q[1]) % P == 0:
        return None
    if p == q:
        slope = (3 * p[0] * p[0] + A) * pow(2 * p[1], P - 2, P) % P
    else:
        slope = (q[1] - p[1]) * pow(q[0] - p[0], P - 2, P) % P
    x = (slope * slope - p[0] - q[0]) % P
    return x, (slope * (p[0] - x) - p[1]) % P


def multiply(k, point):
    result = None
    while k:
        if k & 1:
            result = add(result, point)
        point = add(point, point)
        k >>= 1
    return result


def der_signature(data):
    """(r, s) from a DER SEQUENCE of two INTEGERs."""
    if len(data) < 8 or data[0] != 0x30 or data[1] != len(data) - 2:
        raise ValueError("bad DER")
    values, at = [], 2
    for _ in range(2):
        if data[at] != 0x02:
            raise ValueError("bad DER integer")
        size = data[at + 1]
        values.append(int.from_bytes(data[at + 2:at + 2 + size], "big"))
        at += 2 + size
    if at != len(data):
        raise ValueError("trailing DER bytes")
    return values


def ecdsa_valid(public, digest, signature):
    x, y = int.from_bytes(public[:32], "big"), int.from_bytes(public[32:], "big")
    if x >= P or y >= P or (y * y - (x * x * x + A * x + B)) % P:
        return False
    r, s = der_signature(signature)
    if not (0 < r < N and 0 < s < N):
        return False
    w = pow(s, N - 2, N)
    z = int.from_bytes(digest, "big")
    point = add(multiply(z * w % N, G), multiply(r * w % N, (x, y)))
    return point is not None and point[0] % N == r


def parse(text):
    lines = text.split("\n")
    if not lines or lines[0] != "OurOS attestation v1":
        raise ValueError("not an OurOS attestation document")
    fields = {"event": []}
    for line in lines[1:]:
        if not line:
            continue
        if "signature" in fields:
            raise ValueError("a line follows the signature")
        tag, _, value = line.partition(" ")
        data = bytes.fromhex(value)
        if tag == "event":
            fields["event"].append(data)
        elif tag in ("nonce", "quote", "public", "signature") and tag not in fields:
            fields[tag] = data
        else:
            raise ValueError(f"unexpected line {tag!r}")
    signed = text[:text.index("signature ")].encode("ascii")
    return fields, signed


def event_fields(event):
    sequence, kind, flags = struct.unpack_from("<QII", event)
    label = event[16:80].split(b"\0", 1)[0].decode("ascii", "replace")
    return {"sequence": sequence, "kind": kind, "flags": flags, "label": label,
            "digest": event[80:112].hex(), "chain": event[112:144]}


def verify(text, nonce, public, policy):
    """Return the reasons the document is refused (empty when accepted)."""
    try:
        fields, signed = parse(text)
    except ValueError as error:
        return [f"format: {error}"]
    if any(name not in fields for name in ("nonce", "quote", "public", "signature")):
        return ["format: a required line is missing"]
    if fields["public"] != public:
        return ["signature: the document names a different device key"]
    try:
        if not ecdsa_valid(public, hashlib.sha256(signed).digest(), fields["signature"]):
            return ["signature: ECDSA verification failed"]
    except ValueError as error:
        return [f"signature: {error}"]
    quote = fields["quote"]
    if fields["nonce"] != nonce or len(quote) != QUOTE_BYTES:
        return ["nonce: the document answers a different nonce"]
    if hashlib.sha256(b"OurOS software quote v1" + nonce + quote[:BINDING_AT]).digest() != quote[BINDING_AT:]:
        return ["nonce: the quote binding does not cover this nonce"]
    first, count = struct.unpack_from("<QQ", quote)
    tip = quote[88:120]
    events = fields["event"]
    if not count or len(events) != count - first + 1 or any(len(e) != EVENT_BYTES for e in events):
        return ["chain: the event list does not match the quote's window"]
    # The kernel keeps the last 64 events. Once the boot measurements leave
    # that window they cannot be checked, so such a document is refused.
    if first != 1:
        return ["chain: the boot measurements are no longer in the event log"]
    previous = bytes(32)
    for event in events:
        expected = hashlib.sha256(b"OurOS measurement v1" + previous + event[:CHAIN_AT]).digest()
        if expected != event[CHAIN_AT:]:
            return [f"chain: event {event_fields(event)['sequence']} does not extend the chain"]
        previous = expected
    if previous != tip:
        return ["chain: the events do not end at the quote's tip"]
    reasons, seen = [], set()
    allowed = {(entry["label"], entry["digest"]) for entry in policy["programs"]}
    for event in map(event_fields, events):
        if event["kind"] == KIND_ELF:
            if (event["label"], event["digest"]) not in allowed:
                reasons.append(f"program: {event['label']} {event['digest'][:16]}... is not allowed")
            continue
        seen.add(event["label"])
        if event["label"] in VOLATILE:
            continue
        if policy["boot"].get(event["label"]) != event["digest"]:
            reasons.append(f"boot: {event['label']} differs from the known-good value")
    for label in policy["boot"]:
        if label not in seen:
            reasons.append(f"boot: {label} was not measured")
    return reasons


def learn(text):
    """A policy from a known-good document: its boot values and programs."""
    fields, _ = parse(text)
    boot, programs = {}, []
    for event in map(event_fields, fields["event"]):
        if event["kind"] == KIND_ELF:
            programs.append({"label": event["label"], "digest": event["digest"]})
        elif event["label"] not in VOLATILE:
            boot[event["label"]] = event["digest"]
    return {"boot": boot, "programs": programs}, fields["public"]


def fetch(url, nonce, ca):
    context = ssl.create_default_context(cafile=str(ca))
    context.check_hostname = False
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
    context.set_ecdh_curve("prime256v1")
    with urllib.request.urlopen(f"{url}/attest/{nonce.hex()}", context=context, timeout=30) as reply:
        return reply.read().decode("ascii")


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--url", required=True)
    cli.add_argument("--ca", required=True, type=Path)
    cli.add_argument("--key", required=True, help="enrolled public key: x and y hex, or a 64-byte file")
    cli.add_argument("--policy", required=True, type=Path)
    cli.add_argument("--learn", action="store_true")
    args = cli.parse_args()
    public = Path(args.key).read_bytes() if os.path.isfile(args.key) else bytes.fromhex(args.key)
    if len(public) != 64:
        cli.error("--key must be 64 bytes: x then y")
    nonce = os.urandom(32)
    text = fetch(args.url, nonce, args.ca)
    if args.learn:
        args.policy.write_text(json.dumps(learn(text)[0], indent=2) + "\n", encoding="utf-8")
    reasons = verify(text, nonce, public, json.loads(args.policy.read_text(encoding="utf-8")))
    for reason in reasons:
        print(f"REFUSED: {reason}")
    if not reasons:
        print("ACCEPTED: signature, nonce, measurement chain and policy all hold.")
    return 1 if reasons else 0


if __name__ == "__main__":
    sys.exit(main())
