#!/usr/bin/env python3
"""PKIX TLS on a QEMU device against real OpenSSL chains (task 590).

Python's ssl module serves HTTPS on the host. The guest's httpget reaches
it at 10.0.2.2 and validates the chain against a P-384 root:

- accepted: a P-256 leaf under an RSA intermediate (PKCS#1), an RSA leaf
  (PSS CertificateVerify), a P-384 leaf and an Ed25519 chain;
- refused: a leaf revoked by a CRL (HTTPGET_CRL), a leaf under a non-CA
  intermediate, a name-constraint violation, the wrong host and, once the
  device clock is past its validity, an expired chain;
- client certificates: httpget answers a server that requires one
  (HTTPGET_IDENTITY) and is refused without it, and tcpsrv https
  (TCPSRV_CLIENTS) serves a client with a certificate from its CA and
  refuses one without.

    python scripts/test-pkix-qemu.py [--image build/ci-fixture/work.img]
"""

import argparse
from datetime import datetime, timedelta, timezone
import hashlib
from pathlib import Path
import runpy
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
ATTEST = runpy.run_path(str(ROOT / "scripts/test-attest-qemu.py"))
CASES = runpy.run_path(str(ROOT / "scripts/x509-path-cases.py"))
BODY = b"pkix-ok\n"
HOST = "www.example.test"
REFUSED = r"HTTPS handshake failed|HTTPS certificate hostname rejected"


class Server:
    """One-request-at-a-time HTTPS server on the host for the guest."""

    def __init__(self, context):
        self.context, self.errors = context, []
        self.socket = socket.create_server(("127.0.0.1", 0))
        self.port = self.socket.getsockname()[1]
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            try:
                raw, _ = self.socket.accept()
            except OSError:
                return
            try:
                with self.context.wrap_socket(raw, server_side=True) as tls:
                    tls.settimeout(60)
                    request = b""
                    while b"\r\n\r\n" not in request:
                        chunk = tls.recv(4096)
                        if not chunk:
                            break
                        request += chunk
                    tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n"
                                b"Connection: close\r\n\r\n" % len(BODY) + BODY)
            except (ssl.SSLError, OSError) as error:
                self.errors.append(str(error))

    def close(self):
        self.socket.close()


def server_context(pki, leaf, chain, require=None):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    bundle = pki.dir / f"{leaf}-chain.pem"
    bundle.write_text("".join((pki.dir / f"{name}.pem").read_text() for name in [leaf, *chain]), encoding="ascii")
    context.load_cert_chain(str(bundle), str(pki.dir / f"{leaf}.key"))
    if require:
        context.verify_mode = ssl.CERT_REQUIRED
        context.load_verify_locations(str(pki.dir / f"{require}.pem"))
    return context


def build(pki):
    """The PKI: a P-384 root with RSA, Ed25519, name-constrained and non-CA
    intermediates, server leaves under them, a CRL and a client CA."""
    ca = ["keyUsage=critical,keyCertSign,cRLSign"]
    pki.root("root", "p384", ["basicConstraints=critical,CA:TRUE,pathlen:1"] + ca)
    inter = ["basicConstraints=critical,CA:TRUE,pathlen:0", *ca, "subjectKeyIdentifier=hash",
             "authorityKeyIdentifier=keyid:always", "extendedKeyUsage=serverAuth,clientAuth"]
    pki.issue("rsa", "rsa", "root", 2, inter, ("-sha384",))
    pki.issue("ed", "ed25519", "root", 3, inter, ("-sha384",))
    pki.issue("nc", "p256", "root", 4, inter + ["nameConstraints=critical,permitted;DNS:.allowed.test"],
              ("-sha384",))
    pki.issue("notca", "p256", "root", 5, ["basicConstraints=critical,CA:FALSE", *ca], ("-sha384",))
    web = CASES["leaf"](f"DNS:{HOST}")
    pki.issue("v15", "p256", "rsa", 16, web)
    pki.issue("pss", "rsa", "rsa", 17, web, ("-sha256", "-sigopt", "rsa_padding_mode:pss",
                                            "-sigopt", "rsa_pss_saltlen:32"))
    pki.issue("p384leaf", "p384", "rsa", 18, web, ("-sha384",))
    pki.issue("edleaf", "ed25519", "ed", 19, web, ())
    pki.issue("revoked", "p256", "rsa", 0x99, web)
    pki.issue("ncout", "p256", "nc", 20, web)
    pki.issue("underca", "p256", "notca", 21, web)
    crl = pki.crl("rsa", ["revoked"])
    pki.root("clientca", "p256", ["basicConstraints=critical,CA:TRUE"] + ca, "-sha256")
    base = ["basicConstraints=critical,CA:FALSE", "keyUsage=critical,digitalSignature"]
    pki.issue("client", "p256", "clientca", 30, base + ["extendedKeyUsage=clientAuth"])
    pki.issue("devweb", "p256", "clientca", 31, base + ["extendedKeyUsage=serverAuth",
                                                       "subjectAltName=DNS:device.test"])
    return crl


