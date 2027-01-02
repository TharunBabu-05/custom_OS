# OurOS plan · tasks 662–691

Thirty more user-space tasks, separate from [plan 622–661](ouros-plan-622-661.md)
(whose unfinished tasks stay open there), from the kernel work of
[plan 562–621](ouros-plan-562-621.md) and from the tasks reserved for an
outside contributor (599, 600, 603, 604). Each task is a library in `lib/` or
`user/runtime/` with a program in `user/applications/`, marked **New** or
**Upgrade**.

## Rules for every task

The rules of plan 622–661 apply:

- a host test that fails before the task and passes after it, and a section
  in `scripts/test-userland-tools-qemu.py` (CI group `userland-tools`);
- the library first, so host tests can drive it;
- portable code (no `strlen` and friends in RV64 freestanding code);
- a fuzz target for every parser;
- reference data from a standard or from an independent host
  implementation;
- no ABI change;
- updated program counts;
- commits that pass `check-commit-scope.py`.

OurOS constraints found in that plan also apply:

- Program names are at most 8 characters (FAT 8.3).
- Arguments share 512 bytes, with at most 8 of them.
- One read call moves at most 512 bytes.
- A pipeline stage cannot start programs.
- The shell treats `\` as an escape inside single quotes.

## Batch 33 · File utilities

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 662 | New | `split` and `csplit` | `split` by lines (`-l`) or bytes (`-b`) with `-a` suffix length and a prefix. `csplit` at line numbers and `/RE/` with `{N}` repeats and `-f`/`-n`. The pieces concatenate back to the input. |
| 663 | New | `cksum` and `sum` | POSIX `cksum` CRC and length, and `sum` in the BSD (`-r`) and System V (`-s`) algorithms, matching GNU coreutils on test files. |
| 664 | New | `strings` and `file` | `strings` with `-n` and `-t d|o|x`. `file` identifies at least 20 formats by their magic bytes (ELF with class and machine, PNG, JPEG, GIF, gzip, zip, tar, PDF, WAV, OurOS packages, UTF-8, ASCII and more). |
| 665 | New | `iconv` | Converts between UTF-8, UTF-16LE/BE, UTF-32LE/BE, ISO-8859-1 and ASCII. Invalid input reports its byte offset, or is skipped with `-c`. It round-trips against Python's codecs. |
| 666 | New | `column` and `tsort` | `column -t` aligns tables (`-s` input separators, `-o` output separator), and fill mode packs a list into columns. `tsort` orders a graph topologically and reports a cycle. |

## Batch 34 · Numbers and algorithms

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 667 | New | `factor` | Factors any 64-bit number with deterministic Miller–Rabin and Pollard's rho. A thousand random numbers match Python's factorisation. |
| 668 | New | `shuf` | A Fisher–Yates permutation of lines, `-e` arguments or an `-i LO-HI` range, with `-n`. `-s SEED` makes the order reproducible, and the output is a permutation of the input. |
| 669 | New | `look` | Binary search of a sorted file for lines with a prefix, with `-f` (fold case) and `-d` (dictionary order), matching a linear scan. |
| 670 | New | Big integers and `dc` | `lib/bigint.c` with add, subtract, multiply, divide, modular power, gcd and base conversion. `dc` is an RPN calculator with registers and `i`/`o` radix. A thousand random operations match Python. |
| 671 | New | `ulife` | A Life-like cellular automaton with any B/S rule, RLE pattern files, and wrapping or bounded boards. A glider returns shifted after 4 generations, and known oscillators keep their periods. |

## Batch 35 · Documents and images

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 672 | New | Markdown `umd` | A CommonMark subset (ATX and setext headings, paragraphs, emphasis, code spans and blocks, lists, block quotes, links, thematic breaks) rendered to HTML or terminal text. Forty spec examples match. |
| 673 | New | PNG writing and `uimg` | A PNG encoder (`lib/png_write.c`, zlib stored or deflate blocks, CRCs) and `uimg` to convert between PNG and Netpbm, scale (nearest and bilinear) and crop. Python checks the PNG chunks and pixels with `zlib`. |
| 674 | New | Netpbm and BMP | Readers and writers for PBM, PGM and PPM (plain and raw) and uncompressed BMP (24 and 32 bit), in `lib/image_pnm.c`. Round trips are exact. |
| 675 | Upgrade | JSON Pointer and Patch | RFC 6901 pointers, RFC 6902 patches and RFC 7386 merge patches in `lib/json_patch.c`, with `ujq` gaining `patch` and `merge`. The RFC examples pass. |
| 676 | New | `xxd` | Hex dumps with `-c`, `-g`, `-s` and `-l`, plain `-p` and C include `-i` output, and `-r` to reverse a dump. Dump and reverse round-trip. |

## Batch 36 · Cryptographic tools

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 677 | New | BLAKE2b and `b2sum` | RFC 7693 BLAKE2b with keys and output lengths, and `b2sum` with `-l` and `-c`. The RFC test vector and Python's `hashlib.blake2b` agree. |
| 678 | New | PBKDF2 and scrypt | PBKDF2-HMAC-SHA-256 and RFC 7914 scrypt, with the RFC 7914 test vectors, and `ukdf` to derive keys. |
| 679 | New | `uhmac` | HMAC-SHA-256 and HMAC-SHA-512 and RFC 5869 HKDF as a program. The RFC 4231 and RFC 5869 vectors pass. |
| 680 | New | `ushamir` | Shamir secret sharing over GF(2^8): `split` into N shares with threshold K, and `combine`. Any K shares recover the secret, and K−1 give a different one. |
| 681 | New | `ucert` | Prints an X.509 certificate's subject, issuer, validity, serial, SANs, key type, basic constraints and SHA-256 fingerprint, matching OpenSSL's output for the same certificates. |

## Batch 37 · Network programs

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 682 | New | `udig` | DNS queries (A, AAAA, MX, TXT, CNAME, NS, SOA and PTR) over UDP, retried over TCP when truncated. The answers match a host DNS peer's records. |
| 683 | New | `rfcsvc` | The small RFC services echo (862), discard (863), daytime (867) and quote of the day (865) over TCP and UDP, and a whois client (3912). Host peers check each one. |
| 684 | New | `ukvd` | A Redis-protocol (RESP2) server on the `ukv` database with PING, GET, SET, DEL, EXISTS, KEYS and INCR. A host client's commands persist across a restart. |
| 685 | New | `uws` | A WebSocket client (RFC 6455): handshake, masked text and binary frames, ping and pong, fragmentation and close. It exchanges messages with a host server. |
| 686 | New | `untpd` | An SNTP server (RFC 4330) that answers from OurOS's clock with stratum, reference and the four timestamps. A host client gets a consistent offset. |

## Batch 38 · Developer tools and quality

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 687 | New | `utags` | A ctags-format index of C functions, structures, unions, enumerations, typedefs and macros. Its tags for chosen OurOS sources match an expected list. |
| 688 | New | `uloc` | Counts code, comment and blank lines per language (C, assembly, Python, PowerShell, shell, Markdown) across a directory tree. |
| 689 | New | `utest` | A unit test library for user programs (checks, fixtures, TAP output) and a runner. Tests of three libraries from this plan run on OurOS under it. |
| 690 | New | `umaze` | Seeded maze generation (recursive backtracker and Prim's) with a BFS shortest-path solver. Every maze is perfect, with one path between any two cells. |
| 691 | Upgrade | Fuzz and check the new parsers | Every parser of this plan runs in the CI fuzz job, and a longer scheduled run reaches one million inputs per target without a finding. |

## Progress

Tasks done: 24 of 30. Each entry says what changed, how it was tested, and
what is still open.

- **690 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/maze.c` makes seeded perfect mazes of up to 128 x 128
  cells with the recursive backtracker or Prim's algorithm (on
  `shuffle`'s generator), solves any maze by breadth-first search, and
  writes and reads a `#` text form. `umaze [-a dfs|prim] [-s SEED] [-p]
  WxH` draws one, with the path when `-p` is given, and `umaze -r FILE`
  solves a drawn maze. Host cases (12): 286 mazes by both algorithms are
  spanning trees by the test's own union-find, every path is a shortest
  one, and dead ends are 10.1% and 35.2%, close to the published rates.
  Fuzz target `umaze` reads arbitrary text. QEMU checks mazes and paths
  in Python, seeds and `-r`. Open: other algorithms.

