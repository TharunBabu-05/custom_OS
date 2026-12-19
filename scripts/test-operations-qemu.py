"""Verify account homes, restricted services, maintenance and the support schema."""

import argparse
import hashlib
import http.client
from pathlib import Path
import runpy
import socket
import struct
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
release = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
read_bundle = runpy.run_path(str(ROOT / "scripts/read-support-bundle.py"))["read_bundle"]
backups = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
PASSWORDS = {"alice": "test-alice-246", "bob": "test-bob-246"}


def provision(guest, name, uid):
    guest.send(f"accountadd {name} {uid} 1002 15")
    time.sleep(0.3)
    guest.send(PASSWORDS[name])
    time.sleep(0.3)
    guest.expect(PASSWORDS[name], "Account added.")


def login(guest, name):
    guest.send(f"appterm 40 /boot/LOGIN.ELF {name}")
    time.sleep(1.1)
    guest.expect(PASSWORDS[name], "Authenticated session.")
    guest.wait("OurOS EL0 shell")
    guest.expect("pwd", rf"^/data/home/{name}$")
    guest.expect("getenv HOME", rf"^/data/home/{name}$")


def leave(guest):
    guest.expect("exit", "App resources restored")


def assert_files(guest):
    login(guest, "bob")
    guest.expect("cat /data/home/alice/private.txt", "shell: operation failed|cannot open")
    guest.expect("cat /data/team/report.txt", "^shared-report$")
    guest.expect("cat private.txt", "^bob-only$")
    leave(guest)


def service_status(guest, name, predicate, timeout=12):
    until = time.monotonic()+timeout
    while time.monotonic()<until:
        row = guest.expect(f"svc status {name}", rf"^Service name={name} .*")[0]
        if predicate(row):
            return row
        time.sleep(0.2)
    raise RuntimeError(f"Service did not reach the required state: {row}")


