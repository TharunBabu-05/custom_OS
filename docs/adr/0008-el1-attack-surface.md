# 0008 Keep untrusted-format parsing and test fixtures out of EL1

- **Status:** Accepted
- **Date:** 2026-12-23

## Context

The kernel included the desktop compositor, an image decoder (PNG with
inflate, BMP), vector graphics and known-answer self-test fixtures. The desktop
decoded any image a user selected or set as wallpaper, so a crafted file on
`/data` or `/tmp` reached a complex parser at EL1.

## Decision

- The kernel parses only the fixed raw pixel format in
  [`include/image_raw.h`](../../include/image_raw.h): a magic value, width,
  height and an exact size check, with no compression. `imgview -raw OUT FILE`
  decodes PNG and BMP at EL0 and writes that format. `lib/image_decode.c` is no
  longer linked into any kernel.
- `scripts/build.ps1 -KernelProfile release` builds a kernel without the
  self-test fixtures (P-256, SAE, WPA, AES, DHCP, DNS, ARP/ICMP) or the QEMU
  network model tests. The `diagnostic` profile, used by every existing test
  and image, keeps them and is still the default.

## Next steps

- Move the compositor and UI drawing (`drivers/display/qemu_desktop.c`,
  `lib/ui.c`, `lib/vector_path.c`) to an EL0 service that owns the framebuffer
  through `/dev/fb0`, which `imgview` already uses.
- Pass `-KernelProfile` through the image scripts once a release image is
  qualified on hardware.

## Consequences

- RAMFS files are limited to 4 KiB, so large raw wallpapers belong on `/data`.
- Release kernels answer the self-test commands with a clear message instead
  of running them.