- **689 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/utest.c` is a small unit-test library: check macros,
  `UT_REQUIRE`, skips, a fresh fixture per test with setup and teardown,
  name filters, TAP 13 output and a TAP reader. `user/runtime/utest_suites.c`
  holds 11 tests of the checksums, shuffle and look engines. `utest [-l]
  [FILTER]` runs them on OurOS, and `utest -s [FILE]` summarizes a TAP
  stream. Host cases (9): the exact TAP stream of a demo suite with every
  check kind, fixtures, filters, and the reader on 10 streams including
  the TAP 13 specification's example, in 4 piece sizes. Fuzz target
  `utest` reads arbitrary TAP. QEMU runs the 11 tests and reads TAP from
  a file and a pipe. Open: subtests and timing.

- **688 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sloc.c` counts blank, comment and code lines for C,
  assembly, Python (docstrings count as comments), PowerShell, shell
  (with here-documents) and Markdown, following cloc's rules, from
  pieces of any size. `uloc [-f] [PATH...]` walks trees with `dir_walk`
  and prints totals per language, or per file with `-f`. Host cases
  (11): hand-labelled fixtures for six languages fed in pieces of 1 to
  8,192 bytes, and every OurOS script checked against an independent
  tokenizer (Python's `tokenize` for `.py`, PowerShell's `PSParser` for
  `.ps1`; 435 files, none differ). Fuzz target `uloc`: counts do not
  depend on piece size. QEMU counts a tree written on OurOS. Open: more
  languages.

