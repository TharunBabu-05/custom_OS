# Phase 10 live TLS 1.3 on the LAN

`TLSECHO.ELF` connects over the existing EL0 TCP API and authenticates
a self-signed P-256 leaf using the boot-local certificate fingerprint
and UTC. The original Pi 5 capture used P-256 ECDHE to derive the
handshake and traffic secrets. The client verifies the server's
CertificateVerify and Finished, sends client Finished, and checks the encrypted echo of
the nine bytes
`ouros-tls`. The demo exchanges authenticated close notifications.
[TLS 1.3 record protection and key schedule](https://www.rfc-editor.org/rfc/rfc9846.html#section-5) · [GCM](https://csrc.nist.gov/pubs/sp/800/38/d/final)

The LAN fixture selects TLS_AES_128_GCM_SHA256 and uses the test DNS name
`demo.ouros.test`, with a separately supplied IPv4 address.
`PKGGET.ELF` uses the same pinned trust path for HTTP package downloads.
[Package download test](package-download.md)

`UOS_SYS_RANDOM` (57) serves requests of 1 through 64 bytes into checked
writable EL0 memory. It returns `UOS_ENORANDOM` without modifying the
destination if the RNG200 source is unavailable. The monitor's
`rngtest` initializes and checks the source. No random samples are
printed. The TLS client erases its ephemeral scalars and traffic keys.

## Reference-peer interoperability

The client offers P-256 and X25519 key shares with
`TLS_AES_128_GCM_SHA256` and `TLS_AES_256_GCM_SHA384`. CA mode accepts ordered
chains anchored in an explicitly provided DER certificate, with P-256,
P-384, RSA (2,048–4,096-bit, byte-aligned) and Ed25519 keys. Certificate
signatures may be ECDSA with SHA-256, SHA-384 or SHA-512, RSA PKCS#1 v1.5 or
RSASSA-PSS with those hashes, or Ed25519. TLS CertificateVerify accepts
`ecdsa_secp256r1_sha256`, `ecdsa_secp384r1_sha384`, `rsa_pss_rsae_sha256`,
`_sha384`, `_sha512` and `ed25519`. Pinned mode uses a single self-signed P-256 leaf and
asks the kernel to verify the enrolled fingerprint and the UTC interval.
Both modes require usable time. The existing OurOS server profile uses
P-256, ECDSA and AES-128-GCM.
[TLS 1.3](https://www.rfc-editor.org/rfc/rfc8446.html) ·
[X25519](https://www.rfc-editor.org/rfc/rfc7748.html) ·
[RSA signature encoding](https://www.rfc-editor.org/rfc/rfc8017.html) ·
[X.509](https://www.rfc-editor.org/rfc/rfc5280.html)

Certificates have bounded DER size, a bounded ordered chain, exact DNS SAN
matching, and a 4,096-byte handshake buffer.

### Path validation, revocation and client certificates

Path validation follows RFC 5280. A CA needs `cA` and, when it has key
usage, `keyCertSign`. The path length is enforced. An EKU on a CA limits
what it may issue for. A leaf with key usage needs `digitalSignature`. A
leaf with an EKU needs `serverAuth` (or `clientAuth` for client
certificates) or `anyExtendedKeyUsage`. Unknown non-critical extensions,
such as AIA, CRL distribution points, policies and SCTs, are ignored.
Unknown critical extensions are refused. dNSName name constraints apply to
every DNS name of the leaf. A wildcard that could stand for an excluded
name is refused. Other name forms are not checked, because only DNS names
are authenticated. Failures are reported as expired, constraint, revoked,
name or signature.

Revocation uses CRLs supplied locally; nothing is fetched. A CRL counts when
its issuer signed it (with `cRLSign` when it has key usage). Once a CRL for
an issuer is supplied, it must be current, and a listed serial is refused.
Set `export HTTPGET_CRL=/boot/CA.CRL` before `httpget`.

Mutual TLS works both ways. With `export HTTPGET_IDENTITY=/boot/ID.BIN`
(certificate DER, then the 32-byte P-256 key, the uhttpd identity format),
`httpget` answers a CertificateRequest with an ECDSA P-256 CertificateVerify.
Without it, `httpget` sends an empty certificate. With
`export TCPSRV_CLIENTS=/boot/CA.DER`, `tcpsrv tls` and `tcpsrv https` require a
client certificate that chains to that CA, checked against UTC, and print its
SHA-256. A server sets `tls13_identity.verify_client` to
`tls13_authenticate_client` for this. Because it is a pointer, servers that never
ask for client certificates, such as `uhttpd`, do not link path validation.
`uhttpd` is packaged as a service, and a package member holds at most
49,152 bytes.

Open:
- OCSP, and fetching CRLs;
- policy processing;
- non-DNS name constraints;
- trust stores beyond four anchors, so no public root bundle ships;
- server identities other than P-256.

[Path cases](../scripts/x509-path-cases.py) ·
[Client certificate cases](../scripts/tls-client-cert-cases.py) ·
[QEMU acceptance](../scripts/test-pkix-qemu.py)

### Persistent trust and HTTP

Pack up to four trusted DER CA certificates with
`python scripts/make-tls-bundle.py ROOTS.BIN ROOT.DER [OTHER.DER ...]`.
Copy the bundle to a readable volume, set UTC, and run
`trustbundle /boot/ROOTS.BIN SHA256` at the monitor with the SHA-256
confirmed by the administrator. The kernel checks the version and digest,
validates each CA and its self-signature, then replaces
`/data/.tlsroots` through the filesystem's checked write path. `httpget`
uses it when the root argument is `system`. Explicit DER and boot-local
leaf pins still work. The install command is available on AArch64.

HTTPS clients offer HTTP/1.1 through ALPN. The HTTPS servers select it when
offered, and peers that omit ALPN can use HTTP/1.1. The
`HTTPGET.ELF` CA-authenticated path can resume within one invocation
using a bounded in-memory ticket. It requires the same hostname, port,
trust anchors and negotiated ALPN, and it stops using tickets when the
ticket or certificate validity ends. Resumption always uses fresh key
exchange and sends application data after authentication.
[ALPN](https://www.rfc-editor.org/rfc/rfc7301.html) ·
[TLS resumption](https://www.rfc-editor.org/rfc/rfc8446.html#section-2.2)

`HTTPGET.ELF` streams fixed-length and chunked bodies with a bounded
record buffer. HTTPS redirects accept absolute paths and absolute
`https://` URLs, up to five hops. Supply `OTHER_HOST=IPV4` as the final
argument to allow one additional hostname. Each new origin is separately
authenticated, and the generated requests carry only Host and connection
headers. `PKGGET.ELF` shares the framing parser, keeps its pinned package
origin, and requires the complete authenticated response before publishing.
[HTTP semantics](https://www.rfc-editor.org/rfc/rfc9110.html) ·
[HTTP/1.1 framing](https://www.rfc-editor.org/rfc/rfc9112.html)

`scripts/test-tls13-stream.ps1` generates disposable OpenSSL certificates
and compares the negotiated cipher, group, and signature scheme. It checks
reference vectors, both sides of the original profile, RSA and ECDSA
certificate chains, unsupported negotiation, invalid CA and hostname
inputs, future, expired and unset UTC, and record authentication failure.
The suite also runs client certificates in both directions against Python's
OpenSSL. `scripts/test-x509-path.ps1` checks 26 path verdicts over a
throwaway PKI. `python scripts/test-pkix-qemu.py` runs `HTTPGET.ELF` and
`TCPSRV.ELF` in QEMU against Python TLS peers with real OpenSSL chains. It
accepts four CertificateVerify schemes and refuses revoked, misissued,
wrong-host and expired chains. It also checks client certificates both
ways. The `-Qemu` switch also runs AArch64 `HTTPGET.ELF` against three forced
reference-peer profiles. The RV64 network suite checks HTTPS and hostname
rejection with the same TLS client source.
[Host and QEMU driver](../scripts/test-tls13-stream.ps1) ·
[AArch64 QEMU fixture](../scripts/test-tls13-qemu.py) ·
[RV64 QEMU suite](../scripts/test-riscv64-network.py)

## Update the boot pendrive

In PuTTY, type `exit` if at `user:/$` and `halt` at `>`. Once the
CPU reports that it has halted, power off the Pi and plug the
pendrive into the Windows laptop. Run this from the repository.
Use the drive letter Windows shows for `OUROSBOOT`.

```powershell
$boot = 'D:\'
$zip = 'build/rpi5-header/OurOS-Pi5-header-phase10-live-tls-boot-update.zip'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip -Apply
```

The preview against the offline transcript build selects
`Replace OUROS.IMG`, `Replace TLSCHK.ELF` and `Add TLSECHO.ELF`.
Safely eject the pendrive and boot the Pi. Connect Windows to the same
hotspot as the Pi.

## Bring up Wi-Fi and set the clock

In PuTTY type `exit` from `user:/$`. In a fresh boot, run the monitor
commands below individually, waiting for `>` after each one. Replace
`Jack's` on both lines if you are using a different hotspot. Enter the
hotspot password at the hidden prompt.

```text
rngtest
appterm 5 /boot/TLSECHO.ELF rng-check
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

On the Pi, the RNG app should report two distinct samples with exit
code 0. Copy the Pi's IPv4 address from `ACK address=` in `netinfo`.
Run this in Windows PowerShell to find the laptop's Wi-Fi IPv4 address
and print a fresh UTC command.

```powershell
Get-NetIPAddress -InterfaceAlias Wi-Fi -AddressFamily IPv4
$utc = [DateTime]::UtcNow.ToString("yyyy-MM-dd'T'HH:mm:ss'Z'", [Globalization.CultureInfo]::InvariantCulture)
"utc set $utc"
```

Paste the printed `utc set` line into the Pi's `>` prompt.

## Run the encrypted echo

Start the Windows echo server. These are the previous successful TCP
test addresses. Replace either address that changed. Keep the window open.
The helper uses Node.js and MSYS2 OpenSSL to generate a new disposable
certificate and prints a fresh `trustadd` command for each run.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/tls-echo.ps1 -BindAddress 10.103.105.51 -PeerAddress 10.103.105.102 -Port 4042
```

Paste that window's `trustadd …` line into the Pi monitor and wait for
`Anchor enrolled for this boot.` Then run this in PuTTY. Use the same
laptop address and port as the Windows server.

```text
appterm 90 /boot/TLSECHO.ELF 10.103.105.51 4042 demo.ouros.test
```

PuTTY should show `PASS: live TLS 1.3 pinned handshake and encrypted echo.`
and `state=exited code=0`. Windows should print
`PASS: authenticated TLSv1.3 client Finished and echoed 9 encrypted bytes.`
At the Pi's `>` prompt, run these commands after the test.

```text
netinfo
trustclear
netdown
```

## Local verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-tls-live.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-trust-time.ps1
```

The live loopback test links the same client code as the EL0 app and
exercises AES-GCM, a Node/OpenSSL peer, fragmented I/O, unavailable
entropy, a changed record tag, the wrong DNS name and a wrong pin.
The Cortex-A53 and Cortex-A76 QEMU runs passed the TCP and offline TLS
regressions. They also checked that the RNG syscall rejects invalid
arguments and preserves output when the hardware source is unavailable.
The updater passed preview, apply and rollback on scratch files. The
boot-update ZIP has SHA-256
`dff7c27363ee56583184b701e874af205873dfa5815e35ae83698a2e9dc36fb4`.
The Pi passed `rngtest` and the EL0 RNG check, obtained
`10.103.105.102` from DHCP, set UTC to `2026-11-22T10:17:15Z`,
and enrolled the fingerprint printed by Windows. The live echo
completed with exit code 0 and restored application resources.

```text
Pi: appterm 90 /boot/TLSECHO.ELF 10.103.105.51 4042 demo.ouros.test
Pi: PASS: live TLS 1.3 pinned handshake and encrypted echo.
Windows: PASS: authenticated TLSv1.3 client Finished and echoed 9 encrypted bytes.
```
