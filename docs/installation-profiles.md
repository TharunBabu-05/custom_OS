# Installation, trust, and startup profiles

`scripts/install-pi5.py` accepts `--profile pi5`, `x86_64`, `aarch64`, or `riscv64`.
Use `list` to find the stable target ID. Run `preview` with the release archive,
manifest, detached signature, independently trusted public key and native compiler.
Use `--fixture` for disposable files. `apply` requires the matching `--confirm-id`
and an offline writable target. It replaces the selected disk's boot and data layout.
`verify` compares the installed prefix with the authenticated factory image before
first boot. A guest that has written application data will differ from that image.

The x86_64 release uses an EFI system partition. The AArch64 and RV64 QEMU releases
boot with the corresponding kernel payload from the same signed archive and the
installed disk as their root. Pi 5 uses firmware A/B boot partitions.

The EFI `UEFI_SECURE_BOOT_V1` report describes the firmware setting on the current
boot. Factory image authentication covers the release archive before and after
installation. Firmware key enrollment and signed EFI applications require the UEFI
platform's enrollment workflow. Pi secure boot requires the board's signed
`boot.img` workflow. Recovery media for an enrolled system must be authorized by
that system's firmware policy. [UEFI Secure Boot and Driver Signing](https://uefi.org/specs/UEFI/2.9_A/32_Secure_Boot_and_Driver_Signing.html) · [Raspberry Pi Secure Boot Provisioner](https://www.raspberrypi.com/documentation/security/secure-boot-provisioner.html)

## Stage a trial disk

On an offline regular x86_64, AArch64 or RV64 image, `scripts/stage-release.py`
accepts the existing disk, signed release files, compiler and a new output directory.
It retains the original image and publishes `disk.img`, kernel payloads, and
`candidate.json` together. The boot geometry and root architecture must match.
Launch the candidate separately and keep the original disk offline during the trial.
If validation fails or staging is interrupted, boot the original disk. The data
snapshot is taken at staging time. Changes made during a trial belong to the candidate.
Pi 5 uses the [signed A/B installer and recovery path](pi5-installation-and-acceptance.md).

## TPM2-backed provisioning credentials

On a Linux provisioning host with a usable TPM2 service, run
`python scripts/platform-credential.py status`. The `seal` and `unseal` commands
accept `--name`, `--input` and a new `--output` file. Use `unseal` on a credential
previously sealed by this workflow. Sealing uses TPM2 with PCR 7 and no software
fallback. Keep an independently protected recovery copy to re-enroll after TPM
replacement or a policy change. The utility runs on the provisioning host. OurOS
guest services do not consume these blobs directly. [systemd-creds](https://www.freedesktop.org/software/systemd/man/257/systemd-creds.html)

## Startup prerequisites

AArch64 reads optional `/boot/STARTUP.CFG` when launching its serial shell or
desktop startup target. A plan has at most eight entries. Each entry contains the
policy, unique name, prerequisite name or `-`, and a boot-volume ELF with optional
arguments. A prerequisite must appear earlier in the file. The parser validates the
whole plan before running any jobs. Each job has a ten-second execution budget.

```text
critical storage - /boot/HELLO.ELF
optional report storage /boot/REPORT.ELF
```

The monitor reports pass, failure or failed prerequisite for each entry. After a
critical failure, `datacheck` and the other monitor commands remain available.
Use `rescue menu` to enter read-only diagnostics or choose the rescue startup target
to skip the plan. Keep the startup plan and its ELFs on trusted boot media.
