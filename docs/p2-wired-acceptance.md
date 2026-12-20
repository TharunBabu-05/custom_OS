# P2.1 wired Ethernet acceptance

Use the Pi 5 header UART image and a direct Ethernet cable between the
Pi and the Windows test adapter. The Windows fixture responds only to
the OurOS wired MAC on the selected adapter. Its optional router is
the Windows adapter itself. Keep the cable off a shared LAN while
serving these test leases.

Verify in this order and pair each Pi capture with the matching fixture
log. Store candidates in `build/pi5-p2`, one UART capture per scenario.
Prepare a separate cold boot for each capture. For the rebind/NAK
scenario keep the same boot and UART file open across both modes.

```powershell
Set-Location 'C:\Users\tharu\custom_OS'
New-Item -ItemType Directory -Force build/pi5-p2 | Out-Null
Get-NetAdapter | Format-Table Name,Status,LinkSpeed
Get-NetIPAddress -InterfaceAlias 'Ethernet 3' -AddressFamily IPv4
```

If the dedicated adapter needs its test address, run from an elevated
PowerShell. Keep its default gateway empty.

```powershell
New-NetIPAddress -InterfaceAlias 'Ethernet 3' -IPAddress 192.0.2.1 -PrefixLength 30
```

Start the capture before powering on the Pi. Substitute
`rebind-nak.txt` or `expiry.txt` for later boots. Ctrl+] closes the
Windows serial console.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Log build/pi5-p2/renewal.txt
```

In a second, elevated PowerShell window, define this function for the
fixture runs. Adjust the adapter name to match the direct cable.

```powershell
function Start-OurDhcp {
    param([string]$Mode, [string]$Log, [switch]$Router)
    $options = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', 'scripts/rpi5-dhcp-fixture.ps1',
        '-InterfaceAlias', 'Ethernet 3', '-Mode', $Mode, '-TemporaryFirewallRule',
        '-LeaseSeconds', '120', '-T1Seconds', '35', '-T2Seconds', '80', '-TimeoutSeconds', '180'
    )
    if ($Router) { $options += '-AdvertiseRouter' }
    powershell @options | Tee-Object -FilePath "build/pi5-p2/$Log"
}
```

At the Pi monitor use `exit` first if the startup shell has opened.
Run `ethup` and repeat `ethprobe` until it prints `link=up`.
Start the fixture before `ethdhcp up`. Wait for each command to finish
before entering the next one.

## Renewal

Verified on December 13, 2026. Windows sent the first renewal ACK 35.1
seconds after the initial lease ACK. The Pi remained bound, reported one
completed renewal and zero rebroadcasts, and raised its remaining lifetime
from 92 to 115 seconds.
[Pi UART excerpts and Windows fixture log](../proofs/pi5-wired-dhcp-renewal-2026-12-13.txt)

```powershell
Start-OurDhcp Ack ack-host.txt
```

```text
ethdhcp up
ethdhcp wait
ethlease
ethstatus
ethstats
```

Repeat `ethlease` about every five seconds until the Pi shows
`requests` and `completed` above zero and `remaining_seconds` has
increased compared with a pre-T1 sample. Use `ethdown` afterward.

```powershell
python scripts/verify-wired-dhcp.py renewal build/pi5-p2/renewal.txt build/pi5-p2/ack-host.txt
```

## Rebind and NAK

Rebinding passed on December 13, 2026. Windows left T1 unanswered and
ACKed the T2 broadcast 80.1 seconds after the initial ACK. The Pi
reported one rebroadcast and one completed exchange, and its remaining
lifetime rose from 42 to 116 seconds. In a fresh lease, Windows replied
to the T1 request with a NAK 35.1 seconds after the initial ACK. The
Pi entered `state=nak`, reported zero remaining seconds and withdrew its
active IPv4 address.
[Pi rebind and NAK evidence](../proofs/pi5-wired-dhcp-rebind-2026-12-13.txt)

```powershell
Start-OurDhcp Rebind rebind-host.txt
```

```text
ethdhcp up
ethdhcp wait
ethlease
```

Repeat `ethlease` about every five seconds through T2. The Windows
fixture leaves the unicast requests unanswered and ACKs the T2
broadcast. The Pi must record a rebroadcast, a completed exchange and
a fresh remaining lifetime. At the Pi use `ethdown` and then `ethup`.
Finish the old fixture before starting the next one.

```powershell
Start-OurDhcp Nak nak-host.txt
```

```text
ethdhcp up
ethdhcp wait
ethlease
```

Repeat `ethlease` through T1 until it prints `state=nak`, then run
`ethaddr ip` to confirm the address has been withdrawn. Capture that
state before restarting the client.

```powershell
python scripts/verify-wired-dhcp.py rebind-nak build/pi5-p2/rebind-nak.txt build/pi5-p2/rebind-host.txt build/pi5-p2/nak-host.txt
```

For a clean NAK-only rerun, start a new cold-boot log `nak.txt` and follow
only the NAK fixture and monitor steps above.

```powershell
python scripts/verify-wired-dhcp.py nak build/pi5-p2/nak.txt build/pi5-p2/nak-host.txt
```

## Expiry, route removal and recovery

Verified on December 13, 2026. The Windows fixture left T1 and T2
unanswered. At expiry the Pi still reported carrier up, withdrew its
IPv4 address and closed both socket sessions. The off-subnet TCP probe
returned a network-down error. A fresh lease restored the address and
gateway, and the 16 KiB TCP echo and half-close passed again with the
same SHA-256.
[Pi expiry and recovery evidence](../proofs/pi5-wired-dhcp-expiry-2026-12-13.txt)

Use `192.0.2.5` as a second address on the Windows test adapter. From
the Pi's `192.0.2.2/30` it is off-link and uses the DHCP router at
`192.0.2.1`. Windows owns both addresses on the direct cable.

```powershell
New-NetIPAddress -InterfaceAlias 'Ethernet 3' -IPAddress 192.0.2.5 -PrefixLength 30
Start-OurDhcp Silence silence-host.txt -Router
```

In a third Windows terminal, start the echo server for the baseline.
It serves one peer and exits. Use the same command again for recovery.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/tcp-echo.ps1 -BindAddress 192.0.2.5 -PeerAddress 192.0.2.2 -Port 4041 -WaitForClientFin
```

