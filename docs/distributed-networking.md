
# Networking and distributed services in QEMU

`qnet up` starts virtio-net with DHCPv4. For an isolated Ethernet segment,
`qnet static 192.0.2.11` assigns a static address with a /24 mask. Give each
guest a different MAC and address.

## Encrypted tunnel

The endpoint process opens `/dev/tun0`. One administrator at a time can attach
it. The configured IPv4 and IPv6 peer addresses select host routes. Packet
operations preserve boundaries and accept up to 1,280 bytes. Closing the
descriptor or terminating its owner drops pending packets and tears down the
routes. Outer UDP uses the same port at each endpoint. Use a private file
containing 32 random bytes shared by only the two endpoints.

```text
bg 120 utun listen 192.0.2.11 55045 192.0.2.11,fd42:b::1 /data/peer.key
bg 120 utun dial 192.0.2.12 55045 192.0.2.12,fd42:d::99 /data/peer.key
```

Run the first line on the second guest and the second line on the first guest.
The comma-separated addresses select inner IPv4 and IPv6 peers. Use a dash
for an unused family. Authenticated ephemeral P-256 establishes directional
keys with HKDF-SHA256. Fragments use ChaCha20-Poly1305 and monotonically numbered
nonces. Fragments are acknowledged and retried to accommodate the bounded
UDP receive queue. Run `dial-forward` or `listen-forward` to opt into IPv6 forwarding
between the physical virtio-net link and the tunnel. This configuration allows
authenticated transit sources. It is intended for a controlled network with
explicit routing, and drops forwarding packets when the hop limit expires.
[ChaCha20-Poly1305 specification](https://www.rfc-editor.org/rfc/rfc8439.html)

## WireGuard tunnel

`utun wg-dial` and `utun wg-listen` use the same `/dev/tun0` routes, but
carry them as WireGuard messages: the Noise_IKpsk2 handshake with X25519,
ChaCha20-Poly1305 and BLAKE2s (`lib/wireguard.c`), then one transport
message per IP packet, padded to 16 bytes, with a 2,048-counter replay
window. The key file is 96 bytes: this endpoint's private key, the peer's
public key and a preshared key (use 32 zero bytes for none). A key from
`wg genkey` decodes with `base64 -d`. `utun` prints its public key when the
interface comes up.

```text
bg 120 utun wg-listen 192.0.2.11 51820 192.0.2.11,- /boot/QTESTWGB.BIN
export UTUN_REKEY=60
bg 120 utun wg-dial 192.0.2.12 51820 192.0.2.12,- /boot/QTESTWGA.BIN
```

The dialing side sends a new initiation when there is no session, every
second until answered, and again `UTUN_REKEY` seconds (default 120, 5 to
3,600) after each handshake. Packets still in flight under the previous
keys are accepted. The listening side uses a new session only once data
arrives under it, as WireGuard requires. The outer socket uses
`UOS_UDP_LARGE`, which allows IPv4 datagrams up to 1,452 bytes on
virtio-net; a driver whose frames are smaller fails such a send with
`UOS_EMSGSIZE`. Not implemented: cookie replies under load (mac2 is always
zero), roaming to a new peer address, more than one peer, and the 180-second
key expiry without a rekey. Initiation timestamps use UTC when the clock is
set, otherwise time since boot.

`tests/wireguard_host.c` checks the messages byte for byte against
`scripts/wireguard-reference.py`, an independent Python implementation, and
the RFC 7693, 7748 and 8439 vectors. `scripts/test-distributed-qemu.py --only
wireguard` runs two guests: two TCP echoes of 16 KiB pass through the tunnel
across a rekey, no TCP segment appears in clear, and the hub decrypts each
captured initiation with the Python reference.
[WireGuard whitepaper](https://www.wireguard.com/papers/wireguard.pdf)

## OpenSSH interoperability

OurOS negotiates ECDH and ECDSA on NIST P-256 with
`aes128-gcm@openssh.com`. Each rekey derives new traffic keys
from the fresh exchange hash and the original session identifier. Both
peers can initiate a rekey, and failed exchanges close the connection.
[SSH transport](https://www.rfc-editor.org/rfc/rfc4253.html) ·
[Elliptic curve negotiation](https://www.rfc-editor.org/rfc/rfc5656.html)

On the SSH client, `ssh trustfile /boot/KNOWN.TXT` validates and replaces
`/data/known_hosts`. Use the `system` argument in place of the raw
host public key to require a matching entry. Import plain ECDSA entries with
an exact host, or `[host]:port` for a non-default port. The command requires
UID 0. An absent or changed key closes the connection before the user key
is sent.

On the server, `ssh listen-account PORT USER HOST-KEY AUTH-PUBLIC.BIN`
uses an existing OurOS account for the authenticated shell. The authorized
public key is a 64-byte P-256 point located on `/boot` or an
administrator-controlled path under `/data/.ssh`. The listener reloads
the file for each new session. Each session gets its own process and can
use a pipe-backed command or a PTY. The client/server wire fixture forces
rekey from either side, checks byte-for-byte payload parity, and exercises
EOF and command exit status.

The server also accepts the SFTP v3 subsystem used by modern stock
OpenSSH `scp` and `sftp`. Use `listen-account` on an ownership-capable OurFS
volume with a private home for the account. The account home appears as
`/` to the SFTP session.

```powershell
scp -P 7019 -i client -o UserKnownHostsFile=known_hosts -o StrictHostKeyChecking=yes fixture.txt fixture@PI_IP:/fixture.txt
scp -P 7019 -i client -o UserKnownHostsFile=known_hosts -o StrictHostKeyChecking=yes fixture@PI_IP:/fixture.txt received.txt
sftp -P 7019 -i client -o UserKnownHostsFile=known_hosts -o StrictHostKeyChecking=yes fixture@PI_IP
```

The subset supports canonical paths, file attributes, directory listing,
rename within the account root, regular-file I/O and realpath. Each
session can open one file and one directory. Uploads are bounded to 256 KiB, buffered in memory and
published on a successful CLOSE using the account's file permissions.
Disconnecting before CLOSE discards the pending upload. File mode and
timestamp attributes are advisory. OurOS permissions govern creation
and replacement. The virtual process filesystem is excluded from SFTP.

From the OurOS application shell, the native client accepts local and
remote paths in that order for both operations:

```text
ssh PEER PORT USER system /data/client.key 'sftp-get /data/received.txt /fixture.txt'
ssh PEER PORT USER system /data/client.key 'sftp-put /data/source.txt /fixture.txt'
```

The native client caps each copy at 256 KiB and publishes a local download
after the server acknowledges CLOSE.
[SSH connection protocol](https://www.rfc-editor.org/rfc/rfc4254.html) ·
[OpenSSH interoperability harness](../scripts/test-ssh-interop.py)

## Discovery and IPv6 configuration

`qnet dns NAME [SERVER [PORT]]` retries a matched truncated UDP reply over TCP
to the same server. The TCP reader accepts split length fields and messages,
checks the transaction and question, and closes the socket on timeout or an
invalid frame length. `httpget dns:SERVER[:PORT] PORT HOST PATH` uses the
specified DNS resolver to look up A and AAAA records. The resolver may be IPv4
(`dns:10.0.2.2:53`) or IPv6 (`dns:[fec0::2]:53`, or `dns:fec0::2` for port 53),
and truncated replies retry over TCP in the same family. It tries IPv6 first
and gives the IPv6 connection at most one second when resolving a host this
way. HTTPS validates the requested `HOST` across both address families.
[DNS over TCP](https://www.rfc-editor.org/rfc/rfc7766.html)

Save a reconnect profile from the monitor with `datawrite on`, then
`netprofile save ethernet` (Pi DHCP), `netprofile save qemu` (QEMU DHCP)
or `netprofile save wifi SSID`. On Pi 5 use `netprofile save dual SSID`
to request both Wi-Fi and wired DHCP. Run `netprofile apply` after booting and
mounting data. The wireless path prompts for its passphrase using the
existing hidden-input flow. Only connection mode and SSID are saved;
the previous valid profile is retained for malformed-input recovery.

`qnet ipv6` reports address states, preferred and valid lifetimes and
active RA resolver addresses. `qnet route6 ADDRESS` shows the selected
source and next hop. Use `qnet ipv6 prefer slaac` or `qnet ipv6 prefer dhcp`
to choose between preferred global addresses. `qnet dhcp6` reports renewal, rebind and lease
deadlines plus advertised DNS addresses. IPv6 DNS advertisements are
observable; applications choose a resolver with `dns:`. `netdiag` and Control Center → System Settings →
Network diagnostics show IPv4 link state, gateways, resolver addresses
and last TCP failure.

`qnet linklocal` brings the QEMU link up without DHCPv4. It claims an RFC 3927
IPv4 link-local address (169.254.1.0 to 169.254.254.255, chosen from the MAC
and checked with ARP probes), and SLAAC and DHCPv6 then run as usual. This is
how an IPv6-only network works: `scripts/test-ipv6-qemu.py` runs TCP, UDP, DNS
and HTTP over QEMU's IPv6-only user network, and again over an IPv4-only one.

The neighbor cache follows RFC 4861. An unresolved address is INCOMPLETE and
gets one multicast solicitation a second, three in all. A solicited
advertisement makes an entry REACHABLE for 30 s; after that it is STALE and
still used. The first use of a STALE entry starts DELAY, and five seconds later
PROBE sends up to three unicast solicitations before the entry is deleted.
Solicitations and router advertisements with a link-layer address create
STALE entries. Unsolicited advertisements only update entries that already
exist.

`tcpsrv echo46 PORT SECONDS` echoes over one dual-stack listener
(`UOS_IPV6_TCP_LISTEN_DUAL`), which accepts IPv4 and IPv6 connections and holds
the port for both families. TCP segments fit the 1,280-byte IPv6 minimum MTU,
so TCP never needs a Packet Too Big; UDP honors one (see above).

On Pi 5, `ethstats` reports wired IPv6 lease state, expiry and DNS
advertisements. Use `ethipv6 prefer slaac` or `ethipv6 prefer dhcp` to
set the wired source preference.

For bounded authenticated HTTPS file downloads use
`httpget ADDRESS PORT HOST download:/PATH ROOT.DER TARGET SHA256`.
Use `system` for the installed trust bundle or `@/boot/HASH.TXT` for a
file containing exactly 64 lowercase hex digits. Up to 256 KiB are
staged in memory. Up to four connection attempts use a strong ETag and
validated Content-Range for resume; a changed validator discards the
old bytes. The destination is published only after the final SHA-256
matches. Ctrl+C terminates the application and discards its in-memory
partial transfer.

To verify HTTP/2 from the application shell, use
`httpget ADDRESS PORT HOST h2:/first /second ROOT.DER`. The client requires
TLS ALPN `h2`, opens two GET streams on one authenticated connection and
prints each response body's SHA-256 after both streams finish. It accepts
HTTP 200 responses with at most 16 MiB of DATA per stream and a 4 KiB header
budget. It uses HPACK static and literal fields with a zero-size dynamic table.
The reference test serves 80 KiB per stream and checks a peer reset.
[HTTP/2](https://www.rfc-editor.org/rfc/rfc9113.html) ·
[HPACK](https://www.rfc-editor.org/rfc/rfc7541.html)

On AArch64, `fw profile deny` opts into default-deny for new IPv4 and IPv6
traffic. ARP, DHCP, validated Neighbor Discovery, outgoing echo requests and
their replies, and established TCP or UDP traffic remain available. `fw service
qemu out 4 dns` and `fw service qemu out 4 dns-tcp` allow DNS on the QEMU
interface. Named service rules also accept `any`, `eth`, `wifi`, or `tunnel`,
and an optional final port. Both `fw profile` modes reset tracked flows.
`fw profile open` reopens the defaults while keeping explicit rules. `fw clear`
removes those rules and resets counters.

IPv6 packet filtering and receive dispatch share the Hop-by-Hop and Destination
Options parser. The reassembler uses eight fixed queues with a 15-second
lifetime and a 1,514-byte Ethernet frame limit. It rejects overlaps and applies
port policy after the datagram is complete. Reassembled packets are delivered
locally. Fragmented Neighbor Discovery and IPv6 Routing, AH, and ESP headers
are rejected. [IPv6 specification](https://datatracker.ietf.org/doc/html/rfc8200) ·
[Neighbor Discovery fragmentation rules](https://www.rfc-editor.org/rfc/rfc6980.html)

```text
qnet mdns host alpha.local 7018
qnet mdns resolve alpha.local
qnet mdns browse
qnet mdns
qnet radvd fd42:b::
qnet dhcp6 up
qnet dhcp6
qnet
```

The discovery responder advertises A and AAAA records and a configured
`_ouros._tcp.local` service. The resolver retains one live hostname or browse
result. `qnet dns` directs single-name `.local` queries to mDNS. Give each
responder its own name. Router advertisements advertise a
local /64 prefix. The DHCPv6 client installs a stateful IA_NA address after
duplicate address detection, renews it at T1, and rebinds at T2. An RA with
the managed bit starts DHCPv6 automatically. The monitor reports SLAAC,
DHCPv6, and forwarding state. [mDNS](https://www.rfc-editor.org/rfc/rfc6762.html)
[Neighbor Discovery](https://www.rfc-editor.org/rfc/rfc4861.html)
[DHCPv6](https://www.rfc-editor.org/rfc/rfc8415.html)

## Raft prototype

Start one process on each of three guests. Assign IDs from 1 through 3.
Supply the other nodes in increasing ID order and keep a separate
`/data` state file on each node. Use a 32-byte shared cluster key file.

```text
bg 120 uraft 1 7440 192.0.2.12:7440,192.0.2.13:7440 /data/state /data/cluster.key
uraft ctl 192.0.2.11 7440 /data/cluster.key status
uraft ctl 192.0.2.11 7440 /data/cluster.key put color blue
uraft ctl 192.0.2.12 7440 /data/cluster.key get color
```

Send writes to the reported leader. A write reply waits for a quorum.
Reads return a node's locally committed state and may lag behind the leader.
The B+Tree checkpoint persists the term, vote, log and commit index. The
prototype uses a fixed membership and a bounded 32-entry log.
[Raft paper](https://raft.github.io/raft.pdf)

## Web server

```text
bg 30 uhttpd http 7018 /data 25 /boot/HELLO.ELF
bg 30 uhttpd https 7018 /data 25 /boot/WEBID.BIN
```

Serve one document root per invocation. For TLS, concatenate the leaf-first
DER chain and a 32-byte big-endian P-256 private scalar into the identity
file. Keep the identity file outside the document root. `/ws` accepts
WebSocket upgrades. When a trusted boot ELF is configured, `/cgi` runs it
with only stdout connected. The child drops capabilities and runs under
a syscall filter, a CPU and memory cgroup, and bounded output and wall time.

The QEMU regression harness connects guests through a local Ethernet relay.
It checks discovery, router advertisements, DHCPv6 renewal, tunneled packets,
Raft quorum changes under packet loss, and HTTPS with an independently
verified certificate.
