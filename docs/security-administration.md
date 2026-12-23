# Security administration

Read the [security threat model](security-threat-model.md) first. It states
which attackers package and update signing stops, and how to build a release
kernel with an embedded signing-key pin.

## Signed service sandbox

An installed package may include a signed `sandbox.bin` member. Build
the policy before generating the repository:

```powershell
python scripts/build-repository.py --sandbox-out sandbox.bin --sandbox-root /data/home/alice --sandbox-mask 3 --sandbox-peer 10.0.2.2 --sandbox-port 4041 --sandbox-interface 0
```

Include the file as `sandbox.bin` alongside `main.elf` in the signed
repository manifest. Start the installed application with
`pkgservice NAME UID GID PAGES MASK [arguments]`. The directory must exist
and be accessible to the selected service identity. The signed mask and
operator mask are intersected, and the resulting service receives an
isolated root, PID and IPC namespaces. Process creation and descriptor passing
are disabled for this profile. For TCP, interface 0 selects the primary
link and 1 selects the secondary link. Only the declared IPv4 destination
and port may be connected to. A zero port denies network connections.
UDP, IPv6 and incoming listeners are outside this sandbox profile.
The ordinary `pkgstart` command refuses a package declaring a sandbox.

## Account administration

From the kernel monitor use:

```text
accountpasswd NAME
accountdisable NAME
accountenable NAME
accountrevoke NAME
```

Password changes prompt twice using hidden input. A change or disable
persists the new record before revoking currently scheduled tasks and
keys for the account. Explicit revocation stops current sessions and
services. Enabling the account permits new authentication. Existing
numeric service identities without a login account remain supported.
The original account database format accepts the disabled bit; older
readers fail closed when they encounter it. Account events include the
target UID, operation and number of revoked tasks in the audit chain.

## Signed update freshness

Generate signed, target-specific metadata for a catalog:

```powershell
python scripts/build-repository.py --key signer.pem --fresh-out UPDATE.SIG --fresh-catalog REPO.OPR --fresh-arch aarch64 --seq 12 --not-before 1790000000 --expires 1890000000
```

Supply the current UTC value to the monitor with `utc set`, then use
`pkgrefresh /exchange/REPO.OPR /exchange/UPDATE.SIG`. The metadata binds
the architecture, sequence, validity interval, exact catalog length and
SHA-256 to a pinned P-256 signing key. The highest accepted sequence is
stored in the protected package registry directory before publication.
Older sequences, changed metadata with the same sequence, expired or
future metadata, and legacy signed indexes after activation are refused.
A retry of identical currently valid metadata is permitted after an
interruption. If the cached catalog differs from the committed metadata,
cached operations fail until the intended catalog is published.
An administrator may still install a separately verified offline catalog
by explicit path without an index. The freshness gate applies to indexed
repository updates and cached installs. Existing dual-signature key
rotation is used to change the signing key.

## Entropy and key lifecycle

`rnghealth` reports aggregate request, byte and failure counts.
`keyinfo` reports live and process-scoped key counts plus generation,
import, revocation, cleanup and entropy-denial totals. `keyforget NAME`
revokes an administrator-owned UID key. No key names or secret bytes are
included in the diagnostic counts. Existing source health checks and
bounded entropy failures remain enforced.

## Regression replay

`scripts/test-security-phase300.py` uses a disposable QEMU image to
exercise the signed sandbox, accounts, audit and key lifecycle, and the
update metadata publication boundary. The native security corpus mutates
package policy metadata, tar archives and DNS inputs using a fixed seed.
If the corpus stops at an assertion or sanitizer error, the last input is
retained under `build/security-corpus`. The script prints the replay
command with the exact executable and input file. CI publishes those
binary inputs with sanitizer diagnostics.
