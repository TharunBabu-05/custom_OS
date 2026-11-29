# Phase 9 local TCP client sockets

An EL0 application can connect to a unicast IPv4 peer on the same subnet
as the active background Wi-Fi session. The worker resolves the peer
with ARP, performs the TCP handshake, and moves bytes between the socket
and the radio. Connections are outbound. The send queue holds up to
512 bytes, and the receive window holds up to 1024 bytes. A process can
own two connections. There are three slots total, including sockets whose
close is still in progress. [TCP specification](https://www.rfc-editor.org/rfc/rfc9293.html)

## Application API

The EL0 wrappers in `user/runtime/user.h` use syscalls 50–54. Pass the
peer's four IPv4 octets and a port in host byte order. Leave `reserved`
zero. The kernel chooses the source port. The worker seeds initial TCP
sequence numbers with the board RNG when a background session starts.

| Call | Result |
| --- | --- |
| `uos_tcp_open(&peer)` | Positive handle for an in-progress connection |
| `uos_tcp_status(handle)` | `UOS_EAGAIN` during connection setup or 0 when established |
| `uos_tcp_write(handle, data, bytes)` | Number of bytes queued, or `UOS_EAGAIN` while earlier bytes await acknowledgement |
| `uos_tcp_read(handle, data, capacity)` | Number of stream bytes copied, `UOS_EAGAIN` while empty, or 0 at EOF with a nonempty buffer |
| `uos_tcp_close(handle)` | Releases the handle and queues orderly shutdown of an established connection |

Reads and writes transfer at most 512 bytes per call. Applications can
sleep briefly before retrying `UOS_EAGAIN` and set their own deadlines.
Once connected, there is one data segment in flight. Acknowledged bytes
leave the send queue. Retransmission uses exponential backoff, and the
receiver acknowledges the first missing byte when later data arrives.
Closing connections and completed connections in TIME_WAIT retain their
slots for bounded intervals. An owner exit or successful `exec` releases
its handles. Link loss clears every connection.

This first increment is LAN-only and uses fixed bounds. It handles peer
FIN and RST, the advertised MSS and receive window, partial acknowledgements,
and sequence wraparound. Listening sockets, out-of-order buffering, RTT
estimation, TCP window scaling and Internet routing are later work.
[Retransmission timer specification](https://www.rfc-editor.org/rfc/rfc6298.html)

## Raspberry Pi and Windows test

In PowerShell in `C:\Users\tharu\custom_OS`, update the mounted `OUROSBOOT`
volume. Adjust `$boot` if Windows assigns another drive letter.

```powershell
$boot = 'D:\'
$zip = 'build/rpi5-header/OurOS-Pi5-header-phase9-tcp-boot-update.zip'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip -Apply
```

The preview against Phase 8 selected `OUROS.IMG` and added `TCPCHK.ELF`.
Safely eject the pendrive and boot the Pi. Use the same access point used
for the UDP test. In PuTTY type `exit` from `user:/$`, then run the following
at `>`. Enter the hotspot password at the hidden prompt.

```text
wififiles
wifiinit
wificores
wifiload
wifistart
wificontrol
wificaps
wifiprepare IN
wifiscan
wifitarget Jack's
netup -R Jack's
netinfo
```

Check `TCP sockets=0 enabled=yes` in PuTTY. Verify `ACK address=` for the Pi
and run this in **Windows PowerShell** to check the laptop address.

```powershell
Get-NetIPAddress -InterfaceAlias Wi-Fi -AddressFamily IPv4
```

If your addresses are still the ones used for the successful UDP test,
start the listener in Windows PowerShell with this command.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/tcp-echo.ps1 -BindAddress 10.103.105.51 -PeerAddress 10.103.105.102 -Port 4041
```

Leave that window waiting. In **PuTTY** at `>`, run this command. Keep the
space between the laptop address and port `4041`.

```text
appterm 60 /boot/TCPCHK.ELF 10.103.105.51 4041
```

The app sends `/boot/LARGE.BIN`, checks the returned bytes, and reads EOF
before closing. PuTTY should show `PASS: TCP echoed 16384 bytes. SHA-256`
and `state=exited code=0`. Windows should print `Echoed 16384 bytes. SHA-256`
with the same digest. The standard boot fixture's digest is
`a8c7ef11b44f99d24ca05a81a5cee1be9ed05f4ea2f12df3b83bc2b90e851aa3`.
At the `>` monitor, run `netinfo` to confirm
`TCP sockets=0 enabled=yes`. Use `netdown` when you finish.

## Verification

Native tests exercise a lost SYN, lost data, partial acknowledgements,
reordered and duplicate data, overlap, bad checksums, sequence wraparound,
timeouts, reset, and link loss. On both QEMU profiles, the modeled peer
dropped an initial SYN and the EL0 app retried and verified the 16 KiB
file's SHA-256. The prior UDP socket tests passed on both profiles. The
Windows helper passed a 16 KiB loopback transfer and an orderly close.
The Pi passed the physical 16 KiB file exchange with Windows. Both ends
reported the standard fixture's SHA-256, and the Pi reported exit code 0
with app resources restored. [Pi and Windows capture](../proofs/pi5-tcp-echo-2026-11-22.txt)

| File | SHA-256 |
| --- | --- |
| `OurOS-Pi5-header-phase9-tcp-boot-update.zip` | `3c9e054dd1c1b448c6f8af880b522b2cf14c38804da12381770ddcae36b4a61d` |
| `OUROS.IMG` | `bd5c501403178c22687e9c180c7c501794fb319b10ec35dac7b4497d8cc5f688` |

## Server sockets, send window and default route

This increment adds three features to the same bounded TCP engine.
Native tests cover each one. The QEMU worker test runs `TCPSRV.ELF` against
an in-kernel peer, twice on the same port. On the Pi, a Windows client
reached `TCPSRV.ELF` over the direct cable, and a second server reused the
port while the first connection was in TIME-WAIT. A peer routed through a
real router is still untested.
[TCP engine](../network/tcp.c) · [Host tests](../tests/tcp_host.c) · [Pi capture](../proofs/pi5-tcp-server-2026-11-29.txt)

| Feature | Behavior |
| --- | --- |
| Listen and accept | `uos_tcp_listen(port)` (syscall 102) opens one of two listening ports. A SYN for that port starts a passive open with a hashed initial sequence number; a repeated SYN resends a lost SYN-ACK. The handshake ACK may carry data. `uos_tcp_accept(listener)` (syscall 103) returns a connected handle or `UOS_EAGAIN`, and the listener reports `UOS_EVENT_READ` through event waits while a connection is ready. Each listener holds at most two connections that have not been accepted. Closing it closes those, and connections that were already accepted stay open. `uos_socket_info` reports `UOS_SOCKET_LISTENING`. |
| Send window | Each connection queues up to 4 KiB and sends MSS-sized segments (512 bytes) up to the peer's advertised window, so several segments can be in flight. One retransmission timer covers the oldest unacknowledged byte. On expiry the sender rewinds to that byte and resends (go-back-N) with exponential backoff, and a partial ACK restarts the timer. Writes stay all-or-nothing, so a successful write queued every byte. The receive window is now 4 KiB. |
| Default route | `tcp_set_gateway` and `udp_set_gateway` accept an on-link IPv4 router. Off-link peers resolve the router's MAC with ARP and keep their own IP address in each packet. Wired and Wi-Fi DHCP sessions install the leased router automatically. Without a router, off-link peers still return `UOS_EHOSTUNREACH`. |

Capacity: four connections in total, three per process, and two listeners.

Passive opens validate peer ports before claiming a connection slot.
When the peer sends FIN first, the slot can be reused after OurOS's FIN
is acknowledged and the handle closes. Locally initiated and simultaneous
closes still retain their tuple in `TIME_WAIT`. Native and QEMU tests
cover six consecutive peer-first closes on one port.

### Pi check: echo server

Start a TCP session first: `ethtcpup` on the direct cable with Windows at
`192.0.2.1/30` (set in Administrator PowerShell), `ethdhcp up` with the DHCP
fixture running, or Wi-Fi (`netup <SSID>`). Then start the server from the
`>` monitor. Use `appterm`, not the shell's `run`: `run` gives a program
only 10 seconds (`runio` at most 30) and stops it with exit code 124.

```text
appterm 150 /boot/TCPSRV.ELF 7000 120
```

From Windows, [tcp-client.ps1](../scripts/tcp-client.ps1) connects, sends
a line, closes the write side and compares the echo. `-Address` defaults to
the direct-cable `192.0.2.2`. Pass the leased address for DHCP or Wi-Fi.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/tcp-client.ps1 -Address 192.0.2.2 -Port 7000
```

Windows prints `PASS: TCP echo matched.` and the Pi prints
`PASS: tcpsrv echoed 18 bytes and closed.`. You can start a second server
on the same port right away. Afterward, `NETSTAT.ELF` should show no
established connections, and closed ones may stay in `time_wait` for up to
60 seconds.
