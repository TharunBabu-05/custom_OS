# Phase 11 HDMI framebuffer and text mirror

OurOS reads the enabled `simple-framebuffer` node under `/chosen`
in the live firmware device tree. It checks the pixel format,
dimensions, stride and physical range, then reserves the
page-rounded buffer before the page allocator starts. The MMU
maps it as writable, non-executable Normal-NC memory, including
the Pi 5 case where firmware places scanout in the gap at the top
of the first GiB. The HDMI commands require the verified MMU
mapping. [Simple framebuffer binding](https://www.kernel.org/doc/Documentation/devicetree/bindings/display/simple-framebuffer.yaml) · [Pi 5 firmware notes](https://github.com/raspberrypi/rpi-eeprom/blob/master/firmware-2712/release-notes.md)

The driver renders RGB565 and common 32-bit RGB/BGR modes. The console
renders Basic Latin, Unicode box drawing, and block elements in 8×16 or
16×32 cells. Unsupported characters use a replacement glyph. It uses the
full firmware-provided mode, so a 1920×1080
framebuffer reports 240 columns and 67 rows. A RAM text shadow stores glyphs
and colors. The driver redraws changed cells when scrolling and avoids
reading scanout pixels. It uses write-back memory for the shadow when the
cache profile provides it. `fboff` returns the shadow pages to the allocator.
[Font source](https://github.com/dhepper/font8x8/blob/master/font8x8_basic.h)

The HDMI text mirror supports ANSI cursor positioning, relative movement,
save and restore, line and screen erasure, and 16 foreground and background
colors. `fbansi` draws a red label and a green label on separate rows through
the ordinary console output path. [ECMA-48 control functions](https://ecma-international.org/publications-and-standards/standards/ecma-48/)

On a Pi 5 USB boot with a usable firmware framebuffer and
`ouros.startup=shell`, startup enables the framebuffer and scans the
storage controller's spare USB2 root ports for a boot-protocol keyboard.
Plug the keyboard directly into a spare port on the same controller as the
boot drive. `usbports` shows both controllers over UART for initial setup.
The keyboard uses a US ASCII layout with editing keys, Shift, Caps Lock,
and control letters. An unplugged keyboard is rediscovered when it returns.
UART is also available. The monitor supports `usbkbd`, `usbkbd auto`,
`usbkbd <port>`, `usbkbd off`, and `fbon` for manual setup.

## Raspberry Pi verification

In PuTTY, type `exit` if you are at `user:/$`, then `halt` at
`>`. After the Pi reports that the CPU halted, power it off and
move the pendrive to Windows. Connect one `OUROSBOOT` drive and run these
commands in the repository. Review the preview before running `-Apply`.

```powershell
$zip = 'build/rpi5-header/OurOS-Pi5-header-smp-local-console-boot-update.zip'
$volumes = @([IO.DriveInfo]::GetDrives() | Where-Object { $_.IsReady -and $_.VolumeLabel -eq 'OUROSBOOT' })
if ($volumes.Count -ne 1) { throw 'Connect exactly one OUROSBOOT drive.' }
$boot = $volumes[0].Name
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip -Apply
```

Safely eject the pendrive. Connect a powered monitor or TV to `HDMI0`,
select that display input, connect the boot drive and keyboard, and power
on the Pi. At the shell prompt on HDMI, enter these commands on the USB
keyboard. Disconnect and reconnect it before typing the second command.
[Raspberry Pi display connection guide](https://www.raspberrypi.com/documentation/computers/getting-started.html#displays)

```text
echo local-console-ok
echo keyboard-reconnected
```

In PuTTY, type `exit` at `user:/$` to reach `>`. Run these two commands
first. Look at the HDMI display before entering `fbon`.

```text
fbinfo
fbtest
```

`fbinfo` prints the firmware dimensions, format, stride and address.
`fbtest` draws four vertical bars in red, green, blue and white. If
the monitor says the MMU mapping is required, run `mmuinit` and then
`fbtest` again. If it says there is no enabled firmware framebuffer,
capture `fbinfo` and `memmap` with HDMI0 connected at power-on.

Now run the console mirror test.

```text
fbon
fbinfo
fbansi
echo HDMI mirror check
fboff
echo UART check
```

The second `fbinfo` shows the text dimensions and shadow page count.
`fbansi` should place the two colored labels at the top of the display.
The first echo should appear on HDMI and in PuTTY. The last echo appears
on UART after the mirror is disabled.

## Local verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-framebuffer.ps1
```

The native tests check the Pi scanout gap, rejection of conflicting
memory, RGB565 and both 32-bit channel orders, padded strides, shadow
scrolling and ANSI text behavior. The Cortex-A53 and Cortex-A76 QEMU
tests capture guest memory after the test pattern, ANSI output and normal
mirroring, with guards around the framebuffer. The MMU and package-download
regressions passed on both QEMU profiles. The updater passed preview,
apply and rollback on scratch files. QEMU also verified shell input and
keyboard reconnect with a live USB boot drive. Raspberry Pi HDMI scanout
and integrated console verification are pending.

## Desktop and audio

At the monitor, use `fbfont 1` for 8×16 cells or `fbfont 2` for 16×32 cells
in the console. `desktop` starts four independent EL0 shells on a mapped firmware
framebuffer or QEMU ramfb. `desktop on` previews the compositor from the monitor
and `desktop off` returns to the text mirror. The framebuffer must be at least
320 by 240 pixels. Drag a title bar to move a window and drag its lower-right corner
to resize it. Resize updates the PTY dimensions and delivers `SIGWINCH`.
Use `Alt+Tab` or `Alt+Shift+Tab` to move focus between terminals. The compositor
repaints dirty rectangles for text, pointer motion, window changes, and new app
frames. `desktop stats` reports the frame and pixel totals in monitor preview mode.

### OurGUI workspaces and editor recovery

Press **Ctrl+L** or click the app launcher to open it. Use the arrow keys or
Tab to highlight an app and Enter to open it. The launcher shows the active
workspace number. **Ctrl+G** cycles through four workspaces and **Ctrl+T**
moves the focused window to the next one and follows it there. **Ctrl+W**
cycles through windows in the active workspace, including minimized
windows. **Save workspace** records the launched apps, their window
geometry, stacking order and workspace assignments. A missing
app raises a notice that Escape or a click dismisses while the other
workspace apps continue opening.

In the graphical Files window, use **Shift+C** to copy a selected file,
**M** to move it or **R** to rename it. The destination dialog accepts
keyboard navigation and text entry. When the target exists, press R to
replace it or Escape to keep it. Copy stages the incoming bytes in the
destination directory and shows progress with an Escape cancellation.
Move and rename use the filesystem's atomic rename and require source
and destination on the same volume. Lowercase C copies the selected path
to the clipboard.

Recover a separate file with `edit --recover ORIGINAL NEW`. Use the
original pathname even if it was renamed. The command refuses an
existing output and retains the recovery checkpoint. The graphical
recovery dialog also offers **Save copy** when the source was changed or
is missing.

`desktop stats` reports cumulative frame and painted-pixel counts and
the p95 time from a queued canvas input to the framebuffer redraw that
publishes its update. It uses the latest 64 measured canvas frames and
retains the completed session's counters after leaving the desktop.

Start the graphical shell with `desktop`, then run
`bg 240 /boot/GUICOMP.ELF workspace /data/desktop.workspace` from a desktop
terminal. Enable writes to `/data` before starting the session if the volume
mounted read-only. A workspace can contain up to four launch entries:

```text
OurGUI 1
20 15 120 74 0 /boot/EDIT.ELF --gui /data/dev.c
130 35 110 92 0 /boot/UFM.ELF --gui /data
```

Each line contains canvas x, y, width, height, minimized state (0 or 1), and an
absolute executable path with optional arguments. Moving, resizing, minimizing,
or restoring a workspace window updates that record. Applications launched
outside the workspace file open as ordinary windows.

Ctrl+L opens the GUI launcher. Reopen it after installing or removing a
signed package to refresh its entries. A package with a `main.elf` entry
appears in the launcher. It can also ship a signed `desktop.txt` containing
one suffix such as `.note`, with lowercase letters or digits and no newline.
In the GUI compositor, press Ctrl+O, type the absolute path to an existing
file, and press Enter to launch its handler with the file path as an argument.

`edit --gui` and `imgview --gui` open the file chooser. Use the up and down
arrows or on-screen arrows to browse, Left to go to the parent, Enter or OK to
confirm, and Escape or X to cancel. In the editor, Ctrl+O opens the chooser,
Ctrl+S saves, and Ctrl+A opens Save As. The editor stores unsaved changes in a
separate checkpoint alongside the document. Reopen the original path to
recover, keep, or discard the checkpoint. If the underlying file changed or
was renamed, the editor reports the conflict and lets you decide whether to
recover. The checkpoint includes a small header, so a document at the
filesystem's maximum file size can exceed the checkpoint limit.

QEMU can select ramfb dimensions with `ouros.ramfb=800x600` or
`ouros.ramfb=1920x1080`. The default is 1280×800.
Open **Files** on the taskbar to browse directories and preview
ASCII text, PNG, and BMP. `desktop wallpaper PATH` loads a wallpaper and
`desktop wallpaper off` restores the default background.

- Ctrl+Shift+F opens **Files**. Press `/` and type to filter names in the
  current directory. Enter finishes typing, Up and Down select a result,
  and Left and Right change pages. Enter again opens the selected result.
  Escape cancels the search and restores the previous file preview.
- Ctrl+Shift+T opens **Control Center**. In **Task Manager**, select a
  process with the arrow keys and press S to stop it. Tab reaches
  **Services**, where R restarts a selected service and S stops it.
  Process and service actions require the active desktop terminal's
  account to have UID 0. Use `desktop login NAME` at the monitor to start
  all four terminals under an ordinary account and enroll it for unlocking.
- After creating a local account with `accountadd`, run `desktop lock-account NAME`
  at the monitor to enroll it for this boot. Ctrl+Shift+L or **Lock session**
  in **System Settings** locks the desktop. Enter the enrolled account's
  password to resume the same session. The lock clears the clipboard and
  withholds ordinary keyboard and pointer input.
- Ctrl+Shift+Z toggles normal and 150% desktop labels. The terminal text
  and contents drawn by individual applications retain their own sizes.

`usbmouse`, `usbmouse auto`, `usbmouse <port>`, and `usbmouse off` control the
boot-protocol pointer. Connect the mouse to a spare root port on the boot
controller or put the boot drive, keyboard, and mouse behind one USB2 hub.
With a hub, `usbmouse` and `usbkbd` report the root and downstream ports
(for example, `1.3`). Boot-protocol buttons select panes in `umux` inside
a desktop window. Boot mice that supply a fourth wheel byte and VirtIO input
devices can scroll the file browser or send SGR wheel events to applications
with terminal mouse reporting enabled. The compositor marks 64×64 pixel
tiles and batches adjacent dirty tiles before copying them to the framebuffer.
QEMU verifies simultaneous input and storage, pointer
reconnect, and pane selection on its full-speed hub. Pi HDMI and high-speed
hub transaction translation still need a hardware run.

Run `cube3d` in one of the desktop terminals. The app uses integer transforms,
a depth buffer, Gouraud shading, and perspective-correct texture mapping. It
publishes complete frames to a dedicated window through `/dev/canvas`. Run
`cube3d 1` to draw a single frame. The **Control Center** taskbar button opens
the live process list, read-only hex viewer, and session settings for window
shadows and compositor refresh limits. Taskbar and file icons use antialiased
paths. The SVG path subset accepts absolute move, line, quadratic Bézier,
cubic Bézier, and close verbs with integral coordinates in a 256-unit viewbox.
[SVG path commands](https://www.w3.org/TR/SVG2/paths.html)

The EL0 OurGUI compositor reads client RGB565 surfaces through their
shared mappings. It submits the affected rectangle to `/dev/canvas`,
which publishes the region after all packed rows arrive. The compositor
taskbar restores minimized windows. Title-bar close sends a close event
to the client. The file browser uses retained pointer targets and
anti-aliased proportional bitmap text for its path heading. The same
renderer draws both columns of `ugit gui-diff FILE`.
The compositor batches client damage and excludes areas hidden by higher
windows. It processes input between batches and lowers the frame-rate ceiling
when painting takes longer than half the normal frame interval.

Drag across text in a terminal or the full-screen editor, then press
`Ctrl+Shift+C` to copy and `Ctrl+Shift+V` to paste. In **Files**, copy the
current directory or the previewed file's path, and paste a path to open it.
`clipd set TEXT`, `clipd set-path PATH`, `clipd get`, `clipd type`, and
`clipd clear` use the session clipboard over a local socket. Its types are
UTF-8 text and absolute file paths. File paths still require filesystem
access when opened. A read returns an immutable snapshot up to 511 bytes.
Lock and logout clear the session clipboard. Terminal paste converts tabs
and newlines to spaces to keep pasted text from submitting commands.

At the shell, `imgview PATH` fits a PNG or uncompressed 24-bit or 32-bit BMP
to the framebuffer. `imgview -cover PATH` fills the screen and crops as needed.
The decoder checks PNG chunk CRCs and handles Adam7 interlacing.
In OurGUI, select a file in **Files** and press Enter, or use **Open document**.
The viewer loads UTF-8 text, PNG and BMP on a worker. Use the arrows to
scroll or pan, `+` and `-` to zoom, and Esc to close or cancel. The editor
preserves UTF-8 on disk and treats a base character with supported combining
marks as one unit for cursor movement and deletion. The bitmap fallback
covers a limited set of glyphs and shows a replacement glyph for other text.

Open **Software** in the OurGUI launcher from an administrative desktop.
Refresh a signed catalog with the existing `pkgrefresh` monitor command.
Tab switches between catalog and installed results, `s` searches by name,
and the arrows browse results. Enter opens details or previews the signed
dependency plan. Use `y` to confirm a change and Esc to cancel.
In the installed view, `r` previews removal and `b` previews rollback.
The apply operation revalidates the preview against the catalog and registry.

Open `/dev/ptmx` with `uos_nfd_open` and obtain the slave with
`UOS_IOCTL_PTY_PEER`. Attach the slave to a program's standard descriptors.
The master supports `UOS_IOCTL_PTY_RESIZE`, and the slave receives `SIGWINCH`
when its dimensions change. The PTY also supports canonical input, echo,
signal keys and output processing through the terminal mode flags.

With QEMU Intel HDA attached, run `audio on` at the monitor, then `appshell`.
Start `audiod serve` as a background job or a supervised service and use
`audiod play FILE [VOLUME]` from another process. The daemon accepts up to four
mono or stereo PCM clients and resamples them to 48 kHz stereo. Use `audio info`
for stream counters and `audio off` to stop hardware playback.

In an `appsmpshell` session with secondary SGIs enabled, `audiod serve-rt`
requests an EDF reservation. It reports late blocks and HDA backpressure
at exit. The QEMU test checks two concurrent streams and the resulting PCM.
Its optional `--edf-seconds` argument runs longer streams, checks submitted
block and captured PCM counts, and reports mixer and HDA counters. The HDA
underrun counter includes periods before and after the clients play.
Pi audio backends remain open.

### VirtIO sound

With QEMU's `virtio-sound-device` (and `-global virtio-mmio.force-legacy=false`),
run `audio select virtio` before `audio on`. `audio devices` lists `virtio`
when the device is present. The driver opens the first 48 kHz stereo S16 output
stream and, for `audio cap on`, the first input stream. Each direction keeps
four 2,044-frame periods in flight (170 ms), two DMA pages each. The device
pulls a whole period on QEMU's clock, so `audiod` stays up to 64 ms ahead of
its own clock (FIFO backpressure bounds it); without that lead, clock drift
left one short period, a 16 ms gap, in a 10-minute run.
`/dev/audio` and `audiod` work unchanged on top, and `audio info` adds a
device error count. QEMU's `wav` backend cannot record, so capture needs
another backend; the test uses `none`, which supplies timed silence.

`python scripts/test-virtio-snd-qemu.py --seconds N` mixes two `audiod tone`
clients at once (523 Hz from 24 kHz, volume 45; 733 Hz from 32 kHz, volume 35)
into QEMU's WAV output. It checks both tones and their volume ratio, and that
no silent run of 512 frames or more appears inside the mix. A second boot checks
that capture delivers about 48,000 frames a second. CI runs 20 seconds. The
shell's 300-second job limit splits the 10-minute run into back-to-back mixes
on one device stream: `--seconds 210 --rounds 3`. Each mix is checked on its own.

## Boot and display preferences

On a normal startup the boot menu accepts `1` (shell), `2` (desktop)
or `3` (recovery diagnostics) over HDMI USB input or UART. The saved
default is selected after three seconds. On a writable data volume use
`bootselect shell`, `bootselect desktop` or `bootselect rescue` from the
monitor. Missing or malformed settings select the shell. The recovery
selection opens the diagnostics menu after the ordinary startup mounts;
the firmware's explicit rescue boot remains the dedicated read-only path.

The firmware simple-framebuffer exposes a single native scanout geometry.
`display info` reports it. The desktop Control Center previews compositor
refresh limits of 15, 30 or 60 Hz; Enter confirms and saves to /data and
Escape or a 15-second timeout restores the previous limit. The equivalent
monitor commands are `display preview 15`, `display keep` and
`display revert`. Enable data writes before saving. These limits control
compositor redraw cadence; HDMI timing and EDID mode switching are pending.

On a Pi 5, `hdmimodes` requests EDID blocks through the firmware mailbox,
validates the block checksums and lists recognized progressive modes up to
1920×1080. `hdmiaudio info` reports advertised stereo 48 kHz, 16-bit PCM
support. `hdmiaudio pcmtest` prepares one 192-frame stereo IEC 60958 block
with 50% software volume and prints its hash. These diagnostics never change
the framebuffer geometry or enable an audio controller. The mailbox query
requires firmware support and a connected display. Native BCM2712 HDMI
timing programming, live mode rollback and MAI/DMA audio output remain open.

Firmware interface reference: [Raspberry Pi mailbox properties](https://github.com/raspberrypi/firmware/wiki/Mailbox-property-interface).
Audio interface reference: [Raspberry Pi HDMI audio driver](https://github.com/raspberrypi/linux/blob/rpi-6.18.y/drivers/gpu/drm/vc4/vc4_hdmi.c).
