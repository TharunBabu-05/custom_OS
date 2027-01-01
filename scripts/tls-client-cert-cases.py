#!/usr/bin/env python3
"""TLS 1.3 client certificates against Python's OpenSSL (task 590).

Drives the tls13_stream_host peer over stdin/stdout with ssl.MemoryBIO:
our server requiring a client certificate (TLS13_CLIENT_CA) and our
client answering a CertificateRequest (TLS13_CLIENT_CERT/KEY).

    python scripts/tls-client-cert-cases.py --peer build/.../peer.exe
"""

import argparse
import hashlib
import os
from pathlib import Path
import queue
import runpy
import shutil
import ssl
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
CASES = runpy.run_path(str(ROOT / "scripts/x509-path-cases.py"))
REQUEST = b"interop TLS check\0"


def scalar(pki, name):
    """The raw P-256 private scalar from an OpenSSL key, for the peer."""
    sec1 = subprocess.run([pki.openssl, "ec", "-in", str(pki.dir / f"{name}.key"), "-outform", "DER"],
                          check=True, capture_output=True).stdout
    at = sec1.index(b"\x02\x01\x01\x04\x20") + 5
    path = pki.dir / f"{name}.scalar"
    path.write_bytes(sec1[at:at + 32])
    return str(path)


def pem(pki, name):
    return str(pki.dir / f"{name}.pem")


