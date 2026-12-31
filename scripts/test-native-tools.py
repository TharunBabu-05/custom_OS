"""Exercise the native development tools on a copied QEMU disk image."""

import argparse
from contextlib import closing
from datetime import datetime, timezone
import gzip
import hashlib
import http.client
from pathlib import Path
import queue
import re
import shutil
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import runpy


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/handoff-test"

FIXTURES = {
    "QTESTASM.BIN": r"""
.text
.global _start
_start:
 adr x2, data_value
 ldr w3, [x2]
 cmp w3, #7
 b.ne fail
 adr x2, scratch
 ldr w4, [x2]
 cbnz w4, fail
 str w3, [x2]
 adr x0, message
 mov x1, #12
 mov x8, #1
 svc #0
 mov x0, #0
 b done
fail:
 mov x0, #2
done:
 mov x8, #0
 svc #0
.rodata
message: .ascii "assembly-ok\n"
.data
data_value: .word 7
.bss
.balign 16
scratch: .zero 4
""".lstrip(),
    "QTESTUCC.BIN": """
int main(void) {
    int n = 0;
    int total = 0;
    while (n < 8) {
        total = total + square(n);
        n = n + 1;
    }
    if (total == 140 && (11 % 4) == 3 && square(2 + 1) == 9 && (1 || stop())) {
        if (putchar(88) != 88) { return 3; }
        putchar(10);
        puts("compiler-ok");
        return 0;
    }
    return 2;
}
int square(int value) { return value * value; }
int stop(void) { puts("short-circuit-broken"); return 0; }
""".lstrip(),
    "QTESTMK.BIN": (
        ".PHONY: all\n"
        "all: /data/make-a /data/make-b\n"
        "/data/make-a: /data/make-src\n"
        "\twrite /data/make-a make-a\n"
        "/data/make-b: /data/make-src\n"
        "\twrite /data/make-b make-b\n"
    ),
    "QTESTPKG.BIN": (
        "package devkit 1\n"
        "requires devlib 1\n"
        "file main.elf /data/compiled.elf\n"
        "file note.txt /data/make-src\n"
        "package devlib 1\n"
        "file library.txt /data/make-a\n"
    ),
    "QTESTOLD.BIN": "first\nmiddle\nold last",
    "QTESTNEW.BIN": "first\nmiddle\nnew last\n",
    "QTESTMCR.BIN": """
#define PLUS(x, y) ((x) + (y))
#define SCALE(x) PLUS((x), PLUS(2, 3))
#define ZERO() 0
#define KEEP(x) "x"
#define FEATURE_OFF 0x0
#define FEATURE FEATURE_OFF
#if FEATURE
#error disabled alias expanded as true
#elif !defined(MISSING_FEATURE)
#define TEST_SEED 1
#elif defined(FEATURE)
#error elif evaluated after a matching branch
#else
#error else selected after a matching branch
#endif
enum Size { BASE = (1 << 1), WIDTH = PLUS(BASE, 1), NEXT, MASK = (1 << NEXT) | WIDTH };
struct Point { int x; int y; };
struct Shape { struct Point corner[BASE]; int tail; char code; };
union Storage { long wide; int low; };
int frame(int seed) {
    int buffer[1536];
    union Storage value = { 5 };
    buffer[0] = seed;
    buffer[1535] = 41;
    value.low = buffer[0] + buffer[1535];
    if (value.wide == 42) { return buffer[1535]; }
    return 0;
}
int arguments(int a, int b, int c, int d, long e, int f, int g, int h) {
    return a + b + c + d + e + f + g + h == 36;
}
int main(void) {
    struct Shape shape = { { { SCALE(PLUS(1, 2)), NEXT }, { WIDTH } }, MASK };
    enum Size size = NEXT;
    char *label = KEEP(ignored);
    int values[PLUS(WIDTH, 1)] = { PLUS(2, 3), 9 };
    int indexed[6] = { [BASE + 1] = 7, 8, [1] = 2, [BASE + 1] = 9 };
    struct Shape selected = { .tail = 17, 65, .corner = {
        [1] = { .y = 11, .x = 13 }, [0] = { .x = 3, .y = 5 }, [0] = { .x = 2 }
    } };
    union Storage chosen = { .low = 24 };
    switch (size) {
    case WIDTH + 1:
        if (shape.corner[0].x == 8 && shape.corner[0].y == 4 && shape.corner[1].x == 3 &&
            shape.corner[1].y == 0 && shape.tail == 19 && shape.code == ZERO() &&
            values[0] == 5 && values[3] == 0 && *label == 'x' && frame(TEST_SEED) == 41 &&
            indexed[0] == 0 && indexed[1] == 2 && indexed[2] == 0 && indexed[3] == 9 &&
            indexed[4] == 8 && indexed[5] == 0 && selected.tail == 17 && selected.code == 65 &&
            selected.corner[0].x == 2 && selected.corner[0].y == 0 &&
            selected.corner[1].x == 13 && selected.corner[1].y == 11 && chosen.low == 24 &&
            arguments(1, 2, 3, 4, 5, 6, 7, 8)) {
            puts("typed-compiler-ok");
            return 0;
        }
    }
    return 2;
}
""".lstrip(),
    "QTESTMB.BIN": "#define PLUS(x,y) ((x)+(y))\nint main(void) { return PLUS(2); }\n",
    "QTESTP2.BIN": (
        "package devkit 2\n"
        "requires devlib 1\n"
        "file main.elf /data/typed.elf\n"
        "package devlib 1\n"
        "file library.txt /data/make-a\n"
    ),
    "QTESTPMU.BIN": (
        "package multi 1 aarch64\n"
        "requires devlib 1\n"
        "file main.elf /data/typed.elf\n"
        "package multi 1 x86_64\n"
        "file main.elf /boot/QTESTX64.BIN\n"
        "package multi 1 riscv64\n"
        "file main.elf /boot/QTESTRV6.BIN\n"
        "package devlib 1\n"
        "arch any\n"
        "file library.txt /data/make-a\n"
    ),
    "QTESTPMB.BIN": (
        "package bad 1 x86_64\n"
        "file main.elf /data/typed.elf\n"
    ),
    "QTESTPFN.BIN": (
        "package foreign 1 x86_64\n"
        "file main.elf /boot/QTESTX64.BIN\n"
    ),
}