- **687 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/ctags.c` tags functions, structs, unions, enums,
  enumerators, typedefs and macros in C sources. It handles declarators
  such as `bool (*f)(void)`, `#if 0` and `extern "C"`, and skips an
  `#else` after an unbalanced first branch. `utags [-n] [-L LIST]` writes
  an extended-format tags file, sorted in byte order, with line numbers
  or search patterns. Host cases (20): the expected tags come from
  Clang's AST and `-E -dD` for three OurOS files and a sample of hard
  cases; across 532 OurOS sources, 501 match Clang exactly, and the rest
  differ only in non-host `#if` branches and macro-made functions. Fuzz
  target `utags`. QEMU tags a file written on OurOS. Open: C++ and
  struct members.

- **681 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/x509_info.c` is a new DER reader (the one in `pinned_cert.c` is
  private) that prints an X.509 certificate's version, serial,
  signature algorithm, issuer and subject, validity, key type and the
  basic-constraints, key-usage and subject-alternative-name extensions
  in the layout of `openssl x509 -text -noout`, plus the SHA-256
  fingerprint. `ucert` reads PEM or DER from a file or standard input.
  Host cases (44): six certificates (RSA, P-256, Ed25519 and Python-built
  ones) byte-identical to OpenSSL 3.5.9, truncations and bit flips.
  Control characters in names print as `\HH`. Fuzz target `x509_info`:
  a refused certificate writes nothing. QEMU matches OpenSSL as PEM, DER
  and standard input. Open: the other extensions.

- **680 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/shamir.c` splits and combines secrets over GF(2^8) with a
  constant-time multiply and inverse. `ushamir split K N` prints `X-HEX`
  shares with coefficients from `uos_random`, and `combine` interpolates
  any number of shares. Host cases (78): FIPS-197 field examples, the
  whole multiplication table and shares against a Python log-table
  field, all 16 subsets of 3 or more of 5 shares, all 10 pairs differing,
  and the text form. Fuzz target `shamir`: parsed lines format back the
  same, and distinct shares combine. QEMU: Python combines the guest's
  shares, the guest combines three, and two give another value. Open: K
  in the share text.

