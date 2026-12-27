"""Gate repeated TCP, subprocess, mapping and service teardown on four CPUs."""

import argparse
import hashlib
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
tcp_echo = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))["tcp_echo"]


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
    managed, free, allocated = result["pages"]
    if managed != free+allocated:
        raise RuntimeError("Invalid page accounting in soak snapshot")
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


def mixed_cycle(guest, report):
    with tcp_echo(expected=None) as port:
        guest.send(f"run -t 90 /boot/PERF.ELF mixed-load 10.0.2.2 {port}")
        while True:
            row = guest.wait(r"^MIXED shell (\d+) (\d+) (\d+)$|^child exit=(\d+)$|"
                             r"^MIXED writeback peak=(\d+) limit=\d+ wait_us=(\d+) sync_us=(\d+) peak_pages=(\d+)$|"
                             r"^MIXED admission_us=(\d+)$", 100)
            if row[4] is not None:
                if row[4] != "0":
                    raise RuntimeError(f"Mixed pressure workload failed: {row[0]}")
                break
            if row[5] is not None:
                for key, value in zip(("group_writeback_depth","writeback_wait_us","writeback_sync_us","group_pages"),row.groups()[4:8]):
                    report["high_water"][key]=max(report["high_water"].get(key,0),int(value))
            elif row[9] is not None:
                report["high_water"]["tcp_admission_us"]=max(report["high_water"].get("tcp_admission_us",0),int(row[9]))
            else:
                report["worst_shell_us"] = max(report["worst_shell_us"], int(row[3])-int(row[2]))


