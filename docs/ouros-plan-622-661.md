# OurOS plan · tasks 622–661

These 40 tasks fill out the user space. OurOS has a kernel, a desktop, a
network stack and developer tools, but it still lacks many everyday
command-line tools, data formats, archive formats, cryptographic utilities,
small network programs and system services. Every task here is user-space
work: libraries in `lib/` or `user/runtime/`, and programs in
`user/applications/`. They run alongside the kernel tasks of
[the 562–621 plan](ouros-plan-562-621.md) without touching the same code.
Tasks 599, 600, 603 and 604 of that plan are reserved for an outside
contributor and are not repeated here.

Each task is marked **New** (OurOS does not have it) or **Upgrade** (an
existing feature taken further).

## Rules for every task

1. **Verifiable now.** Each task adds a host test (`tests/*_host.c` with a
   `scripts/test-NAME.ps1` suite) or a QEMU test, or both. The test fails
   before the task and passes after it, and CI runs it. The QEMU checks for
   the new tools share one harness, `scripts/test-userland-tools-qemu.py`, in
   its own CI group.
2. **Library first.** The logic lives in a library that builds on the host, so
   host tests can drive it with many cases. The program is a thin front end.
3. **Portable.** Libraries build freestanding for AArch64, RV64 and x86-64
   user space. The RV64 freestanding `string.h` has only `memcpy`, `memmove`
   and `memset`. Use `strlcpy`, never `strcpy`.
4. **Parsers are fuzzed.** Every new parser or decoder gets a target appended
   to `TARGETS` in `tests/parser_fuzz.c` (append only).
5. **Reference data.** Test vectors come from the standard that defines the
   format or algorithm, or from an independent implementation on the host,
   such as Python's standard library. The source is named in the test.
6. **No ABI change.** These tasks use existing system calls. A task that needs
   a new call stops and records why.
7. **Counts.** New programs update the counts in README.md and os-status.md.
8. **Reviewable commits.** Each commit passes `scripts/check-commit-scope.py`.

## Batch 25 · Text processing tools

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 622 | New | `sed` | `s///` with `g`, `p`, a count and `&`/`\1`–`\9`; `d`, `p`, `n`, `q`, `a`, `i`, `c`, `y`, `=`; line, `$` and regex addresses, ranges and `!`; `-n`, `-e`, `-E` and `-i`. Forty host cases and a QEMU pipeline pass. |
| 623 | New | `awk` | Patterns, `BEGIN`/`END`, fields, `NF`, `NR`, `FS`, `OFS`, variables, associative arrays, arithmetic, comparisons, regex matches, `if`/`while`/`for`/`for-in`, `print`/`printf`, and `length`, `substr`, `index`, `split`, `sub`, `gsub`, `sprintf`, `tolower`, `toupper`. Forty host cases and a QEMU report pass. |
| 624 | New | `xargs`, `tee`, `seq`, `printf` and `yes` | `xargs` with `-n`, `-I` and `-0`; `tee -a`; `seq` with first, step and last and `-w`; `printf` with POSIX conversions and escapes. Host cases and QEMU pipelines pass. |
| 625 | New | Column and line tools | `paste` (`-d`, `-s`), `join` (`-1`, `-2`, `-t`), `comm` (`-123`), `fold` (`-w`, `-s`), `nl`, `expand`, `rev` and `tac`, each matching the POSIX examples. |
| 626 | New | Encodings and checksums | `base64` and `base32` (RFC 4648 vectors, `-d`, wrapping), `od` (`-A`, `-t x1`/`o2`/`c`), and `shasum -a 256\|512` (the sha256sum format; longer names do not fit an 8.3 boot file) with `-c` check files that detect a changed file. |

## Batch 26 · Calculators, scripting helpers and libc

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 627 | New | `expr` and `test` | `expr` arithmetic, comparison, `:` matching and `length`; `test`/`[` with file, string and integer operators and `!`, `-a`, `-o`. Exit statuses follow POSIX in 50 host cases. |
| 628 | New | `bc` | Arbitrary-precision decimal arithmetic with `scale`, `+ - * / % ^`, `sqrt`, variables, arrays, `if`/`while`/`for` and functions. A thousand random expressions match Python's `decimal` to the last digit. |
| 629 | New | `cal`, `basename`, `dirname`, `realpath` and `mktemp` | `cal` prints any month or year of the Gregorian calendar as `ncal`'s reference does. Path tools follow POSIX, including trailing slashes and `..`. `mktemp` creates unique files with mode 0600. |
| 630 | Upgrade | `getopt` and `getopt_long` in libc | POSIX `getopt` (clustering, `--`, optional arguments) and GNU-style `getopt_long`. Thirty host cases pass. Five tools move to it with unchanged tests. |
| 631 | Upgrade | POSIX regular expressions | `user/runtime/regex.c` gains bounded repetition, bracket classes (`[:alpha:]` etc.), BRE back-references, anchors in alternation and leftmost-longest matches with submatch offsets. A 200-case conformance table passes, and `grep`, `sed` and `awk` use it. |

