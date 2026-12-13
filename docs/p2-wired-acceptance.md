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

## Separate route-selection change

The Pi network paths currently share one worker slot and one IPv4 TCP/UDP
link configuration. The proposed scope is concurrent interface contexts,
per-interface IPv4 address and gateway ownership, and a preference for a
live wired default over Wi-Fi for new connections. Carrier or lease loss
should withdraw only the affected routes, so new traffic can use the other
link. Check deterministic preference, fallback and restoration in QEMU,
then capture successful application traffic with both interfaces up,
after pulling Ethernet and after reconnecting it. Existing connections
bound to the lost interface should return a network error. This change
requires separate approval.

Archive the three passing UART captures and the eventual dual-interface
capture with their date, build stamp, and fixture evidence. Register each
UART capture in `proofs/captures.json`, then update the proven scope in
`docs/feature-status.yml` and regenerate the proof matrix and README table.