- **679 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/hmac.c` is streaming HMAC over SHA-256, SHA-384 and SHA-512, with
  HKDF extract and expand on each. `uhmac` prints `HEX  NAME` MACs with a
  text (`-k`) or hex (`-x`) key, and `uhmac hkdf` prints HKDF output.
  Host cases (96): all seven RFC 4231 cases for all three hashes, RFC 5869
  cases 1-3, HKDF-SHA-512 values from Python's `hmac`, keys at and past
  the block size, uneven pieces and the 255-block limit. QEMU checks RFC
  vectors from files and standard input, and the errors. RFC 5869 case 2
  has 80-byte hex inputs, past the 512 argument bytes, so only the host
  test covers it. Open: `-c` verification.

- **678 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/kdf.c` is PBKDF2-HMAC-SHA-256, which keeps HMAC's keyed states and
  hashes the salt once, and RFC 7914 scrypt over a work area the caller
  supplies and the library wipes. `ukdf pbkdf2|scrypt` prints the key in
  hex and maps at most 32 MiB. Host cases (47): RFC 7914 sections 11 and
  12 (three scrypt vectors), Python hashlib values (a 100-byte password,
  33- and 40-byte keys, r=2 p=3) and parameter checks. QEMU checks the RFC
  and hashlib vectors and the errors. Open: N=2^20 (1 GiB) and hex input.

- **691 (2027-01-01): in progress; the fuzz job covers this plan, the
  first long run is pending.** New fuzz targets `tabulate` (column and
  tsort: every node is written once, and without a loop every edge points
  forward) and `look` (a match is reported exactly when lines are
  written) join `split`, `filetype`, `iconv`, `dc`, `life`, `markdown`,
  `netpbm`, `json_patch` and `xxd` in the CI fuzz job. The tsort check
  exposed a bug: a loop was broken by following successors, so a node
  that only follows a loop could be printed before it. tsort now follows
  predecessors, found in one pass over the edges per loop, and reports
  the loop in edge order. Two host cases cover it (11 of 11 pass). The
  weekly workflow `fuzz-long.yml` runs one million libFuzzer inputs per
  target, one job per target, with the run number as seed.
  `fuzz-parsers.py` gained `--only`, `--list`, `--seed` and `--budget`,
  and now fails a libFuzzer sweep whose log does not show the requested
  run count. Open: the first long run, and the targets of tasks 678–690
  when they land.

- **677 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/blake2b.c` is RFC 7693 BLAKE2b, with keys of up to 64 bytes and
  digests of 1 to 64 bytes. It holds the last block back for the
  finalization flag. `b2sum` prints sums in the `HEX  NAME` format, with
  `-l BITS` (multiples of 8 up to 512) and `-c`, which takes each
  digest's length from its hex. Host cases: the RFC's `abc` vector;
  Python `hashlib.blake2b` values for empty input, 256 bits, a key, a
  64-byte key with 160 bits fed in uneven pieces across blocks, and
  exactly one block. QEMU checks 512, 256 and 160 bits against hashlib,
  and `-c` before and after a change. Open: BLAKE2bp and salt or
  personalization parameters.

- **676 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/xxd_engine.c` writes xxd's layout: an 8-digit offset,
  grouped hex padded to its full width, and the text column. It also
  writes plain hex (`-p`, 30 bytes a line) and C include output (`-i`,
  with the file name made an identifier and a `_len` line). It reverses
  a dump or plain hex. Output is a stream, so a dump whose offsets go
  backwards or jump more than 16 MiB ahead has those lines skipped and
  reported: the fuzzer found that `ffffffff:` would otherwise pad 4 GiB.
  `xxd` takes `-p -i -r -u -c -g -s -l`. 9 host cases pass, including a
  700-byte round trip in both styles with input split mid-line, and fuzz
  target `xxd` dumps, reverses and compares each input (20,000
  sanitized runs). QEMU checks the layouts, and a dump of `TSORT.ELF`
  reversed back byte for byte. That round trip found that a shell
  redirect holds far less than SED.ELF's 115 KiB dump. Open: `-b` (bits)
  and `-e` (little-endian groups).

