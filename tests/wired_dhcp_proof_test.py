from pathlib import Path
import runpy
import unittest


verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/verify-wired-dhcp.py"))["verify"]
BOOT = "OurOS: AArch64 kernel booted\nBoard=rpi5-header entered EL2 running EL1\n"
START = "> ethdhcp up\nEthernet DHCP activation started. Use ethlease.\n"
NO_IP = "> ethaddr ip\nNo active Ethernet IPv4 address. Use ethlease for DHCP status.\n"
TCP = "> appterm 35 /boot/TCPCHK.ELF 192.0.2.5 4041 half\n"
TCP_OK = TCP + "PASS: TCP echoed 16384 bytes. SHA-256 hash\nPASS: TCP write half-close acknowledged.\n"
CLOSED = ("> ethprobe\nphy=1 link=up\n" + NO_IP +
          "> ethstatus\nEthernet state=down Mbps=0 losses=0 recoveries=0 speed_changes=0 dma=0 phy=0\n"
          "> appterm 5 /boot/NETSTAT.ELF\nTCP session=down generation=1 slots=0/3\n"
          "UDP session=down generation=1 slots=0/4\n" + TCP +
          "TCP requires an active TCP network session.\nprocess=1 state=exited code=1\n")


def lease(state="bound", requests=0, rebinds=0, done=0, remaining=110, gateway=False):
    router = " router=192.0.2.1" if gateway else ""
    active = "yes" if state == "bound" else "no"
    return (f"> ethlease\nEthernet DHCP state={state} result=0\n"
            f"ACK address=192.0.2.2 server=192.0.2.1 lease_seconds=120 mask=255.255.255.252{router}"
            f" renewal_seconds=35 rebind_seconds=80\nLease active={active}\n"
            f"DHCP renewal=idle requests={requests} rebroadcasts={rebinds} completed={done}"
            f" remaining_seconds={remaining}\n")


def log(mode, *events, gateway=False):
    header = f"DHCP fixture on adapter (ifIndex=5), Windows=192.0.2.1 Pi=192.0.2.2 mode={mode}\n"
    timers = "Lease 120s. T1 35s. T2 80s. Start ethdhcp up on the Pi.\n"
    router = "Advertised router=192.0.2.1\n" if gateway else ""
    return header+timers+router+"".join(f"{i}.0s xid=4ead284e {event}\n"
                                       for i, event in enumerate(("DISCOVER -> OFFER", "REQUEST -> ACK", *events)))


class WiredDhcpProofTest(unittest.TestCase):
    def test_renewal_requires_pi_counters_in_the_same_session(self):
        uart = BOOT+START+lease(remaining=86)+lease(requests=1, done=1)
        fixture = log("Ack", "RENEW -> ACK").replace("\n", "\r\n")
        verify(uart, "renewal", [fixture])
        for changed in (uart.replace("completed=1", "completed=0"),
                        uart.replace("remaining_seconds=110", "remaining_seconds=82"),
                        uart.replace("remaining_seconds=86\n", "remaining_seconds=86\n"+START),
                        uart.replace("> ethlease", "> echo")):
            with self.assertRaises(ValueError):
                verify(changed, "renewal", [fixture])

    def test_rebind_and_nak(self):
        uart = (BOOT+START+lease(remaining=41)+lease(requests=2, rebinds=1, done=1)
                +START+lease()+lease("nak", requests=1, remaining=0)+NO_IP)
        fixtures = [log("Rebind", "RENEW -> deliberately unanswered", "REBIND -> ACK"),
                    log("Nak", "RENEW -> NAK")]
        verify(uart, "rebind", fixtures[:1])
        with self.assertRaises(ValueError):
            verify(uart.replace("rebroadcasts=1", "rebroadcasts=0"), "rebind", fixtures[:1])
        verify(uart.replace("> ethaddr ip\n", "> ethaddr ip \n"), "rebind-nak", fixtures)
        for changed in (uart.replace("rebroadcasts=1", "rebroadcasts=0"),
                        uart.replace("state=nak", "state=expired"), uart.removesuffix(NO_IP),
                        uart.replace("Lease active=no", "Lease active=yes")):
            with self.assertRaises(ValueError):
                verify(changed, "rebind-nak", fixtures)
        with self.assertRaises(ValueError):
            verify(uart, "rebind-nak", list(reversed(fixtures)))

    def test_expiry_and_off_link_recovery(self):
        uart = (BOOT+START+lease(gateway=True)+TCP_OK+
                lease("expired", requests=2, rebinds=1, remaining=0, gateway=True)+
                CLOSED+START+lease(gateway=True)+TCP_OK)
        fixtures = [log("Silence", "RENEW -> deliberately unanswered", "REBIND -> deliberately unanswered",
                        gateway=True), log("Ack", gateway=True)]
        verify(uart, "expiry", fixtures)
        for changed in (uart.replace("link=up", "link=down"), uart.replace("session=down", "session=up"),
                        uart.replace("dma=0", "dma=1"),
                        uart.replace("requires an active TCP network session", "operation timed out"),
                        uart.removesuffix(TCP_OK)):
            with self.assertRaises(ValueError):
                verify(changed, "expiry", fixtures)
        with self.assertRaises(ValueError):
            verify(uart, "expiry", [fixtures[0]+"10.0s xid=abcdef00 REBIND -> ACK\n", fixtures[1]])
