#!/usr/bin/env python3
"""PKIX path validation cases for lib/pinned_cert.c (task 590).

Builds a throwaway PKI with OpenSSL: a P-384 root, RSA, Ed25519 and
name-constrained intermediates, and leaves signed with ECDSA SHA-384,
RSA PKCS#1 v1.5, RSA-PSS and Ed25519, carrying the extensions public CAs
use (CRL distribution points, AIA, policies, an SCT-like OID). Each case
runs tests/x509_path_host.c and compares the verdict.

    python scripts/x509-path-cases.py --binary build/x509-path/x509-path.exe
"""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DAY = 86400


class Pki:
    def __init__(self, directory, openssl):
        self.dir, self.openssl = directory, openssl

    def run(self, *args):
        result = subprocess.run([self.openssl, *map(str, args)], cwd=self.dir, capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(f"openssl {' '.join(map(str, args))} failed:\n{result.stderr}")
        return result.stdout

    def key(self, name, kind):
        options = {"p256": ["-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256"],
                   "p384": ["-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-384"],
                   "rsa": ["-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048"],
                   "ed25519": ["-algorithm", "ED25519"]}[kind]
        self.run("genpkey", *options, "-out", f"{name}.key")

    def der(self, name):
        self.run("x509", "-in", f"{name}.pem", "-outform", "DER", "-out", f"{name}.der")
        return str(self.dir / f"{name}.der")

    def root(self, name, kind, extensions, digest="-sha384"):
        self.key(name, kind)
        (self.dir / f"{name}.ext").write_text("\n".join(extensions) + "\n", encoding="ascii")
        self.run("req", "-new", "-x509", "-key", f"{name}.key", *([digest] if digest else []), "-days", "30",
                 "-subj", f"/CN={name}", "-config", self.blank(), "-extensions", "v3",
                 "-addext", "subjectKeyIdentifier=hash", *sum((["-addext", e] for e in extensions), []),
                 "-out", f"{name}.pem")
        return self.der(name)

    def blank(self):
        config = self.dir / "blank.cnf"
        if not config.exists():
            config.write_text("[req]\ndistinguished_name=dn\n[dn]\n[v3]\n", encoding="ascii")
        return str(config)

    def issue(self, name, kind, issuer, serial, extensions, digest=("-sha256",)):
        # OpenSSL before 3.2 adds no subject key identifier by itself, and a
        # child's authorityKeyIdentifier=keyid:always needs its issuer's.
        if not any(e.startswith("subjectKeyIdentifier") for e in extensions):
            extensions = ["subjectKeyIdentifier=hash", *extensions]
        self.key(name, kind)
        self.run("req", "-new", "-key", f"{name}.key", "-subj", f"/CN={name}", "-config", self.blank(),
                 "-out", f"{name}.csr")
        (self.dir / f"{name}.ext").write_text("\n".join(extensions) + "\n", encoding="ascii")
        self.run("x509", "-req", "-in", f"{name}.csr", "-CA", f"{issuer}.pem", "-CAkey", f"{issuer}.key",
                 "-set_serial", serial, "-days", "30", *digest, "-extfile", f"{name}.ext", "-out", f"{name}.pem")
        return self.der(name)

    def crl(self, issuer, revoked, days=2):
        work = self.dir / f"ca-{issuer}"
        work.mkdir(exist_ok=True)
        (work / "index.txt").write_text("", encoding="ascii")
        (work / "crlnumber").write_text("01\n", encoding="ascii")
        (work / "ca.cnf").write_text(
            "[ca]\ndefault_ca=d\n[d]\ndatabase=index.txt\ncrlnumber=crlnumber\ndefault_md=sha256\n"
            f"default_crl_days={days}\ncrl_extensions=e\n[e]\nauthorityKeyIdentifier=keyid:always\n",
            encoding="ascii")
        for name in revoked:
            subprocess.run([self.openssl, "ca", "-config", "ca.cnf", "-keyfile", f"../{issuer}.key", "-cert",
                            f"../{issuer}.pem", "-revoke", f"../{name}.pem"], cwd=work, check=True,
                           capture_output=True)
        subprocess.run([self.openssl, "ca", "-config", "ca.cnf", "-keyfile", f"../{issuer}.key", "-cert",
                        f"../{issuer}.pem", "-gencrl", "-out", "crl.pem"], cwd=work, check=True, capture_output=True)
        self.run("crl", "-in", work / "crl.pem", "-outform", "DER", "-out", f"{issuer}.crl")
        return str(self.dir / f"{issuer}.crl")


CA = ["keyUsage=critical,keyCertSign,cRLSign"]
LEAF = ["basicConstraints=critical,CA:FALSE", "keyUsage=critical,digitalSignature",
        "subjectKeyIdentifier=hash", "authorityKeyIdentifier=keyid:always",
        "crlDistributionPoints=URI:http://crl.example.test/ca.crl",
        "authorityInfoAccess=caIssuers;URI:http://ca.example.test/ca.der,OCSP;URI:http://ocsp.example.test",
        "certificatePolicies=2.23.140.1.2.1", "1.3.6.1.4.1.11129.2.4.2=ASN1:NULL"]


def leaf(names, eku="serverAuth,clientAuth", extra=()):
    return LEAF + [f"extendedKeyUsage={eku}", f"subjectAltName={names}", *extra]


def build(pki):
    files = {"root": pki.root("root", "p384", ["basicConstraints=critical,CA:TRUE,pathlen:1"] + CA)}
    files["other"] = pki.root("other", "p256", ["basicConstraints=critical,CA:TRUE"] + CA, "-sha256")
    inter = ["basicConstraints=critical,CA:TRUE,pathlen:0", *CA, "extendedKeyUsage=serverAuth,clientAuth",
             "subjectKeyIdentifier=hash", "authorityKeyIdentifier=keyid:always",
             "crlDistributionPoints=URI:http://crl.example.test/root.crl", "certificatePolicies=2.23.140.1.2.1"]
    files["rsa"] = pki.issue("rsa", "rsa", "root", 2, inter, ("-sha384",))
    files["ed"] = pki.issue("ed", "ed25519", "root", 3, inter, ("-sha384",))
    files["nc"] = pki.issue("nc", "p256", "root", 4, inter + [
        "nameConstraints=critical,permitted;DNS:.allowed.test,excluded;DNS:bad.allowed.test"], ("-sha384",))
    files["notca"] = pki.issue("notca", "p256", "root", 5, ["basicConstraints=critical,CA:FALSE", *CA], ("-sha384",))
    files["deep"] = pki.issue("deep", "p256", "rsa", 6, inter, ("-sha256",))
    web = "DNS:www.example.test,DNS:*.apps.example.test,IP:10.0.2.2"
    files["v15"] = pki.issue("v15", "p256", "rsa", 16, leaf(web))
    files["pss"] = pki.issue("pss", "rsa", "rsa", 17, leaf(web), ("-sha256", "-sigopt", "rsa_padding_mode:pss",
                                                               "-sigopt", "rsa_pss_saltlen:32"))
    files["p384leaf"] = pki.issue("p384leaf", "p384", "rsa", 18, leaf(web), ("-sha512",))
    files["edleaf"] = pki.issue("edleaf", "ed25519", "ed", 19, leaf(web), ())
    files["revoked"] = pki.issue("revoked", "p256", "rsa", 0x99, leaf(web))
    files["client"] = pki.issue("client", "p256", "rsa", 20, leaf("DNS:device.example.test", "clientAuth"))
    files["critical"] = pki.issue("critical", "p256", "rsa", 21, leaf(web, extra=["1.2.3.4=critical,ASN1:NULL"]))
    files["ncgood"] = pki.issue("ncgood", "p256", "nc", 22, leaf("DNS:www.allowed.test"))
    files["ncout"] = pki.issue("ncout", "p256", "nc", 23, leaf("DNS:www.allowed.test,DNS:www.example.test"))
    files["ncbad"] = pki.issue("ncbad", "p256", "nc", 24, leaf("DNS:bad.allowed.test"))
    files["ncwild"] = pki.issue("ncwild", "p256", "nc", 25, leaf("DNS:*.allowed.test"))
    files["underca"] = pki.issue("underca", "p256", "notca", 26, leaf(web))
    files["deepleaf"] = pki.issue("deepleaf", "p256", "deep", 27, leaf(web))
    files["crl"] = pki.crl("rsa", ["revoked"])
    with open(files["pss"], "rb") as source:
        broken = bytearray(source.read())
    broken[-5] ^= 1
    files["broken"] = str(pki.dir / "broken.der")
    Path(files["broken"]).write_bytes(broken)
    return files


def cases(f, now):
    host, chain = "www.example.test", lambda *names: [f[n] for n in names]
    return [
        ("ECDSA P-384 root, RSA intermediate, PKCS#1 leaf", "root", host, "server", now, "-", chain("v15", "rsa"), "OK"),
        ("wildcard name", "root", "x.apps.example.test", "server", now, "-", chain("v15", "rsa"), "OK"),
        ("RSA-PSS signed leaf with an RSA key", "root", host, "server", now, "-", chain("pss", "rsa"), "OK"),
        ("SHA-512 signed P-384 leaf", "root", host, "server", now, "-", chain("p384leaf", "rsa"), "OK"),
        ("Ed25519 intermediate and leaf", "root", host, "server", now, "-", chain("edleaf", "ed"), "OK"),
        ("root sent in the chain", "root", host, "server", now, "-", chain("v15", "rsa", "root"), "OK"),
        ("another host", "root", "other.example.test", "server", now, "-", chain("v15", "rsa"), "NAME"),
        ("multi-label wildcard", "root", "a.b.apps.example.test", "server", now, "-", chain("v15", "rsa"), "NAME"),
        ("unknown issuer", "other", host, "server", now, "-", chain("v15", "rsa"), "SIGNATURE"),
        ("corrupted signature", "root", host, "server", now, "-", chain("broken", "rsa"), "SIGNATURE"),
        ("missing intermediate", "root", host, "server", now, "-", chain("v15"), "SIGNATURE"),
        ("expired", "root", host, "server", now + 60 * DAY, "-", chain("v15", "rsa"), "EXPIRED"),
        ("not yet valid", "root", host, "server", now - 2 * DAY, "-", chain("v15", "rsa"), "EXPIRED"),
        ("revoked by CRL", "root", host, "server", now, f["crl"], chain("revoked", "rsa"), "REVOKED"),
        ("not on the CRL", "root", host, "server", now, f["crl"], chain("v15", "rsa"), "OK"),
        ("CRL not current", "root", host, "server", now + 5 * DAY, f["crl"], chain("v15", "rsa"), "REVOKED"),
        ("CRL of another issuer", "root", host, "server", now, f["crl"], chain("edleaf", "ed"), "OK"),
        ("issuer without CA:TRUE", "root", host, "server", now, "-", chain("underca", "notca"), "CONSTRAINT"),
        ("path length exceeded", "root", host, "server", now, "-", chain("deepleaf", "deep", "rsa"), "CONSTRAINT"),
        ("client-only leaf as a server", "root", "device.example.test", "server", now, "-", chain("client", "rsa"),
         "CONSTRAINT"),
        ("client-only leaf as a client", "root", "-", "client", now, "-", chain("client", "rsa"), "OK"),
        ("unknown critical extension", "root", host, "server", now, "-", chain("critical", "rsa"), "FORMAT"),
        ("within name constraints", "root", "www.allowed.test", "server", now, "-", chain("ncgood", "nc"), "OK"),
        ("a name outside the permitted tree", "root", "www.allowed.test", "server", now, "-", chain("ncout", "nc"),
         "CONSTRAINT"),
        ("an excluded name", "root", "bad.allowed.test", "server", now, "-", chain("ncbad", "nc"), "CONSTRAINT"),
        ("a wildcard covering an excluded name", "root", "x.allowed.test", "server", now, "-", chain("ncwild", "nc"),
         "CONSTRAINT"),
    ]


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--binary", required=True, type=Path)
    cli.add_argument("--openssl", default=shutil.which("openssl") or r"C:/Program Files/Git/usr/bin/openssl.exe")
    args = cli.parse_args()
    failures = 0
    with tempfile.TemporaryDirectory(dir=ROOT / "build", prefix="x509-path-") as work:
        files = build(Pki(Path(work), args.openssl))
        now = int(time.time()) + 3600
        for title, anchors, host, purpose, at, crls, chain, expected in cases(files, now):
            result = subprocess.run([str(args.binary), files[anchors], host, purpose, str(at), crls, *chain],
                                    capture_output=True, text=True)
            verdict = result.stdout.strip()
            if verdict != expected:
                print(f"FAIL: {title}: expected {expected}, got {verdict} {result.stderr.strip()}")
                failures += 1
            else:
                print(f"PASS: {title}: {verdict}")
    if failures:
        raise SystemExit(f"{failures} path validation cases failed")
    print("PASS: PKIX path validation over P-384, RSA, RSA-PSS and Ed25519 chains, CRLs, constraints and purposes.")


if __name__ == "__main__":
    main()