def scalar(pki, name):
    sec1 = subprocess.run([pki.openssl, "ec", "-in", str(pki.dir / f"{name}.key"), "-outform", "DER"],
                          check=True, capture_output=True).stdout
    at = sec1.index(b"\x02\x01\x01\x04\x20") + 5
    return sec1[at:at + 32]


def identity(pki, name):
    return (pki.dir / f"{name}.der").read_bytes() + scalar(pki, name)


def fetch(guest, port, expect_ok, host=HOST, refused=REFUSED):
    command = f"httpget 10.0.2.2 {port} {host} /index.txt 1 /boot/QPKIROOT.DER"
    if expect_ok:
        guest.app(command, r"^pkix-ok$", 0, timeout=90)
    else:
        guest.app(command, refused, 1, timeout=90)


def https_client(port, pki, certificate):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
    context.set_ecdh_curve("prime256v1")
    if certificate:
        context.load_cert_chain(str(pki.dir / f"{certificate}.pem"), str(pki.dir / f"{certificate}.key"))
    reply = b""
    try:
        with socket.create_connection(("127.0.0.1", port), 30) as raw, context.wrap_socket(raw) as tls:
            tls.settimeout(60)
            tls.sendall(b"GET /index.txt HTTP/1.1\r\nHost: device.test\r\nConnection: close\r\n\r\n")
            while True:
                chunk = tls.recv(4096)
                if not chunk:
                    break
                reply += chunk
    except (ssl.SSLError, OSError):
        pass  # keep what arrived before an unclean close
    return reply


def check(case, condition):
    if not condition:
        raise RuntimeError(f"{case} did not behave as expected")
    print(f"PASS: {case}.", flush=True)


