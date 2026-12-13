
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
[SSH connection protocol](https://www.rfc-editor.org/rfc/rfc4254.html) ·
[OpenSSH interoperability harness](../scripts/test-ssh-interop.py)

## Discovery and IPv6 configuration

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
