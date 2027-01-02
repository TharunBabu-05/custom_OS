# OurOS plan · tasks 692–711

Twenty more user-space tasks, after [plan 662–691](ouros-plan-662-691.md) and
[plan 622–661](ouros-plan-622-661.md). They are written to be built in
parallel: each task is a library in `lib/` or `user/runtime/`, a host test and
a program, with no shared state between tasks. The rules and OurOS constraints
of plan 662–691 apply.

## Batch 39 · Text and data

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 692 | New | `jfmt` | Pretty-prints, compacts (`-c`) or sorts the keys of (`-s`) JSON with a chosen indent, and validates it, reporting the line and column of the first error. The output matches Python's `json.dumps` for 30 documents. |
| 693 | New | `units` | Converts between about 100 units of length, mass, time, volume, speed, data and temperature, including prefixes. Conversions match reference values to 10 significant digits. |
| 694 | New | `numfmt` | Converts numbers to and from SI and IEC suffixes (`--to`, `--from`), with padding, rounding and a suffix, matching GNU numfmt for 40 cases. |
| 695 | Upgrade | `sort` and `uniq` options | `sort` gains `-n`, `-k` key fields, `-t`, `-f`, `-b` and a stable merge sort; `uniq` gains `-i`, `-f` and `-s`. 40 cases match GNU coreutils. |
| 696 | New | `bech32` | Bech32 and Bech32m (BIP-173, BIP-350) and Base58Check encoding and decoding. The BIPs' valid and invalid test vectors pass. |

## Batch 40 · Encodings and firmware formats

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 697 | New | `uuencode` and `uudecode` | POSIX uuencode, with the traditional and base64 (`-m`) forms. Output matches Python's `binascii` and round-trips. |
| 698 | New | `qprint` | RFC 2045 quoted-printable encoding (soft line breaks at 76, trailing whitespace) and decoding. Matches Python's `quopri` for 30 inputs. |
| 699 | New | `uihex` | Intel HEX and Motorola S-record to binary and back, with record checksums, address records and gaps. Round trips are exact and bad checksums are refused. |
| 700 | New | `crcsum` | A parametric (Rocksoft-model) CRC with 20 named CRC-8/16/32/64 variants from the CRC catalogue. Every variant gives its catalogue check value for `123456789`. |
| 701 | New | `primes` | A segmented sieve printing primes in a range (BSD `primes`), with counts to 10^9 that match the known values of π(x). |

## Batch 41 · Algorithms

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 702 | New | `usudoku` | Solves and checks Sudoku puzzles by constraint propagation and backtracking, and reports whether a solution is unique. 20 known puzzles, including hard ones, solve correctly. |
| 703 | New | `ugraph` | Dijkstra shortest paths, minimum spanning trees (Kruskal), connected components and cycle detection on edge lists. Results match brute force on random graphs. |
| 704 | New | `uhuff` | Canonical Huffman compression and decompression of files, with the code table in the header. Round trips are exact, and known distributions compress to their entropy bound within one bit per symbol. |
| 705 | New | `ustats` | Count, mean, median, mode, variance, standard deviation and percentiles of numeric input, in fixed point, matching Python's `statistics` to the printed precision. |
| 706 | New | `ucdecl` | Explains C declarations in English (`char *(*f)(int)` is "f as pointer to function (int) returning pointer to char") and the reverse. 30 declarations round-trip. |

## Batch 42 · Files and system tools

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 707 | New | `rgrep` | Recursive grep over a directory tree with `-n`, `-l`, `-c`, `-i` and `--include` globs, on the POSIX regex engine. Results match a reference walk on a test tree. |
| 708 | New | `tree` | Directory trees with depth limits (`-L`), hidden files (`-a`), directories only (`-d`), sizes (`-s`) and a summary line, in the layout of the Unix `tree` command. |
| 709 | New | `usync` | One-way directory synchronisation: it copies new and changed files (by size and hash), optionally deletes extras (`--delete`) and has a dry run (`-n`). A second run copies nothing. |
| 710 | New | `upwgen` | Password and passphrase generation from the system random source, with character classes, lengths and an entropy estimate in bits, with no modulo bias. |
| 711 | Upgrade | Fuzz and check the new parsers | Every parser of this plan runs in the CI fuzz job, and every program has a section in the userland tools QEMU suite. |

