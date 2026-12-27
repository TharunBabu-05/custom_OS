# Boot integrity and cryptographic services

## Measured boot

The kernel extends a SHA-256 chain with kernel text, read-only data, initialized writable data, the boot DTB, the effective boot arguments and the signature-policy setting. On the first boot-volume mount it also hashes `CONFIG.TXT` and `CMDLINE.TXT` when present. The boot digest freezes before the first executable measurement. Executable measurements include the authenticated ELF payload and successful interpreter and library loads. The monitor command `attestinfo` reports the policy and enrolled key count.

`UOS_SYS_ATTEST` returns a software quote bound to a caller-supplied 32-byte nonce. The quote carries the boot digest, the chain state preceding the oldest retained record, and the current tip. A caller can replay the last 64 measurements and compare the boot digest with a trusted reference from its own build and hardware profile. The kernel supplies all quote fields. A firmware or kernel attacker can substitute the measurements, so the quote gives local integrity evidence and has no hardware root of trust.

## Remote attestation

A device proves to a remote verifier which software it booted and ran. `attest provision` creates a P-256 device key in `/data/.attest/device.key` and prints the public key on the console as `attest: public x HEX` and `attest: public y HEX`. Record those two lines out of band to enroll the device. `attest provision replace` makes a new key. The key file gets mode 0600. A data volume without file modes (OurFS v5) cannot restrict it, and `attest` prints a warning that local programs can read the key. uhttpd never serves the key, because its static files refuse any path with a component that starts with a dot.

`uhttpd https PORT ROOT SECONDS IDENTITY` serves `GET /attest/NONCE` (64 lowercase hex digits). On the device, `attest quote HEX` prints the same document. The document is text: `OurOS attestation v1`, then `nonce`, `quote` (the `UOS_SYS_ATTEST` quote for that nonce), one `event` line per retained measurement, `public` and `signature` lines, all in hex. The signature is ECDSA P-256 over SHA-256 of every line before it. The device key is imported into the kernel keyring only for the signature and is then revoked.

`scripts/attest-verify.py` checks one document in this order:

1. The signature, made by the enrolled key.
2. The nonce, which is the verifier's fresh one, and the quote binding over it.
3. The chain: each event extends the one before it from a zero start, and the last equals the quote's tip.
4. The policy: every boot measurement equals the known-good value, and every program that ran is in the allowed list.

Firmware writes a fresh `rng-seed` into the DTB on every boot, so the DTB digest is not compared. The boot arguments are measured on their own. The verifier refuses a document after 64 events, because by then the boot measurements have left the kernel's log. `--key` takes the enrolled key: the x hex and then the y hex from the console, as one argument. `--learn` writes a policy from a known-good device:

```powershell
python scripts/attest-verify.py --url https://DEVICE:7018 --ca device.pem --key XHEXYHEX --policy policy.json --learn
python scripts/attest-verify.py --url https://DEVICE:7018 --ca device.pem --key XHEXYHEX --policy policy.json
```

`python scripts/test-attest-qemu.py` boots one QEMU disk five times. It accepts a known-good boot and the same software after a reboot. It refuses each of these:

- a replayed document;
- an edited event log;
- an unexpected program;
- changed boot arguments;
- a kernel image with one byte of read-only data changed;
- a re-provisioned device key.

The device key lives on the data volume, so it is only as safe as the device's root account and storage encryption. There is no hardware root of trust. A kernel attacker can forge the measurements and use the key, as the measured-boot section says.

## Enforced ELF signatures

A signed ELF ends with an embedded 104-byte trailer. It contains `OUROSSG1`, the 32-byte SHA-256 public-key ID and the two 32-byte big-endian ECDSA scalars. ECDSA P-256 signs SHA-256 over the ASCII domain `OurOS signed ELF v1` followed by SHA-256 over the exact ELF payload. The loader strips the trailer before parsing ELF offsets and checks the application, interpreter and each shared library before mapping that object. Signature enforcement prevents ptrace text writes and disables the remote kernel debugger.

The published images do not enforce signatures, so programs that anyone builds with the SDK run on them. Their manifest records `"signed_execution": "off"`. Anyone who controls a device and wants it to run only programs they signed builds a separate locked image with their own P-256 private PEM:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -Locked -ExecSigningKey C:/keys/ouros-exec.pem
```

`-Locked` refuses to build without a key and writes `OurOS-Pi5-header-experimental-sd-extents-v5-locked.img`, whose manifest records `"signed_execution": "enforced"`. The image builder embeds only the public key, signs every staged ELF and shared library, and sets `ouros.enforce_sig=1`. The private key never enters the repository or the image. A later kernel feature could let a device owner enroll their own key on a published image instead. To enroll public keys directly, export the raw P-256 point using `python scripts/sign-elf.py public PRIVATE.pem PUBLIC.bin`, then pass the resulting files as `-ExecPublicKey` to `scripts/build.ps1`. To sign a single binary, use `python scripts/sign-elf.py sign PRIVATE.pem INPUT.ELF OUTPUT.ELF`. Keep the kernel, its command line and the private signing key under trusted control.

## Keyring and audit

`UOS_SYS_KEYCTL` supports creation, import, lookup, public-key derivation, ECDSA signing, HMAC and revocation. Keys live in a bounded kernel pool and there is no operation to read raw private material. Process keys are erased on exit, successful exec and credential changes. UID keys survive exec for the current boot. Restricted or namespaced processes can use their own process keys. The mounted disk's XTS schedule lives in a separate kernel-only slot.

Use `keyload NAME` at the kernel monitor to enter a P-256 private scalar as hidden hex, or `keyload NAME PATH` to import a raw 32-byte scalar from trusted media. Pass `@NAME` where `TCPSRV` expects a TLS private key, where `SSH` expects a host or client private key, or use `CERT:@NAME` for the HTTPS identity in `UHTTPD`. An imported source file remains an independent copy of the material.

`/data/.audit` is writable only through the kernel's append path. It records failed authentication, syscall-filter actions, permission denials, firewall drops and signature refusals. The kernel queues records and checkpoints a batch at an idle console. `auditd flush` and orderly poweroff also checkpoint pending records. Pending events are held in RAM until the checkpoint succeeds. Records carry a sequence number and a SHA-256 chain value. Overflow and media failures appear in audit status. On the EL0 shell, use `auditd flush`, `auditd dump`, and `auditd verify [TIP-SHA256]`. Preserve the tip separately if you need to detect disk rollback or a full chain rewrite.

## Validation

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-security.py build/rpi5-header/OurOS-Pi5-header-experimental-sd-extents-v5.img --signed
```

ARM Crypto Extensions are selected from `ID_AA64ISAR0_EL1`. AES uses AESE/AESD, SHA-256 uses SHA256H/H2, and GCM uses PMULL for GHASH. The portable implementation remains available on hosts and on AArch64 CPUs without the required extensions. The QEMU check requires the accelerated path with `-cpu max`. [Arm instruction overview](https://developer.arm.com/-/media/Files/pdf/graphics-and-multimedia/ARMv8_InstructionSetOverview.pdf#page=44)