def run(kernel, disk, output, cycles, duration=None, mixed=False):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    with socket.socket() as local:
        local.bind(("127.0.0.1", 0))
        port = local.getsockname()[1]
    def digest(path):
        with path.open("rb") as stream:
            return hashlib.file_digest(stream, "sha256").hexdigest()
    report = {"cycles_requested":cycles if duration is None else None,
              "kernel_sha256":digest(kernel),"initial_disk_sha256":digest(disk),
              "qemu_sha256":digest(qemu),"mixed":mixed,
              "duration_requested_seconds":duration,"cycles_completed":0,"outcome":"RUNNING",
              "samples":[],"worst_cycle_seconds":0,"worst_shell_us":0,"high_water":{}}
    report_path = output / "result.json"
    def save():
        pending=report_path.with_suffix(".tmp")
        pending.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
        pending.replace(report_path)

    initial = baseline = latest = None
    started=time.monotonic()
    with Guest(qemu,kernel,disk,0 if mixed else port,output/"soak.log",smp=4,virtio_storage=mixed) as guest:
        recording=False
        shell=False
        try:
            guest.boot(data_expected="/data: OurFS v7",net=True)
            guest.expect("smpstart","Secondary CPUs online=3")
            guest.expect("smpirq on","Secondary SGI routes ready")
            if mixed:
                free=int(guest.expect("meminfo", r"free_pages=(\d+)")[1])
                guest.expect(f"vmpressure {free+128} {free+136}", "VM pressure v1")
            initial=snapshot(guest)
            report["initial_resources"]=initial
            save()
            started=time.monotonic()
            cycle=0
            while (cycle<=cycles if duration is None else
                   cycle<=1 or time.monotonic()-started<duration):
                cycle_started=time.monotonic()
                guest.expect("trace start","Trace recording")
                recording=True
                if mixed:
                    guest.expect("svc start -n soak /boot/IPCECHO.ELF serve soak","Service started")
                    guest.expect("svc restart soak","Service restarted")
                    guest.monitor_app("appexec /boot/IPCECHO.ELF call soak restarted","IPC echo matched: restarted")
                else:
                    guest.expect("svc start -n soak /boot/TCPSRV.ELF 7018 30","Service started")
                    for repeat in range(2):
                        listener_ready(guest)
                        echo(port,cycle*2+repeat)
                        if not repeat:
                            guest.expect("svc restart soak","Service restarted")
                if not mixed:
                    guest.expect("svc stop soak",r"active=no .*cleanup=ok")
                    guest.expect("svc forget soak","Service forgotten")
                guest.expect("appsmpshell","OurOS EL0 shell")
                shell=True
                guest.app("/boot/PERF.ELF unsupported","Usage: perf",status=2)
                if mixed:
                    guest.app("/boot/PERF.ELF pressure-quota","PASS: group pressure reports a quota refusal")
                    guest.app("run -t 30 /boot/PERF.ELF writeback","PASS: both writeback groups")
                    mixed_cycle(guest,report)
                else:
                    guest.app("/boot/PERF.ELF group-backing","PASS: group VM backing")
                guest.expect("exit","App resources restored")
                shell=False
                if mixed:
                    totals=guest.expect("vmpressure",r"pressure_events=(\d+) evictions=(\d+)")
                    report["pressure_events"],report["evictions"]=map(int,totals.groups())
                    guest.expect("svc stop soak",r"active=no .*cleanup=ok")
                    guest.expect("svc forget soak","Service forgotten")
                guest.expect("trace stop","Trace stopped")
                recording=False
                latest=snapshot(guest)
                report["samples"].append({"cycle":cycle,"resources":latest})
                if len(report["samples"])>65:
                    del report["samples"][1]
                if not cycle:
                    baseline=latest
                    report["baseline_resources"]=baseline
                    for key in ("files","sockets","vm","hypervisor"):
                        if any(latest[key]):
                            raise RuntimeError(f"Warm-up left live {key}: {latest[key]}")
                elif latest!=baseline:
                    raise RuntimeError(f"Resource drift in cycle {cycle}. See {report_path}")
                peak=guest.expect("meminfo",r"peak_allocated_pages=(\d+)")
                report["high_water"]["allocated_pages"]=int(peak[1])
                report["worst_cycle_seconds"]=max(report["worst_cycle_seconds"],round(time.monotonic()-cycle_started,3))
                report["cycles_completed"]=cycle
                report["elapsed_seconds"]=round(time.monotonic()-started,2)
                save()
                cycle+=1
            guest.expect("datacheck","PASS: OurFS v7 inode reachability")
            # The runtime security monitor (task 597) must stay quiet all soak.
            alerts=guest.expect("secmon",r"SECMON on events=(\d+) dropped=\d+ alerts=(\d+)")
            report["secmon_events"],report["secmon_alerts"]=int(alerts[1]),int(alerts[2])
            if report["secmon_alerts"]:
                guest.send("secmon alerts")
                rows=[guest.wait(r"SECMON alert rule=.*",5).group(0) for _ in range(min(8,report["secmon_alerts"]))]
                raise RuntimeError(f"Security monitor raised {alerts[2]} alerts during the soak: {rows}")
            guest.poweroff()
            report.update(outcome="PASS",elapsed_seconds=round(time.monotonic()-started,2))
        except Exception as error:
            report["error"]=str(error)
            observed=None
            if guest.process.poll() is None:
                try:
                    if shell:
                        guest.expect("exit","App resources restored",5)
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
                try:
                    observed=snapshot(guest)
                except (RuntimeError,OSError):
                    pass
            report["resource_diff"]={key: {"baseline":value,"observed":(observed or latest or {}).get(key)}
                                     for key,value in (baseline or initial or {}).items()
                                     if value!=(observed or latest or {}).get(key)}
            raise
        finally:
            if report["outcome"]=="RUNNING":
                report["outcome"]="FAIL"
            report["elapsed_seconds"]=round(time.monotonic()-started,2)
            save()
    print(f"PASS: {report['cycles_completed']} four-core soak cycles with no resource drift. See {report_path}")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path)
    parser.add_argument("--kernel",type=Path,default=ROOT/"build/handoff-test/kernel.bin")
    parser.add_argument("--output",type=Path,default=ROOT/"build/handoff-test/kernel-soak")
    mode=parser.add_mutually_exclusive_group()
    mode.add_argument("--cycles",type=int,default=32)
    mode.add_argument("--duration-seconds",type=int)
    mode.add_argument("--overnight",action="store_true",help="Run the mixed workload for eight hours")
    parser.add_argument("--mixed",action="store_true",help="Include concurrent disk/TCP/VM pressure")
    args=parser.parse_args()
    if not 1<=args.cycles<=1000:
        parser.error("--cycles must be between 1 and 1000")
    duration=8*60*60 if args.overnight else args.duration_seconds
    if duration is not None and duration<1:
        parser.error("--duration-seconds must be positive")
    args.output.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as scratch:
        disk=Path(scratch).resolve()/"soak.img"
        format_disk(args.source,disk,64,data_mib=16,large_index=True)
        run(args.kernel.resolve(),disk,args.output,args.cycles,duration,args.mixed or duration is not None)
