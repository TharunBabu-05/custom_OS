# OurOS host SDK version 1

The SDK contains public headers, static and shared native runtimes, and ELF linker scripts.
Extract it into an empty directory. Supply Arm GNU Tools for AArch64 or
Clang and LLD from the same installation for RV64 and x86_64.

```powershell
python build.py --target aarch64 --cc C:/toolchains/arm/bin/aarch64-none-elf-gcc.exe -o SAMPLE.ELF sample.c
python build.py --target riscv64 --cc C:/toolchains/llvm/bin/clang.exe -o SAMPLE.ELF sample.c
python build.py --target x86_64 --cc C:/toolchains/llvm/bin/clang.exe -o SAMPLE.ELF sample.c
```

Each target runs the same source using the native `app_main` entry point.
On all three targets, `--posix` enables `main(argc, argv)`, the partial POSIX headers,
and `libposix.a`. The common single-threaded profile covers opening existing files,
numbered descriptor reads, seeks, EOF, close and monotonic time. AArch64 has
the additional operations described below. The SDK contains no compiler. The `sdk.json` manifest
records the ABI version, builder revision, and SHA-256 of every payload.

## CMake projects

Configure with the SDK toolchain on the first build and use a separate output
directory for each architecture. The sample links two C static libraries.

```text
cmake -S <sdk>/examples/cmake -B build-aarch64 -G Ninja -DCMAKE_TOOLCHAIN_FILE=<sdk>/cmake/OurOSToolchain.cmake -DOUROS_TARGET=aarch64 -DCMAKE_C_COMPILER=<arm-gcc>
cmake --build build-aarch64
```

Use `find_package(OurOS 1 CONFIG REQUIRED)` in your own project and
`ouros_add_executable(NAME SOURCES...)` for the native `app_main` entry.
Link `OurOS::Native` to static libraries that use SDK headers. For an
POSIX executable with `main(argc, argv)`, use `add_executable` and link
`OurOS::POSIX`. Use GCC on AArch64 and Clang with LLD on RV64 and x86_64.
Link `OurOS::Shared` for a native executable using the shipped shared runtime.
For the same native shared executable from the command line, add `--shared`
to the invocation of `build.py`. Install `LIBC.SO` and `LD-OUROS.SO` in
`/boot` on AArch64, and `libuos.so` in `/boot/lib` on RV64 and x86_64.
The shared executable path uses eager relocation. The POSIX archive requires
static linking.

For a freestanding C++17 application, use `--cxx` with Arm GNU g++ or
Clang++ and define the entry point as `extern "C" int app_main()`.
The supported subset includes templates, classes and constant expressions
with the freestanding compiler headers and the C runtime header `libc.h`.
Exceptions, RTTI, hosted C++ libraries and global constructor startup are
outside this profile.

Generate a Meson native static cross file with the extracted SDK.

```text
python build.py meson-cross --target riscv64 --cc <clang> --ar <llvm-ar> -o our-os.ini
meson setup build-rv64 <sdk> --cross-file our-os.ini
meson compile -C build-rv64
```

The cross file identifies the OurOS platform, which current Meson versions
report as an unknown system. An optional `--strip` accepts the matching
target strip tool.

Boot a prepared application disk interactively with the corresponding
QEMU executable and kernel from an OurOS build.

```text
python build.py run --target riscv64 --qemu <qemu-system-riscv64> --kernel <kernel.img> --disk <boot.img>
```

The launcher uses QEMU snapshot mode so guest writes are temporary.

The POSIX readiness adapters provide `poll`, `select` and `ppoll` with a
null signal mask on all three targets. AArch64 also supplies default pthread
mutexes, conditions, rwlocks, once, creator-owned join and detach, as well as
foreground terminal and PTY mode controls. The terminal subset supports
`TCSANOW`, `VMIN=1`, `VTIME=0` and `TIOCGWINSZ`.
The AArch64 signal suspension call switches masks atomically and restores
the previous mask after the signal handler returns.
Numeric IPv4 and IPv6 `inet_pton`, `inet_ntop` and `getaddrinfo` are
available across targets. The native TCP descriptor supports write shutdown.
Full POSIX Internet socket creation and DNS resolution require further work.

The AArch64 POSIX library includes path-based `fstatat`, directory stream
rewind, `posix_spawn` with default actions and attributes, millisecond
monotonic time, whole-second operator-provisioned UTC, and interruptible
`nanosleep`. Relative `fstatat` uses `AT_FDCWD`. Directory streams use
an absolute pathname and can fail if the directory is renamed.
The runtime also exposes `getcwd` with caller-provided storage, `pipe2`
and `dup3` with optional `O_CLOEXEC`, `sleep`, `usleep`, and `clock_getres`.
The timing resolution is one millisecond for monotonic time and one second
for the operator-provisioned realtime clock. The descriptor and sleep
extensions require the AArch64 profile. `posix_spawn` returns its error
number directly and preserves the caller's `errno`.