```text
ethdhcp up
ethdhcp wait
appterm 35 /boot/TCPCHK.ELF 192.0.2.5 4041 half
```

Keep the cable connected and poll `ethlease` through expiry. Do not
stop the client or pull the cable to trigger it. After `state=expired`,
run these checks before starting a fresh acquisition.

```text
ethprobe
ethaddr ip
ethstatus
ethstats
appterm 5 /boot/NETSTAT.ELF
appterm 35 /boot/TCPCHK.ELF 192.0.2.5 4041 half
```

`ethprobe` must still report `link=up`. Both transport sessions must
be down, and the socket check must report that it requires an active
TCP network session. `ethdhcp renew` requires an active lease.
Recover using a fresh `ethdhcp up` once an answering server is running.

```powershell
Start-OurDhcp Ack recovery-host.txt -Router
```

Restart the Windows echo server and run these Pi commands.

```text
ethdhcp up
ethdhcp wait
ethaddr ip
appterm 35 /boot/TCPCHK.ELF 192.0.2.5 4041 half
ethdown
```

```powershell
python scripts/verify-wired-dhcp.py expiry build/pi5-p2/expiry.txt build/pi5-p2/silence-host.txt build/pi5-p2/recovery-host.txt
```

## Replay the archived Pi evidence

The renewal capture and the combined rebind, NAK, expiry, and recovery run
are archived with terminal edits normalized. The combined run retains one
mistyped `ehtprobe` command. Replay permits only that documented rejection.
The Windows fixture logs are included in the repository. The expiry excerpt
remains linked above for the shorter chronology.

```powershell
python scripts/verify-wired-dhcp.py renewal proofs/pi5-wired-dhcp-renewal-2026-12-13.txt proofs/wired-dhcp/ack-2026-12-13.log
python scripts/verify-wired-dhcp.py rebind-nak proofs/pi5-wired-dhcp-rebind-2026-12-13.txt proofs/wired-dhcp/rebind-2026-12-13.log proofs/wired-dhcp/nak-2026-12-13.log --operator-typo ehtprobe
python scripts/verify-wired-dhcp.py expiry proofs/pi5-wired-dhcp-rebind-2026-12-13.txt proofs/wired-dhcp/silence-2026-12-13.log proofs/wired-dhcp/recovery-2026-12-13.log --operator-typo ehtprobe
```

