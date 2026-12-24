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

Published images run unsigned ELF programs, so SDK users can run their own
builds. An attacker who can write to the boot or data partition can therefore
add a program that runs. To close that on one device, build a locked image
with `-Locked -ExecSigningKey KEY.pem`, which runs only programs signed with
that key ([signed execution](integrity.md)).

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

## CPU speculation (AArch64)

The monitor command `speculation` prints what the CPU reports and what the
kernel enabled, for example on a Pi 5 or QEMU `cortex-a76`:
`csv2=1 csv3=1 ssbs=1 dssbs=0 bhb_loop=24 v1=index-masking v3=not-affected`.

| Variant | Handling |
| --- | --- |
| Spectre v1 (bounds check bypass) | User-supplied indexes into descriptor, signal, VM region and syscall filter tables are clamped with `nospec_index()` (`cmp`, `sbc`, `csdb`) after their bounds checks. |
| Spectre v2 (branch target injection) | Relies on the core reporting `CSV2=1`, as the Cortex-A76 does. |
| Spectre-BHB | Exceptions from EL0 run Arm's branch-history loop before any indirect branch: 24 iterations on A76/A77/N1, 32 on A78/X1-class cores, none on the unaffected A53/A55. |
| Spectre v4 (speculative store bypass) | `SCTLR_EL1.DSSBS=0` clears `PSTATE.SSBS` on every exception into the kernel, and user state starts with `SSBS=0`. |
| Meltdown (v3) | The kernel stays mapped (EL1-only) in user page tables. Safe on cores that report `CSV3=1` or are unaffected (A53, A76); the command warns on an affected core such as the A75. |

[`scripts/test-speculation-qemu.py`](../scripts/test-speculation-qemu.py)
checks the A76 and A53 cases in QEMU. The x86-64 and RV64 QEMU prototypes have
no speculation mitigations.

## Not covered yet

- Authentication for the kernel monitor on UART and keyboard.
- A verified boot chain. Pi 5 secure boot needs a provisioned board and signed
  firmware; see [installation profiles](installation-profiles.md).
- Integrity protection for `/data` against offline modification.

Related: [Security administration](security-administration.md) · [Trust and UTC](trust-time.md) · [Signed boot updates](boot-updates.md)