## Progress

Tasks done: 20 of 20. Each entry says what changed, how it was tested, and
what is still open.

- **711 (2027-01-02): done; host fuzz sweeps verified locally, CI pending.**
  Verified all 15 parsers of plan 692–711 (`jfmt`, `units`, `numfmt`,
  `sortkey`, `bech32`, `uucode`, `qprint`, `hexrec`, `crc_model`, `sudoku`,
  `graph`, `huffman`, `rgrep`, `ustats`, `ucdecl`) are registered in
  `scripts/fuzz-parsers.py` (`FUZZ_KIND` 28–42 and 47; 48 targets total)
  and automatically picked up by `.github/workflows/verify.yml` and
  `.github/workflows/fuzz-long.yml` (`--list`). Each passed 10,000 Clang
  ASan/UBSan runs via `scripts/fuzz-parsers.py`. Verified all 19 programs
  of tasks 692–710 (`jfmt`, `units`, `numfmt`, `sort_keys`, `bech32`,
  `uuencode`, `qprint`, `uihex`, `primes`, `crcsum`, `usudoku`, `ugraph`,
  `uhuff`, `rgrep`, `tree`, `usync`, `upwgen`, `ustats`, `ucdecl`) have
  sections in `scripts/test-userland-tools-qemu.py`. `primes`, `tree`,
  `usync` and `upwgen` take integer ranges, directory trees or system
  randomness rather than a file/text parser. Open: hosted CI run and the
  first weekly one-million-input sweep.

- **706 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/cdecl.c` explains C declarations in cdecl's English and
  writes canonical C back: pointers, qualifiers, arrays, functions with
  named or unnamed parameters, storage classes and tags, up to 24
  nesting levels. It refuses functions that return arrays or functions,
  as cdecl does. `ucdecl explain DECL`, `ucdecl declare NAME as ...`, or
  command lines from a file or standard input. Host cases (7): 30
  declarations from K&R 5.12, C11 6.7.6.3 and 7.14.1.1 and the cdecl
  manual are explained and declared back to the same C, and GCC
  `-fsyntax-only` accepts all 30. Fuzz target `ucdecl`. QEMU runs both
  directions from arguments, a file and a pipe, and the errors. Open:
  casts and `typedef` names.

- **705 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/ustats.c` holds numbers as 128-bit fixed point (at most 9
  decimals and 28 integer digits; anything else is refused, not rounded)
  and computes count, sum, min, max, mean, median, mode, sample and
  population variance and deviation, and `quantiles(n=100)` percentiles,
  exclusive or `-i` inclusive, all exact and correctly rounded, with no
  128-bit division (no libgcc). `ustats [-d N] [-i] [-p LIST] [FILE]`.
  Host cases (429): 409 reports from Python 3.12's `statistics` on
  Decimal data, including square-root ties, and 20 parse cases. Fuzz
  target `ustats`. QEMU checks a report, percentiles, a single value and
  a bad number. Open: more than 131,072 numbers.