def active_checks(guest, port, output):
    for name, uid in (("alice", 1001), ("bob", 1003)):
        provision(guest, name, uid)
    guest.send("mkdir /data/team")
    guest.monitor_app("appexec /boot/OSCTL.ELF chown 0 1002 /data/team")
    guest.monitor_app("appexec /boot/OSCTL.ELF chmod 0770 /data/team")
    login(guest, "alice")
    guest.app("echo alice-only > private.txt")
    guest.app("echo shared-report > /data/team/report.txt")
    guest.app("run /boot/OSCTL.ELF chmod 0640 /data/team/report.txt")
    guest.expect("cat private.txt", "^alice-only$")
    leave(guest)
    login(guest, "bob")
    guest.app("echo bob-only > private.txt")
    leave(guest)
    assert_files(guest)

    guest.expect("svc start -n web -m 2 -u alice -p 7018 -r 0 /boot/TCPSRV.ELF http 7018 /data", "Service started")
    guest.expect("svc matrix", r"^web uid=1001 gid=1002 permissions=2 tcp_bind=7018 .*umask=077$")
    for _ in range(20):
        if guest.expect("qnet", r"tcp_handles=(\d+)")[1]=="1":
            break
        time.sleep(0.2)
    else:
        raise RuntimeError("Restricted HTTP listener did not become ready")
    with socket.create_connection(("127.0.0.1", port), timeout=10) as peer:
        peer.sendall(b"GET /team/report.txt HTTP/1.1\r\nHost: fixture\r\nConnection: close\r\n\r\n")
        response = http.client.HTTPResponse(peer)
        response.begin()
        if response.status != 200 or response.read() != b"shared-report\n":
            raise RuntimeError("Restricted web service did not serve the shared fixture")
    guest.expect("svc stop web", "active=no")
    guest.expect("svc forget web", "Service forgotten")

    guest.expect("svc start -n denied -m 2 -u alice -p 7019 -r 0 /boot/TCPSRV.ELF 7018 10", "Service started")
    service_status(guest, "denied", lambda row: "active=no" in row and "last_code=1 " in row)
    guest.expect("svc forget denied", "Service forgotten")
    guest.expect("svc start -n writer -m 0 -u alice -r 0 /boot/SHELL.ELF -c 'write /data/team/blocked.txt forbidden'", "Service started")
    service_status(guest, "writer", lambda row: "active=no" in row and "last_code=1 " in row)
    guest.expect("svc forget writer", "Service forgotten")
    guest.expect("ls /data/team/blocked.txt", "path not found")
    guest.expect("svc start -n manager -m 3 -u alice -r 0 /boot/OSCTL.ELF pkg refresh /boot/HELLO.ELF", "Service started")
    service_status(guest, "manager", lambda row: "active=no" in row and "last_code=1 " in row)
    guest.expect("svc forget manager", "Service forgotten")
    guest.monitor_app("appexec /boot/AUDITD.ELF flush")
    guest.send("appexec /boot/AUDITD.ELF dump")
    guest.wait(r"(service|unknown) uid=1001 .*argument=100001b6a")
    guest.wait(r"capability uid=1001 .*argument=100000014\b")
    guest.wait(r"capability uid=1001 .*argument=8d\b")
    guest.wait("App resources restored")

    guest.expect("svc sched 3 1 -n slow /boot/DOZER.ELF", "Maintenance service scheduled")
    guest.expect("appshell", "OurOS EL0 shell")
    guest.expect("echo shell-responsive", "^shell-responsive$")
    leave(guest)
    service_status(guest, "slow", lambda row: "active=no" in row and "last_code=124 " in row)
    guest.expect("svc stop slow", "enabled=no")
    guest.expect("svc forget slow", "Service forgotten")
    guest.expect("svc sched 120 20 -n backup /boot/UBACKUP.ELF create /data/backups /data/home/alice saved", "Maintenance service scheduled")
    service_status(guest, "backup", lambda row: "launches=1" in row and "last_reason=1 last_code=0" in row)
    guest.expect("svc stop backup", "enabled=no")
    guest.expect("maint scrub 30 10", "Built-in maintenance scheduled")
    time.sleep(1.5)
    guest.expect("cat /data/maintenance.log", "^scrub ok$")
    guest.expect("maint rotate 30", "Built-in maintenance scheduled")
    guest.expect("cat /data/maintenance.prev", "^scrub ok$")
    guest.send("write /data/maintenance.log next-rotation")
    time.sleep(0.3)
    guest.expect("maint rotate 1", "Built-in maintenance scheduled")
    guest.expect("cat /data/maintenance.prev", "^next-rotation$")
    guest.expect("maint off", "Built-in maintenance schedules cleared")

    guest.send("write /data/private.key fixture-key-material")
    time.sleep(0.3)
    guest.expect("cat /data/private.key", "^fixture-key-material$")
    guest.expect("trace start", "Trace recording")
    guest.expect("appshell", "OurOS EL0 shell")
    guest.expect("setenv FIXTURE_SECRET fixture-env-value", r"\$ setenv FIXTURE_SECRET fixture-env-value$")
    leave(guest)
    guest.expect("trace stop", "Trace stopped")
    guest.expect("support export", "Support bundle saved")
    row = guest.expect("cat /data/support.json", r'^\{"format":"ouros-support".*\}$')
    artifact = output / "support.json"
    artifact.write_text(row[0]+"\n",encoding="ascii")
    bundle = read_bundle(artifact)
    if not bundle["trace"]["syscalls"] or not bundle["devices"]["managed_pages"]:
        raise RuntimeError("Support export omitted the observed diagnostic counts")
    services = bundle["services"]
    if services["configured"] != 1 or services["scheduled"] != 1 or services["active"] != 0:
        raise RuntimeError("Support export did not summarize the stopped backup schedule")
    for secret in (*PASSWORDS.values(), "fixture-key-material", "fixture-env-value", "private.txt", "/data/backups"):
        if secret in row[0]:
            raise RuntimeError("Support export disclosed fixture data")
    guest.expect("svc forget backup", "Service forgotten")
    guest.monitor_app("appexec /boot/AUDITD.ELF verify", "PASS: audit chain")


