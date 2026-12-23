# Security policy

OurOS is an experimental operating system, and security reports are welcome.
Tharun Babu maintains the project and handles every report.

## Report a vulnerability

Use GitHub's private vulnerability reporting: open the repository's
**Security** tab and choose **Report a vulnerability**. The report stays
private between you and the maintainer until a fix is published.

Do not open a public issue or pull request for an unfixed vulnerability.

Please include:

- the commit, image name or release you tested,
- the target (Raspberry Pi 5, Pi Zero 2 W, or QEMU AArch64, RV64 or x86-64),
- steps or a file that reproduces the problem,
- what an attacker gains, for example code execution in the kernel, escape
  from a sandbox, or reading another account's files.

## What to expect

You should get an acknowledgement within seven days. The maintainer confirms
the issue, agrees a disclosure date with you, and credits you in the fix
unless you prefer to stay anonymous. OurOS is maintained by one person, so a
complex fix can take longer. You will be told if it does.

## Scope

In scope: the kernel, drivers, filesystems, network stack, update and
signing tools, and the bundled programs and runtime in this repository.

Out of scope: Raspberry Pi firmware, the device tree and radio firmware
(report those upstream, see [PROVENANCE.md](PROVENANCE.md)), and attacks
that [the threat model](docs/security-threat-model.md) already lists as not
covered, such as someone with physical access to the UART monitor or the
boot drive.

Only the latest commit on `main` receives fixes. There are no supported
older releases yet.