- **695 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sortkey.c` ports GNU's key handling: begfield, limfield,
  keycompare with the last-resort comparison, key options inherited from
  the global ones, and gnulib's strnumcmp. `sort` gains `-b -f -n -s -t
  -k` with a stable merge sort, and `uniq` gains `-i -f -s -w`. The old
  behaviour scripts rely on stays: byte order, `-r -u`, the 32 KiB and
  1,024-line limit and its message, exit status 2 and `uniq -c`'s
  unpadded `N line`. Host cases (719): 708 outputs recorded from GNU
  coreutils 9.0 with `LC_ALL=C`, 300 of them random, and 11 key errors.
  Fuzz target `sortkey`. QEMU checks the new orders; the RV64 and x86-64
  builds link the engine too (a one-element `$extra` list in their build
  scripts was splatted as characters and is now an array). Open: `-g`,
  `-h`, `-M`, `-V` and several files.

- **694 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/numfmt.c` follows coreutils 9.0's numfmt: suffix parsing
  (`--from=si|iec|iec-i|auto`), scaling with a tenth below 10, the five
  `--round` modes, `--padding` and auto-padding, `--suffix`, unit sizes,
  and GNU's limits and messages, in exact fractions where GNU uses long
  double. `numfmt` converts its arguments or the first field of each
  input line. Host cases (617): 616 outputs and error messages recorded
  from GNU numfmt 9.0, 400 of them random. Fuzz target `numfmt`. QEMU
  checks SI, IEC and IEC-i both ways, rounding, padding, suffixes,
  fields and the errors. Open: `--field`, `--format`, `--grouping`,
  `--header` and `--invalid`.

- **693 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/units.c` converts between 84 units of length, mass, time, volume,
  speed, data and temperature, with SI and IEC prefixes, word prefixes
  and plurals. It works in exact fractions on `lib/bigint.c` and rounds
  once, half to even, in `%g` layout. `units [-d N] [VALUE] FROM TO`,
  `units -l KIND`, or `FROM TO` lines on standard input. Host cases
  (3,095): 3,038 from Python `fractions` on a table derived again from
  NIST's base definitions, and 34 published values. Fuzz target `units`.
  QEMU checks lengths, temperatures, data sizes, prefixes, plurals,
  batch input and the errors. Open: compound units such as m/s^2.

- **692 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/json_format.c` reads JSON as CPython's scanner does, with the same
  error messages, lines, columns and character offsets, and writes it as
  `json.dumps` does: indent, tabs, compact separators, sorted keys and
  ASCII or `-u` UTF-8 output. Numbers print as Python's repr of the
  nearest double, computed exactly with `lib/bigint.c`. A repeated key
  keeps its first position and its last value. `jfmt` also checks only
  with `-q`. Host cases (9,483): 9,156 numbers and 270 documents in 9
  styles from Python, and 43 error positions from CPython 3.12.10. Fuzz
  target `jfmt`: the compact sorted form reads back unchanged. QEMU
  checks every style and two error positions. Open: NaN and Infinity in
  input, which Python accepts.

- **710 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/pwgen.c` draws from `uos_random` by rejection, with no
  modulo bias, and holds a 256-word list for passphrases. `upwgen`
  takes `-l`, `-c luds` (lower, upper, digits, symbols), `-B` (no
  look-alike characters), `-n`, `-p WORDS`, `-s SEPARATOR` and `-e`. Each
  password holds every chosen class, and the entropy is the exact log2
  of the number of such passwords, in fixed point. Host cases (47): every
  1- and 2-byte draw is unbiased, and the entropy matches Python's
  `math.log2` of the exact count. QEMU checks classes, `-B`, passphrases
  and the entropy against Python. Open: a larger word list.

- **709 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sync_plan.c` merges sorted source and target listings
  into a plan: copy new files, update a file whose size or SHA-256
  differs, and with `--delete` remove extras. The plan never depends on
  an action having run, so `usync -n` reports exactly what a real run
  does. `usync` copies through `DIR/.usync.tmp` and `uos_publish`, and
  refuses a source and target that overlap. Host cases (59), including
  300 random tree pairs: the target ends up equal to the source, and a
  second run does nothing. QEMU checks new, same-size changed and extra
  files, `-n`, `--delete` and an idle second run. Open: modes and times.