- **675 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/json_patch.c` builds JSON trees from `lib/json.c`'s events,
  decoding string escapes including `\u` surrogate pairs. It has RFC
  6901 pointers (`~0` and `~1`, array indices without leading zeros),
  RFC 6902 patches (add, remove, replace, move, copy and test, with `-`
  for the end of an array and a move into its own child refused), and
  RFC 7386 merge patches. A patch is applied to a copy, so a failing
  operation leaves the document unchanged, as the RFC requires.
  Equality treats objects as unordered. `ujq` gains `patch` and `merge`.
  47 host cases pass: RFC 6901 section 5, RFC 6902 appendix A (A.1–A.12
  and A.14–A.16), RFC 7386 appendix A, copy, atomicity and output, also
  under ASan and UBSan. Fuzz target `json_patch` ran 20,000 sanitized
  inputs, and QEMU runs a patch, a merge and a failing test. Open:
  numbers compare as text (`1` differs from `1.0`).

- **673 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/png_write.c` writes 8-bit RGBA PNGs: filter None, one IDAT chunk,
  and a CRC-32 per chunk. `gzip_pack`'s DEFLATE is rewrapped as zlib
  with an Adler-32 checksum. `uimg` reads PNG, Netpbm and BMP by magic
  bytes, writes by extension, and does `info`, `convert`, `scale W H
  [-b]` (nearest, or bilinear in 16.16 fixed point) and `crop`, on
  images of up to 512 x 512 held in touched anonymous mappings. The
  host test decodes a 37 x 23 PNG back to the same pixels with the
  in-tree decoder, and `scripts/png-check.py` checks every CRC, the
  IHDR, the zlib stream and all 851 pixels with Python's zlib. QEMU
  converts a PPM to PNG, prints it with `base64` and checks its pixels
  and CRCs with Python, then scales to BMP, scales to PGM with `-b`,
  and crops. Open: palette and grey PNG output, filters, interlacing
  and images over 512 x 512.

- **674 (2027-01-01): done; host verified locally, CI pending.**
  `lib/image_pnm.c` reads and writes PBM, PGM and PPM (plain P1–P3 and
  raw P4–P6, with comments, any maxval up to 65,535 scaled to 8 bits,
  and 16-bit raw samples), and reads 24- and 32-bit BMPs (bottom-up or
  top-down, `BI_RGB` or `BI_BITFIELDS`) and writes 24-bit ones. The 15
  host cases round-trip all seven formats exactly on an odd width (BMP
  row padding and PBM bit packing), decode hand-made files and refuse
  malformed ones, also under ASan and UBSan. Fuzz target `netpbm` ran
  20,000 sanitized inputs. The formats reach QEMU through `uimg`
  (task 673). Open: palette and RLE BMPs, and PAM (P7).

