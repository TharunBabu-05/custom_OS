"""Gate repeated TCP, subprocess, mapping and service teardown on four CPUs."""

import argparse
import json
from pathlib import Path
import re
import runpy
import socket
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]


def snapshot(guest):
    patterns = {
        "pages": ("meminfo", r"managed_pages=(\d+) free_pages=(\d+) allocated_pages=(\d+)"),
        "files": ("fileinfo", r"Open files: (\d+)/16"),
        "sockets": ("qnet", r"tcp_handles=(\d+) udp_handles=(\d+)"),
        "vm": ("vmpressure", r"resident=(\d+) shared=(\d+) pinned=(\d+) dirty=(\d+) swapped=(\d+)"),
        "hypervisor": ("hvinfo", r"VMs=(\d+) pages=(\d+) .*nat_flows=(\d+) devices=(\d+)"),
    }
    result = {key: list(map(int, guest.expect(command, pattern).groups()))
              for key, (command, pattern) in patterns.items()}
    guest.send("resinfo")
    rows = []
    while True:
        row = guest.wait(r"^(owner=.*|Resource claims: \d+/16)$")[1]
        if row.startswith("Resource"):
            result["device_claims"] = sorted(rows)
            break
        rows.append(row)
    return result


def echo(port, sequence):
    payload = (f"soak-{sequence:06d}\n".encode("ascii")) * 32
    with socket.create_connection(("127.0.0.1", port), timeout=10) as peer:
        peer.sendall(payload)
        peer.shutdown(socket.SHUT_WR)
        with peer.makefile("rb") as stream:
            returned = stream.read(len(payload) + 1)
    if returned != payload:
        raise RuntimeError(f"Incorrect echo in cycle {sequence}")


def listener_ready(guest):
    for _ in range(30):
        if guest.expect("qnet",r"tcp_handles=(\d+)")[1]=="1":
            return
        time.sleep(0.1)
    raise RuntimeError("Supervised TCP listener did not start")


def run(kernel, disk, output, cycles):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    with socket.socket() as local:
        local.bind(("127.0.0.1", 0))
        port = local.getsockname()[1]
    report = {"cycles_requested":cycles,"cycles_completed":0,"outcome":"FAIL","samples":[]}
    report_path = output / "result.json"
    with Guest(qemu,kernel,disk,port,output/"soak.log",smp=4) as guest:
        recording=False
        try:
            guest.boot(data_expected="/data: OurFS v7",net=True)
            guest.expect("smpstart","Secondary CPUs online=3")
            guest.expect("smpirq on","Secondary SGI routes ready")
            started=time.monotonic()
            for cycle in range(cycles+1):
                guest.expect("trace start","Trace recording")
                recording=True
                guest.expect("svc start -n soak /boot/TCPSRV.ELF 7018 30","Service started")
                for repeat in range(2):
                    listener_ready(guest)
                    echo(port,cycle*2+repeat)
                    if not repeat:
                        guest.expect("svc restart soak","Service restarted")
                guest.expect("svc stop soak",r"active=no .*cleanup=ok")
                guest.expect("svc forget soak","Service forgotten")
                guest.expect("appsmpshell","OurOS EL0 shell")
                guest.app("/boot/PERF.ELF group-backing","PASS: group VM backing")
                guest.app("/boot/PERF.ELF unsupported","Usage: perf",status=2)
                guest.expect("exit","App resources restored")
                guest.expect("trace stop","Trace stopped")
                recording=False
                state=snapshot(guest)
                report["samples"].append({"cycle":cycle,"resources":state})
                if not cycle:
                    for key in ("files","sockets","vm","hypervisor"):
                        if any(state[key]):
                            raise RuntimeError(f"Warm-up left live {key}: {state[key]}")
                elif state!=report["samples"][0]["resources"]:
                    raise RuntimeError(f"Resource drift in cycle {cycle}. See {report_path}")
                report["cycles_completed"]=cycle
            guest.expect("datacheck","PASS: OurFS v7 inode reachability")
            guest.poweroff()
            report.update(outcome="PASS",elapsed_seconds=round(time.monotonic()-started,2))
        except Exception:
            if guest.process.poll() is None:
                try:
                    if recording:
                        guest.expect("trace stop","Trace stopped",5)
                    guest.send("trace dump")
                    begin=len(guest.lines)
                    guest.wait("TRACE JSON BEGIN",10)
                    guest.wait("TRACE JSON END",20)
                    trace=guest.lines[begin:]
                    (output/"failure-trace.json").write_text(
                        "\n".join(trace[trace.index("TRACE JSON BEGIN")+1:-1])+"\n",encoding="utf-8")
                except (RuntimeError,OSError,ValueError):
                    pass  # The unconditional UART artifact retains output from an unresponsive guest.
            raise
        finally:
            report_path.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
    print(f"PASS: {cycles} four-core soak cycles with no resource drift. See {report_path}")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path)
    parser.add_argument("--kernel",type=Path,default=ROOT/"build/handoff-test/kernel.bin")
    parser.add_argument("--output",type=Path,default=ROOT/"build/handoff-test/kernel-soak")
    parser.add_argument("--cycles",type=int,default=32)
    args=parser.parse_args()
    if not 1<=args.cycles<=1000:
        parser.error("--cycles must be between 1 and 1000")
    args.output.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as scratch:
        disk=Path(scratch).resolve()/"soak.img"
        format_disk(args.source,disk,64,data_mib=16,large_index=True)
        run(args.kernel.resolve(),disk,args.output,args.cycles)