def _elf_stub(machine):
    header = bytearray(64 + 56)
    header[:7] = b"\x7fELF\x02\x01\x01"
    struct.pack_into("<HHIQQQIHHHHHH", header, 16, 2, machine, 1, 0x40000000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    struct.pack_into("<IIQQQQQQ", header, 64, 1, 5, 0, 0x40000000, 0x40000000, 120, 120, 4096)
    return bytes(header)


def fixtures(directory):
    directory.mkdir(parents=True, exist_ok=True)
    for name,source in (("QTESTLN.BIN","user/runtime/ucc_number.c"),("QTESTLD.BIN","user/runtime/ucc_digit.c"),
                        ("QTESTLR.BIN","tests/ucc_selfhost.c")):
        data=(ROOT/source).read_bytes()
        if name=="QTESTLR.BIN":
            data=b"#define __OUROS_SELFHOST__\n"+data
        (directory/name).write_bytes(data)
    (directory/"QTESTLS.BIN").write_text(".text\n.global _start\n.extern lexical_check\n_start:\n"
                                     " bl lexical_check\n mov x8, #0\n svc #0\n",encoding="ascii")
    for name, data in FIXTURES.items():
        (directory / name).write_bytes(data.encode("ascii"))
    (directory / "QTESTX64.BIN").write_bytes(_elf_stub(62))
    (directory / "QTESTRV6.BIN").write_bytes(_elf_stub(243))
    bmp = (struct.pack("<2sIHHI", b"BM", 58, 0, 0, 54)
           + struct.pack("<IiiHHIIiiII", 40, 1, 1, 1, 24, 0, 4, 0, 0, 0, 0)
           + b"\x00\x60\xff\x00")
    (directory / "QTESTGUI.BIN").write_bytes(bmp)
    assembler = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-as.exe"))
    linker=assembler.with_name("aarch64-none-elf-ld.exe")
    strip=assembler.with_name("aarch64-none-elf-strip.exe")
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        work=Path(temporary)
        lib=work/"library.o"
        app=work/"application.o"
        asm=work/"fixture.s"
        asm.write_text(".text\n.global answer\n.type answer,%function\nanswer: mov w0,#42\nret\n")
        subprocess.run([assembler,"-o",lib,asm],check=True)
        asm.write_text(r"""
.section .text.start,"ax"
.global _start
_start:
 bl answer
 cmp w0,#42
 b.ne fail
 adr x0, success
 mov x1,#17
 mov x8,#1
 svc #0
 mov x8,#9
 svc #0
 cmp x0,#1
 b.ls done
 hold:
 mov x0,#1000
 mov x8,#15
 svc #0
 cbnz x0,fail
 b hold
done:
 mov w0,#0
 b finish
fail:
 mov w0,#1
finish:
 mov x8,#0
 svc #0
.section .rodata
success: .ascii "data-library-ok!\n"
""")
        subprocess.run([assembler,"-o",app,asm],check=True)
        common=["--hash-style=sysv","--build-id=none","-z","now","-z","max-page-size=4096"]
        pie_linker=ROOT/"user/runtime/user-pie.ld"
        dynamic_linker=work/"user-dynamic.ld"
        dynamic_linker.write_text(pie_linker.read_text().replace(
            "    dynamic PT_DYNAMIC FLAGS(6);",
            "    dynamic PT_DYNAMIC FLAGS(6);\n    interpreter PT_INTERP FLAGS(4);").replace(
            "    .hash :", "    .interp : { *(.interp) } :ro :interpreter\n    .hash :"))
        library=directory/"QTESTDSO.BIN"
        executable=directory/"QTESTDYN.BIN"
        subprocess.run([linker,"-shared","-soname","TEST.SO","-e","0",*common,"-T",pie_linker,
                        "-o",library,lib],check=True)
        subprocess.run([linker,"-pie","-dynamic-linker","/boot/LD-OUROS.SO",*common,"-T",dynamic_linker,
                        "-o",executable,app,library],check=True)
        subprocess.run([strip,"--strip-all",library,executable],check=True)


class Guest:
    def __init__(self, qemu, kernel, disk, port, log, *, netdev=None, mac=None, append="ouros.startup=monitor"):
        self.log = log
        self.output = queue.Queue()
        self.lines = []
        self.stderr = log.with_suffix(".stderr.log").open("wb")
        command = [
            str(qemu), "-machine", "virt-9.2,virtualization=on,secure=off",
            "-cpu", "cortex-a76", "-accel", "tcg", "-m", "128", "-smp", "1",
            "-display", "none", "-monitor", "none", "-serial", "stdio",
            "-kernel", str(kernel), "-append", append,
            "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
            "-device", "virtio-net-device,netdev=lan" + (f",mac={mac}" if mac else ""),
            "-netdev", netdev or f"user,id=lan,hostfwd=tcp:127.0.0.1:{port}-:7018",
            "-device", "qemu-xhci,id=xhci,p3=0",
            "-drive", f"file={disk},if=none,format=raw,id=disk",
            "-device", "usb-storage,bus=xhci.0,drive=disk",
        ]
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr)
        self.capture_thread = threading.Thread(target=self.capture, daemon=True)
        self.capture_thread.start()

    def capture(self):
        for line in self.process.stdout:
            self.output.put(line.decode("utf-8", errors="replace").rstrip("\r\n"))
        self.output.put(None)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(timeout=10)
        self.capture_thread.join(timeout=3)
        while not self.output.empty():
            line = self.output.get_nowait()
            if line is not None:
                self.lines.append(line)
        self.log.write_text("\n".join(self.lines) + "\n", encoding="utf-8")
        self.stderr.close()
        self.process.stdin.close()
        self.process.stdout.close()

    def wait(self, pattern, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.output.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            self.lines.append(line)
            match = re.search(pattern, line)
            if match:
                return match
        raise RuntimeError(f"Missing {pattern!r}. See {self.log}\n" + "\n".join(self.lines[-12:]))

    def send(self, line):
        for byte in (line + "\r\n").encode("ascii"):
            self.process.stdin.write(bytes([byte]))
            self.process.stdin.flush()
            time.sleep(0.008)

    def expect(self, command, pattern, timeout=30):
        self.send(command)
        return self.wait(pattern, timeout)

    def app(self, command, pattern=None, status=0, timeout=30):
        self.send(command)
        result = self.wait(pattern, timeout) if pattern else None
        self.wait(rf"^child exit={status}$", timeout)
        return result

    def boot(self, net=False):
        self.wait("Kernel monitor ready", 60)
        time.sleep(0.5)
        self.expect("storageinit", "/boot: FAT32", 45)
        self.expect("datainit", "/data: OurOS")
        self.expect("irqinit", "GICv2 initialization: ok")
        self.expect("timerstart", "Periodic physical timer started")
        if net:
            self.expect("qnet up", "virtio-net DHCP started")
            for _ in range(30):
                state = self.expect("qnet", r"virtio-net (ready|down) address=([0-9.]+)")
                if state.groups() == ("ready", "10.0.2.15"):
                    break
                time.sleep(1)
            else:
                raise RuntimeError("QEMU networking did not acquire its lease")

    def shell(self):
        self.expect("appshell", "OurOS EL0 shell")

    def monitor(self):
        self.expect("exit", "App resources restored")


def check_compilers(guest):
    guest.app("uasm /boot/QTESTASM.BIN -o /data/assembled.elf")
    guest.app("run /data/assembled.elf", r"^assembly-ok$")
    guest.app("ucc /boot/QTESTUCC.BIN -o /data/compiled.elf")
    guest.app("run /data/compiled.elf", r"^compiler-ok$")
    guest.app("ucc /boot/QTESTMCR.BIN -o /data/typed.elf")
    guest.app("run /data/typed.elf", r"^typed-compiler-ok$")
    guest.app("ucc /boot/QTESTMCR.BIN -o /data/typed-copy.elf")
    guest.app("cmp /data/typed.elf /data/typed-copy.elf")
    guest.send("rm /data/typed-copy.elf")
    guest.app("ucc /boot/QTESTMB.BIN -o /data/typed.elf", r"macro argument count", status=1)
    guest.app("run /data/typed.elf", r"^typed-compiler-ok$")
    guest.app("ucc /boot/QTESTASM.BIN -o /data/compiled.elf", r"ucc: line", status=1)
    guest.app("run /data/compiled.elf", r"^compiler-ok$")
    if "short-circuit-broken" in guest.lines:
        raise RuntimeError("The generated C program evaluated the right-hand side of ||")
    print("PASS: native assembly and compilation, segmented data/BSS, control flow, calls, and failed-output preservation.", flush=True)


def check_user_tools(guest):
    guest.send("mkdir /tmp/tool431")
    guest.send("mkdir /tmp/tool431/sub")
    guest.app("echo banana > /tmp/tool431/one.txt")
    guest.app("echo apple >> /tmp/tool431/one.txt")
    guest.app("echo apple >> /tmp/tool431/one.txt")
    guest.app("echo berry >> /tmp/tool431/one.txt")
    guest.app("find /tmp/tool431 -type f -name '*.txt'", r"^/tmp/tool431/one.txt$")
    guest.app("find /tmp/tool431 -type d -name sub", r"^/tmp/tool431/sub$")
    guest.app("find /tmp/tool431 -type x", "Usage: find", status=2)
    guest.app("wc -l /tmp/tool431/one.txt", r"^4$")
    guest.app("wc -wc /tmp/tool431/one.txt", r"^4 25$")
    guest.app("sort -u /tmp/tool431/one.txt > /tmp/sorted431")
    guest.app("wc -l /tmp/sorted431", r"^3$")
    guest.app("sort -r -u /tmp/tool431/one.txt > /tmp/reverse431")
    guest.app("head -n 1 /tmp/reverse431", r"^berry$")
    guest.app("uniq -c -d /tmp/tool431/one.txt", r"^2 apple$")
    guest.app("uniq -u /tmp/tool431/one.txt > /tmp/single431")
    guest.app("wc -l /tmp/single431", r"^2$")
    guest.app("echo a:b:c > /tmp/fields431")
    guest.app("echo plain >> /tmp/fields431")
    guest.app("cut -s -d : -f 2 /tmp/fields431 > /tmp/cut431")
    guest.app("wc -l /tmp/cut431", r"^1$")
    guest.expect("cat /tmp/cut431", r"^b$")
    guest.app("tar create /tmp/tool431 > /tmp/tree431")
    guest.app("tar verify /tmp/tree431", "tar: valid ustar archive")
    guest.app("tar compare /tmp/tree431 /tmp/tool431")
    for path in ("/tmp/tree431", "/tmp/cut431", "/tmp/fields431", "/tmp/single431",
                 "/tmp/sorted431", "/tmp/reverse431", "/tmp/tool431/one.txt"):
        guest.send(f"rm {path}")
    guest.send("rmdir /tmp/tool431/sub")
    guest.send("rmdir /tmp/tool431")
    print("PASS: typed file search, selective counts, unique sort, duplicate filters and archive tree comparison.", flush=True)


def check_gui(guest):
    guest.expect("bg 12 /boot/GUICOMP.ELF check", "guicomp: ready")
    guest.expect("bg 10 /boot/IMGVIEW.ELF --gui-check /boot/QTESTGUI.BIN", "PASS: typed GUI clipboard round trip and bounded copy.")
    guest.wait("imgview: window displayed")
    guest.expect("bg 10 /boot/UFM.ELF --gui-check /boot", "ufm: window displayed")
    guest.expect("waitall", "PASS: two GUI clients shared surfaces and closed cleanly.")
    guest.wait(r"job pid=\d+ exit=0")
    print("PASS: concurrent EL0 image and file-browser clients with shared GUI surfaces and clipboard.", flush=True)


def check_shared_libraries(guest):
    guest.app("run /boot/DYNCHK.ELF", "PASS: dynamic interpreter")
    guest.send("cp /boot/QTESTDYN.BIN /data/dynapp.elf")
    guest.expect("run /data/dynapp.elf", "ELF rejected: dynamic linking failed")
    guest.send("mkdir /data/lib")
    guest.send("cp /boot/QTESTDSO.BIN /data/lib/TEST.SO")
    guest.app("run /data/dynapp.elf", r"^data-library-ok!$")
    guest.monitor()
    guest.expect("svc start -n dynone /data/dynapp.elf hold", "Service started")
    guest.expect("svc start -n dyntwo /data/dynapp.elf hold", "Service started")
    guest.expect("svc status dynone", "active=yes")
    guest.expect("svc status dyntwo", "active=yes")
    guest.send("elfshare")
    shared = guest.wait(r"ELF shared object pages=(\d+) refs=(\d+)")
    assert int(shared.group(2)) > int(shared.group(1)) > 0, shared.string
    guest.expect("svc stop dynone", "cleanup=ok")
    guest.expect("svc stop dyntwo", "cleanup=ok")
    guest.expect("elfshare", "ELF shared object pages=0 refs=0")
    print("PASS: /boot/lib and /data/lib resolution, physical library page sharing and cleanup.", flush=True)
    guest.shell()


def check_build_tools(guest):
    guest.send("cp /boot/QTESTMK.BIN /data/Makefile")
    guest.send("echo initial-input > /data/make-src")
    guest.wait(r"^child exit=0$")
    build = "umake -f /data/Makefile -j 2"
    guest.app(build, r"umake: complete, peak jobs=2")
    guest.app(build, r"umake: complete, peak jobs=0")
    guest.app("echo changed-input >> /data/make-src")
    guest.app(build, r"umake: complete, peak jobs=2")
    guest.send("cp /boot/QTESTOLD.BIN /data/before.txt")
    guest.app("diff /data/before.txt /boot/QTESTNEW.BIN > /data/edit.diff", status=1)
    guest.app("patch /data/before.txt /data/edit.diff")
    guest.app("cmp /data/before.txt /boot/QTESTNEW.BIN")
    guest.app("patch /data/before.txt /data/edit.diff", "malformed diff or context mismatch", status=1)
    guest.app("cmp /data/before.txt /boot/QTESTNEW.BIN")
    print("PASS: parallel recipes, incremental builds and rebuilds, unified diff, and atomic patch rejection.", flush=True)


def check_lexer_selfhost(guest):
    guest.app("uasm -c /boot/QTESTLS.BIN -o /data/lex-start.o")
    for generation in (1,2):
        for part,suffix in (("num","N"),("dig","D"),("run","R")):
            guest.app(f"ucc -c /boot/QTESTL{suffix}.BIN -o /data/lex-{part}{generation}.o")
        objects=" ".join(f"/data/lex-{part}{generation}.o" for part in ("num","dig","run"))
        guest.app(f"uld -o /data/lex{generation}.elf /data/lex-start.o {objects}")
        guest.app(f"run /data/lex{generation}.elf")
    guest.app("cmp /data/lex1.elf /data/lex2.elf")
    for generation in (1,2):
        for part in ("num","dig","run"):
            guest.expect(f"rm /data/lex-{part}{generation}.o && echo removed",r"^removed$")
        guest.expect(f"rm /data/lex{generation}.elf && echo removed",r"^removed$")
    guest.expect("rm /data/lex-start.o && echo removed",r"^removed$")
    print("PASS: UCC rebuilt its numeric lexer from multiple translation units with identical executables.",flush=True)


def check_database(guest):
    guest.expect("ukv /data/check.kv", "ukv: transaction shell")
    # The banner precedes the child's first readline and terminal handoff.
    time.sleep(0.25)
    guest.expect("begin", r"ukv> begin")
    for i in range(11):
        guest.send(f"put key{i:02} value-{i}")
    guest.expect("commit", "ukv: committed generation 1")
    guest.send("begin")
    guest.send("put key00 discarded")
    guest.send("rollback")
    guest.expect("get key00", r"^value-0$")
    guest.expect("quit", r"^child exit=0$")
    guest.app("ukv /data/check.kv get key10", r"^value-10$")

class TlsFixtureServer:
    def __init__(self, guest):
        self.routes = {}
        self.errors = []
        self._stop = threading.Event()
        self.signer = runpy.run_path(str(ROOT / "scripts/sign-elf.py"))
        self.openssl = self.signer["find_openssl"]()
        self._temp = tempfile.TemporaryDirectory(dir=BUILD)
        self.folder = Path(self._temp.name)
        key, cert, config = (self.folder / name for name in ("key.pem", "cert.pem", "cert.cnf"))
        config.write_text(
            "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=server\n"
            "[dn]\nCN=demo.ouros.test\n[server]\n"
            "subjectKeyIdentifier=none\nauthorityKeyIdentifier=none\n"
            "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
            "extendedKeyUsage=serverAuth\nsubjectAltName=DNS:demo.ouros.test\n",
            encoding="ascii",
        )
        subprocess.run([self.openssl, "req", "-new", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-days", "2", "-config", config, "-keyout", key, "-out", cert],
                       check=True, capture_output=True)
        self.key = key
        self.public = self.signer["public_key"](self.openssl, key)
        self.pin = hashlib.sha256(self.public).hexdigest()
        certificate = ssl.PEM_cert_to_DER_cert(cert.read_text(encoding="ascii"))
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.minimum_version = self.context.maximum_version = ssl.TLSVersion.TLSv1_3
        self.context.num_tickets = 0
        self.context.load_cert_chain(cert, key)
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.settimeout(0.5)
        self.listener.listen(4)
        self.port = self.listener.getsockname()[1]
        guest.monitor()
        utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        guest.expect(f"utc set {utc}", "UTC")
        guest.expect("trustadd " + hashlib.sha256(certificate).hexdigest(), "Anchor enrolled")
        guest.shell()
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def _serve(self):
        while not self._stop.is_set():
            try:
                stream, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError as error:
                if not self._stop.is_set():
                    self.errors.append(error)
                break
            with stream:
                try:
                    stream.settimeout(25)
                    with self.context.wrap_socket(stream, server_side=True) as tls:
                        request = b""
                        while b"\r\n\r\n" not in request and len(request) < 2048:
                            block = tls.recv(2048)
                            if not block:
                                break
                            request += block
                        first = request.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
                        parts = first.split(" ")
                        path = parts[1] if len(parts) == 3 and parts[0] == "GET" else ""
                        payload = self.routes.get(path)
                        if payload is None:
                            tls.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                            self.errors.append(AssertionError(f"Unexpected TLS request {first!r}"))
                        else:
                            tls.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {len(payload)}\r\n\r\n".encode() + payload)
                        try:
                            tls.unwrap()
                        except (ssl.SSLEOFError, ConnectionResetError):
                            pass
                except (OSError, AssertionError) as error:
                    self.errors.append(error)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        self._stop.set()
        self.listener.close()
        self._thread.join(timeout=10)
        self._temp.cleanup()
        assert not self._thread.is_alive() and not self.errors, self.errors


def download_index(guest, catalog, tls):
    message = b"OUROSIX1" + struct.pack("<Q", len(catalog)) + hashlib.sha256(catalog).digest() + tls.public
    der = tls.signer["openssl"](tls.openssl, "dgst", "-sha256", "-sign", str(tls.key), data=message)
    tls.routes["/INDEX.SIG"] = message + tls.signer["signature_octets"](der)
    guest.app(f"pkgget 10.0.2.2 {tls.port} {hashlib.sha256(tls.routes['/INDEX.SIG']).hexdigest()} INDEX.SIG",
              "PASS: HTTPS package index downloaded", timeout=40)
    return tls.pin


def check_multiarch_discovery(guest, port, pin, tls):
    for path in ("/data/devkit.opkg", "/data/devkit2.opkg", "/data/INDEX.SIG", "/data/INDEX2.SIG"):
        guest.send(f"rm {path}")
    guest.shell()
    guest.send("run -t 90 /boot/PKGBUILD.ELF build /boot/QTESTPMU.BIN /tmp/sign /data/multi.opkg")
    multi_pin = guest.wait(r"^pkgtrust ([0-9a-f]{64})$", 90).group(1)
    if multi_pin != pin:
        raise RuntimeError("Unexpected signing pin for multi-arch package")
    multi_sha = guest.wait(r"^SHA-256 ([0-9a-f]{64})$").group(1)
    guest.wait(r"pkgbuild: signed 4 release\(s\)")
    guest.wait(r"^child exit=0$")
    guest.app("pkgbuild inspect /data/multi.opkg", r"OUROSRP2 4 release\(s\)")
    for expected_line in ("  multi 1 aarch64", "  multi 1 x86_64", "  multi 1 riscv64", "  devlib 1 any"):
        if expected_line not in guest.lines:
            raise RuntimeError(f"Missing {expected_line!r} in pkgbuild inspect output")
    guest.app("pkgbuild build /boot/QTESTPMB.BIN /tmp/sign /data/bad.opkg",
              "main.elf machine mismatches declared arch", status=1)
    guest.app("run -t 90 /boot/PKGBUILD.ELF build /boot/QTESTPFN.BIN /tmp/sign /data/x64only.opkg",
              r"pkgbuild: signed 1 release\(s\)")
    guest.app("pkgbuild discover /tmp/sign /data/DISCOVER.SIG x86_64:/x64only.opkg:/data/x64only.opkg aarch64:/multi.opkg:/data/multi.opkg",
              r"^DISCOVER\.SIG SHA-256 [0-9a-f]{64}$")
    guest.expect("bg 30 /boot/PKGBUILD.ELF serve 7018 /data/DISCOVER.SIG /data/multi.opkg",
                 "pkgbuild: serving /DISCOVER.SIG", 60)
    with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=10)) as client:
        client.request("GET", "/DISCOVER.SIG")
        disc_resp = client.getresponse()
        disc_body = disc_resp.read()
        if disc_resp.status != 200 or disc_body[:9] != b"OUROSIX2\x02":
            raise RuntimeError("Served discovery index did not match OUROSIX2")
    with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=10)) as client:
        client.request("GET", "/multi.opkg")
        multi_resp = client.getresponse()
        multi_body = multi_resp.read()
        if multi_resp.status != 200 or hashlib.sha256(multi_body).hexdigest() != multi_sha:
            raise RuntimeError("Served multi-arch catalog did not match SHA-256")
    if gzip.decompress(multi_body)[:9] != b"OUROSRP2\x04":
        raise RuntimeError("Served multi-arch catalog header mismatch")
    guest.expect("waitall", r"job pid=\d+ exit=0")
    guest.send("rm /data/DISCOVER.SIG")
    guest.send("rm /data/multi.opkg")

    repo_mod = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
    arm_path = tls.folder / "arm64.opkg"
    arm_path.write_bytes(multi_body)
    x64_path = tls.folder / "x64.opr"
    (tls.folder / "x64.elf").write_bytes(_elf_stub(62))
    (tls.folder / "x64.json").write_text(
        '{"packages":[{"name":"foreign","version":"1","arch":"x86_64","files":{"main.elf":"x64.elf"}}]}',
        encoding="utf-8",
    )
    x64_opr, _ = repo_mod["build"](tls.folder / "x64.json", tls.key, tls.openssl)
    x64_path.write_bytes(x64_opr)
    (tls.folder / "any.txt").write_text("any-data-ok", encoding="ascii")
    (tls.folder / "any.json").write_text(
        '{"packages":[{"name":"anypkg","version":"1","arch":"any","files":{"note.txt":"any.txt"}}]}',
        encoding="utf-8",
    )
    any_opr, _ = repo_mod["build"](tls.folder / "any.json", tls.key, tls.openssl, force_v2=True)
    any_path = tls.folder / "any.opr"
    any_path.write_bytes(any_opr)

    foreign_sig, _ = repo_mod["build_discovery"](
        [f"x86_64:/x64.opr:{x64_path}", f"riscv64:/rv64.opr:{x64_path}"], tls.key, tls.openssl
    )
    discover_sig, _ = repo_mod["build_discovery"](
        [f"x86_64:/x64.opr:{x64_path}", f"any:/anydata.OPR:{any_path}", f"aarch64:/arm64.opkg:{arm_path}"],
        tls.key, tls.openssl,
    )
    any_sig, _ = repo_mod["build_discovery"](
        [f"x86_64:/x64.opr:{x64_path}", f"any:/anydata.OPR:{any_path}"], tls.key, tls.openssl
    )
    tls.routes.update({
        "/FOREIGN.SIG": foreign_sig,
        "/DISCOVER.SIG": discover_sig,
        "/ANY.SIG": any_sig,
        "/arm64.opkg": multi_body,
        "/anydata.OPR": any_opr,
        "/x64.opr": x64_opr,
    })
    guest.app(f"pkgget discover 10.0.2.2 {tls.port} {tls.pin} /FOREIGN.SIG",
              "No compatible catalog for host architecture", status=1, timeout=40)
    guest.app(f"pkgget discover 10.0.2.2 {tls.port} {tls.pin} /DISCOVER.SIG multi.opkg",
              "PASS: HTTPS repository SHA-256 verified. Saved /data/multi.opkg", timeout=40)
    if not any(re.match(r"^SELECTED [0-9a-f]{64} aarch64 /arm64\.opkg$", line) for line in guest.lines):
        raise RuntimeError("Discovery did not select host aarch64 catalog over any")
    guest.app(f"pkgget discover 10.0.2.2 {tls.port} {tls.pin} /ANY.SIG anycat.OPR",
              "PASS: HTTPS repository SHA-256 verified. Saved /data/anycat.OPR", timeout=40)
    if not any(re.match(r"^SELECTED [0-9a-f]{64} any /anydata\.OPR$", line) for line in guest.lines):
        raise RuntimeError("Discovery did not fall back to arch=any catalog")
    guest.send("rm /data/DISCOVER.SIG")
    guest.app(f"pkgget 10.0.2.2 {tls.port} {hashlib.sha256(discover_sig).hexdigest()} DISCOVER.SIG",
              "PASS: HTTPS package index downloaded", timeout=40)
    guest.app(f"pkgget 10.0.2.2 {tls.port} {hashlib.sha256(x64_opr).hexdigest()} x64.OPR /x64.opr",
              "PASS: HTTPS repository SHA-256 verified. Saved /data/x64.OPR", timeout=40)

    guest.monitor()
    guest.expect(f"pkgtrust {tls.pin}", "Package signing key pinned")
    guest.expect(f"pkgtrust add {pin}", "Package signing key pinned")
    guest.expect("pkglist /data/multi.opkg", r"^multi 1 aarch64$")
    guest.wait(r"^devlib 1 any$")
    guest.expect("pkginstall /data/x64only.opkg foreign 1", "Package operation failed: unsupported filesystem format")
    guest.expect("pkginstall /data/x64only.opkg foreign 1 /data/DISCOVER.SIG",
                 "Package operation failed: corrupt filesystem")
    guest.expect("pkginstall /data/x64.OPR foreign 1 /data/DISCOVER.SIG",
                 "Package operation failed: unsupported filesystem format")
    guest.expect("pkginstall /data/anycat.OPR anypkg 1 /data/DISCOVER.SIG", "Package operation failed")
    guest.expect("pkginstall /data/multi.opkg multi 1 /data/DISCOVER.SIG", "Package ready multi 1", 60)
    guest.expect("pkgstart multi", r"^typed-compiler-ok$")
    guest.expect("pkgremove multi", "Package removed multi")
    for path in ("/data/multi.opkg", "/data/anycat.OPR", "/data/x64only.opkg", "/data/x64.OPR", "/data/DISCOVER.SIG"):
        guest.send(f"rm {path}")
    print("PASS: multi-arch OUROSRP2 build/inspect, OUROSIX2 discovery, host arch selection, and verification.",
          flush=True)


