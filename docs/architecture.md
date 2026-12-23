# Architecture and staged implementation

## Architecture decisions

- [0001 Syscall ABI evolution](adr/0001-syscall-abi.md)
- [0002 SMP ownership and lock boundaries](adr/0002-smp-ownership.md)
- [0003 OurFS v7 journal and reflink ordering](adr/0003-ourfs-journal.md)
- [0004 Static and dynamic ELF loading](adr/0004-elf-loading.md)
- [0005 Release archive policy](adr/0005-release-archives.md)
- [0006 Kernel concurrency in stages](adr/0006-kernel-concurrency.md)
- [0007 One portable process core](adr/0007-portable-kernel.md)
- [0008 Untrusted formats and test fixtures out of EL1](adr/0008-el1-attack-surface.md)

Current status (2026-11-28): the staged milestones below are complete through
the multicore user-space stage. The tested Pi 5 boots from USB into an EL0
serial shell with MMU protection, ASID-tagged private address spaces, timer
preemption on all four CPUs, persistent v5 storage, wired and Wi-Fi IPv4,
TLS 1.3 and signed packages. QEMU `virt` exercises the shared kernel, process,
storage and SMP paths. The [status checklist](os-status.md) lists each
subsystem with its evidence, and the [remaining roadmap](remaining-os-roadmap.md)
holds the current phase sequence. The [proof index](../proofs/README.md)
records every physical acceptance run.

The text below keeps the original design contracts and milestone order. The
early "next step" notes in later sections describe the plan as written at
the time; the roadmap supersedes them. Directory placeholders, such as
`boards/rpi_zero2w/`, still do not imply driver support.