## Route selection

The Pi network paths now use separate workers and IPv4 TCP/UDP link state.
For new sockets, the most specific connected subnet wins. With two default
gateways, Ethernet wins. When a link goes down, its existing sockets report
network down and new connections can use the surviving link. On Ethernet
carrier return, the worker obtains a fresh DHCP lease. QEMU covers both
workers, source and gateway selection, socket loss and route restoration.
Physical dual-uplink acceptance is pending.

For a current build on a Gigabit switch, capture `ethstatus`, `ethlease`
and `ethstats` before and after sending traffic to a Gigabit-capable peer.
Record the actual negotiated rate and the deltas for submitted and completed
TX, received frames, RX overruns and RX batches. Repeat the same traffic
with a storage workload running. Record application bytes, elapsed time
and unanswered UDP probes for each pass. Repeat after unplugging and
reconnecting Ethernet, and capture the new lease and route.

For persistent failover, save `netprofile save dual SSID` on writable data,
then run `netprofile show` and `netprofile apply` after reboot. The profile
retains the SSID and prompts for Wi-Fi credentials. With both interfaces
online, use a routed HTTPS peer reachable through either interface and
start a bounded download with `httpget ADDRESS PORT HOST download:/PATH
ROOT.DER TARGET SHA256` from the application shell. Use a server with a
strong ETag and Range support. Disconnect Ethernet during the response
body, capture the Range request on the peer, and verify the final hash.
After reconnecting, capture `ethstatus`, `ethlease`, and `netroute PEER_IP`
to show which route a fresh connection uses.

On December 13, 2026, the P2 build selected Wi-Fi for the on-link Windows
peer. The 16 KiB TCP echo and half-close passed with matching SHA-256
digests. Wired DHCP received no replies in that session.
[Pi and Windows capture](../proofs/pi5-p2-wifi-tcp-2026-12-13.txt)

Use [the Pi 5 P2 acceptance ZIP](../image_files/OurOS-Pi5-header-p2-acceptance.zip).
The ZIP contains a full disk image, so flashing it replaces the target's
partitions. Preserve any data you need before writing the image. Set up
Ethernet DHCP and a WPA3 Wi-Fi connection on the Pi. Both uplinks must be
able to reach the same IPv4 TCP echo server through their gateways. Use the
server's IPv4 address wherever `PEER_IP` appears. A direct Windows-to-Pi cable
with the DHCP fixture alone only proves the wired scenarios above.

Capture on COM3 from power-on. Bring up the Wi-Fi background session using
[the radio preparation instructions](background-networking.md), then enter the
following at the monitor. Repeat `ethprobe` until it reports `link=up`.

```text
netinfo
ethup
ethprobe
ethdhcp up
ethdhcp wait
ethlease
netroute PEER_IP
```

Expect an active Wi-Fi session with TCP enabled, a bound Ethernet lease, and
`interface=ethernet` for `PEER_IP`. Run an echo listener on the host before each
of the three `half` runs below. For the `hold` run, start a fresh listener and
pull the cable as soon as the Pi prints `TCP connected`. If using the Windows
fixture on the echo host, set `-BindAddress` to `PEER_IP` and pass the current
Pi source from `netroute` as `-PeerAddress`.

```text
appterm 35 /boot/TCPCHK.ELF PEER_IP 4041 half
appterm 75 /boot/TCPCHK.ELF PEER_IP 4041 hold
ethstatus
netroute PEER_IP
appterm 35 /boot/TCPCHK.ELF PEER_IP 4041 half
```

The held TCP connection should report network down. Ethernet should be
waiting, and the second successful echo should use the Wi-Fi address.
Reconnect the Ethernet cable, poll `ethlease` until it is bound again, and
restart the echo listener for the wired source address.

```text
ethlease
netroute PEER_IP
appterm 35 /boot/TCPCHK.ELF PEER_IP 4041 half
```

```powershell
python scripts/verify-p2-platform.py routes build/pi5-p2/routes.txt --peer PEER_IP
```

Keep both the UART capture and the host echo output. The `netroute` samples
must show `ethernet`, `wifi`, then `ethernet`, with matching echo hashes and
different wired and Wi-Fi source addresses.