def converse(peer_args, env, context, server_side, timeout=30, *, read_size=65536):
    """Run the peer and the Python end of one connection; return (ok, peer stderr)."""
    process = subprocess.Popen(peer_args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               env={**os.environ, **env})
    incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
    tls = context.wrap_bio(incoming, outgoing, server_side=server_side,
                           server_hostname=None if server_side else "fixture.test")
    messages = queue.Queue()

    def reader():
        try:
            while True:
                data = os.read(process.stdout.fileno(), read_size)
                if not data:
                    return
                messages.put(data)
        finally:
            messages.put(None)

    receiver = threading.Thread(target=reader, daemon=True)
    receiver.start()

    def flush():
        data = outgoing.read()
        if data:
            try:
                process.stdin.write(data)
                process.stdin.flush()
            except OSError:
                pass

    def step(operation):
        while True:
            try:
                return operation()
            except ssl.SSLWantReadError:
                flush()
                if incoming.eof:
                    raise EOFError("peer closed before the TLS operation completed")
                try:
                    data = messages.get(timeout=timeout)
                except queue.Empty as exc:
                    raise TimeoutError("peer stalled") from exc
                if data is None:
                    incoming.write_eof()
                else:
                    incoming.write(data)

    def read_request():
        data = bytearray()
        while len(data) < len(REQUEST):
            part = step(lambda: tls.read(len(REQUEST) - len(data)))
            if not part:
                raise EOFError("peer closed before the complete application message")
            data.extend(part)
        return bytes(data)

    ok = True
    detail = ""
    timed_out = False
    try:
        step(tls.do_handshake)
        flush()
        if server_side:
            received = read_request()
            ok = received == REQUEST
            step(lambda: tls.write(received))
        else:
            step(lambda: tls.write(REQUEST))
            flush()
            ok = read_request() == REQUEST
        flush()
    except (ssl.SSLError, TimeoutError, OSError, EOFError) as exc:
        ok = False
        timed_out = isinstance(exc, TimeoutError)
        detail = f"Python TLS peer: {type(exc).__name__}: {exc}\n"
    flush()
    try:
        process.stdin.close()
    except OSError:
        pass
    try:
        code = process.wait(timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
        code = -1
        timed_out = True
    receiver.join(timeout)
    stderr = process.stderr.read().decode(errors="replace")
    if timed_out:
        raise RuntimeError(f"TLS fixture stalled. {detail}Peer exit code={code}\n{stderr}")
    return ok and code == 0, f"{detail}Peer exit code={code}\n{stderr}"


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--peer", required=True, type=Path)
    cli.add_argument("--openssl", default=shutil.which("openssl") or r"C:/Program Files/Git/usr/bin/openssl.exe")
    args = cli.parse_args()
    peer = str(args.peer.resolve(strict=True))
    failures = 0
    with tempfile.TemporaryDirectory(dir=ROOT / "build", prefix="tls-client-") as work:
        pki = CASES["Pki"](Path(work), args.openssl)
        ca = ["basicConstraints=critical,CA:TRUE", "keyUsage=critical,keyCertSign,cRLSign"]
        server_root = pki.root("serverca", "p256", ca, "-sha256")
        client_root = pki.root("clientca", "p256", ca, "-sha256")
        pki.root("otherca", "p256", ca, "-sha256")
        base = ["basicConstraints=critical,CA:FALSE", "keyUsage=critical,digitalSignature"]
        pki.issue("server", "p256", "serverca", 2, base + ["extendedKeyUsage=serverAuth",
                                                          "subjectAltName=DNS:fixture.test"])
        pki.issue("inter", "p256", "serverca", 3, ca)
        client = pki.issue("client", "p256", "clientca", 4, base + ["extendedKeyUsage=clientAuth",
                                                                 "subjectAltName=DNS:device.test"])
        pki.issue("stranger", "p256", "otherca", 5, base + ["extendedKeyUsage=clientAuth"])
        pki.issue("serveronly", "p256", "clientca", 6, base + ["extendedKeyUsage=serverAuth"])
        server_args = [peer, "server", str(pki.dir / "server.der"), str(pki.dir / "inter.der"),
                       scalar(pki, "server")]
        client_args = [peer, "client", server_root, "fixture.test", "now", "ok"]
        expected = hashlib.sha256(Path(client).read_bytes()).hexdigest()

        def python_client(identity):
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
            context.set_ecdh_curve("prime256v1")
            if identity:
                context.load_cert_chain(pem(pki, identity), str(pki.dir / f"{identity}.key"))
            return context

        def python_server(require):
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
            context.load_cert_chain(pem(pki, "server"), str(pki.dir / "server.key"))
            if require:
                context.verify_mode = ssl.CERT_REQUIRED
                context.load_verify_locations(pem(pki, "clientca"))
            return context

        clients = {"TLS13_CLIENT_CA": client_root}
        identity = {"TLS13_CLIENT_CERT": client, "TLS13_CLIENT_KEY": scalar(pki, "client")}
        stranger = {"TLS13_CLIENT_CERT": str(pki.dir / "stranger.der"), "TLS13_CLIENT_KEY": scalar(pki, "stranger")}
        cases = [
            ("our server accepts a client certificate from its CA", server_args, clients, python_client("client"),
             False, True),
            ("our server refuses a client without a certificate", server_args, clients, python_client(None),
             False, False),
            ("our server refuses a certificate from another CA", server_args, clients, python_client("stranger"),
             False, False),
            ("our server refuses a serverAuth-only certificate", server_args, clients, python_client("serveronly"),
             False, False),
            ("our server without a client CA ignores client certificates", server_args, {},
             python_client("client"), False, True),
            ("our client answers a CertificateRequest", client_args, identity, python_server(True), True, True),
            ("our client without an identity is refused", client_args, {}, python_server(True), True, False),
            ("OpenSSL refuses our client's certificate from another CA", client_args, stranger,
             python_server(True), True, False),
            ("our client with an identity and no request", client_args, identity, python_server(False), True, True),
        ]
        for read_size in (65536, 17):
            for title, peer_args, env, context, server_side, wanted in cases:
                ok, stderr = converse(peer_args, env, context, server_side, read_size=read_size)
                authenticated = f"TLS client certificate={expected}" in stderr
                description = f"{title} (pipe reads up to {read_size} bytes)"
                if ok != wanted or (wanted and peer_args is server_args and env and not authenticated):
                    print(f"FAIL: {description}: ok={ok}\n{stderr.strip()}")
                    failures += 1
                else:
                    print(f"PASS: {description}")
    if failures:
        raise SystemExit(f"{failures} client certificate cases failed")
    print("PASS: TLS 1.3 client certificates in both directions against OpenSSL.")


if __name__ == "__main__":
    main()