- **672 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/markdown.c` renders a CommonMark subset to HTML or
  terminal text. Blocks: ATX and setext headings, paragraphs, thematic
  breaks, fenced code with an info string, indented code, block quotes
  with lazy continuation, and bullet and ordered lists (start numbers,
  tight or loose, nested by indentation). Inlines: code spans, `*`/`_`
  emphasis with CommonMark's flanking rules (nested openers skipped to
  at most 32 levels), links with titles, autolinks, backslash escapes,
  hard breaks and HTML escaping. `umd` prints text, or HTML with `-H`.
  45 examples from the CommonMark 0.30 specification pass, also under
  ASan and UBSan. Fuzz target `markdown` ran 20,000 sanitized documents,
  and QEMU renders a document both ways. Open: raw HTML, reference
  links, entities, tables and URL percent-encoding.

- **671 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/life.c` runs Life-like automata with any `B/S` rule on
  boards of up to 256 x 256, wrapping or bounded, and loads RLE patterns
  (comments, a header with a rule, runs of `b o $`, ending in `!`).
  `ulife` takes `-r -g -s WxH -b` and prints the board and population.
  Host cases: on a torus a glider moves one cell diagonally in 4
  generations and returns after 64. The blinker, toad, beacon, pulsar,
  block and pentadecathlon keep their periods of 2, 2, 2, 3, 1 and 15,
  and on a bounded board a glider ends as a block. Malformed rules and
  RLE are refused. Fuzz target `life` ran 20,000 sanitized patterns.
  QEMU checks the glider's position after four generations. Open:
  larger boards, HashLife, and other neighbourhoods.

- **670 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `lib/bigint.c` has signed integers of up to 5,120 bits in 32-bit limbs
  with no allocation. It adds, subtracts and multiplies (schoolbook),
  divides with truncation (Knuth's algorithm D from Hacker's Delight),
  and computes powers, modular powers, gcds, integer square roots, and
  parsing and formatting in radix 2 to 16. `user/runtime/dc_engine.c` is
  `dc` for integers: `+ - * / % ~ ^ | v p n f c d r z`, registers `s`
  and `l` for `a`–`z`, `i o I O k K q #`, and GNU's 69-digit wrapping.
  `scripts/bigint-vectors.py` writes 1000 random operations on numbers
  of up to 600 bits with Python's results, and all 1000 match, also
  under ASan and UBSan. 24 dc scripts match GNU dc, and fuzz target `dc`
  ran 20,000 sanitized programs. QEMU checks powers and wrapped output
  against Python. Open: fractions (`k` above 0), strings and macros.

- **669 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/look.c` binary-searches a sorted file through positioned
  reads. It keeps two bounds: lines starting before the low one sort
  before the key, and lines starting at or after the high one do not.
  Once the bounds are within 512 bytes, it scans forward through the
  matching lines. `-f` folds case and `-d` compares only letters, digits
  and blanks. For every prefix of every word of a sorted 500-word list
  (2,753 keys), it matches a linear scan; fold, dictionary order and an
  absent key are checked too. `look` uses `uos_pread` and `uos_fstat`,
  and QEMU finds ten numbers by prefix in a sorted 400-line file. Open:
  a default dictionary (OurOS ships none).

- **668 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/shuffle.c` has xoshiro256** seeded through splitmix64,
  an unbiased bounded draw by rejection, and Fisher–Yates. `shuf`
  permutes lines, `-e` arguments or an `-i LO-HI` range of up to 65,536
  numbers, prints `-n` of them, and seeds from `uos_random` unless `-s`
  is given. The host test checks xoshiro256**'s first outputs from
  state {1, 2, 3, 4} against an independent Python version,
  reproducible permutations, and positions uniform within 5% over
  40,000 shuffles. QEMU checks that two `-s 5` runs are identical and
  that the output is a permutation of the input. Open: `-r`
  (repetition) and ranges over 65,536 numbers.