def check_package(guest, port):
    with TlsFixtureServer(guest) as tls:
        guest.app("pkgbuild keygen /tmp/sign")
        guest.app("pkgbuild keygen /tmp/sign", "pkgbuild: keygen failed", status=1)
        guest.send("run -t 90 /boot/PKGBUILD.ELF build /boot/QTESTPKG.BIN /tmp/sign /data/devkit.opkg")
        pin = guest.wait(r"^pkgtrust ([0-9a-f]{64})$", 90).group(1)
        expected = guest.wait(r"^SHA-256 ([0-9a-f]{64})$").group(1)
        guest.wait(r"pkgbuild: signed 2 release\(s\)")
        guest.wait(r"^child exit=0$")
        guest.expect("bg 30 /boot/PKGBUILD.ELF serve 7018 /data/devkit.opkg", "pkgbuild: serving /devkit.opkg", 60)
        with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=10)) as client:
            client.request("GET", "/devkit.opkg")
            response = client.getresponse()
            body = response.read()
            if response.status != 200 or hashlib.sha256(body).hexdigest() != expected:
                raise RuntimeError("The served package did not match the signed build output")
        raw = gzip.decompress(body)
        if raw[:9] != b"OUROSRP1\x02" or hashlib.sha256(raw[16:80]).hexdigest() != pin:
            raise RuntimeError("The served archive did not contain the expected repository identity")
        guest.expect("waitall", r"job pid=\d+ exit=0")
        index_pin = download_index(guest, body, tls)
        guest.app("pkgbuild keygen /tmp/sign2")
        guest.send("run -t 90 /boot/PKGBUILD.ELF build /boot/QTESTP2.BIN /tmp/sign2 /data/devkit2.opkg")
        replacement = guest.wait(r"^pkgtrust ([0-9a-f]{64})$", 90).group(1)
        guest.wait(r"^child exit=0$")
        guest.app("pkgbuild index /data/devkit2.opkg /tmp/sign2 /data/INDEX2.SIG")
        guest.send("cp /data/INDEX2.SIG /data/BAD.SIG")
        guest.monitor()
        guest.expect("pkgtrust " + "0" * 64, "Package signing key pinned")
        install = "pkginstall /data/devkit.opkg devkit 1 /data/INDEX.SIG"
        guest.expect(install, "Package operation failed")
        guest.expect("pkgtrust " + pin, "Package signing key pinned")
        guest.expect(install, "Package operation failed")
        guest.expect("pkgtrust add " + index_pin, "Package signing key pinned")
        guest.expect(install, "Package ready devkit 1", 60)
        upgrade = "pkginstall /data/devkit2.opkg devkit 2 /data/INDEX2.SIG"
        guest.expect(upgrade, "Package operation failed")
        guest.expect("pkglist", r"^devkit 1$")
        guest.expect("pkgtrust add " + replacement, "Package signing key pinned")
        guest.expect("pkginstall /data/devkit2.opkg devkit 2 /data/INDEX.SIG", "Package operation failed")
        guest.expect("pkglist", r"^devkit 1$")
        handle = guest.expect("fopen /data/BAD.SIG rw", r"Opened handle=(\d+)").group(1)
        guest.expect(f"fseek {handle} 112 set", "File offset=112")
        guest.expect(f"fwrite {handle} " + "!" * 32, "Written bytes=32")
        guest.expect(f"fclose {handle}", "File closed")
        guest.expect("pkginstall /data/devkit2.opkg devkit 2 /data/BAD.SIG", "Package operation failed")
        guest.expect("pkglist", r"^devkit 1$")
        guest.send("rm /data/BAD.SIG")
        guest.expect(upgrade, "Package ready devkit 2", 60)
        guest.expect("pkgtrust drop " + pin, "Package signing key removed")
        guest.expect(install, "Package operation failed")
        guest.expect("pkgstart devkit", r"^typed-compiler-ok$")
        guest.expect("pkglist", r"^devlib 1$")
        print("PASS: signed index binding, old/new signing pins, failure rollback, and installed upgrade.", flush=True)
        # Reclaim devkit's inactive rollback slot and downloaded bundles so the 32-node v5 /data volume fits multi-arch discovery.
        guest.expect("pkgprune devkit", "Inactive package slot reclaimed")
        for path in ("/data/devkit.opkg", "/data/devkit2.opkg", "/data/INDEX.SIG", "/data/INDEX2.SIG"):
            guest.send(f"rm {path}")
        check_multiarch_discovery(guest, port, pin, tls)


