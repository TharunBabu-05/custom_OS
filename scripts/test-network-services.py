"""Qualify rolling HTTP, listener quotas, packet evidence and signed deployment."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import http.client
import json
import math
import os
from pathlib import Path
import re
import runpy
import socket
import ssl
import subprocess
import tempfile
from threading import Thread
import time

ROOT = Path(__file__).resolve().parents[1]
APPS = ROOT / "build/apps"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
DISK = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
PACKET = runpy.run_path(str(ROOT / "scripts/network-regression-report.py"))


def local_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def disk(work, apps, extra=()):
    seed, boot, image = (work / name for name in ("seed.bin", "source.img", "guest.img"))
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
                    ". ./scripts/data-format.ps1; [IO.File]::WriteAllBytes($env:OUROS_SERVICE_SEED, "
                    "(New-OurOSDataPartition -Version 5))"],
                   env={**os.environ, "OUROS_SERVICE_SEED": str(seed)}, cwd=ROOT, check=True)
    DISK(boot, seed, [*(APPS / name for name in apps), *extra])
    FORMAT(boot, image, 64, data_mib=16)
    return image


def response(stream):
    incoming = http.client.HTTPResponse(stream)
    incoming.begin()
    with incoming:
        return incoming.status, incoming.read()


def probe(port, timeout=2):
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as stream:
        stream.sendall(b"GET /HELLO.ELF HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n")
        return response(stream)


def reconnect(port, timeout=3):
    limit=time.monotonic()+timeout
    while True:
        try:
            return probe(port,0.35)
        except (TimeoutError, ConnectionError, http.client.RemoteDisconnected):
            if time.monotonic()>=limit:
                raise
            time.sleep(0.04)


def eventually(guest, command, pattern, timeout=3):
    limit = time.monotonic()+timeout
    while time.monotonic()<limit:
        row = guest.expect(command, r"^Service name=.*", timeout=3)[0]
        if re.search(pattern, row):
            return row
        time.sleep(0.05)
    raise RuntimeError(f"No service state {pattern!r}: {row}")


def rollout(work, out):
    boot = disk(work, ("UHTTPD.ELF", "HELLO.ELF"))
    local, independent = local_port(), local_port()
    with GUEST(QEMU,KERNEL,boot,local,out/"rollout.log",extra_forwards=[(independent,7019)]) as guest:
        guest.boot(data_expected="/data: OurFS v7",net=True)
        guest.send("write /data/HELLO.ELF switched")
        guest.expect("cat /data/HELLO.ELF",r"^switched$")
        original=(APPS/"HELLO.ELF").read_bytes()
        guest.expect("svc start -n old /boot/UHTTPD.ELF http 7018 /boot 60","Service started.")
        guest.expect("svc roll old bad 7018 /boot/UHTTPD.ELF https 7018 /data 60 /data/.tls/missing",
                     "Service rollout staged.")
        eventually(guest,"svc status bad",r"active=no .*rollout=failed")
        assert probe(local)==(200,original)
        with socket.create_connection(("127.0.0.1",local),timeout=3) as accepted:
            accepted.sendall(b"GET /HELLO.ELF HTTP/1.1\r\nHost: fixture.test\r\n")
            guest.expect("svc roll old new 7018 /boot/UHTTPD.ELF http 7018 /data 60","Service rollout staged.")
            eventually(guest,"svc status new",r"active=yes .*rollout=published")
            assert probe(local)[1].strip()==b"switched"
            accepted.sendall(b"Connection: close\r\n\r\n")
            assert response(accepted)==(200,original)
        eventually(guest,"svc status old",r"active=no .*cleanup=ok")
        guest.expect("svc stop new","active=no")
        guest.expect("fileinfo","Open files: 0/16")
        guest.poweroff()
    with GUEST(QEMU,KERNEL,boot,local,out/"quota.log",extra_forwards=[(independent,7019)]) as guest:
        guest.boot(data_expected="/data: OurFS v7",net=True)
        guest.expect("svc start -n limited /boot/UHTTPD.ELF http 7018 /boot 60 limits=1:512","Service started.")
        guest.expect("svc start -n independent /boot/UHTTPD.ELF http 7019 /boot 60","Service started.")
        with socket.create_connection(("127.0.0.1",local),timeout=2) as held:
            held.sendall(b"GET /HELLO.ELF HTTP/1.1\r\nHost: fixture.test\r\n\r\n")
            assert response(held)==(200,original)
            try:
                probe(local,0.25)
            except (TimeoutError, ConnectionError, http.client.RemoteDisconnected):
                pass
            else:
                raise RuntimeError("Connection quota admitted a second peer")
            assert probe(independent)==(200,original)
            held.sendall(b"GET /HELLO.ELF HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n")
            assert response(held)==(200,original)
        assert reconnect(local)==(200,original)
        guest.expect("svc stop limited","active=no")
        guest.expect("svc stop independent","active=no")
        guest.expect("fileinfo","Open files: 0/16")
        guest.poweroff()
    print("PASS: supervised HTTP listener handoff, failed startup rollback and isolated admission limits.")


def fairness(work, out):
    ssh = runpy.run_path(str(ROOT / "scripts/test-ssh-interop.py"))
    host, client = work/"host", work/"client"
    host_public, _ = ssh["keypair"](host)
    _, client_public = ssh["keypair"](client)
    raw, authorized = work/"HOST.BIN", work/"ALLOW.BIN"
    subprocess.run(["node","-e",
                    "const c=require('crypto'),f=require('fs');"
                    "const key=c.createPrivateKey(f.readFileSync(process.argv[1])).export({format:'jwk'});"
                    "f.writeFileSync(process.argv[2],Buffer.from(key.d,'base64url'));",
                    host,raw],check=True)
    authorized.write_bytes(client_public)
    large=work/"LARGE.BIN"
    payload=bytes(range(256))*768
    large.write_bytes(payload)
    boot=disk(work,("UHTTPD.ELF","SSH.ELF","SHELL.ELF","HELLO.ELF","NETSTAT.ELF"),[raw,authorized,large])
    http_port,ssh_port,probe_port=local_port(),local_port(),local_port()
    known=work/"known_hosts"
    known.write_text(f"[127.0.0.1]:{ssh_port} {host_public}\n",encoding="ascii")
    stock=["ssh","-F",os.devnull,"-p",str(ssh_port),"-i",client,"-oBatchMode=yes",
           f"-oUserKnownHostsFile={known.as_posix()}","-oStrictHostKeyChecking=yes",
           "-oConnectTimeout=10","-oKexAlgorithms=ecdh-sha2-nistp256",
           "-oCiphers=aes128-gcm@openssh.com","fixture@127.0.0.1","/boot/HELLO.ELF"]
    samples=[]
    results=[]

    def complete(label, before, outcome, size=0):
        return {"client":label,"seconds":round(time.monotonic()-before,4),"outcome":outcome,"bytes":size}

    def slow_http(before, response):
        with response:
            assert response.status==200
            body=bytearray()
            while data:=response.read(1024):
                body.extend(data)
                time.sleep(0.025)
        assert body==payload
        return complete("slow_http_reader",before,"complete",len(body))

    def stalled_ssh(stream, before):
        with stream:
            try:
                while stream.recv(256):
                    pass
            except ConnectionResetError:
                pass
        row=complete("stalled_ssh_handshake",before,"handshake_closed")
        assert row["seconds"]<9,row
        return row

    def stock_ssh():
        before=time.monotonic()
        result=subprocess.run(stock,capture_output=True,timeout=17)
        assert result.returncode==0 and b"OurOS" in result.stdout,(result.stdout,result.stderr)
        return complete("authenticated_ssh",before,"complete",len(result.stdout))

    def sample(guest):
        guest.send("run /boot/NETSTAT.ELF")
        tcp=guest.wait(r"TCP session=up .*slots=(\d+)/")
        udp=guest.wait(r"UDP session=up .*slots=(\d+)/")
        guest.wait("child exit=0")
        samples.append({"tcp_slots":int(tcp[1]),"udp_slots":int(udp[1])})

    def receipt(guest):
        owned=guest.expect("qnet",r"tcp_handles=(\d+) udp_handles=(\d+)")
        files=guest.expect("fileinfo",r"Open files: (\d+)/")
        return [int(owned[1]),int(owned[2]),int(files[1])]

    with GUEST(QEMU,KERNEL,boot,http_port,out/"fairness.log",
               extra_forwards=[(ssh_port,7019),(probe_port,7020)],serial_socket=True) as guest:
        guest.boot(data_expected="/data: OurFS v7",net=True)
        baseline=receipt(guest)
        guest.expect("svc start -n web /boot/UHTTPD.ELF http 7018 /boot 60","Service started")
        guest.expect("svc start -n probe /boot/UHTTPD.ELF http 7020 /boot 60","Service started")
        guest.expect("appshell","OurOS EL0 shell")
        guest.expect("bg 70 /boot/SSH.ELF listen 7019 fixture /boot/HOST.BIN /boot/ALLOW.BIN",
                     "sshd: listening on port")
        with (socket.create_connection(("127.0.0.1",http_port),timeout=8) as slow,
              socket.create_connection(("127.0.0.1",ssh_port),timeout=8) as stalled,
              closing(http.client.HTTPConnection("127.0.0.1",probe_port,timeout=3)) as independent,
              ThreadPoolExecutor(max_workers=3) as pool):
            stalled_start=time.monotonic()
            assert stalled.recv(128).startswith(b"SSH-2.0-")
            slow_start=time.monotonic()
            slow.sendall(b"GET /LARGE.BIN HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n")
            response=http.client.HTTPResponse(slow)
            response.begin()
            pending=[pool.submit(slow_http,slow_start,response),
                     pool.submit(stalled_ssh,stalled,stalled_start),
                     pool.submit(stock_ssh)]
            for index in range(8):
                before=time.monotonic()
                independent.request("GET","/HELLO.ELF",headers={"Host":"fixture.test"})
                response=independent.getresponse()
                body=response.read()
                assert response.status==200 and body==(APPS/"HELLO.ELF").read_bytes()
                results.append(complete(f"independent_http_{index+1}",before,"complete",len(body)))
                sample(guest)
                time.sleep(0.1)
            results.extend(future.result(timeout=17) for future in pending)
        guest.expect("stopall",r"job pid=.* exit=")
        guest.expect("exit","App resources restored")
        for name in ("web","probe"):
            guest.expect(f"svc stop {name}",r"active=no .*cleanup=ok")
        final=receipt(guest)
        assert baseline==final,(baseline,final)
        guest.poweroff()
    ordered=sorted(row["seconds"] for row in results if row["client"].startswith("independent_http_"))
    p95=ordered[math.ceil(len(ordered)*0.95)-1]
    assert p95<3,p95
    report={"clients":results,"independent_p95_seconds":p95,"samples":samples,
            "resources":{"fields":["tcp_handles","udp_handles","open_files"],"before":baseline,"after":final},
            "sampled_high_water":{name:max(row[name] for row in samples) for name in samples[0]}}
    (out/"service-fairness.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
    print(f"PASS: concurrent HTTP and SSH, bounded stalled handshake, independent HTTP p95 {p95:.3f}s.")


@contextmanager
def udp_echo():
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as server:
        server.bind(("127.0.0.1",0))
        server.settimeout(12)
        observed=[]
        def echo():
            message, address=server.recvfrom(4096)
            observed.append(message)
            server.sendto(message,address)
        worker=Thread(target=echo,daemon=True)
        worker.start()
        yield server.getsockname()[1]
        worker.join(3)
        assert observed==[b"pcap-fixture"], observed


def capture(work,out):
    data=work/"LARGE.BIN"
    data.write_bytes(bytes(range(256))*64)
    boot=disk(work,("TCPCHK.ELF","UDPCHK.ELF","NETSTAT.ELF","SHELL.ELF","UPCAP.ELF","HEXDUMP.ELF"),[data])
    log,pcap=out/"packet-fixture.log",out/"packet-fixture.pcap"
    with GUEST(QEMU,KERNEL,boot,0,log,network_args=["-object",f"filter-dump,id=trace,netdev=lan,file={pcap.as_posix()}"]) as guest:
        guest.boot(data_expected="/data: OurFS v7",net=True)
        guest.expect("appshell","OurOS EL0 shell")
        guest.app("run /boot/NETSTAT.ELF")
        peer=runpy.run_path(str(ROOT/"scripts/perf-bench.py"))["tcp_echo"]
        with peer(16384) as tcp_port:
            guest.app(f"run -t 35 /boot/TCPCHK.ELF 10.0.2.2 {tcp_port} echo","PASS: TCP echoed 16384 bytes.")
        with udp_echo() as udp_port:
            guest.expect(f"bg 12 /boot/UPCAP.ELF /data/filtered.pcapng 3 udp:{udp_port}",
                         "upcap: capturing Ethernet")
            guest.app(f"run /boot/UDPCHK.ELF 10.0.2.2 {udp_port} pcap-fixture","PASS: UDP echo matched")
            guest.wait(r"upcap: saved ([1-9]\d*) packets, queue drops=0",timeout=12)
        guest.app("run /boot/NETSTAT.ELF -s")
        begin=len(guest.lines)
        guest.app("run /boot/HEXDUMP.ELF -n 4096 /data/filtered.pcapng")
        captured=bytearray()
        for line in guest.lines[begin:]:
            row=re.fullmatch(r"([0-9a-f]{8})  ([0-9a-f ]+)\|.*\|",line)
            if row:
                assert int(row.group(1),16)==len(captured)
                captured.extend(bytes.fromhex(row.group(2)))
        guest.expect("exit","App resources restored")
        guest.poweroff()
    report=PACKET["report"](pcap,log,"10.0.2.15",tcp_port,udp_port)
    for direction in ("tx","rx"):
        for name,expected in (("tcp_bytes",16384),("udp_bytes",12),("udp_datagrams",1)):
            assert report["observed"][f"{name}_{direction}"]==expected, report
            protocol,field=name.split("_")
            assert report["guest_counters"][protocol][f"{field}_{direction}"]==expected, report
    assert report["syn_options"].keys()=={"tx","rx"}
    capture_path=out/"filtered.pcapng"
    capture_path.write_bytes(captured)
    filtered=list(PACKET["pcap"](capture_path))
    assert len(filtered)==2, filtered
    for _,frame in filtered:
        assert frame[12:14]==b"\x08\x00" and frame[23]==17 and (
            int.from_bytes(frame[34:36],"big")==udp_port or int.from_bytes(frame[36:38],"big")==udp_port)
    (out/"network-regression.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
    print("PASS: TCP payload, UDP packet counts and SYN options reconciled with guest counters.")
    print("PASS: filtered PCAPng records matched the requested UDP port.")


def deployment(work,out):
    openssl=REPO["default_openssl"]()
    runpy.run_path(str(ROOT/"scripts/test-distributed-qemu.py"))["fixtures"](work,openssl)
    key=work/"catalog.key"
    subprocess.run([openssl,"ecparam","-name","prime256v1","-genkey","-noout","-out",key],check=True)
    ssh=runpy.run_path(str(ROOT/"scripts/test-ssh-interop.py"))
    host,client,unknown=(work/name for name in ("host","client","unknown"))
    host_public,_=ssh["keypair"](host)
    _,allowed=ssh["keypair"](client)
    ssh["keypair"](unknown)
    auth,raw=work/"ALLOW.BIN",work/"SSHKEY.BIN"
    auth.write_bytes(allowed)
    subprocess.run(["node","-e",
                    "const c=require('crypto'),f=require('fs');const k=c.createPrivateKey(f.readFileSync(process.argv[1]));"
                    "f.writeFileSync(process.argv[2],Buffer.from(k.export({format:'jwk'}).d,'base64url'));",
                    host,raw],check=True)
    web="https 7018 /data 90 /data/.tls/web"
    daemon="listen-account 7019 fixture /data/.ssh/host /data/.ssh/allowed"
    catalogs=[]
    pins=set()
    for name, program, config in (("testweb","UHTTPD.ELF",web),("testssh","SSH.ELF",daemon)):
        (work/f"{name}.cfg").write_text(config+"\n",encoding="ascii")
        package={"name":name,"version":"1","arch":"aarch64","files":{
            "main.elf":str(APPS/program),"service.cfg":f"{name}.cfg"}}
        spec,catalog=work/f"{name}.json",work/f"{name.upper()}.OPR"
        spec.write_text(json.dumps({"packages":[package]}),encoding="ascii")
        content,pin=REPO["build"](spec,key,openssl)
        catalog.write_bytes(content)
        catalogs.append(catalog)
        pins.add(pin)
    assert len(pins)==1
    boot=disk(work,("SHELL.ELF","LOGIN.ELF","OSCTL.ELF","CAT.ELF","HELLO.ELF"),
              [*catalogs,auth,raw,work/"QTESTWEB.BIN"])
    local,ssh_port=local_port(),local_port()
    known,pem=work/"known_hosts",work/"web.pem"
    known.write_text(f"[127.0.0.1]:{ssh_port} {host_public}\n",encoding="ascii")
    pem.write_text(ssl.DER_cert_to_PEM_cert((work/"QTESTWEB.DER").read_bytes()),encoding="ascii")
    for cycle in range(2):
        with GUEST(QEMU,KERNEL,boot,local,out/f"deploy-{cycle}.log",extra_forwards=[(ssh_port,7019)]) as guest:
            guest.boot(data_expected="/data: OurFS v7",net=True)
            if not cycle:
                guest.expect(f"pkgtrust {pin}","Package signing key pinned")
                guest.expect("pkgtrust save","saved")
                for name in ("testweb","testssh"):
                    guest.expect(f"pkginstall /boot/{name.upper()}.OPR {name} 1",f"Package ready {name} 1")
                guest.send("accountadd fixture 1001 1002 15")
                time.sleep(0.3)
                guest.send("fixturepw123")
                time.sleep(0.3)
                guest.expect("fixturepw123","Account added.")
                guest.expect("appshell","OurOS EL0 shell")
                for folder in (".tls",".ssh"):
                    guest.expect(f"mkdir /data/{folder} && echo ready",r"^ready$")
                    guest.app(f"run /boot/OSCTL.ELF chmod 700 /data/{folder}")
                for source,target in (("QTESTWEB.BIN",".tls/web"),("SSHKEY.BIN",".ssh/host"),("ALLOW.BIN",".ssh/allowed")):
                    guest.expect(f"cp /boot/{source} /data/{target} && echo copied",r"^copied$")
                    guest.app(f"run /boot/OSCTL.ELF chmod 600 /data/{target}")
                guest.expect("exit","App resources restored")
                guest.send("write /data/HELLO.ELF signed-deployment")
                guest.expect("cat /data/HELLO.ELF",r"^signed-deployment$")
            paths={}
            for name,config in (("testweb",web),("testssh",daemon)):
                paths[name]=guest.expect(f"pkgpath {name}",rf"^(/data/\.pkg/{name}-[0-9]+)$")[1]
                guest.expect(f"cat {paths[name]}/service.cfg",rf"^{re.escape(config)}$")
            guest.expect("appshell","OurOS EL0 shell")
            for member in (".ssh/host",".ssh/allowed",".tls/web"):
                guest.app(f"run /boot/OSCTL.ELF stat /data/{member}",r"^mode=0?100600 uid=0 gid=0 ")
            guest.expect("exit","App resources restored")
            guest.expect(f"svc start -n web {paths['testweb']}/main.elf {web}","Service started.")
            tls=ssl.create_default_context(cafile=pem)
            tls.minimum_version=tls.maximum_version=ssl.TLSVersion.TLSv1_3
            tls.set_ecdh_curve("prime256v1")
            def https(path):
                with socket.create_connection(("127.0.0.1",local),timeout=5) as transport:
                    with tls.wrap_socket(transport,server_hostname="fixture.test") as secure:
                        secure.sendall(f"GET {path} HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n".encode("ascii"))
                        return response(secure)
            try:
                code,body=https("/HELLO.ELF")
            except (TimeoutError, ConnectionError, ssl.SSLEOFError):
                code,body=https("/HELLO.ELF")
            assert code==200 and body.strip()==b"signed-deployment"
            assert https("/.tls/web")== (404,b"")
            guest.expect("svc stop web","active=no")
            guest.expect("appshell","OurOS EL0 shell")
            guest.expect(f"bg 70 {paths['testssh']}/main.elf {daemon}","sshd: listening on port 7019")
            def connect(identity):
                return subprocess.run(["ssh","-F",os.devnull,"-p",str(ssh_port),"-i",identity,
                    "-oIdentitiesOnly=yes","-oBatchMode=yes",f"-oUserKnownHostsFile={known.as_posix()}",
                    "-oStrictHostKeyChecking=yes","-oConnectTimeout=6","-oKexAlgorithms=ecdh-sha2-nistp256",
                    "-oCiphers=aes128-gcm@openssh.com","fixture@127.0.0.1","/boot/LOGIN.ELF"],
                    capture_output=True,timeout=15)
            accepted=connect(client)
            assert accepted.returncode==0 and b"uid=1001 gid=1002 capabilities=15" in accepted.stdout,accepted
            denied=connect(unknown)
            assert denied.returncode and b"Permission denied" in denied.stderr,denied
            guest.expect("stopall",r"job pid=\d+ exit=")
            guest.expect("exit","App resources restored")
            guest.expect("fileinfo","Open files: 0/16")
            guest.poweroff()
        assert (out/f"deploy-{cycle}.log").stat().st_size<=65536
    print("PASS: signed HTTPS and SSH configurations rebooted with private credentials and stock-client checks.")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path,default=ROOT/"build/handoff-test/network-services")
    parser.add_argument("--only",choices=("rollout","capture","deployment","fairness"))
    args=parser.parse_args()
    out=args.output.resolve()
    out.mkdir(parents=True,exist_ok=True)
    for test in (rollout,capture,deployment,fairness):
        if args.only is None or args.only==test.__name__:
            with tempfile.TemporaryDirectory(dir=out) as temp:
                test(Path(temp),out)


if __name__=="__main__":
    main()
