"""Exercise the OurOS SSH transport against stock OpenSSH on loopback."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import runpy
import shutil
import socket
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def keypair(path):
    subprocess.run(["ssh-keygen", "-q", "-t", "ecdsa", "-b", "256", "-m", "PEM", "-N", "", "-f", path],
                   check=True, stdin=subprocess.DEVNULL)
    fields = path.with_suffix(".pub").read_text(encoding="ascii").split()
    return " ".join(fields[:2]), base64.b64decode(fields[1])[-64:]


def bridge(listener, command, log, mode="stock-rekey"):
    stream, _ = listener.accept()
    return exchange(stream, command, log, mode)


def exchange(stream, command, log, mode="stock-rekey"):
    with stream, log.open("wb") as errors:
        env=dict(os.environ)
        if mode in ("ouros-rekey", "failed-rekey"):
            env["OUROS_SSH_REKEY"]="1"
        if mode == "failed-rekey":
            env["OUROS_SSH_BREAK_REKEY"]="1"
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=errors, env=env) as peer:
            def incoming():
                try:
                    while data := stream.recv(4096):
                        peer.stdin.write(data)
                        peer.stdin.flush()
                except (OSError, ValueError):
                    pass
                finally:
                    try:
                        peer.stdin.close()
                    except OSError:
                        pass

            with ThreadPoolExecutor(max_workers=1) as pool:
                received = pool.submit(incoming)
                try:
                    while data := peer.stdout.read1(4096):
                        stream.sendall(data)
                except OSError:
                    pass
                finally:
                    try:
                        stream.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                received.result(timeout=10)
            return peer.wait(timeout=10)


def exercise(work, binary):
    host, client, unknown = (work / name for name in ("host", "client", "unknown"))
    ssh_host, _ = keypair(host)
    _, authorized = keypair(client)
    keypair(unknown)
    raw = work / "host.bin"
    subprocess.run(["node", "-e",
                    "const c=require('node:crypto'),f=require('node:fs');"
                    "const key=c.createPrivateKey(f.readFileSync(process.argv[1])).export({format:'jwk'});"
                    "f.writeFileSync(process.argv[2],Buffer.from(key.d,'base64url'));",
                    host, raw], check=True)
    allowed = work / "allowed.bin"
    allowed.write_bytes(authorized)
    known = work / "known_hosts"
    env = dict(os.environ)
    env.pop("SSH_AUTH_SOCK", None)
    payload = bytes(range(251))*384
    for label, user_key in (("stock-rekey", client), ("ouros-rekey", client),
                            ("failed-rekey", client), ("unknown", unknown)):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(10)
            port = listener.getsockname()[1]
            known.write_text(f"[127.0.0.1]:{port} {ssh_host}\n", encoding="ascii")
            log = work / f"{label}.log"
            with ThreadPoolExecutor(max_workers=1) as pool:
                server_rekey = label in ("ouros-rekey", "failed-rekey")
                served = pool.submit(bridge, listener, [binary, raw, allowed], log, label)
                result = subprocess.run(["ssh", "-F", os.devnull, "-p", str(port), "-i", user_key,
                                         "-oIdentitiesOnly=yes", "-oBatchMode=yes",
                                         f"-oUserKnownHostsFile={known.as_posix()}", "-oStrictHostKeyChecking=yes",
                                         "-oKexAlgorithms=ecdh-sha2-nistp256", "-oCiphers=aes128-gcm@openssh.com",
                                         "-oHostKeyAlgorithms=ecdsa-sha2-nistp256",
                                         "-oRekeyLimit=default" if server_rekey else "-oRekeyLimit=16K",
                                         "fixture@127.0.0.1", "fixture"], input=b"" if label == "unknown" else payload,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=35, env=env)
                status = served.result(timeout=10)
            details = (result.stderr.decode(errors="replace"), log.read_text(encoding="ascii"))
            if label == "failed-rekey":
                assert result.returncode not in (0, 7) and status != 0 and len(result.stdout) < len(payload), (
                    result.returncode, status, len(result.stdout), details)
                print("PASS: interrupted rekey closed the authenticated connection without accepting a complete transfer.")
            elif label != "unknown":
                assert result.returncode == 7 and result.stdout == payload and status == 0, details
                assert "SSH exchanges=" in details[1] and int(details[1].split("=")[-1]) > 1, details
                print(f"PASS: {label}: OpenSSH authenticated, transferred identical bytes through rekeys, sent EOF and received exit status 7.")
            else:
                assert result.returncode == 255 and b"Permission denied" in result.stderr and not result.stdout, details
                print("PASS: unknown OpenSSH user key refused.")

    return raw, allowed, client, unknown, ssh_host


def check_sshd(work, binary, raw, client, sshd, user, *, changed=False):
    """The reference command runs a local, configured sshd in stdio mode."""
    from tempfile import TemporaryFile
    client_scalar = work / "client-scalar.bin"
    subprocess.run(["node", "-e",
                    "const c=require('node:crypto'),f=require('node:fs');"
                    "const key=c.createPrivateKey(f.readFileSync(process.argv[1])).export({format:'jwk'});"
                    "f.writeFileSync(process.argv[2],Buffer.from(key.d,'base64url'));",
                    client, client_scalar], check=True)
    host_public = work / "host-public.bin"
    host_public.write_bytes(base64.b64decode(raw.with_name("host.pub").read_text().split()[1])[-64:])
    with TemporaryFile() as guest_log, TemporaryFile() as daemon_log:
        with subprocess.Popen([*sshd, str(raw.with_name("host")), str(client.with_suffix(".pub"))],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=daemon_log) as daemon:
            env=dict(os.environ)
            if changed:
                env["OUROS_SSH_CHANGED_HOST"]="1"
            with subprocess.Popen([binary, client_scalar, host_public, user], stdin=daemon.stdout,
                                  stdout=daemon.stdin, stderr=guest_log, env=env) as guest:
                daemon.stdin.close()
                daemon.stdout.close()
                try:
                    guest.wait(timeout=30)
                finally:
                    if guest.poll() is None:
                        guest.kill()
                    if daemon.poll() is None:
                        daemon.terminate()
                guest_log.seek(0)
                daemon_log.seek(0)
                details = (guest_log.read().decode(errors="replace"), daemon_log.read().decode(errors="replace"))
                assert guest.returncode == 0, details
    if changed:
        print("PASS: OurOS SSH client rejected a changed host key from stock sshd.")
    else:
        print("PASS: OurOS SSH client authenticated to stock sshd, ran a command, and received exit status 7.")


def qemu_check(work, binary, raw, allowed, client, unknown, ssh_host):
    with socket.socket() as reference:
        reference.bind(("127.0.0.1", 0))
        reference.listen(1)
        reference.settimeout(30)
        qemu_sessions(work, binary, raw, allowed, client, unknown, ssh_host, reference)


def qemu_sessions(work, binary, raw, allowed, client, unknown, ssh_host, reference):
    build = ROOT / "build"
    driver = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
    make_disk = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    port = driver["ROOT"] / ".dist/qemu/qemu-system-aarch64.exe"
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        host_port = reserved.getsockname()[1]
    known = work / "known_hosts"
    known.write_text(f"[127.0.0.1]:{host_port} {ssh_host}\n", encoding="ascii")
    trust = work / "KNOWN.TXT"
    reference_port = reference.getsockname()[1]
    trust.write_text(f"[10.0.2.2]:{reference_port} {ssh_host}\n", encoding="ascii")
    bad = work / "BADHOST.TXT"
    bad.write_text("invalid host key\n", encoding="ascii")
    replace = work / "NEWKNOWN.TXT"
    changed_host = " ".join(unknown.with_suffix(".pub").read_text(encoding="ascii").split()[:2])
    replace.write_text(f"[10.0.2.2]:{reference_port} {changed_host}\n", encoding="ascii")
    client_raw = work / "CLIENT.BIN"
    host_public = work / "HOSTPUB.BIN"
    host_public.write_bytes(base64.b64decode(ssh_host.split()[1])[-64:])
    subprocess.run(["node", "-e",
                    "const c=require('node:crypto'),f=require('node:fs');"
                    "const key=c.createPrivateKey(f.readFileSync(process.argv[1])).export({format:'jwk'});"
                    "f.writeFileSync(process.argv[2],Buffer.from(key.d,'base64url'));",
                    client, client_raw], check=True)
    legacy_disk = work / "ssh-legacy.img"
    disk = work / "ssh-test.img"
    seed = work / "v5.bin"
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
                    ". ./scripts/data-format.ps1; [IO.File]::WriteAllBytes($env:OUROS_SSH_TEST_SEED, "
                    "(New-OurOSDataPartition -Version 5))"],
                   cwd=ROOT, env={**os.environ, "OUROS_SSH_TEST_SEED": str(seed)}, check=True)
    apps = [build / "apps" / filename for filename in ("SSH.ELF", "SHELL.ELF", "LOGIN.ELF", "CAT.ELF")]
    make_disk(legacy_disk, seed, apps + [raw, allowed, trust, bad, replace, client_raw, host_public])
    format_v7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
    format_v7(legacy_disk, disk, 32, path_cow=True)
    kernel = build / "handoff-test/kernel.bin"

    def stock_command(private_key, command, terminal, cipher="aes128-gcm@openssh.com", trace=None):
        return ["ssh", "-F", os.devnull, "-p", str(host_port), "-i", private_key,
                *(["-v", "-E", str(trace)] if trace else []),
                "-tt" if terminal else "-T", "-oIdentitiesOnly=yes", "-oBatchMode=yes",
                f"-oUserKnownHostsFile={known.as_posix()}", "-oStrictHostKeyChecking=yes",
                "-oConnectTimeout=8", "-oKexAlgorithms=ecdh-sha2-nistp256",
                f"-oCiphers={cipher}", "-oHostKeyAlgorithms=ecdsa-sha2-nistp256",
                "-oRekeyLimit=16K", "fixture@127.0.0.1", command]

    def stock(private_key, command, *, terminal=False, data=b"", cipher="aes128-gcm@openssh.com", trace=None):
        return subprocess.run(stock_command(private_key, command, terminal, cipher, trace),
                              input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=40)

    with driver["ReleaseGuest"](port, kernel, disk, host_port, work / "setup.log") as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.send("accountadd fixture 1001 1002 15")
        time.sleep(0.3)
        guest.send("fixturepw123")
        time.sleep(0.3)
        guest.expect("fixturepw123", "Account added.")
        guest.expect("appshell", "OurOS EL0 shell")
        guest.expect("mkdir /data/.ssh && cp /boot/ALLOWED.BIN /data/.ssh/allowed && echo key-ready", "key-ready")
        guest.app("/boot/SSH.ELF trustfile /boot/KNOWN.TXT", "known_hosts installed")
        guest.app("/boot/SSH.ELF trustfile /boot/BADHOST.TXT", "known_hosts import rejected", status=1)
        guest.expect("exit", "App resources restored")
        guest.poweroff()
    block = work / "known-hosts-write.cfg"
    block.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\n', encoding="ascii")
    with driver["ReleaseGuest"](port, kernel, disk, 0, work / "failed-write.log",
                                block_debug=block.relative_to(ROOT).as_posix()) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("appshell", "OurOS EL0 shell")
        guest.app("/boot/SSH.ELF trustfile /boot/NEWKNOWN.TXT", "known_hosts storage error", status=1)
    with driver["ReleaseGuest"](port, kernel, disk, host_port, work / "acceptance.log") as guest:
        guest.boot(data_expected="/data: OurFS v7",net=True)
        guest.expect("appshell", "OurOS EL0 shell")
        with ThreadPoolExecutor(max_workers=1) as pool:
            reference.settimeout(12)
            remote = pool.submit(bridge, reference, [binary, raw, allowed], work / "known-client.log")
            guest.app(f"/boot/SSH.ELF 10.0.2.2 {reference_port} fixture system /boot/CLIENT.BIN fixture",
                      status=7, timeout=15)
            assert remote.result(timeout=5) == 0
        guest.expect("bg 120 /boot/SSH.ELF listen-account 7018 fixture /boot/HOST.BIN /data/.ssh/allowed",
                     "sshd: listening on port 7018")
        guest.app("/boot/SSH.ELF 10.0.2.2 7019 fixture system /boot/CLIENT.BIN 'echo denied'",
                  "host is absent", status=1)
        guest.expect("cat /data/known_hosts", f"\\[10\\.0\\.2\\.2\\]:{reference_port} ecdsa")
        denied = stock(unknown, "echo denied")
        assert denied.returncode == 255 and b"Permission denied" in denied.stderr, denied
        unsupported = stock(client, "echo denied", cipher="aes256-ctr")
        assert unsupported.returncode == 255 and b"no matching cipher" in unsupported.stderr, unsupported
        with subprocess.Popen(stock_command(client, "echo ssh-ready && /boot/CAT.ELF && /boot/LOGIN.ELF", False),
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as slow:
            try:
                with ThreadPoolExecutor(max_workers=1) as pool:
                    ready = pool.submit(slow.stdout.readline)
                    try:
                        assert ready.result(timeout=15) == b"ssh-ready\n"
                    except TimeoutError:
                        slow.kill()
                        raise
                fast = stock(client, "/boot/LOGIN.ELF", terminal=True)
                assert fast.returncode == 0 and b"uid=1001 gid=1002 capabilities=15" in fast.stdout, fast
                assert slow.poll() is None
                output, errors = slow.communicate(timeout=15)
                assert slow.returncode == 0 and b"uid=1001 gid=1002 capabilities=15" in output, (output, errors)
            finally:
                if slow.poll() is None:
                    slow.kill()
        result = stock(client, "/boot/CAT.ELF")
        assert result.returncode == 0, result
        result = stock(client, "/boot/CAT.ELF", data=b"input-eof-verified\n")
        assert result.returncode == 0 and result.stdout == b"input-eof-verified\n", result
        payload = bytes(range(251))*384
        started = time.monotonic()
        # The session limit only bounds a hung stream: a slow runner took 31 s
        # for these 96 KiB (run 51989465928), so allow 120 s.
        streamed = stock(client, "run -t 120 /boot/CAT.ELF", data=payload, trace=work / "stream-client.log")
        assert streamed.returncode == 0 and streamed.stdout == payload, (
            streamed.returncode, len(streamed.stdout), len(payload),
            round(time.monotonic()-started, 2), streamed.stderr)
        print(f"PASS: OpenSSH streamed {len(payload)} identical bytes through the guest pipe and received exit status 0.")
        source_file=work / "transfer.bin"
        received_file=work / "received.bin"
        source_file.write_bytes(bytes(range(251))*16)
        scp=["scp","-F",os.devnull,"-P",str(host_port),"-i",client,
             "-oIdentitiesOnly=yes","-oBatchMode=yes",f"-oUserKnownHostsFile={known.as_posix()}",
             "-oStrictHostKeyChecking=yes","-oKexAlgorithms=ecdh-sha2-nistp256",
             "-oCiphers=aes128-gcm@openssh.com","-oHostKeyAlgorithms=ecdsa-sha2-nistp256"]
        remote_file="fixture@127.0.0.1:/transfer.bin"
        for paths in ((source_file,remote_file),(remote_file,received_file)):
            transfer=subprocess.run([*scp,*paths],capture_output=True,timeout=30)
            assert transfer.returncode==0,transfer
        assert received_file.read_bytes()==source_file.read_bytes()
        def packet(kind,body):
            return struct.pack(">IB",len(body)+1,kind)+body
        def string(value):
            return struct.pack(">I",len(value))+value
        requests=(packet(1,struct.pack(">I",3))+
                  packet(3,struct.pack(">I",1)+string(b"/transfer.bin")+struct.pack(">II",0x1a,0))+
                  packet(6,struct.pack(">I",2)+string(b"file")+struct.pack(">Q",0)+string(b"interrupted"))+
                  packet(13,struct.pack(">I",3)+string(b"/transfer.bin")))
        subsystem=stock_command(client,"sftp",False)
        subsystem.insert(-2,"-s")
        cut=subprocess.run(subsystem,input=requests,capture_output=True,timeout=25)
        responses=[];at=0
        while at+4<=len(cut.stdout):
            size=struct.unpack_from(">I",cut.stdout,at)[0];at+=4
            assert size and at+size<=len(cut.stdout)
            responses.append(cut.stdout[at:at+size]);at+=size
        assert [message[0] for message in responses]==[2,102,101,101],responses
        assert struct.unpack_from(">I",responses[2],5)[0]==0
        assert struct.unpack_from(">I",responses[3],5)[0]==8
        transfer=subprocess.run([*scp,remote_file,received_file],capture_output=True,timeout=30)
        assert transfer.returncode==0 and received_file.read_bytes()==source_file.read_bytes(),transfer
        sftp=["sftp",*scp[1:],"-b","-","fixture@127.0.0.1"]
        listing=subprocess.run(sftp,input=b"ls -1 /\nrename /transfer.bin /moved.bin\nls -1 /\n",
                               capture_output=True,timeout=30)
        assert listing.returncode==0 and b"\n/moved.bin" in listing.stdout and b"\n/proc" not in listing.stdout,listing
        transfer=subprocess.run([*scp,"fixture@127.0.0.1:/moved.bin",received_file],capture_output=True,timeout=30)
        assert transfer.returncode==0 and received_file.read_bytes()==source_file.read_bytes(),transfer
        for path in (b"/boot/HELLO.ELF",b"/proc",b"/../"):
            denied=subprocess.run(sftp,input=b"ls "+path+b"\n",capture_output=True,timeout=30)
            assert denied.returncode!=0,denied
        print("PASS: stock OpenSSH scp transferred identical bytes through the SFTP v3 subsystem.")
        print("PASS: stock OpenSSH sftp listed and renamed a file inside the account root.")
        print("PASS: SFTP unsupported removal rejected; incomplete upload retained the original file.")
        result = stock(client, "/boot/CAT.ELF /missing-ssh-fixture")
        assert 0 < result.returncode < 255, result
        for mode in ("interrupt", "pty"):
            stream = socket.create_connection(("127.0.0.1", host_port), timeout=8)
            pty_log = work / f"{mode}.log"
            assert exchange(stream, [binary, client_raw, host_public, "fixture", mode], pty_log) == 0, pty_log.read_text()
        native_disk=work / "sftp-native.img"
        format_v7(legacy_disk, native_disk, 32, path_cow=True)
        with driver["ReleaseGuest"](port,kernel,native_disk,0,work / "sftp-native.log") as native:
            native.boot(data_expected="/data: OurFS v7",net=True)
            native.expect("appshell","OurOS EL0 shell")
            connection=f"/boot/SSH.ELF 10.0.2.2 {host_port} fixture /boot/HOSTPUB.BIN /boot/CLIENT.BIN"
            native.app(f"{connection} 'sftp-get /data/native.bin /moved.bin'",
                       f"SFTP transferred {source_file.stat().st_size} bytes")
            native.app(f"{connection} 'sftp-put /data/native.bin /echo.bin'",
                       f"SFTP transferred {source_file.stat().st_size} bytes")
            native.expect("exit","App resources restored")
            native.poweroff()
        transfer=subprocess.run([*scp,"fixture@127.0.0.1:/echo.bin",received_file],capture_output=True,timeout=30)
        assert transfer.returncode==0 and received_file.read_bytes()==source_file.read_bytes(),transfer
        print("PASS: OurOS SFTP client fetched and uploaded the same bytes over authenticated SSH.")
        guest.expect("rm /data/.ssh/allowed && echo key-removed", "key-removed")
        removed = stock(client, "echo denied")
        assert removed.returncode == 255 and not removed.stdout, removed
        guest.expect("exit", "App resources restored")
        guest.expect("fileinfo", "Open files: 0/16")
        guest.poweroff()
    print("PASS: persistent host trust, atomic replacement, OpenSSH account auth, concurrent PTY/exec, live resize, and failed rekey cleanup.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-compiler", default=os.environ.get("OUROS_HOST_CC", "gcc"))
    parser.add_argument("--qemu", action="store_true")
    parser.add_argument("--vectors-only", action="store_true")
    parser.add_argument("--qemu-logs", type=Path)
    parser.add_argument("--reference-user")
    parser.add_argument("--reference-command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.reference_command and not args.reference_user:
        parser.error("--reference-command requires --reference-user")
    (ROOT / "build").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as scratch:
        work = Path(scratch)
        binary = work / "ssh-peer.exe"
        sources = ["tests/ssh_interop_host.c", "lib/ssh2.c", "lib/aes_gcm.c", "lib/aes.c",
                   "lib/p256.c", "lib/ecdsa.c", "lib/pinned_cert.c", "lib/rsa_verify.c",
                   "lib/sha384.c", "lib/sigverify.c",
                   "lib/trust_time.c", "lib/crypto.c", "lib/sha256.c"]
        subprocess.run([args.host_compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                        *sources, "-lbcrypt", "-o", binary], check=True, cwd=ROOT)
        subprocess.run([binary, "vectors"], check=True, cwd=ROOT)
        if args.vectors_only:
            return
        fixture = exercise(work, binary)
        if args.reference_command:
            check_sshd(work, binary, fixture[0], fixture[2], args.reference_command, args.reference_user)
            check_sshd(work, binary, fixture[0], fixture[2], args.reference_command, args.reference_user, changed=True)
        if args.qemu:
            try:
                qemu_check(work, binary, *fixture)
            finally:
                if args.qemu_logs:
                    args.qemu_logs.mkdir(parents=True, exist_ok=True)
                    for log in work.glob("*.log"):
                        shutil.copyfile(log, args.qemu_logs / log.name)


if __name__ == "__main__":
    main()