def first_boot(guest, port):
    guest.boot(net=True)
    guest.shell()
    check_user_tools(guest)
    check_compilers(guest)
    check_gui(guest)
    check_shared_libraries(guest)
    check_build_tools(guest)
    check_lexer_selfhost(guest)
    check_database(guest)
    check_package(guest, port)
    guest.shell()
    guest.expect("ukv /data/check.kv", "ukv: transaction shell")
    time.sleep(0.25)
    guest.expect("begin", r"ukv> begin")
    guest.send("del key00")
    guest.expect("get key00", "ukv: key not found")
    # Leave the transaction active and terminate the VM without a guest shutdown.


def self_hosting(guest):
    guest.boot()
    guest.shell()
    guest.expect("ls /boot/sdk", r"LIBUOS\.A")
    guest.send("cp /boot/sdk/makefile.txt /data/sdk.mk")
    guest.app("umake -f /data/sdk.mk -j 2", "umake: complete", timeout=60)
    guest.app("run /data/sdk.elf", r"^Native SDK build OK$")
    guest.app("umake -f /data/sdk.mk -j 2", "peak jobs=0")
    print("PASS: on-device compilation, assembly, archive linking, and incremental rebuild.", flush=True)

    guest.send("mkdir /data/repo")
    guest.send("cd /data/repo")
    guest.app("ugit init", "Repository initialized")
    guest.app("echo first > main.c")
    guest.app("ugit add main.c", "staged main.c")
    first = guest.app('ugit commit -m "first snapshot"', r"^commit ([0-9a-f]{64}) first snapshot$").group(1)
    guest.send("rm main.c")
    guest.app("echo second > main.c")
    guest.app("ugit diff main.c", r"^\+second$")
    guest.expect("bg 12 /boot/GUICOMP.ELF check", r"guicomp: ready$")
    guest.expect("bg 10 /boot/UGIT.ELF gui-diff main.c", r"ugit: diff window displayed$")
    guest.expect("stopall", r"^job pid=\d+ exit=130$")
    guest.expect("jobs", r"^No background job\.$")
    guest.app("ugit add main.c", "staged main.c")
    guest.app("ugit diff", r"^\+second$")
    guest.app('ugit commit -m "second snapshot"', r"^commit [0-9a-f]{64} second snapshot$")
    guest.app("ugit log", rf"^commit {first} first snapshot$")
    guest.app(f"ugit checkout {first[:8]} main.c", "restored main.c")
    guest.expect("cat main.c", r"^first$")
    guest.app("ugit checkout HEAD", "restored main.c")
    guest.expect("cat main.c", r"^second$")
    guest.send("rm main.c")
    guest.app("echo unstaged > main.c")
    guest.app("ugit checkout HEAD", "checkout would overwrite local changes", status=1)
    guest.app("ugit add -d main.c", "staged main.c")
    guest.app("ugit diff", r"^-second$")
    guest.app('ugit commit -m "remove file"', r"^commit [0-9a-f]{64} remove file$")
    guest.app("ugit checkout HEAD main.c", "file does not exist in that revision", status=1)
    print("PASS: version-control index, checksummed history, diff, restore, and dirty-file refusal.", flush=True)

    guest.app("echo int > /tmp/first.c")
    guest.app("echo ret > /tmp/second.s")
    guest.send("edit /tmp/first.c /tmp/second.s")
    guest.wait(r"\[35mint")

    def keys(data):
        for key in data:
            guest.process.stdin.write(bytes([key]))
            guest.process.stdin.flush()
            time.sleep(0.08)

    keys(b"\x0e")
    guest.wait(r"\[35mret")
    keys(b"X\x1a\x13\x10")
    guest.wait(r"\[35mint")
    keys(b"\x12int\nlong\n\x1a\x19\x13\x11")
    guest.wait(r"child exit=0$")
    guest.expect("cat /tmp/first.c", r"^long$")
    guest.expect("cat /tmp/second.s", r"^ret$")
    guest.monitor()
    guest.expect("fileinfo", "Open files: 0/")
    print("PASS: editor tab switching, syntax colors, undo/redo, incremental replace, and save.", flush=True)