`capabilities.json` lists the expected capabilities of each target. Query it
directly with `python build.py caps [--target ARCH]`, and validate an app's
compatibility manifest during build with `--check-compat compat.txt`.
At runtime, include `user.h` and `sdk_caps.h` and call
`uos_abi_query(&info)` on all three targets to query the running kernel's
ABI major, minor and feature tokens. The live `v7` token depends on the mounted
filesystem and can be reported on any of the three targets. The helper accepts the older `/proc/abi`
report and returns false when it must use compiled target defaults. Test individual tokens
with `sdk_abi_has(&info, "gui")`. Signed packages may include an optional
`compat.txt` member (`sdk=`, `abi=`, `abi_minor=`, `arch=`, `requires=`) that is checked
before `pkgplan`, `pkginstall`, `pkgstart`, and `pkgservice`.

The AArch64 SDK also exports `gui_client.h`, `desktop_canvas.h`, and `ui.h`
(implemented in `libuos.a`) for building external OurGUI applications with
`gui_open`, `gui_present`, `gui_next`, `gui_clipboard`, `gui_text`,
`gui_text_scaled`, `gui_file_dialog`, and `gui_close`. Include `desktop.txt`
with a lowercase file extension (such as `.note`) in a signed package to
register launcher file associations.

The three-target CI suite checks the declarations against the guests and records
the observed results in its `matrix.json` artifact, alongside SHA-256
identities for the SDK ZIP, each guest kernel, each disk image and its boot partition.
Run the contract with `--keep-boot-fixtures` to retain its input disks.
Replay identity checks with `--verify-report matrix.json` and one
`--boot-image ARCH=PATH` per target.

Start a multi-file project with `python "<sdk>/build.py" init "my project"`.
The generated directory includes two C sources, a shared header, and build
instructions. The command requires a new directory so it cannot overwrite a
project.

Add `--debug` to the SDK build to retain DWARF and print the SHA-256 build ID
of the exact executable. Preserve that ELF with the crash evidence. An owned
child core supplies `image_sha256` and the fault PC on all three targets.
Resolve the address using the corresponding debug ELF and an LLVM addr2line
executable. The SDK refuses an ELF whose hash differs from the supplied ID.

```text
python build.py symbolize PROJECT.ELF 0xADDRESS --addr2line llvm-addr2line.exe --build-id SHA256
```

Include `positioned_io.h` to use `uos_preadv` and `uos_pwritev` with native
file handles. They use bounded positioned calls and keep the descriptor
cursor unchanged. Empty vectors are skipped. Positive partial transfers
report the number of bytes already transferred. The calls use 64-bit
offsets, subject to the destination filesystem's file size limit. A vector
write can publish earlier chunks if a later chunk fails.

All three targets support shared and exclusive byte-range locks on numbered
v7 file descriptors. Locks belong to the process and are released on close
or exit. Children inherit the descriptor and acquire their own locks.
The RV64 and x86_64 implementations support interrupting an active lock wait
with `UOS_SIGUSR1` from the parent. The portable profile covers byte ranges
on v7, with bounded wait deadlines and a 32-record table on those two targets.

The included `src/pkgapply.c` installs one platform-matched executable or an architecture-independent Wasm module
from a signed OUROSRP2 catalog. Build it with `src/crypto.c`, `src/ecdsa.c`,
`src/p256.c`, and `src/sha256.c`. Give it a trusted file containing exactly
64 hexadecimal characters of the signing key's SHA-256 fingerprint.
Keep that file on trusted media or provision it independently of the
catalog. The installer verifies the signature and ELF machine before
replacing the destination. An optional signed `compat.txt` is checked against
the target SDK version, syscall ABI, architecture and feature set. Use
`main.wasm` in an `any` architecture row with a signed compatibility manifest
requiring `wasm`, and choose a destination ending in `.wasm`. Start the
installed native executable from the shell, or run `uwasm /data/module.wasm`.
Wasm file access uses explicit input/output paths. Use `-` to grant stdin.
`--clock` grants monotonic time. `--tcp IP PORT` grants one TCP stream at guest
descriptor 3, opened on first use with a ten-second connection and I/O deadline.
Other sockets and arbitrary filesystem opens are unavailable to Wasm modules.
The portable installer copies the selected executable. Preinstall any
required RV64 shared libraries under `/boot/lib`.
The kernel package registry and supervised service lifecycle are available
on AArch64.
