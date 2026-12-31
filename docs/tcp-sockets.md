# Phase 9 local TCP client sockets

An EL0 application can connect to a unicast IPv4 peer on the same subnet
as the active background Wi-Fi session. The worker resolves the peer
with ARP, performs the TCP handshake, and moves bytes between the socket
and the radio. The current stack also supports listening, on-link routing
through a DHCP gateway, IPv6 on QEMU, and 4 KiB send and receive queues
per connection. [TCP specification](https://www.rfc-editor.org/rfc/rfc9293.html)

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

Reads and writes transfer up to 512 bytes per call. Use socket readiness
and an application deadline when a call returns `UOS_EAGAIN`. Acknowledged
bytes leave the send queue, and several segments can be in flight within
both the advertised receive window and the congestion window. Closing
connections and TIME_WAIT retain their slots for bounded intervals.
Process exit, successful `exec`, and link teardown release owned handles.

TCP negotiates timestamps during connection setup. Negotiated connections
echo the most recent accepted timestamp, reject stale timestamps while the
PAWS validity interval is active, and use timestamp echoes for RTT samples.
The 60-byte header limit allows three SACK blocks with timestamps.

## Supervised listeners and route changes

Use `svc start -n NAME -b primary ADDRESS ELF [arguments]` to restrict
TCP listeners to a local address on the primary interface. Use
`-b secondary ADDRESS` for the secondary IPv4 interface. On Pi 5 these
IPv4 interfaces are Ethernet and Wi-Fi. QEMU also supports binding to an
assigned IPv6 address on its primary interface. The application chooses
the port and must use the matching address family. The restriction is
inherited by service children. Without `-b`, existing wildcard behavior
applies. A SYN for a bound port on another local interface receives a
TCP reset when the stack has capacity to send one.

Active TCP and UDP sockets retain the route selected at open. Loss of
that interface signals an error or hangup and I/O returns `UOS_ENETDOWN`.
A new socket uses the best available route. Keep an absolute deadline
across retries and retry only application operations that can safely be
repeated. Sockets already running on the surviving interface continue
using it after the preferred route returns.

In QEMU use `qnet dnsinfo` to see the interface, route generation, and
send count for the monitor's IPv4 DNS query. A send count of zero on a
completed query indicates a cache hit. The monitor scopes replies to
the resolver endpoint and selected route generation. An NXDOMAIN
response can be cached when it includes a matching authority SOA. Its
lifetime is the lower of the SOA TTL and MINIMUM, capped at 300 seconds.

Run `qnet trace on PORT`, reproduce the connection, then run
`qnet trace off` and `qnet trace show`. The bounded 128-record trace
contains TCP tuples, sequence and acknowledgment numbers, firewall
decisions, open and retry events, and loss of the associated link.
It records no payload bytes and reports how many records were overwritten.
The QEMU network workflow publishes a local packet capture and a
correlation report, plus a mixed HTTP/SSH report with per-client timing,
independent-request p95, and sampled resource high-water marks.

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
| Listen and accept | `uos_tcp_listen(port)` (syscall 102) opens one of four listening ports. A SYN for that port starts a passive open with a hashed initial sequence number; a repeated SYN resends a lost SYN-ACK. The handshake ACK may carry data. `uos_tcp_accept(listener)` (syscall 103) returns a connected handle or `UOS_EAGAIN`, and the listener reports `UOS_EVENT_READ` through event waits while a connection is ready. Each listener holds at most two connections that have not been accepted. Closing it closes those, and connections that were already accepted stay open. `uos_socket_info` reports `UOS_SOCKET_LISTENING`. |
| Send window | Each connection queues up to 4 KiB. Its send budget follows the smaller of the advertised receive window and congestion window. One timer covers the oldest outstanding segment. Three duplicate acknowledgements trigger fast retransmission, and a timeout reduces the congestion window to one MSS. |
| Default route | `tcp_set_gateway` and `udp_set_gateway` accept an on-link IPv4 router. Off-link peers resolve the router's MAC with ARP and keep their own IP address in each packet. Wired and Wi-Fi DHCP sessions install the leased router automatically. Without a router, off-link peers still return `UOS_EHOSTUNREACH`. |

The default capacity is four connections in total, three per process, and
four listeners. On AArch64, `tcpscale on` before network startup selects an
on-demand table of up to 1,024 connection slots. `tcpscale` reports the
allocated slot count and configured ceiling. The expanded profile allows
up to 64 pending connections per listener and 1,023 owned connections per
process, subject to available memory. Additional slots remain reusable until
the last network interface goes offline, when they return to the heap.
`tcpscale off` restores the default profile while offline. Event sets can
hold 512 entries, including raw TCP handles and timer handles.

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

## Network services in QEMU

Start the guest Ethernet session with `qnet up` at the monitor. Receive
completions arrive by interrupt: the VirtIO-net IRQ handler acknowledges
the device and makes the network worker due at once, a socket write does
the same so queued data leaves without waiting, and the 10 ms poll stays
for protocol timers. `qnet irq off` (while the link is down) selects the
polled path; `qnet` shows `irq=on|off irqs=N`.
`scripts/test-virtio-net-irq-qemu.py` compares the two: a 32-byte echo
takes about 0.9 ms instead of about 20 ms, and four echo streams on four
CPUs run together (task 530). Use
`tcpcc newreno` or `tcpcc cubic` before opening sockets to choose their
congestion controller. NewReno is the boot default. Both modes negotiate
SACK and window scaling and use the same bounded loss-recovery path.
[NewReno](https://www.rfc-editor.org/rfc/rfc6582) · [CUBIC](https://www.rfc-editor.org/rfc/rfc9438) · [SACK](https://www.rfc-editor.org/rfc/rfc2018) · [Window scaling](https://www.rfc-editor.org/rfc/rfc7323)

The firewall has 24 ordered rules and up to 2,048 expiring TCP/UDP flow entries.
The first matching rule wins. Both directions start with an allow policy.
Rules affect IP frames at the Ethernet and Wi-Fi boundaries. ARP remains
available for address resolution. The EL0 utility requires UID 0 and network
permission. A source or destination of `any` matches all addresses, and a
port of `0` matches all ports. `fw clear` resets both policies and flow state.

```text
fw add in allow tcp4 any any 0,0,established
fw add in allow tcp4 10.0.2.0/24 any 0,2222,new
fw policy in drop
fw list
```

The DNS client caches positive A responses until their minimum answer and
CNAME TTL expires. The UDP cache is scoped to the active resolver. `doh`
requires an IPv4 resolver address, its certificate hostname, a trusted DER
root, and kernel UTC. It POSTs a DNS message to `/dns-query` and subtracts the
HTTP `Age` from the DNS TTL before caching within the invocation.
[DNS over HTTPS](https://www.rfc-editor.org/rfc/rfc8484)

```text
doh 10.0.2.2 RESOLVER_PORT fixture.test fixture.test /boot/QTESTRCA.DER 2
```

`webstat 8080 120` serves a dashboard at `/` and streams the `/proc`
snapshots over `/stats`. To reach it from the host, append
`,hostfwd=tcp:127.0.0.1:8080-:8080` to the QEMU user netdev and open
`http://127.0.0.1:8080/`. The dashboard allows browser upgrades from
the same origin and serves one active telemetry stream at a time.
[WebSocket](https://www.rfc-editor.org/rfc/rfc6455)

`ssh serve` uses a P-256 host private scalar and a single authorized P-256
client public point. It accepts one session channel and runs the requested
command or opens a PTY-backed shell with the invoking process's credentials.
The client uses a pinned host public point and a client private scalar to
run a command. Public point files are 64 bytes of big-endian X and Y. Private
scalar files are 32 bytes. Use private key paths readable only by their
owner for regular use. The fixture generator creates disposable keys for
the QEMU test image.

`ssh listen` keeps one listener for successive authenticated sessions
within its time limit. Launch it as a shell background job when you need
the local prompt during a remote session.
[SSH transport](https://www.rfc-editor.org/rfc/rfc4253) · [ECDH and ECDSA](https://www.rfc-editor.org/rfc/rfc5656) · [AES-GCM framing](https://www.rfc-editor.org/rfc/rfc5647)

```text
ssh serve 2222 fixture /boot/QTESTSHK.BIN /boot/QTESTSHA.BIN
ssh 127.0.0.1 2222 fixture /boot/QTESTSHP.BIN /boot/QTESTSCK.BIN 'echo ssh-ok'
```

`scripts/test-virtio-net-qemu.ps1` supports loopback-only Windows OpenSSH
and browser tests with `-SshDirectory` and `-TlsDirectory`. The
`-TcpImpairment` switch uses a QEMU frame redirector to drop the first TCP
payload and delay every fifth payload for the fixture's echo connection.
`-Congestion cubic` runs that test with CUBIC selected.