- **708 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/tree_view.c` prints tree 2.x's layout from an abstract
  directory lister: entries in byte order, `-L`, `-a`, `-d`, `-s`
  (`[%11llu]`), several roots with one summary line, and
  `[error opening dir]` marks. `tree` reads directories with the OurOS
  calls; lines are ASCII, as tree prints them in the C locale, and
  `--charset=utf-8` switches to box drawing. Host cases (25): the
  expected text comes from Python walking the same tree built on disk
  with `os.scandir`. QEMU checks the layout, every option, the summary
  and a missing root. Open: `-P` patterns and `-J` JSON output.

- **707 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/rgrep_engine.c` does fnmatch globs, per-line matching on
  the POSIX regex engine and the output of `-n -l -c -i -v -E`. `rgrep`
  walks directories with `dir_walk`, takes up to four `--include` globs,
  skips files with a NUL byte in their first 512 bytes and prints paths
  without `./` when no PATH is given. Host cases (34): 25 runs over a
  12-file tree print exactly what a Python walk with `re` and `fnmatch`
  prints, and 3,067 globs match `fnmatch.fnmatchcase`. Fuzz target
  `rgrep`. QEMU runs every option over a tree, binary skipping and the
  error statuses. Globs must be quoted, because the shell expands `*`.
  Open: `--exclude`, `-w` and context lines.

- **704 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/huffman.c` builds canonical Huffman codes of at most 24
  bits (counts are halved when Huffman's algorithm would need more). The
  `UHF1` file holds the size, a CRC-32 and the canonical table; decoding
  is bit-serial, as in puff, and checks the table, the padding, trailing
  data and the CRC. `uhuff [-d|-t|-s] FILE [OUT]`. Host cases (134): code
  costs equal Python's optimal heapq cost for 9 distributions, entropy
  within 2^-16 of `math.log2`, a forced code byte-identical to Python's,
  and every truncation and bit flip refused. Fuzz target `huffman`. QEMU
  checks the statistics and round-trips text and TSORT.ELF. Open:
  package-merge length limiting and standard input for compression.

- **703 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/graph.c` reads `FROM TO [WEIGHT]` edge lists (at most
  1,024 nodes and 4,096 edges) and has Dijkstra, Kruskal spanning
  forests, union-find components and DFS cycles, with cycles returned as
  edges. `ugraph [-d] path|mst|comp|cycle FILE` runs them, directed with
  `-d`. Host cases (12,112): the CLRS figure 24.6 and 23.4 examples, and
  3,000 random graphs against brute force (Floyd-Warshall, the lightest
  of all acyclic edge subsets, transitive closure). Fuzz target `graph`.
  QEMU runs the CLRS examples, components, unreachable nodes and the
  errors. Open: strongly connected components and negative-weight
  shortest paths.

- **702 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sudoku.c` propagates naked and hidden singles and
  branches on the most constrained cell or unit digit over 82 explicit
  levels, without recursion; it stops at a second solution. `usudoku`
  reads puzzles on one line or drawn as grids, prints `# unique`,
  `# not unique` or `# no solution` as comments so its output reads back,
  pretty-prints with `-p` and checks grids with `-c`. Host cases (466): 20
  known puzzles (Inkala, AI Escargot, Easter Monster, Golden Nugget and
  others) against an independent Python exact-cover solver, several- and
  no-solution puzzles, conflicts, the reader and 400 random cuts. Fuzz
  target `sudoku`. QEMU solves, prints, reads back and checks grids.
  Open: other sizes than 9x9.

