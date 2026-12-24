# Boot integrity and cryptographic services

## Measured boot

The kernel extends a SHA-256 chain with kernel text, read-only data, initialized writable data, the boot DTB, the effective boot arguments and the signature-policy setting. On the first boot-volume mount it also hashes `CONFIG.TXT` and `CMDLINE.TXT` when present. The boot digest freezes before the first executable measurement. Executable measurements include the authenticated ELF payload and successful interpreter and library loads. The monitor command `attestinfo` reports the policy and enrolled key count.

`UOS_SYS_ATTEST` returns a software quote bound to a caller-supplied 32-byte nonce. The quote carries the boot digest, the chain state preceding the oldest retained record, and the current tip. A caller can replay the last 64 measurements and compare the boot digest with a trusted reference from its own build and hardware profile. The kernel supplies all quote fields. A firmware or kernel attacker can substitute the measurements, so the quote gives local integrity evidence and has no hardware root of trust.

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
