"""Exercise signed sandbox launch, account administration and freshness on a private disk."""
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import runpy
import socket
import subprocess
import tempfile
from threading import Thread
import time

ROOT = Path(__file__).resolve().parents[1]
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
OUT = ROOT / "build/security-phase300"


def fixture(work):
    compiler = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"))
    app = work / "SBXCHK.ELF"
    subprocess.run([compiler, "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
                    "-fno-stack-protector", "-fno-pic", "-fno-pie", "-mgeneral-regs-only", "-nostdlib",
                    "-Iinclude", "-Iuser/runtime", "-Wl,--build-id=none,-z,max-page-size=4096,-T,user/runtime/user.ld",
                    "user/runtime/start.S", "tests/security_sandbox_guest.c", "lib/memory.c", "-o", app],
                   cwd=ROOT, check=True)
    executable = REPO["default_openssl"]()
    key, new_key = work / "old.pem", work / "new.pem"
    for target in (key, new_key):
        subprocess.run([executable, "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-out", target], check=True, capture_output=True)
    manifest=work/"manifest.json"
    apps=[]
    for name, account, mask, peer, port, interface in (("writer","alice",3,"10.0.2.2",4041,0),
                                                      ("reader","bob",2,"10.0.2.2",4041,1)):
        policy=work/f"{name}.bin"
        policy.write_bytes(REPO["build_sandbox"](f"/data/home/{account}",mask,peer,port,interface))
        apps.append({"name":name,"version":"1","files":{"main.elf":app.name,"sandbox.bin":policy.name},
                     "arch":"aarch64"})
    manifest.write_text(json.dumps({"packages":apps}),encoding="ascii")
    catalog=work/"GOOD.OPR"
    payload,pin=REPO["build"](manifest,key,executable,force_v2=True)
    catalog.write_bytes(payload)
    newer=work/"NEW.OPR"
    payload,new_pin=REPO["build"](manifest,new_key,executable,force_v2=True)
    newer.write_bytes(payload)
    now=int(time.time())
    files=[catalog,newer,app]
    for name,source,arch,seq,start,end,signer in (
        ("GOOD.SIG",catalog,"aarch64",2,now-600,now+86400,key),
        ("OLD.SIG",catalog,"aarch64",1,now-600,now+86400,key),
        ("EXP.SIG",catalog,"aarch64",3,now-600,now-1,key),
        ("FUTURE.SIG",catalog,"aarch64",3,now+3600,now+86400,key),
        ("REPLAY.SIG",catalog,"aarch64",2,now-600,now+43200,key),
        ("ARCH.SIG",catalog,"riscv64",3,now-600,now+86400,key),
        ("NEW.SIG",newer,"aarch64",3,now-600,now+86400,new_key)):
        path=work/name
        path.write_bytes(REPO["build_freshness"](source,arch,seq,start,end,signer,executable)[0])
        files.append(path)
    rotation=work/"ROTATE.SIG"
    rotation.write_bytes(REPO["build_rotation"](key,new_key,1,True,executable)[0])
    files.append(rotation)
    test_key=work/"KEY.BIN"
    test_key.write_bytes((1).to_bytes(32,"big"))
    files.append(test_key)
    seed=work/"seed.bin"
    subprocess.run(["powershell","-NoProfile","-ExecutionPolicy","Bypass","-Command",
                    ". ./scripts/data-format.ps1; [IO.File]::WriteAllBytes($env:OUROS_SECURITY_SEED, (New-OurOSDataPartition -Version 5))"],
                   cwd=ROOT,env={**os.environ,"OUROS_SECURITY_SEED":str(seed)},check=True)
    legacy=work/"legacy.img"
    boot_apps=[ROOT/"build/apps"/name for name in ("LOGIN.ELF","SHELL.ELF","DOZER.ELF","AUDITD.ELF","SECCHK.ELF")]
    runpy.run_path(str(ROOT/"scripts/image-riscv64.py"))["write_disk"](legacy,seed,files+boot_apps)
    disk=work/"security.img"
    FORMAT(legacy,disk,64,data_mib=8,path_cow=True)
    return disk,pin,new_pin


