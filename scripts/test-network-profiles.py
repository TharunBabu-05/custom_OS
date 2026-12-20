"""Reopen a saved profile and recover the previous profile from invalid data."""
import argparse
from pathlib import Path
import runpy
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WORK = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))


def verify(source, output):
    with tempfile.TemporaryDirectory(dir=output) as raw:
        disk = Path(raw) / "profile.img"
        WORK["format_v7"](source, disk, 32, path_cow=True)
        def guest(name):
            return WORK["Guest"](ROOT / ".dist/qemu/qemu-system-aarch64.exe",
                                 ROOT / "build/handoff-test/kernel.bin", disk, 0, output / f"{name}.log")
        with guest("save") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("netdiag", "Primary/wired offline")
            g.expect("netprofile save qemu", "Network profile saved")
            g.expect("netprofile save dual fixture-network", "Network profile saved")
            g.expect("netprofile show", "Network profile: dual fixture-network")
            g.expect("netprofile save invalid", "Usage: netprofile")
            g.expect("netprofile show", "Network profile: dual fixture-network")
            g.poweroff()
        with guest("reopen") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("netprofile show", "Network profile: dual fixture-network")
            g.expect("write /data/net-profile invalid", ">")
            g.expect("netprofile apply", "Using previous network profile")
            g.wait("virtio-net DHCP started")
            for _ in range(45):
                state=g.expect("qnet",r"virtio-net (ready|down) address=")
                if state.group(1)=="ready":
                    break
                time.sleep(1)
            else:
                raise RuntimeError("Saved DHCP profile did not connect")
            g.expect("netdiag",r"Primary/wired online address=10\.0\.2\.15 gateway=10\.0\.2\.2 resolver=10\.0\.2\.3")
            g.expect("qnet down", "virtio-net stopped")
            g.expect("netdiag", "Primary/wired offline")
            g.poweroff()
    print("PASS: persisted dual-uplink SSID, malformed profile fallback, applied DHCP profile and live/offline diagnostics.")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=False)
    verify(args.source.resolve(),args.output.resolve())