## Batch 27 · Data formats

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 632 | New | TOML configuration | A TOML 1.0 parser (tables, arrays of tables, inline tables, strings, integers, floats, booleans, dates) with a lookup API and `utoml get FILE KEY`. A subset of the official toml-test cases passes, and a fuzz target runs. |
| 633 | New | CSV | An RFC 4180 reader and writer (quotes, embedded newlines, CRLF) and `ucsv` to select columns, filter rows and convert to JSON. Python's `csv` module reads every file it writes. |
| 634 | New | CBOR | RFC 8949 encoding and decoding with diagnostic notation and `ucbor`. Every Appendix A example round-trips. |
| 635 | New | URLs | RFC 3986 parsing, normalisation, percent-encoding and reference resolution. All of RFC 3986 section 5.4's examples resolve correctly, and a fuzz target runs. |
| 636 | New | UUIDs | RFC 9562 version 4 and version 7 UUIDs, with parsing, formatting, ordering and `uuidgen`. Version 7 UUIDs from one process sort by creation time. |

## Batch 28 · Archives and compression

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 637 | New | bzip2 decompression | A `bunzip2` that decodes multi-stream files, and their CRCs, made by Python's `bz2`, and rejects corrupt ones. |
| 638 | New | xz decompression | An LZMA2 decoder in the xz container with CRC32/CRC64 checks and `unxz`, tested against files made by Python's `lzma`. |
| 639 | New | ZIP archives | `uzip` creates and extracts ZIP files (stored and deflate, CRC-32, directories, UTF-8 names, ZIP64 sizes). Python's `zipfile` reads what it writes, and it extracts what `zipfile` writes. Path traversal is refused. |
| 640 | Upgrade | pax tar headers | `tar` and `user/runtime/ustar.c` read and write pax extended headers: names over 100 bytes, sizes over 8 GiB in headers, and mtimes. Python's `tarfile` agrees in both directions. |
| 641 | New | cpio archives | The `newc` format with `ucpio -o` and `-i`, checked against Python-built archives, which is the format of Linux initramfs images. |

## Batch 29 · Cryptographic tools

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 642 | New | SHA-3 and SHAKE | FIPS 202 SHA3-224/256/384/512 and SHAKE128/256 with `sha3sum`. NIST vectors and Python's `hashlib` agree. |
| 643 | New | Argon2id | RFC 9106 Argon2id, whose reference vector passes, and an `argon2` tool. Memory and passes are configurable, and wrong inputs are refused. |
| 644 | New | One-time passwords | RFC 4226 HOTP and RFC 6238 TOTP (SHA-1/256/512) with `uotp`. The RFC appendix vectors pass. |
| 645 | New | Ed25519 signatures | Ed25519 signing (verification exists) and `usign` for files, with keys and signatures in signify's format. RFC 8032 vectors pass, and a changed byte fails verification. |
| 646 | New | File encryption | `ucrypt` encrypts to an X25519 recipient or a passphrase (Argon2id) in ChaCha20-Poly1305 chunks. Truncation, reordering and any changed byte are detected. |

## Batch 30 · Network programs

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 647 | New | `unc` | A netcat-style tool: TCP and UDP, connect and listen, IPv4 and IPv6. QEMU exchanges data with a host peer in each mode. |
| 648 | New | TFTP | An RFC 1350 client and server with the RFC 2347–2349 options (block size, timeout, transfer size), tested both ways against a Python peer, including loss and retransmission. |
| 649 | New | syslog | RFC 5424 messages with `logger`, and `usyslogd`, which receives over UDP and local sockets, writes to files and forwards to a remote host. A host receiver parses what it forwards. |
| 650 | New | MQTT | An MQTT 3.1.1 client (`umqtt pub`/`sub`, QoS 0 and 1, retained messages, keep-alive) and a small broker. QEMU and a host peer exchange messages both ways. |
| 651 | New | Metrics endpoint | `umetrics` serves CPU, memory, process, network and filesystem counters in the Prometheus text format over HTTP. A host scraper parses it and sees counters grow. |