**Current work:** multicore kernel concurrency, cache profiles, user runtime
growth, networking routes and larger storage. See the
[extended plan](remaining-os-roadmap.md#extended-plan) and the
[core expansion sequence](remaining-os-roadmap.md#core-os-expansion-sequence).

## Design

Use a modular monolithic kernel: kernel services and drivers share the privileged
address space, but have explicit interfaces. Start with one active core and
polling UART. Add memory protection, interrupts, scheduling, and user space in
that order. Initial design targets EL1 kernel code and later EL0 applications;
the actual firmware entry EL and transitions must be measured and documented.

Both board ports are intended to share AArch64 exception/context/page-table
code, barriers and timer abstractions as these are implemented. They have separate board discovery,
interrupt-controller wiring, UART instances/clocks, peripheral mappings, boot
files, and later storage/USB drivers. A common instruction set is not a common
peripheral map or a promise that the same binary boots both boards.

Compile early shared code for an ARMv8-A baseline when portability is required.
Board builds may use their own `-mcpu` setting. Do not link Cortex-A76-specific
objects into a Cortex-A53 image. Discover RAM from DTB memory/reserved regions;
installed capacity is not all allocatable RAM. Use 4 KiB pages as the initial
design choice, subject to CPU feature checks and documented boot assumptions.

## Source layout

```text
boot/{rpi5,rpi_zero2w}/        Board-specific firmware manifests/configs (future)
arch/aarch64/
  boot/                      Entry, stack, BSS, exception-level normalization
  cpu/                       CPU discovery, barriers, secondary-core startup
  mmu/                       Page tables, MMU enable, TLB maintenance
  interrupts/                Common saved exception frames and return/probe tests
  context/                   Save/restore CPU state
boards/{rpi5,rpi_zero2w,qemu_virt}/  Memory maps, early console, board initialization
kernel/
  core/                      Init ordering, logging, panic, device-tree discovery
  memory/                    Physical allocator, virtual address policy, heap
  interrupts/                Exception dispatch, bounded GIC/timer IRQ service
  scheduler/                 Runnable queues, scheduling policy, timer ticks
  process/                   Tasks, address spaces, lifecycle, image loading
  syscall/                   Validated EL0-to-EL1 ABI and dispatch
drivers/{uart,gpio,timer,irq,storage,display,usb}/  Hardware implementations
filesystem/                  VFS, initial RAM filesystem, later FAT/block storage
lib/                         Small in-tree freestanding utilities
include/                     Public internal interfaces, architecture contracts
user/{shell,applications}/    Future EL0 programs; separate from the kernel
linker/                      Board image linker scripts (future)
scripts/                     Setup, verification, later packaging
tools/                       Future host utilities
tests/toolchain/              Nonbootable C/assembly/linker probes
docs/                        Architecture, setup, evidence, development log
build/                       Ignored generated outputs, separated by target
```

Empty directories are reserved boundaries, not implemented subsystems. No ARMv6
directory is created for the confirmed boards. Add one only for a real ARM32 port.

## Contracts to implement

| Boundary | Contract and key requirements |
| --- | --- |
| Firmware -> architecture entry | Capture incoming registers/DTB before C; verify EL, MMU/cache state and load address; park secondary cores; establish aligned stack and clear BSS |
| Board -> shared kernel | Supply validated boot information: usable/reserved RAM, console, IRQ/timer wiring, and hardware identity |
| CPU exceptions -> kernel | Preserve a defined register frame; distinguish sync faults, IRQ/FIQ and SError; diagnose unexpected vectors |
| Memory -> other services | Reserve kernel/DTB/stacks/firmware first; allocate physical pages; map with permissions and correct device memory attributes |
| IRQ/timer -> scheduler | Acknowledge/end interrupts correctly; expose monotonic time; preempt only with valid context handling |
| Task -> address space | Separate kernel stacks and user mappings; explicit ownership and lifecycle |
| Syscall -> user memory | Validate numbers, pointers, lengths and access; never trust EL0 addresses |
| VFS -> filesystem -> block device | Shared file handles and offsets; device drivers expose blocks; filesystems parse on-disk formats |
| Shell -> syscalls | Start as a kernel monitor if useful, explicitly named as such; later migrate to an actual EL0 shell |

Memory order and locking are part of each interface; SMP comes after the uniprocessor
implementation is stable. GPIO and UART drivers must not silently assume Pi 5's
RP1 peripherals match BCM2710A1 peripherals.

## Milestones and evidence

1. **Environment (native baseline complete):** portable Windows GNU AArch64 tools,
   two successful CPU compile/link checks, QEMU and GDB verified. Ubuntu and SD
   packaging utilities are deferred; they do not block native kernel development.
2. **First kernel:** separate generic QEMU board with UART output and GDB inspection;
   then Pi 5 firmware integration and a captured UART boot message on real hardware.
   QEMU startup/monitor/exception/GDB checks now pass. QEMU success alone does not
   complete the hardware milestone.
3. **Core:** exception diagnostics, timer IRQs, physical pages, heap and MMU.
   Exercise a deliberate fault, allocation boundaries and mapping permissions.
   PMM/heap and MMU/USB have Pi evidence. The new 288-byte exception frame
   preserves every GPR and ELR/SPSR; `exctest` checks synchronous BRK return,
   and `timertest` checks asynchronous timer IRQ return. GICv2 acknowledges and
   completes PPI30 while the architectural timer is rearmed at 100 Hz. All
   new IRQ/timer behavior still requires Pi validation.
4. **Tasks (next):** kernel context switches and scheduling, then EL0, syscall validation,
   executable loading and a general VFS. A bounded RAMFS already works in the
   kernel monitor; it does not implement process isolation or executable loading.
   Demonstrate isolation and two tasks before claiming user-space support.
5. **CLI:** implement commands only as their underlying services work. `help`,
   `echo`, `info` first; `ls`/`mkdir` now use the bounded RAMFS; `reboot`/`shutdown` need
   documented board mechanisms. Clearly state RAM-only persistence limits.
6. **Zero 2 W board port:** share AArch64 code, adapt firmware/UART/interrupts,
   verify actual UART boot and memory behavior on its 512 MB platform.
7. **Advanced:** SD/FAT persistence, GPIO/display, supported keyboard/USB, networking,
   SMP, security review, then GUI. Scope each feature independently.

Each stage records: implemented behavior, build result, emulation result, hardware
result, observed failures, and exact next acceptance criterion.

The user boots from a USB pendrive and has no microSD card. [USB storage](usb.md)
now has Pi evidence through RP1 DMA, enumeration, BOT/SCSI sector reads, FAT32
mount and ring wrap. Firmware USB boot and kernel USB I/O are separate paths;
both are observed for this device. Continue preserving that read-only path while
developing the heap, virtual memory and interrupts. SD handoff is optional and
still needs a separate hardware test.

## Build and deployment pipeline

C / `.S` -> per-board objects -> linker script -> debug ELF -> raw boot image ->
board-specific firmware/config package -> regular SD image file -> inspect/check
image -> explicitly confirmed physical flash -> UART capture on the board.

The QEMU board gets its own image and run command. Its memory map and entry
protocol must not be reused as Pi hardware assumptions. Preserve debug ELF files
for GDB even when firmware loads only a raw binary. Do not add successful-looking
placeholder image/run targets.

## Architecture reference

The [Arm A-profile Architecture Reference Manual](https://developer.arm.com/documentation/ddi0487/latest/)
is the normative reference for exception levels, system registers, translation,
barriers, and exception handling. Keep manual/board references beside the
implemented register and boot assumptions; individual drivers and phase guides
record which mappings and entry conditions have been tested.
