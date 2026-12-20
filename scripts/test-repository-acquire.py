"""Verify package acquisition over pinned TLS and HTTP range reconnects."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
from tempfile import TemporaryDirectory


ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
REPO = SDK["REPO"]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
PATH = "/repo.OPR"
ETAG = b'"repo-fixture-v1"'


def catalog(work, openssl):
    key = work / "catalog.key"
    subprocess.run([openssl,"ecparam","-name","prime256v1","-genkey","-noout","-out",key],check=True)
    member = work / "payload.txt"
    member.write_bytes(b"verified\n"*300)
    manifest = work / "manifest.json"
    manifest.write_text(json.dumps({"packages":[
        {"name":"acquire","version":"1","arch":"aarch64","files":{"version.txt":member.name}}
    ]}),encoding="ascii")
    payload,pin = REPO["build"](manifest,key,openssl,force_v2=True)
    binary = work / "repo.OPR"
    binary.write_bytes(payload)
    index,signer = REPO["build_discovery"]([f"aarch64:{PATH}:{binary}"],key,openssl)
    if signer!=pin or len(payload)<=1536:
        raise ValueError("Repository fixture cannot exercise range recovery")
    good, stale = work/"REPOPIN.TXT",work/"STALE.TXT"
    good.write_text(f"{pin}:{hashlib.sha256(index).hexdigest()}",encoding="ascii")
    stale.write_text(f"{pin}:{'0'*64}",encoding="ascii")
    return index,payload,pin,good,stale


def run(work, logs):
    openssl = REPO["default_openssl"]()
    index,payload,pin,identity,stale = catalog(work,openssl)
    source, disk = work/"source.img",work/"guest.img"
    SDK["make_disk"]("aarch64",source,[ROOT/"build/apps/PKGGET.ELF",identity,stale])
    SDK["V7"]["format_copy"](source,disk,64)
    with RELEASE["StaticTlsServer"](openssl) as server, SDK["ARCH"]["start"](
            "aarch64",disk,logs/"repository.log",serial_socket=True,network=True) as guest:
        server.routes["/DISCOVER.SIG"] = index
        guest.boot(data_expected="/data: OurFS v7",net=True)
        utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        guest.expect(f"utc set {utc}","source=operator")
        guest.expect(f"trustadd {server.cert_pin}","Anchor enrolled")
        guest.expect(f"pkgtrust {pin}","Package signing key pinned")
        cmd = f"appterm 100 /boot/PKGGET.ELF acquire 10.0.2.2 {server.port}"
        args = "@/boot/REPOPIN.TXT acquire 1"
        guest.monitor_app(f"{cmd} @/boot/STALE.TXT acquire 1",
                          "Discovery index differs from expected SHA-256",status=1)
        server.routes[PATH] = payload[:-1]+bytes([payload[-1]^1])
        guest.monitor_app(f"{cmd} {args}","Package SHA-256 mismatch",status=1)
        server.routes[PATH] = payload
        guest.monitor_app(f"{cmd} @/boot/REPOPIN.TXT acquire 2","Repository install rejected",status=1)
        calls = []
        wrong_etag=True
        first = 1024
        size = len(payload)
        def response(request):
            headers = {row.split(b":",1)[0].lower():row.split(b":",1)[1].strip()
                       for row in request.split(b"\r\n")[1:] if b":" in row}
            if b"range" not in headers:
                calls.append(0)
                return f"HTTP/1.1 200 OK\r\nContent-Length: {size}\r\n".encode() + \
                    b"ETag: "+ETAG+b"\r\n\r\n"+payload[:first]
            offset = int(headers[b"range"].removeprefix(b"bytes=").removesuffix(b"-"))
            if offset!=first or headers.get(b"if-range")!=ETAG:
                raise AssertionError(f"Unexpected resume validator {headers!r}")
            calls.append(offset)
            return (f"HTTP/1.1 206 Partial Content\r\nContent-Length: {size-offset}\r\n"
                    f"Content-Range: bytes {offset}-{size-1}/{size}\r\n".encode() +
                    b"ETag: "+(b'"wrong"' if wrong_etag else ETAG)+b"\r\n\r\n"+payload[offset:])
        server.raw_responses[PATH] = response
        guest.monitor_app(f"{cmd} {args}","Catalog length or range validator rejected",status=1)
        wrong_etag=False
        guest.send(f"{cmd} {args}")
        guest.wait("Resuming verified catalog transfer")
        guest.wait("PASS: signed repository selection installed")
        guest.wait(r"\bstate=exited code=0\b")
        guest.wait("App resources restored")
        if calls!=[0,first,0,first]:
            raise RuntimeError(f"Unexpected HTTP transfer sequence: {calls!r}")
        guest.expect("pkginfo","Package acquire 1 signer=")
        guest.expect("pkgverify","Package verification passed")
        guest.poweroff()
    print("PASS: stale discovery, catalog hash and range validator rejection, exact version and signed install.")


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path,default=ROOT/"build/repository-acquire")
    args = parser.parse_args()
    logs = args.output.resolve()
    logs.mkdir(parents=True,exist_ok=True)
    with TemporaryDirectory(dir=logs) as temp:
        run(Path(temp),logs)
