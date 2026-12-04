# EL0 floating point, SIMD and the C library subset

EL0 programs can use floating point and Advanced SIMD (V0–V31, FPSR and
FPCR). A small C library offers formatted output, parsing, strings, sorting
and a heap. QEMU on Cortex-A53 and Cortex-A76 passed both checks below.
Physical acceptance on the Pi is pending.

## FP/SIMD context switching

The kernel is built with `-mgeneral-regs-only` and never uses these
registers. `CPACR_EL1.FPEN` controls EL0 access on each CPU.

| Step | Behavior |
| --- | --- |
| First use | A process starts with EL0 FP/SIMD trapped. Its first FP instruction raises EC `0x07`. The kernel zeroes all 32 vector registers, FPSR and FPCR, enables EL0 access and retries the instruction. A new image and `exec` always start from this zero state, so no register contents pass between processes or images. |
| Boot CPU | The scheduler tracks which process owns the live registers. When it resumes a different process or returns to the kernel loop, it saves the owner's 528-byte state, then loads the next process's state or re-enables the trap. Returning to the same process costs nothing. |
| Multicore slices | A slice loads the process state before entering EL0 and saves it when the slice ends. The next slice of that process may run on any CPU. A first use inside a slice is handled on that CPU. |
| Accounting | `appinfo` prints `FP/SIMD: boot_cpu_first_use=… saves=… loads=…`. |

Applications opt in by building without `-mgeneral-regs-only`. In
[build-apps.ps1](../scripts/build-apps.ps1), add the name to `$fpApps`.
Everything else keeps the integer-only flags and never traps.

`FPCHK.ELF` checks a zero first-use state. It then loads a PID-specific
pattern into V0–V31 and a PID-specific rounding mode into FPCR. It yields and
spins 48 times, so timer preemption and, under `appmulti`, CPU migration
happen while the pattern is live. Then it checks every register, FPCR and an
exact double-precision sum.

## CPU feature flags

`uos_system_stats` sets `UOS_SYSTEM_FPSIMD` (128) when EL0 FP/SIMD is
available, `UOS_SYSTEM_AES` (256) when `ID_AA64ISAR0_EL1` reports the AES
instructions, and `UOS_SYSTEM_SHA2` (512) for SHA-256. The structure size is
unchanged. EL0 cannot read the ID registers directly, so applications check
these bits before using crypto-extension instructions.

## C library subset

[libc.h](../user/runtime/libc.h) and [libc.c](../user/runtime/libc.c)
provide:

| Area | Functions |
| --- | --- |
| Strings | `memmove memcmp memchr strlen strnlen strcmp strncmp strcpy strncpy strcat strchr strrchr strstr strspn strcspn strdup` (`memcpy`/`memset` from [memory.c](../lib/memory.c)) |
| Character classes | `isdigit isxdigit isalpha isalnum isspace isupper islower isprint ispunct toupper tolower` (ASCII) |
| stdlib | `malloc calloc realloc free` on the existing page allocator, `strtol strtoul strtoll strtoull atoi atol abs labs qsort bsearch getenv exit` |
| Output | `printf vprintf snprintf vsnprintf puts putchar` with `d i u x X o p s c % f F e E`, the `- + space 0 #` flags, width, precision, `*` and `hh h l ll z t j` |
| File streams | `fopen fclose fread fwrite fgets fputs fprintf fflush fseek ftell feof ferror clearerr`. File reads and writes use buffers. Modes accept `b` and `+`. |
| Parsing and utilities | `sscanf` for numeric and text fields, UTC calendar conversion and formatting, AArch64 `setjmp` and `longjmp`, `sin`, `cos`, `sqrt`, and a regular-expression engine with whole-match offsets. |

`qsort` is an in-place heapsort. Parsing saturates on overflow. `%f` and
`%e` round half away from zero and support up to 17 fraction digits.
Output goes straight to the process stdout, so output is complete when
`app_main` returns. `printf` formats up to 511 bytes on the stack and
uses the heap for longer output.

Set `UOS_MALLOC_TRACE=1` in the shell environment before launching a libc
application. Tracing records up to three allocation PCs using frame pointers,
checks allocation guards at free, realloc, and normal exit, and reports recent
double frees and still-live allocations. Reports run when `app_main` returns
or calls libc `exit`. Launch a test with `run /boot/LIBCCHK.ELF trace` and use
`unsetenv UOS_MALLOC_TRACE` to stop tracing subsequent launches.

The default linker supports the library's writable globals. Compile callers
that pass floating-point values with FP/SIMD enabled. Use the headers in
`user/runtime/posix` for programs that link `libposix.a`. Those programs
enter through `main(argc, argv)` and flush buffered output on
return. `POSIXCHK.ELF` checks the numbered descriptor and signal APIs through
standard headers, including `open`, `read`, `write`, `stat`, `pipe`,
`fork`, `execve`, and `waitpid`. Custom signal handlers run one at a time
for SIGINT, SIGTERM, SIGUSR1, and SIGALRM. `sigaction` accepts an empty
mask and zero flags. The math library uses hardware `sqrt` and approximate
trigonometric functions. Regex matches report the whole expression's span.

## Verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
$image=(powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -KeepBuildFiles -BuildOnly | Select-String '^IMAGE: ').Line.Substring(7)
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -Image $image -FpSimd
```

The suite runs three FPCHK processes on the boot CPU and LIBCCHK under
`ouros.cache=nc`. Under the default profile it then runs four FPCHK
processes across all four CPUs.

On the Pi, from the startup shell:

```text
run /boot/FPCHK.ELF
run /boot/LIBCCHK.ELF
exit
apprun /boot/FPCHK.ELF /boot/FPCHK.ELF /boot/FPCHK.ELF
smpstart
smpirq on
appmulti -t 10 /boot/FPCHK.ELF /boot/FPCHK.ELF /boot/FPCHK.ELF /boot/FPCHK.ELF
smpirq off
smpstop
```

Every FPCHK run should print `PASS: FP/SIMD fresh zero state…`, and the
batches should end with `App resources restored`.
