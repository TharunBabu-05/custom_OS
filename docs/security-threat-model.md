# Security threat model

This page states what OurOS package and update signing protects against today,
and what it does not. It covers the AArch64 kernel on QEMU and the Raspberry Pi 5.

## Summary

| Attacker | Protected? | Why |
| --- | --- | --- |
| Network attacker who alters a package, catalog, release bundle or rotation record in transit | **Yes** | Every bundle and record is verified with ECDSA P-256 against a pinned signing key before use. |
| Network attacker who replays an older signed release or catalog | **Yes** | Rotation epochs and catalog freshness records only move forward. |
| Program on the device without full release privileges | **Yes** | Trust and release calls need UID 0, the full policy and the root namespaces. |
| Anyone at the UART console or a directly attached keyboard | **No** | The kernel monitor (`>`) has no login and can run `pkgtrust`, write files and replace boot slots. |
| Anyone who can remove or rewrite the boot drive offline | **No** | Raspberry Pi firmware loads `OUROS.IMG` without checking a signature, and `/data/.pkg/trust` is a plain file. |

Use the physical console and the boot medium only in places you control.

## Where package trust comes from

The kernel trusts a signing key when the SHA-256 of its raw public key (X||Y)
matches a *pin*. Pins come from three places:

1. **Built-in pins**, compiled into the kernel with
   `scripts/build.ps1 -PackageTrustPin <sha256>`. The same option exists on
   `package-rpi5.ps1` and `image-rpi5.ps1`. Built-in pins cannot be removed
   at run time. In a kernel with built-in pins, `pkgtrust <pin>` and
   `pkgtrust add` are refused. Trust then grows only through a rotation
   record signed by a key that is already trusted. A rotation from a built-in
   key can add a key but cannot retire the built-in one.
2. **The trust store** `/data/.pkg/trust` on the mounted data volume. The
   kernel reads it again for every trust decision, so pins from one data
   volume never apply after a different volume is mounted. A malformed store
   fails closed, and nothing from it is trusted.
3. **Session pins**, entered with `pkgtrust` while no trust store exists.
   They last until reboot, or until `pkgtrust save` writes them to a store.

`pkgtrust list` marks built-in pins. A kernel without built-in pins prints a
note saying so.

## Release builds

Development and QEMU test images do not embed a pin. Their acceptance steps
read a fingerprint from `TRUST.TXT` on the same exchange partition as the
update and enter it with `pkgtrust`. That is trust on first use: it is fine
for tests, but it gives no protection against someone who can change that
partition.

For a release image, embed the release signing key's pin so that no manual
step is needed:

```powershell
python scripts/build-repository.py --key release.pem ...   # prints "pkgtrust <pin>"
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -PackageTrustPin <pin>
```

Keep the release private key off the device and out of the repository.

## Signatures made on the device

SSH host keys, TLS server keys, the keyring and `pkgbuild` sign with
`ecdsa_p256_sign()` in [`lib/ecdsa.c`](../lib/ecdsa.c). The nonce is derived
with RFC 6979 (HMAC-SHA-256) from the private key and message hash. Fresh
random bytes are mixed in as additional data (RFC 6979 §3.6), so a failed or
repeated RNG output cannot reuse a nonce across different messages. Scalar
arithmetic on the key and nonce does not branch on secret values.
[`tests/ecdsa_host.c`](../tests/ecdsa_host.c) checks the RFC 6979 A.2.5
known answers. This is a source-level property, not an independent
side-channel audit of every compiler and CPU.

## Not covered yet

- Authentication for the kernel monitor on UART and keyboard.
- A verified boot chain. Pi 5 secure boot needs a provisioned board and signed
  firmware; see [installation profiles](installation-profiles.md).
- Integrity protection for `/data` against offline modification.

Related: [Security administration](security-administration.md) · [Trust and UTC](trust-time.md) · [Signed boot updates](boot-updates-tharun_verified.md)
