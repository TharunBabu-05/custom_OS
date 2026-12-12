# Manual verification suites

Run these from the repository root with the fixture described in each row.
Current-image verification runs through the
[OurOS verification workflow](../../.github/workflows/verify.yml). The
legacy runners below preserve older reproduction steps and assertions.

| Runner | Fixture and reason for manual execution |
| --- | --- |
| [test-apps-qemu.ps1](test-apps-qemu.ps1) | Matching historical AArch64 handoff kernel and original snapshot-format USB image. It asserts the old EL0 summary and decodes the old snapshot bank layout. CI covers current app startup, faults and isolation through the shell, ELF and QEMU diagnostics suites. |
| [test-tools-qemu.ps1](test-tools-qemu.ps1) | Same fixture as the app runner. It calls the original app matrix with `-Tools`. CI covers the current shell, native tools and workspace tools. |
| [test-files-qemu.ps1](test-files-qemu.ps1) | Matching original snapshot-format USB image. The guest handle checks run on newer images, while the independent byte and generation checks expect the original bank layout. CI covers current handle, namespace and persistence behavior. |
| [test-persist-qemu.ps1](test-persist-qemu.ps1) | An image built with `-DataVersion 1` and its matching handoff kernel. It compares v1 bank offsets, expected generations and three cold boots. CI covers v4/v5 imports, cross-architecture persistence and v7 replay. |
| [test-rpi5-update.ps1](test-rpi5-update.ps1) | Supply `-Package` with a legacy header boot-update ZIP containing `OUROS.IMG`, `SHELL.ELF` and `CMDLINE.TXT` within the v1 updater's 127-entry limit. The full current application bundle exceeds that format limit. CI uses the signed full-distribution installer tests. |
| [test-virtio-9p.py](test-virtio-9p.py) | Requires a QEMU executable built with VirtFS support. Set `--qemu` to that executable and optionally supply `--image` to test EL0 descriptors. The Windows QEMU workflow does not provision VirtFS. |

The QEMU runners copy their media and the boot-update test uses a scratch
directory. Use repository image files for the fixtures.