def run(image, openssl, work):
    pki = CASES["Pki"](work, openssl)
    crl = build(pki)
    disk = work / "pkix.img"
    shutil.copyfile(image, disk)
    trust_bundle = work / "QPKIRTS.BIN"
    subprocess.run([sys.executable, str(ROOT / "scripts/make-tls-bundle.py"), str(trust_bundle),
                    str(pki.dir / "root.der")], check=True, stdout=subprocess.DEVNULL)
    trust_bytes = trust_bundle.read_bytes()
    files = {"QPKIROOT.DER": (pki.dir / "root.der").read_bytes(), "QPKICRL.DER": Path(crl).read_bytes(),
             "QPKIID.BIN": identity(pki, "client"), "QPKICCA.DER": (pki.dir / "clientca.der").read_bytes(),
             "QPKIWCRT.DER": (pki.dir / "devweb.der").read_bytes(), "QPKIWKEY.BIN": scalar(pki, "devweb"),
             trust_bundle.name: trust_bytes}
    for name, data in files.items():
        ATTEST["add_boot_file"](disk, name, data)
    servers = {}
    for name, chain in (("v15", ["rsa"]), ("pss", ["rsa"]), ("p384leaf", ["rsa"]), ("edleaf", ["ed"]),
                        ("revoked", ["rsa"]), ("ncout", ["nc"]), ("underca", ["notca"])):
        servers[name] = Server(server_context(pki, name, chain))
    servers["mutual"] = Server(server_context(pki, "v15", ["rsa"], require="clientca"))
    now = datetime.now(timezone.utc)
    with ATTEST["device"](work, disk, "pkix") as (guest, url):
        guest.monitor()
        guest.expect(f"utc set {now.strftime('%Y-%m-%dT%H:%M:%SZ')}", "UTC")
        seal = hashlib.sha256(trust_bytes).hexdigest()
        guest.expect(f"trustbundle /boot/{trust_bundle.name} {seal}", "TLS trust bundle installed.")
        guest.shell()
        port = servers["v15"].port
        guest.app(f"ubrowse -1 10.0.2.2 {port} {HOST} /index.txt system", r"^pkix-ok$", timeout=90)
        guest.app(f"ubrowse -1 10.0.2.2 {port} other.example.test /index.txt system", r"^ubrowse: request failed$",
                  status=1, timeout=90)
        check("browser uses installed roots and refuses the wrong hostname", True)
        fetch(guest, servers["v15"].port, True)
        check("P-256 leaf under an RSA intermediate and a P-384 root accepted", True)
        fetch(guest, servers["pss"].port, True)
        check("RSA leaf with an RSA-PSS CertificateVerify accepted", True)
        fetch(guest, servers["p384leaf"].port, True)
        check("P-384 leaf (ecdsa_secp384r1_sha384) accepted", True)
        fetch(guest, servers["edleaf"].port, True)
        check("Ed25519 intermediate and leaf accepted", True)
        fetch(guest, servers["v15"].port, False, host="other.example.test")
        check("wrong host refused", True)
        fetch(guest, servers["underca"].port, False)
        check("leaf under a non-CA intermediate refused", True)
        fetch(guest, servers["ncout"].port, False)
        check("name outside the intermediate's constraints refused", True)
        guest.send("export HTTPGET_CRL=/boot/QPKICRL.DER")
        fetch(guest, servers["revoked"].port, False)
        check("revoked leaf refused by the CRL", True)
        fetch(guest, servers["v15"].port, True)
        check("unrevoked leaf accepted with the CRL", True)
        guest.send("unsetenv HTTPGET_CRL")
        # TLS 1.3 clients finish first; the server's refusal arrives as an alert.
        fetch(guest, servers["mutual"].port, False, refused=r"response incomplete or rejected|" + REFUSED)
        check("server requiring a client certificate refuses httpget without one",
              any("certificate" in error.lower() for error in servers["mutual"].errors))
        guest.send("export HTTPGET_IDENTITY=/boot/QPKIID.BIN")
        fetch(guest, servers["mutual"].port, True)
        check("httpget's client certificate accepted by OpenSSL", True)
        guest.send("unsetenv HTTPGET_IDENTITY")
        guest.app("echo pkix-ok > /data/index.txt")
        guest.send("export TCPSRV_CLIENTS=/boot/QPKICCA.DER")
        port = int(url.rsplit(":", 1)[1])
        serve = "bg 60 tcpsrv https 7018 /data /boot/QPKIWCRT.DER /boot/QPKIWKEY.BIN"
        guest.send(serve)
        guest.wait("tcpsrv: listening on port 7018", 30)
        reply = https_client(port, pki, "client")
        digest = hashlib.sha256((pki.dir / "client.der").read_bytes()).hexdigest()
        guest.wait(f"tcpsrv: client certificate {digest}", 30)
        # tcpsrv answers with chunked transfer coding.
        if not reply.startswith(b"HTTP/1.1 200 ") or b"\r\n" + BODY not in reply:
            raise RuntimeError(f"tcpsrv with a client certificate replied {reply[:300]!r}")
        check("tcpsrv serves a client with a certificate from its CA", True)
        time.sleep(2)  # tcpsrv serves one connection, then exits
        guest.send(serve)
        guest.wait("tcpsrv: listening on port 7018", 30)
        check("tcpsrv refuses a client without a certificate", not https_client(port, pki, None))
        guest.wait(r"TLS handshake result=", 30)
        time.sleep(2)
        guest.monitor()
        later = now + timedelta(days=60)
        guest.expect(f"utc set {later.strftime('%Y-%m-%dT%H:%M:%SZ')}", "UTC")
        guest.shell()
        guest.app(f"httpget 10.0.2.2 {servers['v15'].port} {HOST} /index.txt 1 /boot/QPKIROOT.DER",
                  r"certificate path refused", 1, timeout=90)
        check("chain refused once the device clock is past its validity", True)
    for server in servers.values():
        server.close()


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--image", type=Path, default=ROOT / "build/ci-fixture/work.img")
    cli.add_argument("--openssl", default=shutil.which("openssl") or r"C:/Program Files/Git/usr/bin/openssl.exe")
    args = cli.parse_args()
    with tempfile.TemporaryDirectory(dir=OUT, prefix="pkix-") as work:
        run(args.image.resolve(strict=True), args.openssl, Path(work))
    print("PASS: PKIX TLS in QEMU: four signature schemes, CRL revocation, misissued chains, expiry and "
          "client certificates both ways.", flush=True)


if __name__ == "__main__":
    main()