def interrupted_backup(guest, port):
    files = [(b"first", b"original-first"), (b"second", b"original-second")]
    hashes = [hashlib.sha256(payload).digest() for _, payload in files]
    records = [struct.pack("<BBHQ", 1, len(name), 0, len(payload)) + name + digest
               for (name, payload), digest in zip(files, hashes)]
    leaves = [hashlib.sha256(b"\0" + record).digest() for record in records]
    tree = hashlib.sha256(b"\1" + b"".join(leaves)).digest()
    entries = b"".join(records)
    manifest = b"OUBK\1\0\0\0" + struct.pack("<II", 2, len(entries)) + tree + entries
    header = b"OUBD\2\0\0\0" + struct.pack("<II", len(manifest), 0)
    slots = 2
    while slots < 2 * (len(entries) // 32):
        slots *= 2
    for index in range(2):
        guest.expect("bg 30 /boot/UBACKUP.ELF receive /data/remote resumed 7018", "ubackup: listening")
        with socket.create_connection(("127.0.0.1", port), timeout=10) as connection, connection.makefile("rb") as reply:
            connection.sendall(header + manifest)
            assert reply.read(slots).count(b"\1") == 2 - index
            payload = files[index][1]
            connection.sendall(hashes[index] + struct.pack("<I", len(payload)) + payload)
            if index == 0:
                connection.shutdown(socket.SHUT_WR)
            assert reply.read(1) == bytes([index])
        guest.expect("waitall", f"exit={1-index}")
        if index == 0:
            guest.expect("run /boot/UBACKUP.ELF verify /data/remote resumed", "ubackup: operation failed")
            guest.wait("child exit=1")
    guest.expect("run /boot/UBACKUP.ELF restore /data/remote resumed /tmp/remote", "ubackup: complete")
    guest.wait("child exit=0")
    guest.expect("cat /tmp/remote/first", "^original-first$")
    guest.expect("cat /tmp/remote/second", "^original-second$")


def run(image, kernel, compiler, output):
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        port = reserved.getsockname()[1]
    with tempfile.TemporaryDirectory(dir=output) as raw:
        disk = Path(raw).resolve() / "operations.img"
        format_disk(image,disk,64,data_mib=16,large_index=True)
        with release["ReleaseGuest"](QEMU,kernel,disk,port,output/"operations.log",virtio_storage=True) as guest:
            guest.boot(data_expected="/data: OurFS v7",net=True)
            active_checks(guest,port,output)
            guest.poweroff()
        with release["ReleaseGuest"](QEMU,kernel,disk,port,output/"retention.log",virtio_storage=True) as guest:
            guest.boot(data_expected="/data: OurFS v7",net=True)
            guest.expect("appshell", "OurOS EL0 shell")
            guest.expect("mkdir /data/live && write /data/live/value original && echo seeded", "^seeded$")
            guest.expect("run /boot/UBACKUP.ELF retain /data/online /data/live snap /data/retention", "ubackup: complete")
            guest.wait("child exit=0")
            guest.expect("write /data/live/value changed && echo changed", "^changed$")
            guest.expect("run /boot/UBACKUP.ELF restore /data/online snap /tmp/restored", "ubackup: complete")
            guest.wait("child exit=0")
            guest.expect("cat /tmp/restored/value", "^original$")
            guest.expect("cat /data/live/value", "^changed$")
            interrupted_backup(guest, port)
            leave(guest)
            guest.expect("unsnapshot /data/retention", "Snapshot removed.")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.poweroff()
        with release["ReleaseGuest"](QEMU,kernel,disk,0,output/"reboot.log",virtio_storage=True) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            assert_files(guest)
            guest.poweroff()
        archive = disk.with_suffix(".zip")
        restored = disk.with_name("restored.img")
        backups["backup"](disk,archive,compiler)
        backups["restore"](archive,restored,compiler)
        with release["ReleaseGuest"](QEMU,kernel,restored,0,output/"restore.log",virtio_storage=True) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            assert_files(guest)
            guest.poweroff()
    print("PASS: home access rules survived reboot and backup restore, restricted services and bounded jobs ran, and the support schema validated.")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image",type=Path)
    parser.add_argument("--kernel",type=Path,default=ROOT/"build/handoff-test/kernel.bin")
    parser.add_argument("--host-compiler",type=Path,required=True)
    parser.add_argument("--output",type=Path,default=ROOT/"build/handoff-test/operations")
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    run(args.image.resolve(),args.kernel.resolve(),args.host_compiler.resolve(),args.output.resolve())