## Batch 31 · Services and developer tools

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 652 | New | `ucron` | Five-field crontab schedules with ranges, steps, lists, names and `@hourly`-style macros, evaluated in the configured time zone. Host tests compute the next run across month ends and DST changes, and QEMU runs a job at a set minute. |
| 653 | New | Log rotation | `ulogrotate` rotates by size or age, keeps N files and compresses old ones with gzip. The files it leaves are checked in QEMU. |
| 654 | New | Manual pages | A `man` command that renders a small man-page markup, with pages for every program in this plan. A check fails when a program has no page. |
| 655 | Upgrade | Three-way merge in `ugit` | `ugit merge` finds the merge base and merges text with diff3, writing conflict markers. Twenty merge cases match `git merge-file` on the host. |
| 656 | New | `ubench` | A microbenchmark harness with ten benchmarks (memcpy, SHA-256, AES-GCM, ChaCha20-Poly1305, deflate, JSON, regex, sort, P-256, X25519) reporting ns per operation, with results recorded in the Progress entry. |

## Batch 32 · Quality

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 657 | New | Property-based host tests | A small generator and shrinking helper for host tests, applied to five libraries from this plan (round trips and invariants). A seeded mutation in each is found and shrunk. |
| 658 | Upgrade | Raise the host coverage floor | Tests for the least-covered user-space libraries raise the host coverage floor in `docs/coverage-floor.json` by at least two points. |
| 659 | Upgrade | Fuzz the new parsers in CI | Every parser added by this plan runs in the CI fuzz job, and a longer scheduled run reaches one million inputs per target without a finding. |
| 660 | New | A conformance table for the new tools | One table of at least 100 command lines with expected output and exit status runs on QEMU in CI and covers every program in this plan. |
| 661 | Upgrade | The new tools on RV64 and x86-64 | Every program in this plan builds for RV64 and x86-64, and the conformance table passes on both in QEMU. |

## Suggested order

Batches 25 and 26 first: they set up the shared QEMU harness and the regular
expression engine that later tools use. 646 needs 643 and 645, 655 needs 631,
and 657–661 come after the tools they cover.

## Progress

Tasks done: 5 of 40. Each entry says what changed, how it was tested, and
what is still open.

- **626 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/encode.c` streams RFC 4648 base64 and base32 both ways,
  with wrapping. Decoding skips newlines and refuses bad characters,
  short groups, wrong padding and data after padding. It also formats
  `od` lines (`-t x1 x2 x4 o1 o2 o4 d1 d2 d4 u1 u2 u4 c`, `-A o|d|x|n`,
  little-endian, `*` for repeated lines unless `-v`) and parses checksum
  lines. `sha256sum` does not fit an 8.3 boot file name, so the program
  is `shasum -a 256|512` with `-c`, in the sha256sum format. It reports
  each file as OK or FAILED, warns with a count and exits 1. 49 host
  cases pass (the RFC 4648 section 10 vectors for both codecs, and GNU
  od output), also under ASan and UBSan. Fuzz target `encode` ran 20,000
  sanitized inputs. The QEMU section checks base64 and base32 against
  known text and hashes against Python's `hashlib`. It also showed that
  the shell will not redirect onto an existing file. Open: `base64 -i`
  (ignore garbage), and `od -j`, `-N` and `-w`.

- **625 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/textcols.c` has the engines. `paste` takes `-s` and
  `-d` lists with `\n \t \\ \0`. `join` takes `-1 -2 -t -a`, pairs
  equal keys many to many (up to 32 lines of the second file per key)
  and splits fields on blanks or a character. `comm` takes `-123`.
  `fold` takes `-w -s`, with tab columns. `nl` takes `-b a|t|n`,
  `-n ln|rn|rz`, `-w -s -v -i`, and indents unnumbered lines. `expand`
  takes `-t N` or a list, and a tab past the list is a space. `rev`
  keeps UTF-8 characters whole. `tac` holds up to 4 MiB in an anonymous
  mapping. 34 host cases pass against GNU coreutils output, also under
  ASan and UBSan, and the QEMU section checks 14 command lines. `tac`
  found two kernel rules a program must follow: one read call moves at
  most 512 bytes, and the kernel copies only into pages already mapped
  writable, so `tac` touches each page before reading into it. Open:
  `join -o` and `-e`, `nl -p` and regex styles, and `unexpand`.

