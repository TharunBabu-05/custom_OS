# Phase 4 process and shell workflows

## Native development tools

`uasm SOURCE -o /data/PROGRAM.ELF` assembles AArch64 source with labels,
branches, arithmetic, load and store instructions, and OurOS `svc` calls.
It accepts `.text`, `.rodata`, `.data`, and `.bss`, alongside alignment,
integer, zero-fill, and string directives. The entry label defaults to
`_start` and can be selected with `.entry`. The segmented executable follows
the [Arm ELF ABI](https://github.com/ARM-software/abi-aa/blob/main/aaelf64/aaelf64.rst).

`ucc SOURCE -o /data/PROGRAM.ELF` compiles an integer C subset with
`int main(void)`, integer functions with up to eight arguments, local
variables, arithmetic, comparisons, short-circuit logic, `if`, `while`,
and `return`. `puts` takes a string literal, and `putchar` takes an integer.
The basic integer path uses fixed-width 32-bit operations. The typed
path adds pointers, arrays, structs and enums. Both paths accept preprocessed source.
Both tools accept up to 32 KiB of source and validate the ELF before publication.
The preprocessor accepts `#elif` with integer literals, macro aliases,
`defined`, and unary negation.

`uasm -c` and `ucc -c` write AArch64 ELF relocatable objects. Declare assembly
exports with `.global` and external names with `.extern`. The compiler accepts
function prototypes for calls resolved when linking. Supply a startup object
that defines `_start` and exits through the OurOS syscall ABI. `uld -e SYMBOL`
selects a different entry. The linker can read compatible non-PIC Arm GNU
objects, resolves local and global symbols, and loads archive members on demand.
`uar -t` lists archive members.

```text
uasm -c /data/start.s -o /data/start.o
ucc -c /data/main.c -o /data/main.o
uasm -c /data/helper.s -o /data/helper.o
uar -c /data/helpers.a /data/helper.o
uld -o /data/app.elf /data/start.o /data/main.o /data/helpers.a
run /data/app.elf
```

The compiler folds constants, removes unreachable code and dead expression
values, and assigns registers by scanning expression live ranges. `-O0` uses the
stack-based expression emitter for a comparison. `perf ucc PLAIN.ELF OPT.ELF`
runs each version five times and prints the average elapsed time.

```text
ucc /data/hello.c -o /data/hello.elf
run /data/hello.elf
umake -f /data/Makefile -j 2
diff /data/old.txt /data/new.txt > /data/change.diff
patch /data/old.txt /data/change.diff
```

`umake` accepts single-target rules, whitespace-separated prerequisites,
`.PHONY`, and tab-indented shell recipes. It runs up to three independent
recipes concurrently. It uses timestamps and a `<Makefile>.umake` content
and recipe fingerprint file to recognize changes on volumes with unset or
coarse timestamps. Recipes can use `write` or `replace` to publish existing
targets. The build input directory must be writable to store fingerprint state.

`diff` returns 1 for unequal inputs and emits one unified hunk with up to
three lines of surrounding context. `patch` accepts multiple unified hunks
with exact positions and context. Both handle a missing final newline and
limit text files to 32 KiB and 4,096 lines. [Unified diff format](https://www.gnu.org/software/diffutils/manual/html_node/Detailed-Unified.html)

`ukv /data/reference.kv` opens a database shell. Use `begin`, `put KEY VALUE`,
`del KEY`, `get KEY`, `list`, `commit`, `rollback`, and `quit`. A standalone
`ukv /data/reference.kv put KEY VALUE` commits one update. The file holds up
to 256 entries with 23-byte keys and 71-byte values. An exclusive writer
lease serializes transactions. A commit bulk-builds a checksummed B+Tree,
publishes the entire image with the filesystem's atomic replacement, and
synchronizes storage before reporting success. Exiting discards an open
transaction. The `.kvlock` sidecar is used for writer coordination.

### WebAssembly

`uwasm -v MODULE` validates a WebAssembly MVP module. `uwasm MODULE` runs
the start section and a zero-argument `_start` or `main` export when present.
The interpreter supports typed integer and floating-point instructions,
structured control flow, a function table, and one growable linear memory
with a 1 MiB limit. Each run has bounded instructions and call depth.

`uwasm --jit MODULE` compiles a subset of validated straight-line i32
functions to AArch64 instructions. It uses registers for locals and the
operand stack. Functions that access linear memory or use unsupported
instructions still run in the bounds-checking interpreter. The kernel
publishes the code cache through a one-way RW-to-RX transition and
disallows JIT mappings when signed-execution enforcement is active.
`uwasm --profile MODULE` reports interpreter timings for comparison.

The optional `-LuaPort` image flag includes an upstream Lua script runner
with table and coroutine libraries and explicit `store_text` and
`load_text` bindings for `/data`. It uses the Windows cross-compiler and
links the OurOS runtime statically with Newlib numeric routines. The image
ships the Lua and Newlib notices. [Lua source releases](https://www.lua.org/ftp/)

`uwasm MODULE INPUT NEW-OUTPUT` supplies file descriptors to the module.
The module can read the chosen input, write stdout/stderr, write the explicitly
created `/data` output file, close those descriptors, or exit through the
supported WASI imports. Other host functions and filesystem paths are
unavailable to the module. Use `-` for empty input and omit the output path
to display stdout on the shell.

`uwasm --wasi [--dir GUEST:HOST]... [--env NAME=VALUE]... MODULE [ARG]...`
runs a WASI preview 1 program unchanged
([user/runtime/wasi_host.c](../user/runtime/wasi_host.c)): `args_*` (the
module path is argument zero), `environ_*`, `clock_time_get` and
`clock_res_get` (realtime needs UTC set; monotonic and the CPU clocks
count from boot), `random_get`, `poll_oneoff` clock sleeps, `sched_yield`,
`proc_exit`, and the file calls `path_open`, `fd_read`, `fd_write`,
`fd_seek`, `fd_tell`, `fd_close`, `fd_sync`, `fd_fdstat_get`,
`fd_filestat_get`, `fd_readdir`, `fd_prestat_*`, `path_filestat_get`,
`path_create_directory`, `path_remove_directory`, `path_unlink_file` and
`path_rename`. Each `--dir` preopens HOST under the guest name GUEST (fd 3
onward, at most four). Paths resolve only inside a preopened directory:
an absolute path or a `..` component returns `ENOTCAPABLE`, so a module
without `--dir` reaches no file at all. A WASI run gets 100 million
interpreter instructions.

```text
uwasm --wasi --dir /work:/tmp --env MODE=test /boot/APP.WASM input.txt
```

`scripts/test-wasi-qemu.py` compiles ten C programs in `tests/wasi/` with
Clang for `wasm32-wasip1` (no libc: `tests/wasi/wasi.h` declares the
standard imports) and runs them in QEMU.

## Binary comparison and inspection

`cmp FIRST SECOND` compares the bytes in two files and reports the first
difference using a one-based byte number. Equal inputs return code 0,
a byte or length difference returns 1, and invalid arguments or I/O
errors return 2. Use `-` for one input to compare a file against a pipe.

`hexdump [-s offset] [-n length] [file|-]` prints zero-based offsets,
hexadecimal bytes, and printable ASCII in 16-byte rows. The offset
defaults to 0 and the output limit defaults to 256 bytes. Both options
accept decimal values from 0 to 65,536. Omit the file or use `-` to
read from standard input.

```text
write /tmp/bin-a alpha
write /tmp/bin-b alpha
cmp /tmp/bin-a /tmp/bin-b && echo binary-match
write /tmp/bin-b alpxa
cmp /tmp/bin-a /tmp/bin-b || echo mismatch=$?
hexdump -s 1 -n 3 /tmp/bin-a
rm /tmp/bin-a
rm /tmp/bin-b
```

Expect `binary-match`, a difference at byte 4 with `mismatch=1`,
and offset `00000001` with bytes `6c 70 68` and ASCII `lph`.

Use `build/rpi5-header/OurOS-Pi5-header-binary-tools-boot-update.zip`
with the [boot updater](boot-updates.md). Against the
directory tools update, the preview should add `CMP.ELF` and `HEXDUMP.ELF`.
Both QEMU profiles passed binary comparisons and hex ranges across
read boundaries, pipe input, output redirection, and cleanup. The Pi
confirmed exit codes 0 and 1, the first mismatch at byte 4, offset
and ASCII output for the three-byte range, and cleanup.
[Pi capture](../proofs/pi5-binary-tools-2026-11-22.txt)

## Recursive search and directory usage

`find [path] [-name pattern] [-type f|d]` lists a file or walks a directory,
including its starting path. The optional pattern matches the basename
and is case-sensitive. `*` matches any number of bytes and `?` matches
one byte. Use `-type f` for regular files or `-type d` for directories.
Both filters can be combined. `du [path]` reports logical file bytes, file count, and directory
count for the same tree, including the starting directory. With no path,
both use the current directory.

```text
mkdir /tmp/du-demo
mkdir /tmp/du-demo/sub
write /tmp/du-demo/one.txt alpha
write /tmp/du-demo/sub/two.txt beta
find /tmp/du-demo -name '*.txt'
du /tmp/du-demo
rm /tmp/du-demo/sub/two.txt
rm /tmp/du-demo/one.txt
rmdir /tmp/du-demo/sub
rmdir /tmp/du-demo
```

Expect the two `.txt` paths and `bytes=9 files=2 directories=2`.
`du` totals file lengths. Use `df` for mount limits and capacity.
The walk shares the existing 255-byte path and 1,024-index directory
limits and caps a traversal at 4,096 entries. Run measurements while
the directory tree is stable, since enumeration uses the live namespace.

Use `build/rpi5-header/OurOS-Pi5-header-directory-tools-boot-update.zip`
with the [boot updater](boot-updates.md). Against the
shell-history update, the preview should add `DU.ELF` and `FIND.ELF`.
Both QEMU profiles passed recursive searches, wildcard filters,
pipeline output, size reporting on the boot and data mounts, and
resource cleanup. The Pi found both text files and reported
`bytes=7 files=2 directories=2`, matching the five bytes of `alpha`
and two bytes of `ba` in its capture.
[Pi directory tools capture](../proofs/pi5-directory-tools-2026-11-22.txt)

## Session command history

`history` lists up to 16 previously entered command lines with
their numbers. Type `!!` to repeat the most recent entry or `!N`
to repeat the command on line number N. Enter either form on its own
line. The shell prints the recalled text, then runs it with the
current working directory and environment. Each replay gets a new
entry. Use `history -c` to clear the list.

History lives in the current shell's private memory and starts empty
in each new shell. The shell stores an entered `source` command as
one entry. Script lines, history-management commands, and comments
are excluded. Recalling a missing or expired entry returns status 1.

Try this in a fresh shell.

```text
echo first
echo second | cat
history
!!
!1
history -c
history
```

`!!` should replay the pipeline, and `!1` should print `first`.
The final command should print `History is empty.`

Use `build/rpi5-header/OurOS-Pi5-header-shell-history-boot-update.zip`
with the [boot updater](boot-updates.md). Against the verified
shell-streams package, the preview should show `Replace SHELL.ELF`.
Both QEMU profiles passed replay, eviction, clearing, and a fresh
session. Each shell released the private history page on exit.
The Pi listed both entries, replayed the latest pipeline and entry 1,
and reported an empty history after clearing.
[Pi shell history capture](../proofs/pi5-shell-history-2026-11-22.txt)

## Search, count, and preview files

The shell can find these programs through its default `PATH`. Each
accepts a file path or reads from a pipeline or `runio` when the file
argument is omitted or is `-`.

| Command | Output |
| --- | --- |
| `grep LITERAL [file]` | Lines containing the case-sensitive literal. Status 0 means a match, 1 means no match, and 2 means an input or usage error. The pattern is 1–127 bytes and each line can contain up to 4,096 bytes before LF. |
| `wc [-lwc] [file]` | Newlines, words separated by ASCII whitespace, and bytes, in that order. Select any of these with `-l`, `-w`, or `-c`. An unterminated final line counts toward words and bytes. |
| `head [-n N] [file]` | The first N lines, including any unterminated last line within that limit. The default is 10. In a pipeline it drains the remaining input so the producer can finish. |

Try these from the `user:/$` prompt.

```text
runio - /tmp/text-demo ECHO "hello from OurOS"
grep OurOS /tmp/text-demo
wc /tmp/text-demo
head -n 1 /tmp/text-demo
pipe CAT /tmp/text-demo -- wc
rm /tmp/text-demo
```

The two counts should both print `1 3 17`. A pipeline can also
write its output to a new file through `pipeio`.

The text-tools update is based on the Pi-verified Phase 10 kernel.
Use the current `OUROSBOOT` drive letter in Windows PowerShell.

```powershell
$boot = 'D:\'
$zip = 'build/rpi5-header/OurOS-Pi5-header-text-tools-boot-update.zip'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $zip -Apply
```

The preview against Phase 10 adds `GREP.ELF`, `HEAD.ELF`, and `WC.ELF`.
If the preview lists a kernel replacement, pause before applying
and confirm which kernel the pendrive is using.

The Pi passed the search, preview, direct count, and piped count with
the expected output and zero exit statuses. [Pi text utility capture](../proofs/pi5-text-tools-2026-11-22.txt)

## Text pipeline tools

| Command | Behavior |
| --- | --- |
| `tail [-n N\|-c N] [file]` | Prints the last N lines or bytes. The default is 10 lines. Counts range from 0 through 32,768. Line mode keeps up to 32 KiB of the suffix and reports an error if the requested lines exceed it. |
| `cut [-s] [-d BYTE] -f N[-M] [file]` | Selects one field or a contiguous range using a single delimiter byte. Fields start at 1. The default delimiter is a tab. Lines without the delimiter pass through unless `-s` is supplied. |
| `sort [-r] [-u] [file]` | Orders lines by unsigned byte value. `-r` reverses the order and `-u` removes duplicate lines. The input limit is 32 KiB and 1,024 lines. |
| `uniq [-c] [-d\|-u] [file]` | Collapses adjacent equal lines. `-c` prefixes each result with its count, `-d` selects repeated runs, and `-u` selects singletons. Use `sort` first to group duplicates from different parts of the input. |
| `tr FROM TO [file]`, `tr -d BYTES [file]` | Maps equal-length literal byte sets or deletes selected bytes. The escape sequences are `\n`, `\r`, `\t`, `\\`, and `\xHH`. |

All five commands accept a filename, redirected input, or one upstream
pipe. `cut`, `sort`, and `uniq` accept up to 4,096 bytes before LF.
`tail` and `cut` preserve an unterminated last line. `sort` and `uniq`
write LF after each output record. Usage, limit, and I/O errors exit 2.
Escape backslashes for the shell as shown in the example.

```text
echo 'alpha|beta|gamma' | tr '|' '\\n'
source -e /boot/TEXTCHK.OSH
```

## Portable archives

Run these commands from the EL0 shell at `user:/$`. Use `appshell`
to open it from the kernel monitor.

| Command | Behavior |
| --- | --- |
| `tar create DIR > NEW.tar` | Archives a directory's contents, with names relative to `DIR`. Put the output outside the source tree. |
| `tar list ARCHIVE` | Prints member type, byte count, and relative path. |
| `tar verify ARCHIVE` | Checks the archive's structure, header checksums, member paths and types, and terminating blocks. |
| `tar extract ARCHIVE MEMBER > NEWFILE` | Copies one regular file to stdout. Pass the member path printed by `tar list`. |
| `tar compare ARCHIVE DIR` | Compares paths, types, and file bytes against a directory tree. Reports the first changed, added, or missing member. |

Use `-` for archive input from a pipe or from `<` redirection.
Successful commands return 0. A difference or a missing regular
member returns 1. Invalid archives, usage, and I/O failures return 2.
Create and extract write binary output. A failed command can leave a
new empty or partially written file if the shell opened the output
before the command failed.

The uncompressed ustar reader accepts regular files and directories
with components up to 31 bytes using letters, digits, spaces, `.`, `_`,
or `-`. Quote member names containing spaces. The archive cap is 32 KiB, including its headers and padding.
The destination mount can impose a smaller file limit, including
RAMFS's 4 KiB limit. Creation writes fixed metadata and preserves file
bytes and empty directories. Run creation and comparison while the
source tree is stable. Use `sha256 ARCHIVE` to check all archive bytes
against a known digest.
[ustar format and header checksum](https://docs.oracle.com/cd/E26926_01/html/E29113/pax-1.html)

```text
source -e /boot/TARCHK.OSH
```

## Pipe and redirection operators

The shell supports pipelines of up to four programs and file
redirection with `< INPUT`, `> NEWFILE`, and `>> OUT`. Use `>` to
create a new output file and `>>` to append or create one. A pipeline
can read a file into its first program and redirect its last
program's output.
Programs are resolved through `PATH`, including the executable
versions of `echo`, `cat`, `ls`, and `pwd`.

```text
echo "hello from OurOS" > /tmp/streams-in
cat < /tmp/streams-in | grep OurOS > /tmp/streams-out
wc < /tmp/streams-out | head -n 1 && echo streams-ok
echo "a | b < c > d"
rm /tmp/streams-in
rm /tmp/streams-out
```

The count should print `1 3 17`. Operators can touch adjacent words.
Quote or escape them to pass literal text. Variable values cannot
introduce operators. A command can have one input and one output
redirection, and each pipeline stage can have up to eight words
including the program. All commands on one entered line share the
127-byte limit. The same syntax works inside `source` scripts and
with `&&` and `||`. The existing `pipe`, `pipeio`, and `runio`
commands also work.

Use `build/rpi5-header/OurOS-Pi5-header-shell-streams-boot-update.zip`
with the updater commands above. Against the text-tools package,
the preview shows `Replace SHELL.ELF`. Both QEMU profiles passed the
operator and command-list tests, including literal operators, expanded
paths, no-overwrite behavior, and resource cleanup. The Pi passed
input and output redirection, two-stage pipelines and `&&` after
correcting the input filename and search text. It printed `1 3 17`
and `streams-ok`, then removed both temporary files.
[Pi shell streams capture](../proofs/pi5-shell-streams-2026-11-22.txt)

## Two jobs

`bg SECONDS PROGRAM` and `bgio SECONDS IN OUT PROGRAM` can start two
background jobs. `jobs` lists both PIDs and their states. `fg PID` gives
one child the terminal and waits for it. `stop PID` cancels and collects
one child. With one job, `fg` and `stop` still accept no arguments.

Ordinary shell job control allows two children. One background job
leaves room for a foreground command. A pipeline
or `exec` requires collecting the background jobs first. Completed jobs
retain their result and slot until collected. Their original deadlines
keep running. Exiting the shell cancels and collects any remaining children,
then releases their private pages and file handles.

```text
bg 30 /boot/SPIN.ELF
bg 1 /boot/SPIN.ELF
jobs
```

Use `fg` with the second PID to collect its timeout, code 124. `jobs` can
still show the first PID as pending. Use `stop` with its PID to collect it.
Before the 30-second deadline, `stop` returns code 130.

### Sessions, process groups and the terminal

Each VT's root shell leads a session (task 574,
[kernel/process/job_control.c](../kernel/process/job_control.c)). The
interactive shell starts every command and background job in a process
group of its own (`UOS_SPAWN_PGROUP`), gives a foreground command's group
the terminal as it starts (`UOS_SPAWN_FOREGROUND`), and takes the terminal
back when the command exits or stops. `fg PID` hands the terminal to the
job's group before resuming it.

A process in the session but outside the foreground group that reads the
terminal gets SIGTTIN (signal 29 here; 21 and 22 are real-time signals).
By default that stops its whole group, and the read runs again once the
group continues, so `jobs` shows the job as stopped and `fg` lets it read.
With a handler the read returns `EINTR`; with SIGTTIN blocked or ignored it
fails with `EIO`. This applies only once the shell has set a foreground
group, so other programs that read the terminal behave as before.

libc has `setsid`, `setpgid`, `getpgid`, `getpgrp`, `getsid`, `tcsetpgrp`
and `tcgetpgrp` (operations of `UOS_SYS_TERMINAL`). A group leader cannot
start a session; a new session has no controlling terminal, so its reads
return `ENOTTY`. `ps -j` lists each process's group, session, VT, flags
(`s` session leader, `g` group leader, `t` controlling terminal, `+`
foreground), user and system CPU time and resource limits; `top` shows
the group, session and CPU time. `scripts/test-jobctl-qemu.py` runs
`JOBCHK.ELF`'s 14 cases, stops a background reader with SIGTTIN, checks
`jobs` and `ps -j`, brings it back with `fg` to read a typed line, and
checks `top`'s columns.

### Checkpoint and restore

`checkpoint PID FILE` saves a stopped job of the shell (task 579,
[kernel/process/checkpoint.c](../kernel/process/checkpoint.c)); `restore
FILE` starts it again as a foreground job, in the same boot or after a
reboot. A checkpoint holds the job's writable memory (data, stack, heap
pages and private anonymous mappings), registers and FP state, signal
actions, mask and stack, its working directory, arguments and
environment, and its open files (path, access and offset), pipes held at
both ends (empty) and timers (time left and interval). A call the job was
blocked in returns `EINTR` once restored, so it simply retries.

```text
/boot/CKCOUNT.ELF                 # counts to 1000, then waits for a line
^Z                                # job pid=3 stopped
checkpoint 3 /data/count.ck       # checkpoint saved pid=3 pages=7 bytes=34296
restore /data/count.ck            # later, or after a reboot
```

A job is refused, with the reason, when it is running, has threads or
children, holds a socket or another kind of descriptor, has unread data
in a pipe, maps files or shared memory or has pages swapped out, uses
redirected streams, is in a signal handler, is a position-independent
program, or exceeds 1 MiB. Restore trusts nothing in the file for
privilege: it reloads the program through the normal loader (and its
signature check), refuses it if the program changed, rebuilds the user
frame from the saved registers alone, checks every address and the heap,
and runs the job with the restoring shell's user, permissions and limits.
A SHA-256 over the file catches damage. The kernel interface is
`UOS_SYS_CHILD_CORE` with `UOS_CHILD_CHECKPOINT` and a spawn with
`UOS_SPAWN_RESTORE`. `scripts/test-checkpoint-qemu.py` saves CKCOUNT at
1000, refuses one that holds a socket, a stranger PID and a damaged file,
reboots, and restores it to count on to 2000.

## Command lists and scripts

| Operator | Runs the next command when |
| --- | --- |
| `;` | The previous command finishes |
| `&&` | The previous executed command succeeds |
| `\|\|` | The previous executed command fails |

The shell evaluates lists from left to right. A skipped command leaves `$?`
unchanged. Quote or escape delimiters to pass them as argument text.
The shell identifies operators before expanding variables. For example,
an expanded string that contains `&&` stays part of the argument.

```text
echo "one; two"; cat /tmp/missing || echo missing=$?
write /tmp/demo 'echo "script; text"; cat /tmp/missing || echo script-status=$?'
source /tmp/demo
```

`source PATH` reads an ASCII text file into the current shell, so `cd` and
environment updates persist. It accepts LF and CRLF, blank lines and lines
starting with `#` after optional whitespace. The limits are 4,096 bytes,
32 lines, 127 bytes per line and eight commands per line. Nested `source`
reports status 2. An invalid operator sequence or unmatched quote rejects
the entire affected line and stops the script. Executed commands on earlier
lines retain their effects. `source` returns the last executed command's
status. `exit` in a script exits the current shell.

## Build and verify

Both increments build on `7200377`. The two-job check passed separately
before the scripting increment. The combined build passed both checks on
Cortex-A53 and Cortex-A76, including terminal handoff, timeouts, parent
cleanup, quoting, status propagation and malformed script refusal. The
process-control regression and reboot regression passed on both profiles. Build
a verified v4 scratch image and set `$image` to the path printed after
`IMAGE:` to rerun the checks.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -KeepBuildFiles -BuildOnly
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -Image $image -TwoJobs
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -Image $image -CommandLists
```

The Windows preview selects `OUROS.IMG`, `SHELL.ELF`, `PS.ELF` and
`SPAWNCHK.ELF` against the Phase 2 and Phase 3 boot files. It selects
`OUROS.IMG` and `SHELL.ELF` against the initial Phase 4 build. The updater
regression passed. The 9,774-byte shell runs from `/boot`. Installing a copy under
`/data` requires a v4 volume with a 16 KiB file limit. Earlier installed
shells remain usable. QEMU booted the current shell with v2 and v3 volumes,
refused an oversized install and ran a smaller app installed under `/data`.
[Windows boot update](boot-updates.md)

Windows applied the initial Phase 4 build to the SanDisk on 2026-11-22. The updater
verified the four new files and kept a hash-checked rollback copy under
`backups/pi5-boot-20261122-093502-47c7cde5`.
The follow-up was also applied and verified on the same drive. Its rollback
copy is under `backups/pi5-boot-20261122-095119-f27c9dce`.

The Pi passed independent background jobs, PID-specific terminal handoff,
timeout and cancellation, command lists, `source`, and cleanup of six
children with zero open files. Hardware testing also found that `help`
exceeded the console's per-write limit. The follow-up splits that output
into two writes. Both QEMU profiles and the corrected Pi build printed the
complete help text. The Pi passed both workflows again before the successful
watchdog reboot.
[First Pi capture](../proofs/pi5-shell-workflows-2026-11-22.txt) · [Passing Pi capture](../proofs/pi5-safe-reboot-2026-11-22.txt)

| File | SHA-256 |
| --- | --- |
| `OurOS-Pi5-header-boot-update.zip` | `8ea842f9e3172521e3cf4d42dfeae9a1ec6d787ac08fc1a8d3436270a3277512` |
| `OUROS.IMG` | `d82cbda7805189b036c5c71950080dfa7c4c333e75ecd82abf346879bfb0591b` |
| `SHELL.ELF` | `327d64c3de64230c9a54e43cb8e79f237417249f290e8a87cf2d271a53500cc1` |

## Terminal tools

`tty` reports the mirrored framebuffer's text area when available and
uses 80 columns by 24 rows for UART alone. `tty clear` clears the local
framebuffer and sends a clear-and-home sequence to the serial terminal.
`tty key 5000` reads one key without echo. A timeout of zero only checks
for queued input. Serial and USB arrows, Home, End, and Delete share key
codes. Enter returns code 10 and Left returns code 131. Ctrl+C cancels
the foreground program in both line and key input.

On direct PL011 interrupt routes, `uartirq on` enables the receive queue
after `irqinit` and `timerstart`. `uartirq cpu 0xAFFINITY` selects a routed
secondary CPU, and `uartirq status` reports the current target. UART errors
invalidate queued input and use the ordinary damaged-line recovery.
`uartirq off` restores polling. Pi header UART still uses polling.
[PL011 receive affinity](peripheral-irqs.md#pl011-receive-affinity)
[PL011 technical reference manual](https://documentation-service.arm.com/static/5e8e36c2fd977155116a90b5)

`more PATH` reads text a page at a time. Space advances a page, Enter
or Down advances one row, and `q` quits. `more -n 4 PATH` sets a
four-row page. The pager wraps long lines and displays unsupported
bytes as dots.

`edit PATH [PATH ...]` opens the full-screen editor. It accepts writable
ASCII text and starts an empty buffer for a new file. The editor highlights
C and AArch64 assembly tokens. Each tab keeps its own cursor, edits, undo
history, and last saved revision.

| Keys | Action |
| --- | --- |
| Ctrl+O, Ctrl+W | Open or close a tab. Closing requires the tab to be saved. |
| Ctrl+N, Ctrl+P | Move to the next or previous tab. |
| Ctrl+F, Ctrl+R | Find as you type or find and replace one match. Ctrl+F in the prompt advances to the next match. |
| Ctrl+Z, Ctrl+Y | Undo or redo. History grows with available memory. |
| Ctrl+S, Ctrl+Q, Ctrl+X | Save the active tab, quit when all tabs are saved, or discard and quit. |

The filesystem determines the maximum writable file size. Saves replace the
file in a single filesystem operation. Concurrent editor sessions use the
last successful save. `edit -l PATH` opens the original line editor for
an existing ASCII file up to 512 bytes.

## On-device SDK and version control

Pi disk images include `/boot/sdk/` with `user.h`, `libc.h`, `stdio.h`,
`string.h`, `libuos.a`, a startup file, and a two-source example.
The SDK supplies a small subset of stdio and string operations.
Copy the makefile to a writable
directory before building so `umake` can record its dependency state. The
archive exposes the small freestanding API declared by those headers.
`ucc` accepts tagged structs, nested brace initializers, enum constant
expressions, local fixed-size arrays, pointers, and switch blocks. It also
accepts fixed-signature function pointers with supported scalar argument
and return types, including function addresses resolved by `uld`. Its
preprocessor supports object and function-like macros, basic conditionals,
and includes from the source directory, the optional `-I` directory, and
`/boot/sdk`. Typed functions support local storage up to 32 KiB.
The SDK example uses an 8 KiB local array, a linked function pointer,
and the packaged stdio and string declarations.

`ugit` uses a repository in the current `/data` directory. Its commands
initialize the repository, stage files or deletions, commit the index,
show the commit log, compare changes, and restore paths from a revision.
`ugit gui-diff FILE` opens a scrollable, line-aligned view of the index and
working copy in OurGUI. Arrow keys scroll, Home resets the view, and Q closes
the window. The color marks show rows that differ at the same line number.
`diff` with no path compares the index to HEAD. `diff FILE` compares the
working file with the index. Revision names accept HEAD or an unambiguous
commit hash prefix of at least four characters.

The repository stores SHA-256 addressed blobs, applies LZ4 compression
when it saves space, and updates its pack via atomic file replacement.
A pack can use up to 32 KiB, subject to the mounted filesystem limit,
and tracks up to 24 files per revision. Checkout restores files in place.
It leaves HEAD, the index, and paths absent from the chosen revision alone.
Checkout refuses to overwrite local changes and untracked files. A whole-tree
checkout publishes each file separately.

At the shell prompt, Tab completes a command word or an unquoted path
argument. Relative names use the current directory. Completion also works
after command separators and redirection operators. Prefixes with more than
one match extend only to the shared part of those names.

The original editor used a ten-second wall-clock limit, so a slow session
could end with `child exit=124` at the `edit>` prompt. The boot-volume
editor and pager now pause that budget while they own the terminal and
are blocked on input. Use `run -i PROGRAM [args]` for the same behavior
with another foreground program. The budget resumes whenever the app
becomes runnable, changes wait reason, or loses terminal ownership.
`run -t SECONDS PROGRAM [args]` sets a fixed wall-clock deadline.
Ctrl+C still cancels a foreground program.

Syscall 108 (`uos_readkey`) accepts a timeout up to 30 seconds and
returns `UOS_EAGAIN` for an empty nonblocking read or `UOS_ETIMEDOUT`
when a timed read expires. Syscall 109 exposes terminal information and
foreground screen clearing. Terminal input follows the same foreground
ownership and redirection rules as line reads.

`UOS_SPAWN_TERMINAL_IDLE` on `UOS_SYS_SPAWN_EX` requests the paused
terminal budget without changing the syscall number or argument layout.
Only the current terminal owner can request it, and the launch takes
no redirection descriptor. A timed key read keeps its own timeout.

## Text web, JSON and chat

- ubrowse streams HTTP and authenticated HTTPS into the terminal. It renders
  headings, paragraphs and preformatted blocks, and assigns numbers to
  same-origin links. The prompt accepts a link number, back, reload or quit.
  HTTPS takes a DER root certificate and uses kernel UTC for validation.
  The viewer renders a limited ASCII HTML subset without script execution.
- ujq streams one JSON value from a file or stdin. Paths use .field and
  [index] selectors. Dot by itself emits the complete compact JSON value.
  The parser bounds nesting to 32 and individual tokens to 4 KiB. Results
  can begin streaming before a later syntax error is reported.
- uchat uses authenticated TLS and text WebSocket frames. The daemon writes
  room histories through the B+Tree storage used by ukv. Join shows the
  latest eight messages and can post, switch rooms or refresh. Each action
  opens a short request. Display names are labels supplied by clients.

## Mini-Script and the file manager

`run /boot/ULUA.ELF /data/example.ul` evaluates an OurOS Mini-Script file.
The language uses parenthesized expressions and semicolon line comments.
An example creates a closure and uses it to print `42`.

```text
(let make (fn (x) (fn (y) (add x y)))
  (let plus40 (make 40)
    (print (plus40 (get (list 2) 0)))))
```

`let` takes a name, initializer, and body. Functions take one parameter and
capture lexical bindings. `begin` evaluates expressions in sequence, and
`if` treats zero and `nil` as false. Lists use zero-based indexes. Dictionaries
take alternating string keys and values, such as `(dict "port" 7000)`.
`(read PATH)` and `(write PATH TEXT)` work with text files. `(tcp IP PORT TEXT)`
sends a text request to a numeric IPv4 peer, closes the send side, and reads
the reply to EOF. File reads and TCP replies are limited to 4 KiB each.

`run -i /boot/UFM.ELF /boot /data` opens two directory panes in an ANSI
terminal. Use Tab to switch panes, Up and Down to select an entry, and Left
to go to the parent. Enter or Right opens directories or launches an ELF.
`c`, `m`, and `r` copy, move, and clone into the other pane. Reflink requires
a writable v6 extent volume, and move requires a compatible source and
destination. `a` archives a directory as `.tar.gz`, `z` compresses
a file as `.gz`, `h` previews the first 256 bytes in hex, and `q` exits.
