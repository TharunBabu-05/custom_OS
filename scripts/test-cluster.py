"""Exercise developer tools and isolated network services on disposable OurOS guests."""

import argparse
from contextlib import ExitStack
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
distributed = runpy.run_path(str(HERE / "test-distributed-qemu.py"))
OUT = distributed["OUT"]


def prepare(path):
    distributed["fixtures"](path, r"C:/Program Files/Git/usr/bin/openssl.exe")
    subprocess.run(["node", "-e", """
const fs = require('node:fs'), path = require('node:path'), crypto = require('node:crypto');
for (const [secret, publicKey] of [['QTESTSHK.BIN','QTESTSHP.BIN'], ['QTESTSCK.BIN','QTESTSHA.BIN']]) {
    const key = crypto.generateKeyPairSync('ec', {namedCurve: 'prime256v1'}).privateKey.export({format:'jwk'});
    const bytes = name => Buffer.from(key[name], 'base64url');
    fs.writeFileSync(path.join(process.argv[1], secret), bytes('d'));
    fs.writeFileSync(path.join(process.argv[1], publicKey), Buffer.concat([bytes('x'),bytes('y')]));
}
""", str(path)], check=True)


def keys(guest, data):
    for key in data:
        guest.process.stdin.write(bytes([key]))
        guest.process.stdin.flush()
        time.sleep(0.024)


def mux(guest):
    token = guest.expect("bg 120 umux serve", r"umux: attach with umux attach ([0-9a-f]{32})").group(1)
    guest.expect(f"umux attach {token}", r"umux  Ctrl\+B")
    keys(guest, b"echo pane-one\n")
    guest.wait(r"Hpane-one")
    keys(guest, b"\x02%")
    guest.wait(r"pane 2")
    keys(guest, b"\x022echo pane-two\n")
    guest.wait(r"Hpane-two")
    keys(guest, b'\x02"')
    guest.wait(r"\x1b\[8;1H.*pane 2")
    keys(guest, b"\x02/")
    guest.wait("Search scrollback")
    keys(guest, b"pane-two\n")
    guest.wait(r"history=\d+ match")
    keys(guest, b"\x02d")
    guest.wait("umux: detached")
    guest.wait(r"^child exit=0$")
    guest.expect(f"umux attach {token}", r"Hpane-two")
    keys(guest, b"\x02q")
    guest.wait("umux: stop requested")
    guest.wait(r"^child exit=0$")
    guest.expect("waitall", r"job pid=\d+ exit=0")
    print("PASS: PTY panes, both split orientations, scrollback search and detach/reattach.", flush=True)


def developer(image, directory):
    with ExitStack() as stack:
        guest = distributed["guest"](stack, image, directory, "developer", distributed["port"]())
        guest.boot()
        guest.expect("crash on", "Persistent crash capture enabled")
        guest.shell()
        trace = guest.app("ustrace /boot/SLEEP.ELF 25",
                          r"sleep_ms\(0x19, .*\) = 0 <(\d+) us>")
        assert int(trace.group(1)) >= 24000, trace.string
        assert any("exit(" in line and "<no return>" in line for line in guest.lines)
        guest.app("run /boot/FAULT.ELF", status=125)
        guest.monitor()
        guest.wait("ELF core saved to /data/user.core")
        guest.shell()
        guest.app("ucrash /data/user.core all /boot/FAULT.SYM", r"#0 0x[0-9a-f]+ app_main\+")
        assert any("EC=0x24 (data abort)" in line for line in guest.lines)
        assert any("Recorded memory mappings" in line for line in guest.lines)
        guest.app("echo invalid > /tmp/invalid.core")
        guest.app("ucrash /tmp/invalid.core", "invalid AArch64 core", status=1)
        print("PASS: traced blocking syscall duration and decoded a saved, symbolized AArch64 core.", flush=True)
        mux(guest)


def pcap(guest, expected):
    begin = len(guest.lines)
    guest.app("run -t 20 /boot/HEXDUMP.ELF -n 32768 /data/ssh.pcap")
    data = bytearray()
    for line in guest.lines[begin:]:
        row = re.fullmatch(r"([0-9a-f]{8})  ([0-9a-f ]+)\|.*\|", line)
        if row:
            assert int(row.group(1), 16) == len(data)
            data.extend(bytes.fromhex(row.group(2)))
    assert struct.unpack_from("<IHHIIII", data) == (0xa1b2c3d4, 2, 4, 0, 0, 384, 1)
    at, count, directions = 24, 0, set()
    while at < len(data):
        _, us, captured, original = struct.unpack_from("<IIII", data, at)
        assert us < 1_000_000 and 14 <= captured <= min(384, original)
        frame = data[at + 16:at + 16 + captured]
        assert len(frame) == captured and frame[12:14] == b"\x08\x00"
        directions.add(bytes(frame[6:12]))
        at += 16 + captured
        count += 1
    assert count == expected and len(directions) >= 2, (count, expected, directions)
    (OUT / "cluster-ssh.pcap").write_bytes(data)


def ssh(image, directory):
    with ExitStack() as stack:
        hub = stack.enter_context(distributed["Hub"]())
        launch, static = distributed["guest"], distributed["static"]
        a = launch(stack, image, directory, "ssh-a", 0, hub=hub, node=1)
        b = launch(stack, image, directory, "ssh-b", 0, hub=hub, node=2)
        static(a, 1)
        static(b, 2)
        a.shell()
        b.shell()
        b.app("runlim 0 upcap /tmp/denied.pcap 1", "capture unavailable", status=1)
        b.expect("bg 25 upcap /data/ssh.pcap 12 ip", "upcap: capturing Ethernet")
        b.expect("bg 30 ssh serve 2222 fixture /boot/QTESTSHK.BIN /boot/QTESTSHA.BIN",
                 "sshd: listening on port 2222")
        a.app("ssh 192.0.2.12 2222 fixture /boot/QTESTSHP.BIN /boot/QTESTSCK.BIN 'echo ssh-cluster-ok'",
              r"^ssh-cluster-ok$", timeout=24)
        saved = b.wait(r"upcap: saved ([1-9]\d*) packets, queue drops=0", 24)
        b.expect("waitall", r"job pid=\d+ exit=0")
        pcap(b, int(saved.group(1)))
        print("PASS: authenticated SSH across two socket-linked guests and filtered Ethernet PCAP readback.", flush=True)
        b.app("echo cluster-http-ok > /data/index.txt")
        b.expect("bg 25 uhttpd http 7018 /data 20", "uhttpd: http port=7018 workers=2")
        a.app("httpget 192.0.2.12 7018 fixture.test /index.txt", r"^cluster-http-ok$")
        b.expect("stopall", r"job pid=\d+ exit=")
        print("PASS: a socket-linked guest fetched an HTTP file from its peer.", flush=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--image", type=Path)
    cli.add_argument("--fixtures", required=True, type=Path)
    cli.add_argument("--only", choices=("all", "developer", "ssh", "links", "raft", "web"), default="all")
    args = cli.parse_args()
    if not args.image:
        prepare(args.fixtures.resolve())
        return
    OUT.mkdir(parents=True, exist_ok=True)
    image = args.image.resolve(strict=True)
    cases = {"developer": developer, "ssh": ssh, "links": distributed["links"],
             "raft": distributed["raft"],
             "web": lambda disk, directory: distributed["web"](disk, directory, args.fixtures.resolve(strict=True))}
    for name, run in cases.items():
        if args.only in ("all", name):
            with tempfile.TemporaryDirectory(prefix=f"cluster-{name}-", dir=OUT) as work:
                run(image, Path(work))


if __name__ == "__main__":
    main()
