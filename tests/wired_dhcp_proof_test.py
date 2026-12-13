from pathlib import Path
import runpy
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROOFS = ROOT / "proofs"
verifier = runpy.run_path(str(ROOT / "scripts/verify-wired-dhcp.py"))
verify, read = verifier["verify"], verifier["read"]
BOOT = "OurOS: AArch64 kernel booted\nBoard=rpi5-header entered EL2 running EL1\n"
START = "> ethdhcp up\nEthernet DHCP activation started. Use ethlease.\n"
NO_IP = "> ethaddr ip\nNo active Ethernet IPv4 address. Use ethlease for DHCP status.\n"
TCP = "> appterm 35 /boot/TCPCHK.ELF 192.0.2.5 4041 half\n"
HASH = "a8c7ef11b44f99d24ca05a81a5cee1be9ed05f4ea2f12df3b83bc2b90e851aa3"
TCP_OK = TCP + f"PASS: TCP echoed 16384 bytes. SHA-256 {HASH}\nPASS: TCP write half-close acknowledged.\n"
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
    def test_archived_physical_runs(self):
        renewal = read(PROOFS / "pi5-wired-dhcp-renewal-2026-12-13.txt")
        combined = read(PROOFS / "pi5-wired-dhcp-rebind-2026-12-13.txt")
        for scenario, uart, modes, typo in (
                ("renewal", renewal, ("ack",), None),
                ("rebind-nak", combined, ("rebind", "nak"), "ehtprobe"),
                ("expiry", combined, ("silence", "recovery"), "ehtprobe")):
            with self.subTest(scenario=scenario):
                logs = [read(PROOFS / "wired-dhcp" / f"{mode}-2026-12-13.log") for mode in modes]
                verify(uart, scenario, logs, typo)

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
        verify(BOOT+START+lease()+lease("nak", requests=1, remaining=0)+NO_IP, "nak", fixtures[1:])
        for changed in (uart.replace("rebroadcasts=1", "rebroadcasts=0"),
                        uart.replace("state=nak", "state=expired"), uart.removesuffix(NO_IP),
                        uart.replace("Lease active=no", "Lease active=yes")):
            with self.assertRaises(ValueError):
                verify(changed, "rebind-nak", fixtures)
        with self.assertRaises(ValueError):
            verify(uart, "rebind-nak", list(reversed(fixtures)))

    def test_uart_echo_edits_and_explicit_historical_typo(self):
        uart = (BOOT + "> ehtprobe'\b \b\r\nUnknown command. Type help.\r\n" + START +
                lease(remaining=86) + lease(requests=1, done=1).replace("> ethlease", "> ethlex\b \base"))
        fixtures = [log("Ack", "RENEW -> ACK")]
        with self.assertRaisesRegex(ValueError, "Unknown command"):
            verify(uart, "renewal", fixtures)
        verify(uart, "renewal", fixtures, "ehtprobe")
        with self.assertRaisesRegex(ValueError, "Unknown command"):
            verify(uart.replace("ehtprobe", "unknown"), "renewal", fixtures, "ehtprobe")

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
        changed_hash = uart.removesuffix(TCP_OK) + TCP_OK.replace(HASH, "0" * 64)
        with self.assertRaisesRegex(ValueError, "SHA-256 changed"):
            verify(changed_hash, "expiry", fixtures)