def run_self_hosting(qemu, kernel, image):
    BUILD.mkdir(parents=True, exist_ok=True)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix="self-hosting-", dir=BUILD) as temp:
        scratch = Path(temp) / "scratch.img"
        shutil.copyfile(image, scratch)
        with Guest(qemu, kernel, scratch, port, BUILD / "self-hosting.log") as guest:
            self_hosting(guest)


def run_zlib(qemu, kernel, image):
    BUILD.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="zlib-port-", dir=BUILD) as temp:
        scratch = Path(temp) / "scratch.img"
        shutil.copyfile(image, scratch)
        for first in (True, False):
            with Guest(qemu, kernel, scratch, 0, BUILD / f"zlib-port-{first}.log") as guest:
                guest.boot()
                guest.shell()
                if first:
                    guest.app("run -t 30 /boot/ZEXAMPLE.ELF /data/zexample.gz", r"^zlib version 1\.4 ", timeout=40)
                guest.app("hexdump -n 3 /data/zexample.gz", r"1f 8b 08")
                if not first:
                    guest.app("/boot/COMPRESS.ELF gunzip /data/zexample.gz > /tmp/zexample.txt")
                    guest.expect("cat /tmp/zexample.txt", r"^hello, hello!")
                guest.monitor()
                guest.expect("fileinfo", "Open files: 0/16")
                guest.expect("poweroff", "Poweroff: storage synchronized and idle")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("zlib test guest did not shut down cleanly")
    print("PASS: upstream zlib example with dynamic libc; native gunzip read its output after a QEMU restart.")


