"""Exercise RV64 TCP, HTTP, and TLS against loopback-only host services."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import runpy
import socket
import ssl
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread


ROOT = Path(__file__).resolve().parents[1]
BODY = b"rv64-http-fixture-body\n"
GUEST_HOST = "192.0.2.1"
NAME = "rv64.fixture.test"


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path != "/check" or self.headers.get("Host") != NAME:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(BODY)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(BODY)
        if isinstance(self.connection, ssl.SSLSocket):
            self.connection.settimeout(3)
            try:
                self.connection.unwrap()
            except (OSError, ssl.SSLError):
                pass

    def log_message(self, *_args):
        pass


def certificates(work):
    openssl = runpy.run_path(str(ROOT/"scripts/build-repository.py"))["default_openssl"]()
    ca, ca_key, ca_der = (work/name for name in ("root.pem", "root.key", "QTESTRCA.DER"))
    leaf, leaf_key, request, extensions = (work/name for name in ("leaf.pem", "leaf.key", "leaf.csr", "leaf.ext"))
    common = ("-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-sha256")
    def ssl_cmd(*args):
        subprocess.run([openssl, *args], check=True, capture_output=True)
    ssl_cmd("req", "-new", "-x509", *common, "-days", "2", "-subj", "/CN=OurOS RV64 Test Root",
            "-addext", "basicConstraints=critical,CA:TRUE,pathlen:0",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign", "-keyout", ca_key, "-out", ca)
    ssl_cmd("req", "-new", *common, "-subj", f"/CN={NAME}", "-keyout", leaf_key, "-out", request)
    extensions.write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
                          f"subjectAltName=DNS:{NAME}\nextendedKeyUsage=serverAuth\n", encoding="ascii")
    ssl_cmd("x509", "-req", "-in", request, "-CA", ca, "-CAkey", ca_key, "-set_serial", "2",
            "-extfile", extensions, "-days", "2", "-sha256", "-out", leaf)
    ssl_cmd("x509", "-in", ca, "-outform", "DER", "-out", ca_der)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
    context.num_tickets = 0
    context.load_cert_chain(leaf, leaf_key)
    return context, ca_der


@contextmanager
def http_server(context=None):
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        if context:
            server.socket = context.wrap_socket(server.socket, server_side=True)
        runner = Thread(target=server.serve_forever, daemon=True)
        runner.start()
        try:
            yield server.server_port
        finally:
            server.shutdown()
            runner.join()


def guest(qemu, kernel, disk, log, forwarding=""):
    Guest = runpy.run_path(str(ROOT/"scripts/test-release-qemu.py"))["ReleaseGuest"]
    command = [str(qemu), "-machine", "virt", "-cpu", "rv64,h=false", "-smp", "2", "-m", "128M",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", str(kernel),
               "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"if=none,id=boot,file={disk},format=raw,readonly=on",
               "-device", "virtio-blk-device,drive=boot", "-device", "virtio-rng-device",
               "-netdev", "user,id=lan,ipv4=on,ipv6=off,net=192.0.2.0/24,host=192.0.2.1"+forwarding,
               "-device", "virtio-net-device,netdev=lan"]
    return Guest(qemu, kernel, disk, 0, log, command=command)


def shared_ipv4(qemu, kernel, build):
    fixtures = runpy.run_path(str(ROOT/"scripts/test-riscv64.py"))
    Guest = runpy.run_path(str(ROOT/"scripts/test-release-qemu.py"))["ReleaseGuest"]
    disk = build/"OurOS-QEMU-RV64-root.img"
    with socket.create_server(("127.0.0.1", 0)) as network:
        network.settimeout(15)
        command = [str(qemu), "-machine", "virt", "-cpu", "rv64,h=false", "-smp", "2", "-m", "128M",
                   "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", str(kernel),
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", f"if=none,id=boot,file={disk},format=raw,readonly=on",
                   "-device", "virtio-blk-device,drive=boot", "-device", "virtio-rng-device",
                   "-netdev", f"socket,id=lan,connect=127.0.0.1:{network.getsockname()[1]}",
                   "-device", "virtio-net-device,netdev=lan,mac=52:54:00:12:34:56"]
        with Guest(qemu, kernel, disk, 0, build/"rv64-ipv4-shared.log", command=command) as g:
            g.wait("OurOS: RV64 shared process, syscall and VFS core")
            g.wait("OurOS EL0 shell")
            with network.accept()[0] as peer:
                peer.settimeout(10)
                fixtures["net_check"](peer)
                g.send("run /boot/RVUDP.ELF")
                fixtures["udp_echo"](peer)
                g.wait("PASS: RV64 EL0 UDP payload and checksum verified.")
                g.wait(r"^child exit=0$")
                g.app("run /boot/RVTCP.ELF", "PASS: RV64 TCP loopback, numbered readiness, short read, half-close and cleanup.")
                g.expect("exit", "App resources restored; monitor ready.")
                g.wait("VirtIO-net PLIC interrupt acknowledged")
                if g.process.wait(timeout=10):
                    raise RuntimeError("RV64 shared IPv4 test did not shut down cleanly")
    print("PASS: shared RV64 IPv4, wire UDP, and TCP readiness and cleanup.")


def main(qemu, kernel, build, *, shared=False):
    cleanup = "App resources restored; monitor ready." if shared else "restored allocator baseline"
    with TemporaryDirectory(dir=build) as temp:
        work = Path(temp)
        context, ca = certificates(work)
        disk = work/"tls-boot.img"
        make_disk = runpy.run_path(str(ROOT/"scripts/image-riscv64.py"))["write_disk"]
        apps = [build/name for name in ("SHELL.ELF", "HTTPGET.ELF", "TCPSRV.ELF", "RVTCP.ELF")]
        make_disk(disk, build/"data-v5.bin", apps+[ca])
        with http_server() as plain, http_server(context) as secure:
            with guest(qemu, kernel, disk, build/"rv64-http.log") as g:
                if shared:
                    g.wait("OurOS: RV64 shared process, syscall and VFS core")
                g.wait("OurOS EL0 shell")
                g.app(f"run /boot/HTTPGET.ELF {GUEST_HOST} {plain} {NAME} /check",
                      r"^"+BODY.decode().strip()+r"$")
                g.app(f"run /boot/HTTPGET.ELF {GUEST_HOST} {secure} {NAME} /check 1 /boot/QTESTRCA.DER",
                      r"^"+BODY.decode().strip()+r"$", timeout=40)
                g.app(f"run /boot/HTTPGET.ELF {GUEST_HOST} {secure} wrong.fixture.test /check 1 /boot/QTESTRCA.DER",
                      r"^HTTPS certificate hostname rejected\.$", status=1, timeout=40)
                g.send("exit")
                if shared:
                    g.wait(cleanup)
                    g.wait("VirtIO-net PLIC interrupt acknowledged")
                else:
                    g.wait("VirtIO-net PLIC interrupt acknowledged")
                    g.wait("socket readiness parked on interrupts and deadlines")
                    g.wait(cleanup)
                assert g.process.wait(timeout=10)==0
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        with socket.socket() as refused:
            refused.bind(("127.0.0.1", 0))
            bad_port = refused.getsockname()[1]
            with guest(qemu, kernel, disk, build/"rv64-tcp-wire.log",
                       f",hostfwd=tcp:127.0.0.1:{port}-192.0.2.2:7000") as g:
                if shared:
                    g.wait("OurOS: RV64 shared process, syscall and VFS core")
                g.wait("OurOS EL0 shell")
                g.app(f"run /boot/RVTCP.ELF {bad_port}", "PASS: RV64 TCP connect failed on a closed port")
                g.expect("run /boot/TCPSRV.ELF 7000 10", "tcpsrv: listening on port 7000")
                payload = bytes(i%251 for i in range(1733))
                with socket.create_connection(("127.0.0.1", port), timeout=5) as stream:
                    stream.sendall(payload)
                    stream.shutdown(socket.SHUT_WR)
                    with stream.makefile("rb") as reply:
                        assert reply.read()==payload
                g.wait("PASS: tcpsrv echoed 1733 bytes and closed")
                g.wait(r"^child exit=0$")
                g.expect("exit", cleanup)
                assert g.process.wait(timeout=10)==0
    print("PASS: RV64 TCP wire echo and closed-port failure, HTTP and TLS body parity, and certificate hostname rejection.")


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("build", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--shared-ipv4", action="store_true", help="Run the shared-core IPv4 fixture")
    mode.add_argument("--shared", action="store_true", help="Qualify HTTP and TLS on the shared runtime")
    args = parser.parse_args()
    paths = [path.resolve(strict=True) for path in (args.qemu, args.kernel, args.build)]
    if args.shared_ipv4:
        shared_ipv4(*paths)
    else:
        main(*paths, shared=args.shared)