- **667 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/numtheory.c` factors 64-bit numbers. It trial-divides by
  primes below 1000, then runs deterministic Miller–Rabin (the first 12
  prime bases) and Brent's variant of Pollard's rho. The 128-bit
  remainder uses Hacker's Delight `divlu`, because OurOS programs do not
  link libgcc, whose 128-bit division `%` on `__int128` would need.
  `scripts/numtheory-vectors.py` builds 1000 numbers from primes it
  chooses: smooth numbers, semiprimes of 31- and 32-bit primes, 64-bit
  primes, and prime squares with a cofactor. All 1000 factorisations
  match, with and without ASan and UBSan, in about 1 s. `factor` takes
  arguments or standard input. QEMU factors 2^64−1, a 64-bit semiprime
  and the largest 64-bit prime. Open: numbers past 64 bits (GNU uses
  GMP for those).

- **666 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/tabulate.c`: `column -t` aligns fields split on blanks
  or `-s` characters and joins them with two spaces or `-o`, leaving the
  last column unpadded. Fill mode pads entries with tabs to the widest
  entry rounded up to a tab stop, down the columns, or across them with
  `-x`, within `-c` columns. `tsort` emits ready nodes in the order they
  first appeared. On a loop it names the members, breaks the loop at its
  first node, finishes the order and exits 1. 9 host cases (util-linux
  column and GNU tsort output, and edge order on a larger graph) and the
  QEMU section pass. Limits: 64 KiB and 4096 lines of input, and 2048
  nodes and 8192 edges.

- **665 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/charconv.c` converts between UTF-8, UTF-16LE/BE,
  UTF-32LE/BE, ISO-8859-1 and ASCII, and carries a character split
  across reads. Decoding is strict: it refuses overlong UTF-8,
  surrogates in UTF-8 or UTF-32, unpaired UTF-16 surrogates and code
  points past U+10FFFF. `iconv -f -t` reports the byte offset of invalid
  input or of a character the target lacks; `-c` drops both. 18 cases,
  each fed whole and in 1- to 3-byte pieces (71 runs), match Python's
  codecs. Fuzz target `iconv` converts each input between all 49 pairs.
  QEMU round-trips `café` through UTF-16LE and checks its bytes with
  `od`. Open: BOM-detecting `UTF-16` and `UTF-32`, `//TRANSLIT`, and the
  legacy code pages.

- **664 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/filetype.c` names 29 kinds of file by their magic bytes:
  ELF (class, byte order, type and machine), PNG and GIF with their
  sizes, BMP with its depth, JPEG, gzip, zip, tar, PDF with its version,
  WAV, xz, bzip2 with its block size, zstd, 7z, WebAssembly, ar, cpio,
  device trees, SQLite, OurOS packages and indexes, MS-DOS executables,
  UTF-16 text and MBR boot sectors. Text is ASCII or UTF-8, with scripts
  and CRLF noted, and anything else is data. `strings` streams printable
  runs with `-n` and `-t d|o|x`. 35 host cases pass, fuzz target
  `filetype` ran 20,000 sanitized inputs, and QEMU identifies
  `/boot/SED.ELF` and finds the usage strings inside the grep and sed
  images. Open: MIME output (`file -i`) and nested archives.

- **663 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/checksums.c` has the POSIX cksum CRC (polynomial
  0x04C11DB7 with the length appended), the BSD rotating sum and the
  System V folded sum. `cksum` prints the CRC, the length and the name;
  `sum` prints the BSD sum with 1024-byte blocks, or the System V sum
  with 512-byte blocks under `-s`. The host cases check the POSIX value
  for `123456789` (930766865), GNU's output for `hello` (3015617425,
  36979 and 542), empty input, folding, and a 70,000-byte input against
  an independent Python implementation. QEMU prints the same values.
  Open: `cksum -a` (other algorithms, as in GNU 9).

- **662 (2027-01-01): done; host and QEMU verified locally, CI pending.**
  `user/runtime/filesplit.c` splits by lines or bytes, with letter or
  digit suffixes. It also runs `csplit` operands: `N`, `/RE/+N`, `%RE%+N`
  and `{N}`. As in GNU csplit, a piece started by a match searches after
  that line, so `/a/ {1}` on three `a` lines gives pieces of 0, 2 and 4
  bytes. `split` takes `-l -b (k/m) -a -d` and a prefix. `csplit` takes
  `-f -n -s -k`, prints piece sizes and removes its pieces after an
  error unless `-k`. 16 host cases pass, fuzz target `split` ran 20,000
  sanitized inputs, and the QEMU section checks piece sizes, contents
  and the cleanup. Open: negative offsets, `{*}` and `split -n`.