def run(qemu, kernel, image):
    BUILD.mkdir(parents=True, exist_ok=True)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").digest()
    with tempfile.TemporaryDirectory(prefix="native-tools-", dir=BUILD) as temp:
        scratch = Path(temp) / "scratch.img"
        shutil.copyfile(image, scratch)
        with Guest(qemu, kernel, scratch, port, BUILD / "native-tools.log") as guest:
            first_boot(guest, port)
        with Guest(qemu, kernel, scratch, port, BUILD / "native-tools-reopen.log") as guest:
            guest.boot()
            guest.shell()
            guest.app("ukv /data/check.kv get key00", r"^value-0$")
            guest.app("ukv /data/check.kv get key10", r"^value-10$")
            guest.app("ukv /data/check.kv del key00", "ukv: committed generation 2")
            guest.app("ukv /data/check.kv get key00", "ukv: key not found", status=1)
            guest.monitor()
            guest.expect("fileinfo", "Open files: 0/16")
            guest.expect("poweroff", "Poweroff: storage synchronized and idle")
            if guest.process.wait(timeout=10):
                raise RuntimeError("QEMU did not exit cleanly")
    with image.open("rb") as source:
        if hashlib.file_digest(source, "sha256").digest() != before:
            raise RuntimeError("The source disk image changed")
    print("PASS: multileaf database commit, rollback, restart with an open transaction, and cleanup.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--fixtures", type=Path, help="Write the boot fixtures to a staging directory")
    mode.add_argument("--image", type=Path, help="Test a writable v5 image built with the boot fixtures")
    suite = parser.add_mutually_exclusive_group()
    suite.add_argument("--self-hosting", action="store_true", help="Test the SDK, ugit and full-screen editor")
    suite.add_argument("--zlib", action="store_true", help="Test the upstream zlib example on a -ZlibPort image")
    parser.add_argument("--kernel", type=Path, default=BUILD / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=ROOT / ".dist/qemu/qemu-system-aarch64.exe")
    args = parser.parse_args()
    if args.fixtures:
        fixtures(args.fixtures)
    else:
        verify = run_zlib if args.zlib else run_self_hosting if args.self_hosting else run
        verify(args.qemu.resolve(strict=True), args.kernel.resolve(strict=True), args.image.resolve(strict=True))