- **700 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/crc_model.c` is a parametric CRC of width 1 to 64 (Williams's
  model: poly, init, refin, refout, xorout) with a table per model and a
  catalogue of 20 named variants of CRC-8, -16, -32 and -64. `crcsum`
  takes `-a NAME`, `-m WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT`, `-l` and `-t`
  (every variant against its check value). Host cases (93): check values,
  zlib and binascii, and a bit-serial Python model over widths 3 to 64.
  Fuzz target `crc_model`: parsed models give one result whole and in
  pieces. QEMU checks all 20 check values, zlib.crc32, CRC-5/USB and
  CRC-24/OPENPGP as custom models, and the errors. Open: the catalogue's
  other variants.

- **701 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/sieve.c` is a segmented sieve of Eratosthenes over odd
  numbers, 65,536 to a segment, for any 64-bit range; past 65537^2,
  `numtheory`'s Miller-Rabin confirms the survivors. `primes [-h] [-d]
  [-c] [START [STOP]]` follows BSD: STOP is excluded and defaults to
  2^64-1, and START comes from standard input when it is not given. `-c`
  (count) is an OurOS addition. Host cases (27): pi(10^k) to 10^9 and
  pi(2^k) to 2^30 against OEIS, and windows near 2^32, 10^12, 10^18 and
  2^64 against a Python Miller-Rabin. QEMU counts pi(10^5) and pi(10^7)
  and checks primes around 2^32 and below 2^64. Open: a wheel for counts
  past 10^10.

- **699 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/hexrec.c` reads Intel HEX (types 00 to 05, with segment
  wrap) and S-records (S0 to S9 except S4, with S5/S6 counts checked),
  checking checksums and lengths, and writes either format in records
  that do not depend on how the data arrives. Its page image keeps gaps
  and refuses conflicting overlaps. `uihex` converts to `-i`, `-s` or
  `-b` (gaps filled), and from binary with `-B -a`. Host cases (98):
  Python-built files, Wikipedia's two examples with every checksum
  changed in turn, round trips and 14 refusals. Fuzz target `hexrec`.
  QEMU converts Wikipedia's example both ways and round-trips TSORT.ELF
  through S3 records. Open: images over 1 MiB.

- **697 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/uucode.c` streams traditional uuencode (backtick for
  zero, as `binascii.b2a_uu(backtick=True)`) and `begin-base64` with its
  `====` end. `uuencode [-m] [FILE] NAME` writes the begin line with the
  file's mode; `uudecode [-p] [-o FILE]` finds the begin line after any
  leading text, accepts either form and refuses bad characters and a
  missing end. Host cases (572): 170 binascii vectors fed in 1-, 64- and
  4096-byte pieces, headers and errors. Fuzz target `uucode` found an
  over-read after `end` (fixed, with a host case) and checks both round
  trips. QEMU matches binascii and round-trips TSORT.ELF both ways.
  Open: the historical `uuencode -r`.

- **698 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `user/runtime/qprint.c` streams RFC 2045 quoted-printable the way
  Python's `quopri` (binascii) writes it: soft breaks at 76, a space or
  tab encoded before a line end and at the end of the data, and `.` alone
  on a line encoded. Lines end as the first one does. `qprint` has `-d`,
  `-t`, `-H` (RFC 2047 `_`) and `-b` (binary). Decoding takes either case
  of hex and soft breaks, and leaves a malformed `=` as it is. Host cases
  (2,625): 375 quopri vectors fed in 7 piece sizes. Fuzz target `qprint`
  checks line lengths and the binary round trip. QEMU matches quopri and
  round-trips TSORT.ELF with `-b`. Open: a first line over 4 KiB gets LF
  endings.

- **696 (2027-01-02): done; host and QEMU verified locally, CI pending.**
  `lib/bech32.c` has Bech32 and Bech32m (BIP-173, BIP-350), segwit
  addresses (version 0 Bech32 with 20- or 32-byte programs, versions 1 to
  16 Bech32m with 2 to 40 bytes), and Base58 and Base58Check. `bech32` has
  the subcommands `encode [-m]`, `decode`, `segwit`, `address`, `b58`,
  `b58check`, `unb58` and `unb58check`. Host cases (196): every valid and
  invalid BIP vector, Bitcoin Core's Base58 vectors and Base58Check values
  from Python. Fuzz target `bech32` re-encodes whatever it decodes. QEMU
  checks BIP strings and addresses, segwit encoding and Base58Check.
  Open: strings over 90 characters, such as Lightning invoices.