- **624 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/shutil.c` holds the engines. `printf` reuses its format
  while arguments remain. It has `d i u o x X c s b e E f F g G %%`, the
  flags `-+ #0`, `*` widths and precisions, character constants (`'A`)
  and 0x or octal numbers, escapes including `\NNN` and `\c`, and
  `%b`. A bad number warns and exits 1, and a bad conversion exits 2.
  `seq` is exact in decimal fixed point (`0.5 0.25 1` gives `0.50 0.75
  1.00`) and has `-w` and `-s`. `yes`, and `tee` with `-a`. `xargs`
  reads POSIX words, `-0` items or `-I` lines, with `-n`, and fits runs
  into the 8-argument, 512-byte block. 54 host cases (GNU coreutils and
  findutils output) pass, also under ASan and UBSan. Fuzz target
  `printf` ran 20,000 sanitized inputs. The QEMU section checks 21
  command lines. Two OurOS behaviours shape the tools. `head` drains a
  pipe on purpose, so `yes` ends when a reader such as `sed 2q` exits,
  and the kernel reports the producer's failed write as status 74. The
  kernel does not let a pipeline stage start programs, so `xargs` reads
  a redirected file (`xargs CMD < FILE`); as a pipeline stage it says so
  and exits 126. Open: `xargs -P` and `-t`, and `printf %a`.

- **622 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sed_engine.c` is a stream editor on the task-631 regex
  engine. It has `s` with `g`, `p`, a count, `I`, `&` and `\1`–`\9`; an
  empty match right after a match is skipped, as GNU sed does, so
  `s/a*/x/g` on `baaac` gives `xbxcx`. It also has `y`, `d D p P n N q =`,
  `a i c` (one-line and POSIX forms), the hold space (`h H g G x`),
  labels with `b` and `t`, and blocks, addresses (line, `$`, `/RE/`,
  `\cREc`), ranges, `!` and comments; an empty RE reuses the last one.
  `sed` reads files as one stream and takes `-n -E -r -i -e`. `-i` writes
  `FILE.sed` and replaces the file atomically with `uos_publish`.
  `tests/sed_host.c` runs 71 cases against GNU sed's output, also under
  ASan and UBSan. Fuzz target `sed` ran 20,000 sanitized scripts. Fuzzing
  needed a step limit, because a script can loop forever, as in any sed;
  the program runs without one. The QEMU section checks 15 command lines.
  Open: `r`, `w` and `l`, and GNU address forms such as `0,/RE/` and
  `addr,+N`. Output lines always end with a newline, and scripts are at
  most about 500 bytes, because all of a program's arguments share 512
  bytes.

- **631 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/regex.c` is a new engine for POSIX BRE and ERE. It adds
  bracket classes, equivalence classes and collating symbols; bounded
  repetition up to `RE_DUP_MAX` (255); groups with submatch offsets; and
  back-references (also `\1`–`\9` in ERE, and `\|`, `\+`, `\?` in BRE).
  `REG_ICASE`, `REG_NEWLINE`, `REG_NOSUB`, `REG_NOTBOL`, `REG_NOTEOL` and
  the POSIX error codes work. It compiles a parse tree into a backtracking
  program and returns the leftmost-longest match. Among equally long
  matches, submatches come from the first in pattern order, and a repeated
  group reports its last iteration. Without back-references, a
  visited-state bitmap bounds the work to program size times text length:
  `(a+)+b` on 40 `a`s fails at once. With back-references, a step budget
  applies, and exceeding it returns `REG_ESPACE` instead of a wrong result.
  Buffers over 32 KiB are anonymous mappings, because the user allocator
  serves at most 64 KiB per object. `tests/regex_host.c` has 205 cases in
  the AT&T test notation. The old engine failed 111 of them, and the new
  one passes all of them, also under ASan and UBSan. Fuzz target `regex`
  ran 20,000 sanitized inputs. `grep` moved from literal matching to the
  engine, with `-E -F -i -v -c -n -l -q -x -s -e` and several files, and
  it builds for RV64 and x86-64. `test-userland-tools-qemu.py` (new CI
  group `userland-tools`) checks 17 `grep` command lines on QEMU, and the
  `libcchk` regex check. A manual pipeline check passed on the RV64 and
  x86-64 guests. The OurOS shell treats `\` as an escape inside single
  quotes, so a regular expression backslash is typed as `\\` there.
  Open: collating order is byte order, with no locales.