def password(guest, command, secret, marker):
    guest.send(command)
    time.sleep(0.4)
    guest.send(secret)
    time.sleep(0.4)
    guest.expect(secret,marker)


def login(guest, secret, valid):
    time.sleep(1.1)
    guest.send("appterm 20 /boot/LOGIN.ELF alice")
    time.sleep(0.5)
    guest.expect(secret,"Authenticated session." if valid else "Authentication failed.")
    if valid:
        guest.wait("OurOS EL0 shell")
        guest.expect("exit","App resources restored")
    else:
        guest.wait("App resources restored")


def wait_service(guest,name,marker):
    for _ in range(20):
        row=guest.expect(f"svc status {name}",rf"Service name={name} .*").string
        if "active=no" in row and marker in row:
            return
        time.sleep(0.1)
    raise RuntimeError(row)


def verify(work):
    disk,pin,_=fixture(work)
    with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"security.log",virtio_storage=True) as g:
        g.boot(data_expected="/data: OurFS v7",net=True)
        password(g,"accountadd alice 1001 1002 15","initial-alice","Account added")
        password(g,"accountadd bob 1003 1002 15","initial-bob","Account added")
        g.expect("utc set "+datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),"source=operator")
        g.expect("pkgtrust "+pin,"Package signing key pinned")
        g.expect("pkgtrust save","Package trust store saved")
        g.expect("pkgrefresh /boot/GOOD.OPR /boot/GOOD.SIG","Repository catalog refreshed")
        for sig in ("OLD","EXP","FUTURE","REPLAY","ARCH"):
            g.expect(f"pkgrefresh /boot/GOOD.OPR /boot/{sig}.SIG","Package operation failed")
        for name,uid,mode in (("writer",1001,"allow"),("reader",1003,"deny")):
            g.expect(f"pkginstall @catalog {name} 1","Package ready")
            g.expect(f"pkgservice {name} {uid} 1002 64 15 {mode}","Package service started")
            wait_service(g,name,"last_code=0 ")
            g.expect(f"svc forget {name}","Service forgotten")
        g.expect("cat /data/home/alice/inside.txt","^sandbox$")
        g.expect("ls /data/home/bob/inside.txt","path not found")
        g.expect("pkgstart writer","Package operation failed")
        g.expect("appterm 20 /boot/SBXCHK.ELF login", "PASS: login refused while sibling thread lived and succeeded after join.")
        g.wait("App resources restored")
        login(g,"initial-alice",True)
        password(g,"accountpasswd alice","changed-alice","Account operation complete")
        login(g,"initial-alice",False)
        login(g,"changed-alice",True)
        g.expect("svc start -n live -u alice /boot/DOZER.ELF","Service started")
        g.expect("accountdisable alice","Account operation complete")
        wait_service(g,"live","enabled=no")
        g.expect("svc forget live","Service forgotten")
        login(g,"changed-alice",False)
        g.expect("accountenable alice","Account operation complete")
        login(g,"changed-alice",True)
        g.expect("rnghealth","Entropy requests=")
        g.monitor_app("appexec /boot/SECCHK.ELF keyring","PASS: security keyring")
        g.expect("keyinfo","Keyring live=0")
        g.expect("keyload fixture /boot/KEY.BIN","P-256 key loaded")
        g.expect("keyinfo","Keyring live=1")
        g.expect("keyforget fixture","Key revoked.")
        g.expect("keyinfo","Keyring live=0")
        g.send("appexec /boot/SBXCHK.ELF keycrash")
        g.wait("App resources restored")
        g.expect("keyinfo","Keyring live=0")
        g.expect("pkgrotate /boot/ROTATE.SIG","Package signing key rotated epoch=1")
        g.monitor_app("appexec /boot/AUDITD.ELF flush")
        g.monitor_app("appexec /boot/AUDITD.ELF verify","PASS: audit chain")
        g.send("appexec /boot/AUDITD.ELF dump")
        g.wait(r"account uid=1001 .*argument=")
        g.wait("App resources restored")
        g.expect("pkgfreshcut /boot/NEW.OPR /boot/NEW.SIG","Freshness cut after durable metadata.")
        g.process.kill()
        g.process.wait(timeout=15)
    with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"reboot.log",virtio_storage=True) as g:
        g.boot(data_expected="/data: OurFS v7")
        g.expect("utc set "+datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),"source=operator")
        g.expect("pkgrefresh /boot/GOOD.OPR /boot/GOOD.SIG","Package operation failed")
        g.expect("pkglist available","Package operation failed")
        g.expect("pkgrefresh /boot/NEW.OPR /boot/NEW.SIG","Repository catalog refreshed")
        g.expect("pkglist available","writer 1 aarch64")
        login(g,"changed-alice",True)
        g.expect("datacheck","PASS: OurFS v7")
        g.poweroff()
    fault=work/"account-write.cfg"
    fault.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\nonce = "on"\n',encoding="ascii")
    with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"account-cut.log",virtio_storage=True,
                                 block_debug=fault.relative_to(ROOT).as_posix()) as g:
        g.boot(data_expected="/data: OurFS v7")
        password(g,"accountpasswd alice","interrupted-alice","Account operation refused")
        g.process.kill()
        g.process.wait(timeout=15)
    with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"account-recovery.log",virtio_storage=True) as g:
        g.boot(data_expected="/data: OurFS v7")
        login(g,"changed-alice",True)
        login(g,"interrupted-alice",False)
        g.expect("datacheck","PASS: OurFS v7")
        g.poweroff()
    command=[str(QEMU),"-machine","virt-9.2,virtualization=on,secure=off","-cpu","cortex-a76",
             "-m","256","-smp","1","-display","none","-monitor","none","-serial","stdio",
             "-kernel",str(KERNEL),"-append","ouros.startup=monitor","-global","virtio-mmio.force-legacy=false",
             "-drive",f"file={disk},format=raw,if=none,id=media","-device","virtio-blk-device,drive=media"]
    with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"entropy-missing.log",command=command) as g:
        g.boot(data_expected="/data: OurFS v7")
        g.monitor_app("appexec /boot/SBXCHK.ELF entropy","PASS: unavailable entropy refused")
        g.expect("keyinfo",r"Keyring live=0 .*entropy_denials=1")
        g.expect("rnghealth",r"Entropy requests=\d+ bytes=0 failures=[1-9]")
        g.poweroff()
    # The Windows QEMU build exposes EGD rather than the POSIX rng-random
    # backend. Give the guest an intentionally repeating entropy source.
    with socket.create_server(("127.0.0.1",0)) as listener:
        listener.settimeout(20)
        errors=[]
        def repeat_entropy():
            try:
                with listener.accept()[0] as connection, connection.makefile("rb") as requests:
                    while True:
                        request=requests.read(2)
                        if not request:
                            break
                        if len(request)!=2 or request[0] not in (1,2):
                            raise RuntimeError(f"Unexpected EGD request {request!r}")
                        payload=bytes(request[1])
                        connection.sendall((bytes([request[1]]) if request[0]==1 else b"")+payload)
            except ConnectionResetError:
                # QEMU may reset the EGD chardev while shutting down on Windows.
                pass
            except (OSError, RuntimeError) as error:
                errors.append(error)
        worker=Thread(target=repeat_entropy,daemon=True)
        worker.start()
        command += ["-chardev",f"socket,id=entropy,host=127.0.0.1,port={listener.getsockname()[1]}",
                    "-object","rng-egd,id=broken,chardev=entropy","-device","virtio-rng-device,rng=broken"]
        with RELEASE["ReleaseGuest"](QEMU,KERNEL,disk,0,OUT/"entropy-repeated.log",command=command) as g:
            g.boot(data_expected="/data: OurFS v7")
            g.monitor_app("appexec /boot/SBXCHK.ELF repeat","PASS: unavailable entropy refused")
            g.expect("keyinfo",r"Keyring live=0 .*entropy_denials=1")
            g.poweroff()
        worker.join(timeout=5)
        if errors or worker.is_alive():
            raise RuntimeError(f"EGD fixture did not close cleanly: {errors}")
    print("PASS: signed sandbox resource policies, account disable/password recovery, key lifecycle and monotonic signed metadata.")


if __name__ == "__main__":
    OUT.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT) as work:
        verify(Path(work))
