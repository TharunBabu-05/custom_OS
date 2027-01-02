#!/usr/bin/env python3
"""Userland tools of plan 622-661 on QEMU: one boot, one section per tool.

Each section writes its fixtures into /tmp from the EL0 shell, runs the tool,
and checks the output lines and the exit status. Host tests cover each
library in depth; this suite proves the programs work on OurOS itself.

    python scripts/test-userland-tools-qemu.py --image IMAGE [--only NAME ...]
"""
import argparse
import base64
import hashlib
from pathlib import Path
import re
import runpy
import shutil
import socket
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/handoff-test"
NATIVE = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))


def run(guest, command, lines=(), status=0, timeout=30):
    """Sends one command and checks its output lines in order and its exit status."""
    guest.send(command)
    for line in lines:
        guest.wait(line, timeout)
    guest.wait(rf"^(child|pipeline) exit={status}$", timeout)


def output_lines(guest, command, timeout=30):
    """Sends a command and returns its output lines up to its exit line."""
    guest.send(command)
    lines = []
    seen = False
    while True:
        match = guest.wait(r"^(.*)$", timeout)
        if not seen:
            if match[1] == command or match[1].endswith("$ " + command):
                seen = True
            continue
        if match[1] in ("child exit=0", "pipeline exit=0"):
            return lines
        if " exit=" in match[1] and match[1].split(" exit=")[0] in ("child", "pipeline"):
            raise RuntimeError(f"{command} failed: {match[1]}")
        lines.append(match[1])


def write(guest, path, lines):
    """Creates a text file from the shell, one echo per line."""
    for i, line in enumerate(lines):
        run(guest, f"echo {line} {'>' if i == 0 else '>>'} {path}")


def check_grep(guest):
    """Task 631: grep on the POSIX regular expression engine.

    The OurOS shell treats a backslash as an escape even inside single
    quotes, so a regular expression backslash is written as two."""
    write(guest, "/tmp/g1", ["'apple pie'", "'Banana split'", "'cherry tart'", "'apple crumble'", "date"])
    write(guest, "/tmp/g2", ["'hello hello'", "'hello world'"])
    run(guest, "grep apple /tmp/g1", [r"^apple pie$", r"^apple crumble$"])
    run(guest, "grep -c apple /tmp/g1", [r"^2$"])
    run(guest, "grep -n an /tmp/g1", [r"^2:Banana split$"])
    run(guest, "grep -i banana /tmp/g1", [r"^Banana split$"])
    run(guest, "grep -v -c a /tmp/g1", [r"^0$"], status=1)
    run(guest, "grep -c -E '^(apple|date)( |$)' /tmp/g1", [r"^3$"])
    run(guest, r"grep 'ch*e[r]\\{2\\}y' /tmp/g1", [r"^cherry tart$"])
    run(guest, "grep -x date /tmp/g1", [r"^date$"])
    run(guest, "grep -q pie /tmp/g1")
    run(guest, "grep zzz /tmp/g1", status=1)
    run(guest, r"grep 'a\\(' /tmp/g1", [r"^grep: unmatched \( or \\\($"], status=2)
    run(guest, "grep -l apple /tmp/g1 /tmp/g2", [r"^/tmp/g1$"])
    run(guest, "grep -c hello /tmp/g1 /tmp/g2", [r"^/tmp/g1:0$", r"^/tmp/g2:2$"])
    run(guest, r"grep '\\(hel*o\\) \\1' /tmp/g2", [r"^hello hello$"])
    run(guest, "cat /tmp/g1 | grep -F 'e c'", [r"^apple crumble$"])
    run(guest, "grep -E -x '[[:alpha:]]+' /tmp/g1", [r"^date$"])
    run(guest, "libcchk", [r"^PASS: libc formatting"])
    for path in ("/tmp/g1", "/tmp/g2"):
        guest.send(f"rm {path}")
    print("PASS: grep with BRE, ERE, fixed strings, back-references, counts, names and exit statuses.", flush=True)


def check_sed(guest):
    """Task 622: sed on files, stdin and in place. Regex backslashes are doubled for the shell."""
    write(guest, "/tmp/s1", ["'one two'", "'three four'", "'five six'"])
    run(guest, "sed 's/o/0/g' /tmp/s1", [r"^0ne tw0$", r"^three f0ur$", r"^five six$"])
    run(guest, "sed -n 2p /tmp/s1", [r"^three four$"])
    run(guest, "sed -n '$=' /tmp/s1", [r"^3$"])
    run(guest, r"sed -E 's/([a-z]+) ([a-z]+)/\\2 \\1/' /tmp/s1", [r"^two one$", r"^four three$"])
    run(guest, "sed '2d;3s/^/> /' /tmp/s1", [r"^one two$", r"^> five six$"])
    run(guest, "sed '1i head' /tmp/s1", [r"^head$", r"^one two$"])
    run(guest, "sed 'y/abc/ABC/;$!d' /tmp/s1", [r"^five six$"])
    run(guest, "cat /tmp/s1 | sed -n '/four/,$p'", [r"^three four$", r"^five six$"])
    run(guest, "sed -n '1!G;h;$p' /tmp/s1", [r"^five six$", r"^three four$", r"^one two$"])
    run(guest, "sed -i s/six/6/ /tmp/s1")
    guest.expect("cat /tmp/s1", r"^five 6$")  # a shell builtin: no exit line
    run(guest, r"sed ':a;N;$!ba;s/\\n/,/g' /tmp/s1", [r"^one two,three four,five 6$"])
    run(guest, "sed k /tmp/s1", [r"^sed: unknown command at char 1$"], status=1)
    run(guest, "sed p /tmp/none", [r"^sed: /tmp/none: cannot open$"], status=2)
    guest.send("rm /tmp/s1")
    print("PASS: sed substitution, addresses, ranges, hold space, branches, -n, -E, -i and errors.", flush=True)


def check_shell_utilities(guest):
    """Task 624: printf, seq, yes, tee and xargs. Backslashes are doubled for the shell."""
    run(guest, r"printf '%s=%d\\n' x 42", [r"^x=42$"])
    run(guest, r"printf '%5.2f|%x %o|%-3s|\\n' 3.14159 255 8 ab", [r"^ 3\.14\|ff 10\|ab \|$"])
    guest.send("printf '%s,' a b c")  # no final newline: the exit line follows on the same line
    guest.wait(r"^a,b,c,child exit=0$")
    run(guest, r"printf '%d\\n' zz", [r"^printf: zz: invalid number$", r"^0$"], status=1)
    run(guest, "seq 3", [r"^1$", r"^2$", r"^3$"])
    run(guest, "seq -w 8 10", [r"^08$", r"^09$", r"^10$"])
    run(guest, "seq -s , 1 2 7", [r"^1,3,5,7$"])
    run(guest, "seq 1 0 3", [r"^seq: invalid operand or zero increment$"], status=1)
    # head drains a pipe on purpose, so yes stops only when its reader exits,
    # as sed q does. OurOS then reports the producer's failed write as 74.
    run(guest, "yes | sed 2q", [r"^y$", r"^y$"], status=74)
    run(guest, "yes ok | sed 1q", [r"^ok$"], status=74)
    run(guest, "echo a b c | tee /tmp/t1", [r"^a b c$"])
    run(guest, "echo d | tee -a /tmp/t1", [r"^d$"])
    run(guest, "wc -l /tmp/t1", [r"^2$"])
    # A pipeline stage cannot start programs on OurOS, so xargs reads a file.
    run(guest, "echo one two three > /tmp/xa")
    run(guest, r"printf 'a\\nb\\n' > /tmp/xb")
    run(guest, "xargs echo < /tmp/xa", [r"^one two three$"])
    run(guest, "xargs -n 1 echo < /tmp/xa", [r"^one$", r"^two$", r"^three$"])
    run(guest, "xargs -I X echo item-X < /tmp/xb", [r"^item-a$", r"^item-b$"])
    run(guest, "xargs nosuch < /tmp/xa", [r"^xargs: /boot/NOSUCH\.ELF: no such program$"], status=127)
    run(guest, "echo x | xargs echo", [r"^xargs: /boot/ECHO\.ELF: cannot start it here"], status=126)
    for path in ("/tmp/t1", "/tmp/xa", "/tmp/xb"):
        guest.send(f"rm {path}")
    print("PASS: printf conversions, seq widths and separators, yes, tee -a and xargs batching and -I.", flush=True)


def check_columns(guest):
    """Task 625: paste, join, comm, fold, nl, expand, rev and tac."""
    write(guest, "/tmp/c1", ["'1 apple'", "'2 banana'", "'3 cherry'"])
    write(guest, "/tmp/c2", ["'1 red'", "'3 dark'", "'4 green'"])
    write(guest, "/tmp/c3", ["a", "b", "d"])
    write(guest, "/tmp/c4", ["b", "c", "d"])
    run(guest, "echo abcdefghij > /tmp/c5")
    run(guest, r"printf 'a\\tb\\n' > /tmp/c6")
    run(guest, "paste /tmp/c1 /tmp/c2", [r"^1 apple\t1 red$", r"^2 banana\t3 dark$", r"^3 cherry\t4 green$"])
    run(guest, "paste -s -d , /tmp/c2", [r"^1 red,3 dark,4 green$"])
    run(guest, "join /tmp/c1 /tmp/c2", [r"^1 apple red$", r"^3 cherry dark$"])
    run(guest, "join -a 1 /tmp/c1 /tmp/c2", [r"^1 apple red$", r"^2 banana$", r"^3 cherry dark$"])
    run(guest, "comm -12 /tmp/c3 /tmp/c4", [r"^b$", r"^d$"])
    run(guest, "comm -3 /tmp/c3 /tmp/c4", [r"^a$", r"^\tc$"])
    run(guest, "fold -w 5 /tmp/c5", [r"^abcde$", r"^fghij$"])
    run(guest, "nl /tmp/c3", [r"^     1\ta$", r"^     2\tb$", r"^     3\td$"])
    run(guest, "expand -t 4 /tmp/c6", [r"^a   b$"])
    run(guest, "rev /tmp/c5", [r"^jihgfedcba$"])
    run(guest, "tac /tmp/c3", [r"^d$", r"^b$", r"^a$"])
    run(guest, "cat /tmp/c3 | tac", [r"^d$", r"^b$", r"^a$"])
    run(guest, "join /tmp/c1", [r"^Usage: join"], status=2)
    for i in range(1, 7):
        guest.send(f"rm /tmp/c{i}")
    print("PASS: paste, join -a, comm, fold, nl, expand -t, rev and tac on files and pipes.", flush=True)


def check_encodings(guest):
    """Task 626: base64, base32, od and shasum, checked against Python."""
    run(guest, "echo foobar > /tmp/e1")
    data = b"foobar\n"
    run(guest, "base64 /tmp/e1", [r"^Zm9vYmFyCg==$"])
    run(guest, "base64 /tmp/e1 > /tmp/e2")
    run(guest, "base64 -d /tmp/e2", [r"^foobar$"])
    run(guest, "base32 /tmp/e1", [r"^MZXW6YTBOIFA====$"])
    run(guest, "echo 'Zm9v!' | base64 -d", [r"base64: invalid input$"], status=1)
    run(guest, "od -t x1 /tmp/e1", [r"^0000000 66 6f 6f 62 61 72 0a$", r"^0000007$"])
    run(guest, "od -t c /tmp/e1", [r"^0000000   f   o   o   b   a   r  \\n$"])
    run(guest, "od /tmp/e1", [r"^0000000 067546 061157 071141 000012$"])
    run(guest, "shasum /tmp/e1", [rf"^{hashlib.sha256(data).hexdigest()}  /tmp/e1$"])
    run(guest, "shasum -a 512 /tmp/e1", [rf"^{hashlib.sha512(data).hexdigest()}  /tmp/e1$"])
    run(guest, "shasum /tmp/e1 > /tmp/e3")
    run(guest, "shasum -c /tmp/e3", [r"^/tmp/e1: OK$"])
    guest.send("rm /tmp/e1")  # the shell refuses to redirect onto an existing file
    run(guest, "echo changed > /tmp/e1")
    run(guest, "shasum -c /tmp/e3",
        [r"^/tmp/e1: FAILED$", r"^shasum: WARNING: 1 computed checksum did NOT match \(0 unreadable\)$"], status=1)
    for i in range(1, 4):
        guest.send(f"rm /tmp/e{i}")
    print("PASS: base64 and base32 both ways, od types, and shasum -a 256/512 with -c.", flush=True)


def check_split(guest):
    """Task 662: split and csplit; the pieces join back to the input."""
    run(guest, "seq 1 10 > /tmp/n")
    run(guest, "split -l 4 /tmp/n /tmp/p")
    run(guest, "wc -l /tmp/paa", [r"^4$"])
    run(guest, "wc -l /tmp/pac", [r"^2$"])
    run(guest, "split -b 7 -d -a 3 /tmp/n /tmp/b")
    run(guest, "wc -c /tmp/b002", [r"^7$"])
    run(guest, "csplit -f /tmp/q /tmp/n 4 /8/", [r"^6$", r"^8$", r"^7$"])
    run(guest, "wc -l /tmp/q02", [r"^3$"])
    run(guest, "csplit -s -f /tmp/s /tmp/n /zz/", [r"^csplit: no match for a pattern$"], status=1)
    guest.expect("stat /tmp/s00 || echo removed", r"^removed$")
    for name in ("n", "paa", "pab", "pac", "b000", "b001", "b002", "q00", "q01", "q02"):
        guest.send(f"rm /tmp/{name}")
    print("PASS: split by lines and bytes with suffixes, csplit at lines and patterns, cleanup on error.", flush=True)


def check_checksums(guest):
    """Task 663: cksum and sum print what GNU coreutils prints for "hello"."""
    run(guest, "echo hello > /tmp/k")
    run(guest, "cksum /tmp/k", [r"^3015617425 6 /tmp/k$"])
    run(guest, "echo hello | cksum", [r"^3015617425 6$"])
    run(guest, "sum /tmp/k", [r"^36979     1$"])
    run(guest, "sum -s /tmp/k", [r"^542 1$"])
    run(guest, "cksum /tmp/none", [r"^cksum: /tmp/none: cannot read$"], status=1)
    guest.send("rm /tmp/k")
    print("PASS: cksum CRC and length, BSD and System V sum.", flush=True)


def check_filetype(guest):
    """Task 664: file names the formats of OurOS's own files; strings finds text in a binary."""
    run(guest, "file /boot/SED.ELF", [r"^/boot/SED\.ELF: ELF 64-bit LSB executable, ARM aarch64$"])
    run(guest, "echo plain > /tmp/f1")
    run(guest, "file /tmp/f1", [r"^/tmp/f1: ASCII text$"])
    run(guest, "file /tmp/none", [r"^/tmp/none: cannot open$"], status=1)
    run(guest, "strings -n 8 /boot/SED.ELF | grep -c 'Usage: sed'", [r"^1$"])
    run(guest, "strings -t x -n 10 /boot/GREP.ELF | grep -c 'Usage: grep'", [r"^1$"])
    guest.send("rm /tmp/f1")
    print("PASS: file on ELF and text, strings with -n and -t on program images.", flush=True)


def check_iconv(guest):
    """Task 665: UTF-8 to UTF-16LE and back, and the error paths."""
    run(guest, r"printf 'caf\\303\\251\\n' > /tmp/i1")
    run(guest, "iconv -f UTF-8 -t UTF-16LE /tmp/i1 > /tmp/i2")
    run(guest, "od -t x1 /tmp/i2", [r"^0000000 63 00 61 00 66 00 e9 00 0a 00$"])
    run(guest, "iconv -f UTF-16LE -t UTF-8 /tmp/i2 > /tmp/i3")
    run(guest, "cmp /tmp/i1 /tmp/i3")
    run(guest, "iconv -f UTF-8 -t ASCII /tmp/i1", [r"iconv: cannot convert at byte 3$"], status=1)
    run(guest, "iconv -c -f UTF-8 -t ASCII /tmp/i1", [r"^caf$"])
    run(guest, "iconv -f UTF-8 -t KLINGON /tmp/i1", [r"^iconv: unknown encoding KLINGON$"], status=2)
    for i in range(1, 4):
        guest.send(f"rm /tmp/i{i}")
    print("PASS: iconv UTF-8 and UTF-16LE round trip, unencodable input and -c.", flush=True)


def check_tabulate(guest):
    """Task 666: column -t and fill mode, tsort order and loops."""
    write(guest, "/tmp/t1", ["'a bb ccc'", "'dddd e f'"])
    run(guest, "column -t /tmp/t1", [r"^a     bb  ccc$", r"^dddd  e   f$"])
    # Width 20 holds two 8-column cells: five entries make three rows.
    run(guest, "seq 1 5 | column -c 20", [r"^1\t4$", r"^2\t5$", r"^3$"])
    write(guest, "/tmp/t2", ["'shirt tie'", "'tie jacket'", "'shirt belt'", "'belt jacket'"])
    run(guest, "tsort /tmp/t2", [r"^shirt$", r"^tie$", r"^belt$", r"^jacket$"])
    write(guest, "/tmp/t3", ["'a b'", "'b a'"])
    run(guest, "tsort /tmp/t3", [r"^tsort: input contains a loop:$", r"^tsort: a$", r"^tsort: b$"], status=1)
    for i in range(1, 4):
        guest.send(f"rm /tmp/t{i}")
    print("PASS: column -t and fill, tsort order and loop report.", flush=True)


def check_factor(guest):
    """Task 667: factor on small, semiprime and prime 64-bit numbers."""
    run(guest, "factor 360", [r"^360: 2 2 2 3 3 5$"])
    run(guest, "factor 18446744073709551615", [r"^18446744073709551615: 3 5 17 257 641 65537 6700417$"])
    run(guest, "factor 2833511103175689047", [r"^2833511103175689047: 1186144343 2388841729$"])
    run(guest, "factor 18446744073709551557", [r"^18446744073709551557: 18446744073709551557$"])
    run(guest, "echo 12 97 | factor", [r"^12: 2 2 3$", r"^97: 97$"])
    run(guest, "factor 12x", [r"^factor: '12x' is not a valid positive integer$"], status=1)
    print("PASS: factor with trial division, Pollard rho and Miller-Rabin on OurOS.", flush=True)


def check_shuf(guest):
    """Task 668: shuf is a permutation, reproducible with -s, and honours -n, -e and -i."""
    run(guest, "seq 1 20 | shuf -s 5 > /tmp/s1")
    run(guest, "seq 1 20 | shuf -s 5 > /tmp/s2")
    run(guest, "cmp /tmp/s1 /tmp/s2")
    # OurOS sort has no -n: compare both lists sorted as text.
    run(guest, "sort /tmp/s1 > /tmp/s3")
    run(guest, "seq 1 20 | sort > /tmp/s4")
    run(guest, "cmp /tmp/s3 /tmp/s4")
    run(guest, "shuf -n 3 -i 1-1000 | wc -l", [r"^3$"])
    run(guest, "shuf -e only", [r"^only$"])
    run(guest, "shuf -i 9-5", [r"^Usage: shuf"], status=2)
    for i in range(1, 5):
        guest.send(f"rm /tmp/s{i}")
    print("PASS: shuf permutations, seeds, -n, -e and -i ranges.", flush=True)


def check_look(guest):
    """Task 669: look finds prefixes in a sorted 400-line file by binary search."""
    run(guest, "seq 1000 1400 | sort > /tmp/l1")
    run(guest, "look 137 /tmp/l1", [rf"^{n}$" for n in range(1370, 1380)])
    run(guest, "look 1400 /tmp/l1", [r"^1400$"])
    run(guest, "look 2 /tmp/l1", status=1)
    run(guest, "look 1 /tmp/none", [r"^look: /tmp/none: cannot open$"], status=2)
    guest.send("rm /tmp/l1")
    print("PASS: look binary search on a sorted file, absent keys and errors.", flush=True)


def check_dc(guest):
    """Task 670: dc on big integers, checked against Python."""
    run(guest, "dc -e '2 64^p'", [rf"^{2 ** 64}$"])
    # GNU dc wraps numbers at 69 digits with a backslash.
    digits = str(3 ** 200 % 7 ** 100)
    chunks = [digits[i:i + 69] for i in range(0, len(digits), 69)]
    run(guest, "dc -e '3 200^ 7 100^ % p'", [rf"^{c}\\$" for c in chunks[:-1]] + [rf"^{chunks[-1]}$"])
    run(guest, "dc -e '4 13 497|p 16o 255p'", [r"^445$", r"^FF$"])
    run(guest, "echo 10 3 ~ f | dc", [r"^1$", r"^3$"])
    run(guest, "dc -e '1 0/'", [r"^dc: divide by zero$"])
    print("PASS: dc powers, remainders, modular powers, radix and errors.", flush=True)


def check_life(guest):
    """Task 671: a glider travels one cell diagonally every four generations."""
    run(guest, "echo 'bo$2bo$3o!' > /tmp/g.rle")
    run(guest, "ulife -s 6x6 -g 4 /tmp/g.rle",
        [r"^\.\.\.\.\.\.$", r"^\.\.O\.\.\.$", r"^\.\.\.O\.\.$", r"^\.OOO\.\.$",
         r"^generation 4 population 5$"])
    run(guest, "echo '$3o!' | ulife -s 3x3 -g 1 -b", [r"^\.O\.$", r"^\.O\.$", r"^\.O\.$",
                                                     r"^generation 1 population 3$"])
    run(guest, "ulife -r B9/S2 /tmp/g.rle", [r"^ulife: bad rule"], status=2)
    guest.send("rm /tmp/g.rle")
    print("PASS: ulife glider travel, blinker phase and rule errors.", flush=True)


def check_markdown(guest):
    """Task 672: umd renders Markdown as HTML and as terminal text."""
    write(guest, "/tmp/d.md", ["'# Title'", "''", "'Some *text* and `code`.'", "''", "'- one'", "'- two'"])
    run(guest, "umd -H /tmp/d.md", [r"^<h1>Title</h1>$", r"^<p>Some <em>text</em> and <code>code</code>\.</p>$",
                                    r"^<ul>$", r"^<li>one</li>$", r"^<li>two</li>$", r"^</ul>$"])
    run(guest, "umd /tmp/d.md", [r"^Title$", r"^=====$", r"^Some text and code\.$", r"^\* one$"])
    guest.send("rm /tmp/d.md")
    print("PASS: umd HTML and terminal rendering.", flush=True)


def png_pixels(data):
    """Decodes an 8-bit RGBA PNG written by uimg with Python's zlib, checking every CRC."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, chunks = 8, {}
    while at < len(data):
        length = int.from_bytes(data[at:at + 4], "big")
        kind, body = data[at + 4:at + 8], data[at + 8:at + 8 + length]
        assert zlib.crc32(kind + body) == int.from_bytes(data[at + 8 + length:at + 12 + length], "big"), kind
        chunks[kind] = body
        at += 12 + length
    width, height = int.from_bytes(chunks[b"IHDR"][:4], "big"), int.from_bytes(chunks[b"IHDR"][4:8], "big")
    raw = zlib.decompress(chunks[b"IDAT"])
    stride = 1 + 4 * width
    return width, height, [tuple(raw[y * stride + 1 + 4 * x:y * stride + 5 + 4 * x]) for y in range(height)
                           for x in range(width)]


def check_images(guest):
    """Tasks 673 and 674: uimg converts PPM to PNG (checked with Python), scales and crops."""
    run(guest, r"printf 'P3 2 2 255 255 0 0 0 255 0 0 0 255 255 255 255\\n' > /tmp/a.ppm")
    run(guest, "uimg info /tmp/a.ppm", [r"^2 x 2$"])
    run(guest, "uimg convert /tmp/a.ppm /tmp/a.png")
    width, height, pixels = png_pixels(base64.b64decode("".join(output_lines(guest, "base64 /tmp/a.png"))))
    expected = [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 255, 255)]
    if (width, height, pixels) != (2, 2, expected):
        raise RuntimeError(f"PNG from uimg decoded to {width}x{height} {pixels}")
    run(guest, "uimg scale 4 4 /tmp/a.png /tmp/b.bmp")
    run(guest, "uimg info /tmp/b.bmp", [r"^4 x 4$"])
    run(guest, "uimg scale 3 3 -b /tmp/a.png /tmp/c.pgm")
    run(guest, "uimg crop 1 0 1 2 /tmp/a.ppm /tmp/d.png")
    run(guest, "uimg info /tmp/d.png", [r"^1 x 2$"])
    run(guest, "uimg crop 1 1 2 2 /tmp/a.ppm /tmp/e.png", [r"^uimg: crop rectangle outside the image$"], status=1)
    for name in ("a.ppm", "a.png", "b.bmp", "c.pgm", "d.png"):
        guest.send(f"rm /tmp/{name}")
    print("PASS: uimg PPM to PNG (pixels and CRCs checked with Python's zlib), BMP scaling, bilinear PGM, crop.",
          flush=True)


def check_json(guest):
    """Task 675: ujq patch and merge on files."""
    run(guest, """echo '{"foo":["bar","baz"],"n":1}' > /tmp/j1""")
    run(guest, """echo '[{"op":"add","path":"/foo/1","value":"qux"},{"op":"remove","path":"/n"}]' > /tmp/j2""")
    run(guest, "ujq patch /tmp/j1 /tmp/j2", [r'^\{"foo":\["bar","qux","baz"\]\}$'])
    run(guest, """echo '{"n":null,"m":{"k":2}}' > /tmp/j3""")
    run(guest, "ujq merge /tmp/j1 /tmp/j3", [r'^\{"foo":\["bar","baz"\],"m":\{"k":2\}\}$'])
    run(guest, """echo '[{"op":"test","path":"/n","value":2}]' > /tmp/j4""")
    run(guest, "ujq patch /tmp/j1 /tmp/j4", [r"^ujq: test failed$"], status=1)
    for i in range(1, 5):
        guest.send(f"rm /tmp/j{i}")
    print("PASS: ujq RFC 6902 patch, RFC 7386 merge and a failing test operation.", flush=True)


def check_xxd(guest):
    """Task 676: xxd dumps, plain and include output, and the reverse."""
    run(guest, "echo hello > /tmp/x1")
    run(guest, "xxd /tmp/x1", [r"^00000000: 6865 6c6c 6f0a                           hello\.$"])
    run(guest, "xxd -p /tmp/x1", [r"^68656c6c6f0a$"])
    run(guest, "xxd -i /tmp/x1", [r"^unsigned char _tmp_x1\[\] = \{$", r"^  0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x0a$",
                                   r"^unsigned int _tmp_x1_len = 6;$"])
    run(guest, "xxd -s 1 -l 3 /tmp/x1", [r"^00000001: 656c 6c   +ell$"])
    # A dump is about four times its input: /tmp files hold 4 KiB and a shell
    # redirect far less than SED.ELF's 115 KiB dump, so TSORT.ELF goes to /data.
    run(guest, "xxd /boot/TSORT.ELF > /data/x2")
    run(guest, "xxd -r /data/x2 > /data/x3")
    run(guest, "cmp /boot/TSORT.ELF /data/x3")
    guest.send("rm /tmp/x1")
    guest.send("rm /data/x2")
    guest.send("rm /data/x3")
    print("PASS: xxd layout, -p, -i, -s/-l, and a dump of TSORT.ELF reversed back byte for byte.", flush=True)


def check_b2sum(guest):
    """Task 677: b2sum against Python's hashlib.blake2b, lengths and -c."""
    run(guest, "echo hello > /tmp/b1")
    data = b"hello\n"
    run(guest, "b2sum /tmp/b1", [rf"^{hashlib.blake2b(data).hexdigest()}  /tmp/b1$"])
    run(guest, "b2sum -l 256 /tmp/b1", [rf"^{hashlib.blake2b(data, digest_size=32).hexdigest()}  /tmp/b1$"])
    run(guest, "b2sum -l 160 /tmp/b1 > /tmp/b2")
    run(guest, "b2sum -c /tmp/b2", [r"^/tmp/b1: OK$"])
    guest.send("rm /tmp/b1")
    run(guest, "echo changed > /tmp/b1")
    run(guest, "b2sum -c /tmp/b2", [r"^/tmp/b1: FAILED$", r"^b2sum: WARNING: 1 computed checksum did NOT match$"],
        status=1)
    run(guest, "b2sum -l 12 /tmp/b1", [r"^Usage: b2sum"], status=2)
    guest.send("rm /tmp/b1")
    guest.send("rm /tmp/b2")
    print("PASS: b2sum 512, 256 and 160 bits against hashlib, and -c before and after a change.", flush=True)



def check_ukdf(guest):
    """Task 678: ukdf PBKDF2-HMAC-SHA-256 and scrypt against RFC 7914 and Python's hashlib."""
    run(guest, "ukdf pbkdf2 passwd salt 1 64",
        [r"^55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
         r"49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783$"])
    run(guest, "ukdf pbkdf2 Password NaCl 80000 64",
        [r"^4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56"
         r"a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d$"], timeout=180)
    # BYTES defaults to 32.
    run(guest, "ukdf pbkdf2 OurOS qemu 1000", [rf"^{hashlib.pbkdf2_hmac('sha256', b'OurOS', b'qemu', 1000).hex()}$"])
    run(guest, "ukdf scrypt '' '' 16 1 1 64",
        [r"^77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442"
         r"fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906$"])
    run(guest, "ukdf scrypt password NaCl 1024 8 16 64",
        [r"^fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b373162"
         r"2eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640$"], timeout=180)
    want = hashlib.scrypt(b"OurOS", salt=b"ukdf", n=32, r=2, p=3, dklen=17).hex()
    run(guest, "ukdf scrypt OurOS ukdf 32 2 3 17", [rf"^{want}$"])
    run(guest, "ukdf scrypt a b 24 1 1", [r"^ukdf: N must be a power of two"], status=2)
    run(guest, "ukdf scrypt a b 65536 8 1", [r"^ukdf: scrypt needs more than 32 MiB"], status=1)
    run(guest, "ukdf pbkdf2 a b 0", [r"^Usage: ukdf"], status=2)
    print("PASS: ukdf PBKDF2 and scrypt RFC 7914 vectors, hashlib values, and parameter errors.", flush=True)


def check_uhmac(guest):
    """Task 679: uhmac HMAC-SHA-256/512 (RFC 4231) and HKDF (RFC 5869, and SHA-512 from Python's hmac)."""
    run(guest, "printf 'Hi There' > /tmp/h1")
    run(guest, "uhmac -x 0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b /tmp/h1",
        [r"^b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7  /tmp/h1$"])
    run(guest, "cat /tmp/h1 | uhmac -a sha512 -x 0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b",
        [r"^87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cde"
         r"daa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854  -$"])
    run(guest, "printf 'what do ya want for nothing?' > /tmp/h2")
    run(guest, "uhmac -k Jefe /tmp/h2",
        [r"^5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843  /tmp/h2$"])
    run(guest, "uhmac -a sha512 -k Jefe /tmp/h2",
        [r"^164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea250554"
         r"9758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737  /tmp/h2$"])
    ikm = "0b" * 22
    run(guest, f"uhmac hkdf {ikm} 000102030405060708090a0b0c f0f1f2f3f4f5f6f7f8f9 42",
        [r"^3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865$"])
    run(guest, f"uhmac hkdf {ikm} '' '' 42",
        [r"^8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8$"])
    run(guest, f"uhmac hkdf -a sha512 {ikm} '' '' 100",
        [r"^f5fa02b18298a72a8c23898a8703472c6eb179dc204c03425c970e3b164bf90fff22d04836d0e2343bacc4e7cb6045fa"
         r"aa698e0e3b3eb91331306def1db8319e8a699b5ee45ab993847dc4df75bde023692c8c0710a67a55123f10a8b2d8327f"
         r"9eb138da$"])
    run(guest, "uhmac hkdf 00 '' '' 8161", [r"^uhmac: BYTES must be 1 to 8160 for this hash$"], status=2)
    run(guest, "uhmac -x 0g /tmp/h1", [r"^uhmac: HEXKEY must be hex$"], status=2)
    run(guest, "uhmac /tmp/h1", [r"^Usage: uhmac"], status=2)
    guest.send("rm /tmp/h1")
    guest.send("rm /tmp/h2")
    print("PASS: uhmac RFC 4231 HMAC-SHA-256/512, RFC 5869 HKDF, HKDF-SHA-512 and argument errors.", flush=True)


def check_ushamir(guest):
    """Task 680: ushamir split and combine. Python combines the guest's shares
    independently; any K shares recover the secret and K-1 give another value."""
    def mul(a, b):
        product = 0
        while b:
            product ^= a if b & 1 else 0
            a = (a << 1) ^ (0x11B if a & 0x80 else 0)
            b >>= 1
        return product

    def combine(shares):
        secret = bytearray(len(shares[0][1]))
        for i, (xi, yi) in enumerate(shares):
            basis = 1
            for j, (xj, _) in enumerate(shares):
                if j != i:
                    inverse = next(v for v in range(1, 256) if mul(xj ^ xi, v) == 1)
                    basis = mul(basis, mul(xj, inverse))
            for b, value in enumerate(yi):
                secret[b] ^= mul(basis, value)
        return bytes(secret)

    run(guest, "echo 'attack at dawn' > /tmp/s1")
    lines = output_lines(guest, "ushamir split 3 5 /tmp/s1")
    shares = []
    for i, line in enumerate(lines):
        x, _, hex_text = line.partition("-")
        if x != str(i + 1) or len(hex_text) != 30:
            raise RuntimeError(f"ushamir share {i + 1} is {line!r}")
        shares.append((i + 1, bytes.fromhex(hex_text)))
    if len(shares) != 5:
        raise RuntimeError(f"ushamir split printed {len(shares)} shares")
    for chosen in ((0, 1, 2), (0, 2, 4), (1, 3, 4), (0, 1, 2, 3, 4)):
        if combine([shares[i] for i in chosen]) != b"attack at dawn\n":
            raise RuntimeError(f"Python could not combine ushamir shares {chosen}")
    write(guest, "/tmp/s2", [lines[0], lines[2], lines[4]])
    run(guest, "ushamir combine /tmp/s2", [r"^attack at dawn$"])
    run(guest, "cat /tmp/s2 | ushamir combine", [r"^attack at dawn$"])
    write(guest, "/tmp/s3", [lines[1], lines[3]])
    run(guest, "ushamir combine /tmp/s3 > /tmp/s4")
    run(guest, "cmp /tmp/s1 /tmp/s4", status=1)
    write(guest, "/tmp/s5", [lines[0], lines[0], lines[1]])
    run(guest, "ushamir combine /tmp/s5", [r"^ushamir: share 1 appears twice$"], status=1)
    write(guest, "/tmp/s6", ["0-00"])
    run(guest, "ushamir combine /tmp/s6", [r"^ushamir: line 1: not a share$"], status=1)
    run(guest, "ushamir split 1 5 /tmp/s1", [r"^ushamir: K must be at least 2 and at most N$"], status=2)
    run(guest, "ushamir split 6 5 /tmp/s1", [r"^ushamir: K must be at least 2 and at most N$"], status=2)
    for i in range(1, 7):
        guest.send(f"rm /tmp/s{i}")
    print("PASS: ushamir 3-of-5 shares combined by Python and the guest, 2 shares differ, and errors.", flush=True)


def check_bech32(guest):
    """Task 696: bech32 against BIP-173 and BIP-350 vectors, and Base58Check."""
    run(guest, "bech32 decode A12UEL5L", [r"^bech32 a$"])
    run(guest, "bech32 decode a1lqfn3a", [r"^bech32m a$"])
    # The data part "qpzry9x8gf2tvdw0s3jn54khce6mua7l" is the values 0 to 31 in order.
    data = int("".join(f"{v:05b}" for v in range(32)), 2).to_bytes(20, "big").hex()
    run(guest, "bech32 decode abcdef1qpzry9x8gf2tvdw0s3jn54khce6mua7lmqqqxw", [rf"^bech32 abcdef {data}$"])
    run(guest, "bech32 decode A1G7SGD8", [r"^bech32: invalid Bech32 or Bech32m string$"], status=1)
    run(guest, "bech32 address bc BC1QW508D6QEJXTDG4Y5R3ZARVARY0C5XW7KV8F3T4",
        [r"^0014751e76e8199196d454941c45d1b3a323f1433bd6$"])
    run(guest, "bech32 address bc bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqzk5jj0",
        [r"^512079be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798$"])
    # Bech32 where BIP-350 requires Bech32m, and the wrong network.
    run(guest, "bech32 address bc bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqh2y7hd",
        [r"^bech32: invalid segwit address$"], status=1)
    run(guest, "bech32 address tb BC1QW508D6QEJXTDG4Y5R3ZARVARY0C5XW7KV8F3T4",
        [r"^bech32: invalid segwit address$"], status=1)
    run(guest, "bech32 segwit bc 0 751e76e8199196d454941c45d1b3a323f1433bd6",
        [r"^bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4$"])
    run(guest, "bech32 segwit bc 1 79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798",
        [r"^bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqzk5jj0$"])
    # Base58 (Bitcoin Core's vectors) and Base58Check (the genesis block address).
    run(guest, "bech32 b58 626262", [r"^a3gV$"])
    run(guest, "bech32 unb58 3SEo3LWLoPntC", [r"^bf4f89001e670274dd$"])
    run(guest, "bech32 b58check 0062e907b15cbf27d5425399ebf6f0fb50ebb88f18", [r"^1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa$"])
    run(guest, "bech32 unb58check 1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", [r"^0062e907b15cbf27d5425399ebf6f0fb50ebb88f18$"])
    run(guest, "bech32 unb58check 1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNb",
        [r"^bech32: invalid Base58Check string or checksum$"], status=1)
    print("PASS: bech32 BIP-173/350 strings and addresses, segwit encoding, Base58 and Base58Check.", flush=True)


def check_qprint(guest):
    """Task 698: qprint against Python's quopri, and a binary round trip."""
    import quopri
    run(guest, "echo 'a=b tail ' > /tmp/q1")
    want = quopri.encodestring(b"a=b tail \n").decode()          # "a=3Db tail=20"
    run(guest, "qprint /tmp/q1", ["^" + want.rstrip("\n") + "$"])
    line = "x" * 100
    run(guest, f"echo {line} > /tmp/q2")
    want = quopri.encodestring(line.encode() + b"\n").decode().splitlines()  # a soft break at 76
    run(guest, "qprint /tmp/q2", [f"^{want[0]}$", f"^{want[1]}$"])
    tabs = quopri.encodestring(b"a=b tail \n", quotetabs=True).decode().rstrip("\n")  # "a=3Db=20tail=20"
    run(guest, "qprint -t /tmp/q1", ["^" + tabs + "$"])
    header = quopri.encodestring(b"a=b tail \n", header=True).decode().rstrip("\n")  # "a=3Db_tail_"
    run(guest, "qprint -H /tmp/q1", ["^" + header + "$"])
    # Decoding: escapes in either case, a soft break, and "=" before other text kept.
    write(guest, "/tmp/q4", ["'Hello=20World=21 =4f=4B'", "'soft='", "'break =G1'"])
    run(guest, "qprint -d /tmp/q4", [r"^Hello World! OK$", r"^softbreak =G1$"])
    # Binary data encodes line ends too and decodes back byte for byte.
    run(guest, "qprint -b /boot/TSORT.ELF > /data/q5")
    run(guest, "qprint -d /data/q5 > /data/q6")
    run(guest, "cmp /boot/TSORT.ELF /data/q6")
    for name in ("/tmp/q1", "/tmp/q2", "/tmp/q4", "/data/q5", "/data/q6"):
        guest.send(f"rm {name}")
    print("PASS: qprint matches quopri (-t, -H, soft breaks) and round-trips TSORT.ELF with -b.", flush=True)


def check_uuencode(guest):
    """Task 697: uuencode and uudecode against Python's binascii, and round trips."""
    import binascii
    data = b"hello\n"
    run(guest, "echo hello > /tmp/u1")
    want = ["begin 644 u1", binascii.b2a_uu(data, backtick=True).decode().rstrip("\n"), "`", "end"]
    got = output_lines(guest, "uuencode /tmp/u1 u1")
    if got != want:
        raise RuntimeError(f"uuencode: {got!r}, expected {want!r}")
    want = ["begin-base64 644 u1", binascii.b2a_base64(data).decode().rstrip("\n"), "===="]
    got = output_lines(guest, "uuencode -m /tmp/u1 u1")
    if got != want:
        raise RuntimeError(f"uuencode -m: {got!r}, expected {want!r}")
    # Standard input, -p to standard output, and -o.
    run(guest, "cat /tmp/u1 | uuencode name", [r"^begin 644 name$", r"^`$", r"^end$"])
    run(guest, "uuencode /tmp/u1 name > /tmp/u2")
    run(guest, "uudecode -p /tmp/u2", [r"^hello$"])
    run(guest, "uudecode -o /tmp/u3 /tmp/u2")
    run(guest, "cmp /tmp/u1 /tmp/u3")
    # A binary file both ways, each decoded to the name in its begin line.
    run(guest, "uuencode /boot/TSORT.ELF /data/u5 > /data/u4")
    run(guest, "uudecode /data/u4")
    run(guest, "cmp /boot/TSORT.ELF /data/u5")
    run(guest, "uuencode -m /boot/TSORT.ELF /data/u7 > /data/u6")
    run(guest, "uudecode < /data/u6")
    run(guest, "cmp /boot/TSORT.ELF /data/u7")
    # A changed character and a missing end line are refused.
    run(guest, "echo begin 644 /tmp/u8 > /tmp/u9")
    run(guest, "echo '#86)~' >> /tmp/u9")
    run(guest, "uudecode /tmp/u9", [r"^uudecode: line 2: bad character$"], status=1)
    run(guest, "uudecode /tmp/u1", [r"^uudecode: line 1: no begin line$"], status=1)
    for name in ("/tmp/u1", "/tmp/u2", "/tmp/u3", "/tmp/u8", "/tmp/u9", "/data/u4", "/data/u5", "/data/u6", "/data/u7"):
        guest.send(f"rm {name}")
    print("PASS: uuencode matches binascii in both forms; uudecode round-trips TSORT.ELF both ways.", flush=True)


def check_uihex(guest):
    """Task 699: uihex on Wikipedia's Intel HEX example, S-records and round trips."""
    wiki = [":10010000214601360121470136007EFE09D2190140", ":100110002146017E17C20001FF5F16002148011928",
            ":10012000194E79234623965778239EDA3F01B2CAA7", ":100130003F0156702B5E712B722B732146013421C7",
            ":00000001FF"]
    write(guest, "/tmp/h1", wiki)
    # To binary and back: the same records.
    run(guest, "uihex -b /tmp/h1 > /tmp/h2")
    got = output_lines(guest, "uihex -B -a 0x100 /tmp/h2")
    if got != wiki:
        raise RuntimeError(f"uihex -B: {got!r}, expected {wiki!r}")
    # S-records of the same data, checksums computed here.
    def srec(kind, address, width, data):
        body = bytes([width + len(data) + 1]) + address.to_bytes(width, "big") + data
        return f"S{kind}" + (body + bytes([255 - (sum(body) & 255)])).hex().upper()
    data = b"".join(bytes.fromhex(line[9:-2]) for line in wiki[:4])
    want = [srec(0, 0, 2, b"")] + [srec(1, 0x100 + at, 2, data[at:at + 16]) for at in range(0, 64, 16)]
    want += [srec(5, 4, 2, b""), srec(9, 0, 2, b"")]
    got = output_lines(guest, "uihex -s /tmp/h1")
    if got != want:
        raise RuntimeError(f"uihex -s: {got!r}, expected {want!r}")
    # A binary at 0x8000000 through Intel HEX and S3 records back to itself.
    run(guest, "uihex -B -a 0x8000000 /boot/TSORT.ELF > /data/h3")
    run(guest, "uihex -s -r 32 /data/h3 > /data/h4")
    run(guest, "uihex -b /data/h4 > /data/h5")
    run(guest, "cmp /boot/TSORT.ELF /data/h5")
    # A changed checksum and a missing end record are refused.
    run(guest, "echo :10010000214601360121470136007EFE09D2190141 > /tmp/h6")
    run(guest, "uihex -b /tmp/h6", [r"^uihex: line 1: bad checksum$"], status=1)
    write(guest, "/tmp/h7", [wiki[0]])
    run(guest, "uihex -b /tmp/h7", [r"^uihex: line 1: no end record$"], status=1)
    for name in ("/tmp/h1", "/tmp/h2", "/data/h3", "/data/h4", "/data/h5", "/tmp/h6", "/tmp/h7"):
        guest.send(f"rm {name}")
    print("PASS: uihex on Wikipedia's example, S-records, TSORT.ELF round trip, refused checksums.", flush=True)


def check_primes(guest):
    """Task 701: primes against known values of pi(x) and primes near 2^32 and 2^64."""
    run(guest, "primes 0 30", [rf"^{p}$" for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29)])
    # pi(10^5) = 9592 through a pipe, and pi(10^7) = 664579 counted by -c.
    run(guest, "primes 0 100001 | wc -l", [r"^9592$"])
    run(guest, "primes -c 0 10000001", [r"^664579$"], timeout=120)
    # 2^32 - 5 and 2^32 + 15; STOP is not included.
    run(guest, "primes 4294967280 4294967311", [r"^4294967291$"])
    run(guest, "primes 4294967280 4294967312", [r"^4294967291$", r"^4294967311$"])
    # The last primes below 2^64 (2^64 less 95, 83 and 59), STOP left out.
    run(guest, "primes 18446744073709551500",
        [r"^18446744073709551521$", r"^18446744073709551533$", r"^18446744073709551557$"])
    # START from standard input, hex, and gaps.
    run(guest, "echo 18446744073709551550 > /tmp/p1")
    run(guest, "primes < /tmp/p1", [r"^18446744073709551557$"])
    run(guest, "primes -h -d 10 30", [r"^b$", r"^d \(2\)$", r"^11 \(4\)$", r"^13 \(2\)$", r"^17 \(4\)$", r"^1d \(6\)$"])
    run(guest, "primes 30 10", [r"^primes: start value must be less than stop value$"], status=1)
    guest.send("rm /tmp/p1")
    print("PASS: primes, pi(10^5) and pi(10^7), primes around 2^32 and below 2^64, -h -d and stdin.", flush=True)


def check_crcsum(guest):
    """Task 700: crcsum, every catalogue variant's check value, zlib.crc32, a custom model and stdin."""
    catalogue = {"CRC-8/SMBUS": "f4", "CRC-8/MAXIM-DOW": "a1", "CRC-8/AUTOSAR": "df", "CRC-8/BLUETOOTH": "26",
                 "CRC-8/ROHC": "d0", "CRC-16/ARC": "bb3d", "CRC-16/IBM-3740": "29b1", "CRC-16/XMODEM": "31c3",
                 "CRC-16/KERMIT": "2189", "CRC-16/MODBUS": "4b37", "CRC-16/IBM-SDLC": "906e", "CRC-16/USB": "b4c8",
                 "CRC-32/ISO-HDLC": "cbf43926", "CRC-32/BZIP2": "fc891918", "CRC-32/ISCSI": "e3069283",
                 "CRC-32/CKSUM": "765e7680", "CRC-32/MPEG-2": "0376e6e7", "CRC-64/ECMA-182": "6c40df5f0b497347",
                 "CRC-64/XZ": "995dc9bbdf1939fa", "CRC-64/GO-ISO": "b90956c775a41001"}
    run(guest, "printf '123456789' > /tmp/k1")
    run(guest, "crcsum -t", [rf"^{name}: OK$" for name in catalogue] +
        [r"^crcsum: all 20 variants give their check values$"])
    for name, check in catalogue.items():
        run(guest, f"crcsum -a {name} /tmp/k1", [rf"^{check}  /tmp/k1$"])
    run(guest, "echo hello > /tmp/k2")
    run(guest, "crcsum /tmp/k2 /tmp/k1", [rf"^{zlib.crc32(b'hello' + bytes([10])):08x}  /tmp/k2$", r"^cbf43926  /tmp/k1$"])
    run(guest, "cat /tmp/k1 | crcsum -a crc-32c", [r"^e3069283  -$"])
    # CRC-5/USB and CRC-24/OPENPGP from the catalogue, as custom models.
    run(guest, "crcsum -m 5,05,1f,1,1,1f /tmp/k1", [r"^19  /tmp/k1$"])
    run(guest, "crcsum -m 24,864cfb,b704ce,0,0,0 /tmp/k1", [r"^21cf02  /tmp/k1$"])
    run(guest, "crcsum -l", [r"^CRC-8/SMBUS width=8 poly=0x07 init=0x00 refin=false refout=false xorout=0x00 check=0xf4$"])
    run(guest, "crcsum -a CRC-9/NONE /tmp/k1", [r"^crcsum: unknown CRC CRC-9/NONE"], status=2)
    run(guest, "crcsum -m 65,1,0,0,0,0 /tmp/k1", [r"^crcsum: -m needs"], status=2)
    guest.send("rm /tmp/k1")
    guest.send("rm /tmp/k2")
    print("PASS: crcsum 20 catalogue check values, -t, zlib.crc32, CRC-5 and CRC-24 models, stdin, errors.", flush=True)


def check_ucert(guest):
    """Task 681: ucert on PEM, DER and standard input, against OpenSSL 3.5.9's own lines."""
    pem = [
        "-----BEGIN CERTIFICATE-----",
        "MIIB+TCCAaugAwIBAgIBADAFBgMrZXAwbjETMBEGCgmSJomT8ixkARkWA29yZzEX",
        "MBUGCgmSJomT8ixkARkWB2V4YW1wbGUxHzANBgNVBAsMBkN1cnZlczAOBgNVBAMM",
        "B0Vkd2FyZHMxHTAbBgkqhkiG9w0BCQEWDmVkQGV4YW1wbGUub3JnMB4XDTI3MDEw",
        "MTEyNTgwNloXDTI3MDEzMTEyNTgwNlowbjETMBEGCgmSJomT8ixkARkWA29yZzEX",
        "MBUGCgmSJomT8ixkARkWB2V4YW1wbGUxHzANBgNVBAsMBkN1cnZlczAOBgNVBAMM",
        "B0Vkd2FyZHMxHTAbBgkqhkiG9w0BCQEWDmVkQGV4YW1wbGUub3JnMCowBQYDK2Vw",
        "AyEABfoTK3q58HLi83LXFVj5jVF+aqUXpKXK5dwUa/ndCtSjbjBsMB0GA1UdDgQW",
        "BBSkeIJg4S/XJpzfXFYq40WN0waQhDAfBgNVHSMEGDAWgBSkeIJg4S/XJpzfXFYq",
        "40WN0waQhDAPBgNVHRMBAf8EBTADAQH/MBkGA1UdEQQSMBCCDmVkLmV4YW1wbGUu",
        "b3JnMAUGAytlcANBAAKwnHRt4d8KjnJWol/J+NimJyxRlfEAmHSUDrTuwkXFDPAG",
        "uAf9d2cV9RkGLEFd+O7PWeoaAMZrjiMjNfB9QwM=",
        "-----END CERTIFICATE-----",
    ]
    expected = [
        "Certificate:",
        "    Data:",
        "        Version: 3 (0x2)",
        "        Serial Number: 0 (0x0)",
        "        Signature Algorithm: ED25519",
        "        Issuer: DC=org, DC=example, OU=Curves + CN=Edwards, emailAddress=ed@example.org",
        "        Validity",
        "            Not Before: Jan  1 12:58:06 2027 GMT",
        "            Not After : Jan 31 12:58:06 2027 GMT",
        "        Subject: DC=org, DC=example, OU=Curves + CN=Edwards, emailAddress=ed@example.org",
        "        Subject Public Key Info:",
        "            Public Key Algorithm: ED25519",
        "                ED25519 Public-Key:",
        "        X509v3 extensions:",
        "            X509v3 Basic Constraints: critical",
        "                CA:TRUE",
        "            X509v3 Subject Alternative Name: ",
        "                DNS:ed.example.org",
        "sha256 Fingerprint=E5:D3:5D:3C:1A:B6:2F:9A:1A:43:B7:2E:11:2F:9D:85:58:5D:6C:20:8C:A9:F7:F0:12:9E:36:FC:0D:17:74:FC",
    ]
    write(guest, "/tmp/c1", [f"'{line}'" for line in pem])
    got = [line.rstrip() for line in output_lines(guest, "ucert /tmp/c1")]
    if got != [line.rstrip() for line in expected]:
        raise RuntimeError(f"ucert printed {got}")
    # The same certificate as DER, from a file and from standard input.
    write(guest, "/tmp/c2", [f"'{line}'" for line in pem[1:-1]])
    run(guest, "base64 -d /tmp/c2 > /tmp/c3")
    run(guest, "ucert /tmp/c3", [r"^Certificate:$", rf"^{expected[-1]}$"])
    run(guest, "cat /tmp/c1 | ucert", [r"^        Serial Number: 0 \(0x0\)$", rf"^{expected[-1]}$"])
    run(guest, "ucert /tmp/c2", [r"^ucert: /tmp/c2: not an X\.509 certificate$"], status=1)
    run(guest, "ucert /tmp/none", [r"^ucert: /tmp/none: cannot open$"], status=1)
    for i in range(1, 4):
        guest.send(f"rm /tmp/c{i}")
    print("PASS: ucert fields match OpenSSL for an Ed25519 certificate as PEM, DER and stdin; errors.", flush=True)


def check_usudoku(guest):
    """Task 702: usudoku solves known puzzles and tells unique from not unique.

    Solutions come from an independent exact-cover solver (Python). The
    output of a solve reads back as puzzles, so -c checks it."""
    write(guest, "/tmp/s1", [
        "'53..7....6..195....98....6.8...6...34..8.3..17...2...6.6....28....419..5....8..79'",
        "'8..........36......7..9.2...5...7.......457.....1...3...1....68..85...1..9....4..'",
    ])
    wikipedia = "534678912672195348198342567859761423426853791713924856961537284287419635345286179"
    inkala = "812753649943682175675491283154237896369845721287169534521974368438526917796318452"
    run(guest, "usudoku /tmp/s1", [rf"^{wikipedia}$", r"^# unique$", rf"^{inkala}$", r"^# unique$"])
    run(guest, "usudoku -p /tmp/s1", [r"^5 3 4 \| 6 7 8 \| 9 1 2$", r"^6 7 2 \| 1 9 5 \| 3 4 8$",
                                      r"^1 9 8 \| 3 4 2 \| 5 6 7$", r"^------\+-------\+------$",
                                      r"^3 4 5 \| 2 8 6 \| 1 7 9$", r"^# unique$", r"^8 1 2 \| 7 5 3 \| 6 4 9$"])
    run(guest, "cat /tmp/s1 | usudoku", [rf"^{wikipedia}$", r"^# unique$", rf"^{inkala}$", r"^# unique$"])
    # A printed grid reads back: check the pretty solutions.
    run(guest, "usudoku -p /tmp/s1 > /tmp/s2")
    run(guest, "usudoku -c /tmp/s2", [r"^valid$", r"^valid$"])
    run(guest, "usudoku -c /tmp/s1", [r"^incomplete: 51 empty cells$", r"^incomplete: 60 empty cells$"], status=1)
    # An empty grid has many solutions; Norvig's "impossible" puzzle has none.
    write(guest, "/tmp/s3", ["'" + "0" * 81 + "'",
                             "'.....5.8....6.1.43..........1.5........1.6...3.......553.....61........4.........'",
                             "'55" + "." * 79 + "'"])
    run(guest, "usudoku /tmp/s3", [r"^\d{81}$", r"^# not unique$", r"^# no solution$",
                                   r"^# no solution: row 1 has two 5s$"], status=1)
    run(guest, "usudoku -c /tmp/s3", [r"^incomplete: 81 empty cells$", r"^incomplete: 64 empty cells$",
                                      r"^invalid: row 1 has two 5s$"], status=1)
    run(guest, "echo 12x > /tmp/s4")
    run(guest, "usudoku /tmp/s4", [r"^usudoku: line 1: unexpected character 0x78$"], status=2)
    run(guest, "echo 123 > /tmp/s5")
    run(guest, "usudoku /tmp/s5", [r"^usudoku: incomplete puzzle at the end$"], status=2)
    run(guest, "usudoku -x", [r"^Usage: usudoku \[-c\] \[-p\] \[FILE\]$"], status=2)
    for path in ("/tmp/s1", "/tmp/s2", "/tmp/s3", "/tmp/s4", "/tmp/s5"):
        guest.send(f"rm {path}")
    print("PASS: usudoku solves known puzzles, tells unique, several and no solutions apart, and checks grids.",
          flush=True)


def check_ugraph(guest):
    """Task 703: ugraph on CLRS figure 24.6 (Dijkstra) and figure 23.4 (Kruskal, weight 37)."""
    write(guest, "/tmp/u1", ["'s t 10'", "'s y 5'", "'t x 1'", "'t y 2'", "'y t 3'", "'y x 9'", "'y z 2'",
                             "'x z 4'", "'z x 6'", "'z s 7'"])
    run(guest, "ugraph -d path /tmp/u1 s", [r"^s 0$", r"^t 8$", r"^y 5$", r"^x 9$", r"^z 7$"])
    run(guest, "ugraph -d path /tmp/u1 s x", [r"^s y t x$", r"^distance 9$"])
    # Undirected, t and x come closer: s-y-t is 7, then x is 8.
    run(guest, "ugraph path /tmp/u1 s", [r"^s 0$", r"^t 7$", r"^y 5$", r"^x 8$", r"^z 7$"])
    run(guest, "ugraph -d cycle /tmp/u1", [r"^x z x$"])
    write(guest, "/tmp/u2", ["'a b 4'", "'a h 8'", "'b c 8'", "'b h 11'", "'c d 7'", "'c f 4'", "'c i 2'",
                             "'d e 9'", "'d f 14'", "'e f 10'", "'f g 2'", "'g h 1'", "'g i 6'", "'h i 7'"])
    run(guest, "ugraph mst /tmp/u2", [r"^g h 1$", r"^c i 2$", r"^f g 2$", r"^a b 4$", r"^c f 4$", r"^c d 7$",
                                      r"^a h 8$", r"^d e 9$", r"^total 37$", r"^trees 1$"])
    run(guest, "cat /tmp/u2 | ugraph mst -", [r"^total 37$", r"^trees 1$"])
    run(guest, "ugraph cycle /tmp/u2", [r"^c d e f c$"])
    write(guest, "/tmp/u3", ["'a b'", "c", "'d e'", "'b f'"])
    run(guest, "ugraph comp /tmp/u3", [r"^a b f$", r"^c$", r"^d e$"])
    run(guest, "ugraph cycle /tmp/u3", [r"^no cycle$"], status=1)
    run(guest, "ugraph path /tmp/u3 a", [r"^a 0$", r"^b 1$", r"^c unreachable$", r"^f 2$"])
    run(guest, "ugraph -d path /tmp/u3 c a", [r"^ugraph: no path from c to a$"], status=1)
    run(guest, "ugraph path /tmp/u1 q", [r"^ugraph: no node q$"], status=2)
    run(guest, "echo 'a b -1' > /tmp/u4")
    run(guest, "ugraph path /tmp/u4 a", [r"^ugraph: a negative edge weight"], status=2)
    run(guest, "ugraph mst /tmp/u4", [r"^a b -1$", r"^total -1$"])
    run(guest, "echo 'a b c d' > /tmp/u5")
    run(guest, "ugraph mst /tmp/u5", [r"^ugraph: line 1: expected FROM TO \[WEIGHT\]$"], status=2)
    run(guest, "ugraph path /tmp/u1", [r"^Usage: ugraph "], status=2)
    for path in ("/tmp/u1", "/tmp/u2", "/tmp/u3", "/tmp/u4", "/tmp/u5"):
        guest.send(f"rm {path}")
    print("PASS: ugraph shortest paths, spanning forest, components and cycles on the CLRS examples.", flush=True)


def check_uhuff(guest):
    """Task 704: uhuff statistics against Python, and exact round trips of text and of TSORT.ELF."""
    import collections
    import heapq
    import math
    text = b"hello world, hello huffman\n"
    run(guest, "echo 'hello world, hello huffman' > /tmp/h1")
    counts = collections.Counter(text)
    entropy = -sum(c / len(text) * math.log2(c / len(text)) for c in counts.values())
    weights = list(counts.values())
    heapq.heapify(weights)
    cost = 0
    while len(weights) > 1:
        merged = heapq.heappop(weights) + heapq.heappop(weights)
        cost += merged
        heapq.heappush(weights, merged)
    run(guest, "uhuff -s /tmp/h1", [rf"^bytes {len(text)}$", rf"^symbols {len(counts)}$",
                                    rf"^entropy {entropy:.3f} bits per byte$",
                                    rf"^code {cost / len(text):.3f} bits per byte$", r"^compressed 50 bytes$"])
    run(guest, "uhuff /tmp/h1 /tmp/h2")
    run(guest, "uhuff -t /tmp/h2", [r"^/tmp/h2: OK$"])
    run(guest, "uhuff -d /tmp/h2 /tmp/h3")
    run(guest, "cmp /tmp/h1 /tmp/h3")
    run(guest, "cat /tmp/h2 | uhuff -d -", [r"^hello world, hello huffman$"])
    run(guest, "uhuff -t /tmp/h1", [r"^uhuff: /tmp/h1: not a uhuff file$"], status=1)
    run(guest, "uhuff -", [r"^uhuff: compression reads FILE twice"], status=2)
    run(guest, "uhuff -x /tmp/h1", [r"^Usage: uhuff \[-d \| -t \| -s\] FILE \[OUT\]$"], status=2)
    # A binary file, through /data, back byte for byte.
    run(guest, "uhuff /boot/TSORT.ELF /data/h4")
    run(guest, "uhuff -d /data/h4 /data/h5")
    run(guest, "cmp /boot/TSORT.ELF /data/h5")
    for path in ("/tmp/h1", "/tmp/h2", "/tmp/h3", "/data/h4", "/data/h5"):
        guest.send(f"rm {path}")
    print("PASS: uhuff entropy and code length match Python, and text and TSORT.ELF round-trip exactly.", flush=True)


def check_rgrep(guest):
    """Task 707: rgrep over a small tree. Directory order is the file system's,
    so outputs over several files go through sort. Globs are quoted for the shell."""
    guest.send("mkdir /tmp/r7")
    guest.send("mkdir /tmp/r7/sub")
    write(guest, "/tmp/r7/main.c", ["'int main(void)'", "'return 0; // TODO'"])
    write(guest, "/tmp/r7/sub/util.h", ["'LIMIT 10'", "'int limit(void);'"])
    write(guest, "/tmp/r7/sub/notes.txt", ["'todo: write docs'", "'Nothing else'"])
    write(guest, "/tmp/r7/sub/x.c", ["'static int hidden = 0;'", "'TODO later'"])
    run(guest, "rgrep -n TODO /tmp/r7 | sort", [r"^/tmp/r7/main\.c:2:return 0; // TODO$",
                                                r"^/tmp/r7/sub/x\.c:2:TODO later$"])
    run(guest, "rgrep -il todo /tmp/r7 | sort", [r"^/tmp/r7/main\.c$", r"^/tmp/r7/sub/notes\.txt$",
                                                 r"^/tmp/r7/sub/x\.c$"])
    run(guest, "rgrep -c TODO /tmp/r7 | sort", [r"^/tmp/r7/main\.c:1$", r"^/tmp/r7/sub/notes\.txt:0$",
                                                r"^/tmp/r7/sub/util\.h:0$", r"^/tmp/r7/sub/x\.c:1$"])
    run(guest, "rgrep '--include=*.c' int /tmp/r7 | sort", [r"^/tmp/r7/main\.c:int main\(void\)$",
                                                            r"^/tmp/r7/sub/x\.c:static int hidden = 0;$"])
    run(guest, "rgrep -E -in '--include=*.h' 'limit|todo' /tmp/r7", [r"^/tmp/r7/sub/util\.h:1:LIMIT 10$",
                                                                     r"^/tmp/r7/sub/util\.h:2:int limit\(void\);$"])
    run(guest, "rgrep -v -c . /tmp/r7/main.c", [r"^/tmp/r7/main\.c:0$"], status=1)
    # Without -E, | is an ordinary character.
    run(guest, "rgrep 'limit|todo' /tmp/r7", status=1)
    run(guest, "rgrep zzz /tmp/r7", status=1)
    run(guest, r"rgrep 'a\\(' /tmp/r7", [r"^rgrep: unmatched \( or \\\($"], status=2)
    run(guest, "rgrep TODO /tmp/r7/missing", [r"^rgrep: /tmp/r7/missing: path unavailable$"], status=2)
    # An ELF file has a NUL byte in its first 512 bytes: skipped as binary.
    run(guest, "rgrep -c ELF /boot/TSORT.ELF", status=1)
    run(guest, "rgrep -x TODO", [r"^Usage: rgrep "], status=2)
    # With no PATH, the current directory, printed without "./".
    guest.send("cd /tmp/r7")
    run(guest, "rgrep -l hidden", [r"^sub/x\.c$"])
    guest.send("cd /")
    for path in ("/tmp/r7/main.c", "/tmp/r7/sub/util.h", "/tmp/r7/sub/notes.txt", "/tmp/r7/sub/x.c"):
        guest.send(f"rm {path}")
    guest.send("rmdir /tmp/r7/sub")
    guest.send("rmdir /tmp/r7")
    print("PASS: rgrep -n -l -c -i -v -E, --include globs, binary skipping and error statuses over a tree.", flush=True)


def check_tree(guest):
    """Task 708: tree's layout, -L, -a, -d, -s, the summary line and errors."""
    for i, path in enumerate(("/tmp/t", "/tmp/t/sub", "/tmp/t/sub/deep")):
        guest.expect(f"mkdir {path} && echo :t{i}", rf"^:t{i}$")
    run(guest, "echo hello > /tmp/t/a.txt")
    run(guest, "echo x > /tmp/t/sub/b")
    run(guest, "echo h > /tmp/t/.hid")
    run(guest, "tree /tmp/t", [r"^/tmp/t$", r"^\|-- a\.txt$", r"^`-- sub$", r"^    \|-- b$", r"^    `-- deep$",
                               r"^2 directories, 2 files$"])
    run(guest, "tree -L 1 /tmp/t", [r"^\|-- a\.txt$", r"^`-- sub$", r"^1 directory, 1 file$"])
    run(guest, "tree -a -L 1 /tmp/t", [r"^\|-- \.hid$", r"^\|-- a\.txt$", r"^`-- sub$", r"^1 directory, 2 files$"])
    run(guest, "tree -d /tmp/t", [r"^/tmp/t$", r"^`-- sub$", r"^    `-- deep$", r"^2 directories$"])
    run(guest, "tree -s /tmp/t/sub", [r"^\[ +\d+\]  /tmp/t/sub$", r"^\|-- \[          2\]  b$",
                                      r"^`-- \[ +\d+\]  deep$", r"^1 directory, 1 file$"])
    run(guest, "tree /tmp/none", [r"^/tmp/none  \[error opening dir\]$", r"^0 directories, 0 files$"], status=1)
    run(guest, "tree -L 0 /tmp/t", [r"^tree: Invalid level, must be greater than 0\.$"], status=2)
    for name in ("a.txt", "sub/b", ".hid"):
        guest.send(f"rm /tmp/t/{name}")
    for name in ("/tmp/t/sub/deep", "/tmp/t/sub", "/tmp/t"):
        guest.send(f"rmdir {name}")
    print("PASS: tree layout, -L, -a, -d, -s, the summary line and a missing root.", flush=True)


def check_usync(guest):
    """Task 709: usync copies new files, finds a same-size change by SHA-256,
    deletes extras with --delete, changes nothing with -n, and a second run
    copies nothing."""
    guest.expect("mkdir /tmp/s && echo :s1", r"^:s1$")
    guest.expect("mkdir /tmp/s/d && echo :s2", r"^:s2$")
    run(guest, "echo one > /tmp/s/a")
    run(guest, "echo two > /tmp/s/d/b")
    plan = [r"^mkdir \.$", r"^copy a$", r"^mkdir d$", r"^copy d/b$"]
    run(guest, "usync -n /tmp/s /tmp/c", plan + [r"^usync: 2 copied, 0 updated, 0 deleted, 0 unchanged \(dry run\)$"])
    guest.expect("stat /tmp/c || echo absent", r"^absent$")
    run(guest, "usync /tmp/s /tmp/c", plan + [r"^usync: 2 copied, 0 updated, 0 deleted, 0 unchanged$"])
    run(guest, "cmp /tmp/s/d/b /tmp/c/d/b")
    run(guest, "usync /tmp/s /tmp/c", [r"^usync: 0 copied, 0 updated, 0 deleted, 2 unchanged$"])
    guest.send("rm /tmp/s/a")
    run(guest, "echo ONE > /tmp/s/a")
    run(guest, "echo extra > /tmp/c/x")
    run(guest, "usync /tmp/s /tmp/c", [r"^update a$", r"^usync: 0 copied, 1 updated, 0 deleted, 1 unchanged$"])
    guest.expect("cat /tmp/c/a", r"^ONE$")
    guest.expect("cat /tmp/c/x", r"^extra$")
    run(guest, "usync -n --delete /tmp/s /tmp/c",
        [r"^delete x$", r"^usync: 0 copied, 0 updated, 1 deleted, 2 unchanged \(dry run\)$"])
    run(guest, "usync --delete /tmp/s /tmp/c", [r"^delete x$", r"^usync: 0 copied, 0 updated, 1 deleted, 2 unchanged$"])
    guest.expect("stat /tmp/c/x || echo gone", r"^gone$")
    run(guest, "usync /tmp/s /tmp/s/d", [r"^usync: SOURCE and TARGET overlap$"], status=2)
    run(guest, "usync /tmp/none /tmp/c", [r"^usync: /tmp/none: not a directory$"], status=1)
    for name in ("/tmp/s/a", "/tmp/s/d/b", "/tmp/c/a", "/tmp/c/d/b"):
        guest.send(f"rm {name}")
    for name in ("/tmp/s/d", "/tmp/s", "/tmp/c/d", "/tmp/c"):
        guest.send(f"rmdir {name}")
    print("PASS: usync new, changed (same size) and extra files, -n, --delete and an idle second run.", flush=True)


def password_bits(length, sizes):
    """log2 of the passwords of length with at least one of each class (sizes)."""
    import math
    total = sum(sizes)
    count = 0
    for subset in range(1 << len(sizes)):
        removed = sum(s for i, s in enumerate(sizes) if subset & (1 << i))
        count += (-1) ** bin(subset).count("1") * (total - removed) ** length
    return f"{math.log2(count):.1f}"


def check_upwgen(guest):
    """Task 710: passwords with every chosen class, -B, passphrases and
    entropy estimates that match Python's exact count."""
    run(guest, "upwgen", [r"^[A-Za-z0-9]{16}$"])
    lines = output_lines(guest, "upwgen -l 24 -c luds -n 5 -e")
    passwords, entropy = lines[:-1], lines[-1]
    if len(passwords) != 5 or len(set(passwords)) != 5:
        raise RuntimeError(f"upwgen passwords: {lines}")
    for p in passwords:
        if len(p) != 24 or not (any(c.islower() for c in p) and any(c.isupper() for c in p) and
                                any(c.isdigit() for c in p) and any(not c.isalnum() for c in p)):
            raise RuntimeError(f"upwgen password lacks a class: {p!r}")
    if entropy != f"entropy: {password_bits(24, [26, 26, 10, 32])} bits":
        raise RuntimeError(f"upwgen entropy: {entropy!r}")
    run(guest, "upwgen -B -l 40 -n 3", [r"^[^B8G6I1l0OQDS5Z2]{40}$"] * 3)
    run(guest, "upwgen -c d -l 8 -e", [r"^[0-9]{8}$", r"^entropy: 26\.6 bits$"])
    lines = output_lines(guest, "upwgen -p 6 -e")
    if len(lines) != 2 or len(lines[0].split("-")) != 6 or lines[1] != "entropy: 48.0 bits":
        raise RuntimeError(f"upwgen passphrase: {lines}")
    run(guest, "upwgen -p 4 -s .", [r"^[a-z]+\.[a-z]+\.[a-z]+\.[a-z]+$"])
    run(guest, "upwgen -l 3 -c luds", [r"^upwgen: LENGTH must be at least the number of classes$"], status=2)
    run(guest, "upwgen -p 3 -B", [r"^Usage: upwgen"], status=2)
    print("PASS: upwgen classes, -B, passphrases and entropy against Python's exact count.", flush=True)


def check_jfmt(guest):
    """Task 692: jfmt writes what Python's json.dumps writes, and reports
    json.loads's error positions. Expected lines were computed with Python."""
    # A repeated key keeps its first position and takes its last value.
    run(guest, """echo '{"b":[1,-0,1e5],"a":{"x":null},"b":"last"}' > /tmp/jf1""")
    run(guest, "jfmt /tmp/jf1", [r'^\{$', r'^    "b": "last",$', r'^    "a": \{$', r'^        "x": null$',
                                 r'^    \}$', r'^\}$'])
    run(guest, "jfmt -c -s /tmp/jf1", [r'^\{"a":\{"x":null\},"b":"last"\}$'])
    run(guest, "jfmt -q /tmp/jf1")
    # Numbers become Python's repr of the nearest double. The shell reads a
    # backslash as an escape even in single quotes, so \u is written \\u.
    run(guest, r"""echo '[1e5,0.1,1e23,-0.0,1e400,"\\u00e9"]' > /tmp/jf2""")
    run(guest, "jfmt -c /tmp/jf2", [r'^\[100000\.0,0\.1,1e\+23,-0\.0,Infinity,"\\u00e9"\]$'])
    run(guest, """echo '{"k":[1,{"z":2}]}' | jfmt -i 2""", [r'^\{$', r'^  "k": \[$', r'^    1,$', r'^    \{$',
                                                             r'^      "z": 2$', r'^    \}$', r'^  \]$', r'^\}$'])
    run(guest, """echo '{"k":[1,{"z":2}]}' | jfmt -t""", [r'^\{$', r'^\t"k": \[$', r'^\t\t1,$', r'^\t\t\{$',
                                                           r'^\t\t\t"z": 2$', r'^\t\t\}$', r'^\t\]$', r'^\}$'])
    # Errors: json.loads's message, line, column and character offset.
    run(guest, """echo '{"a": [1, 2 3]}' > /tmp/jf3""")
    run(guest, "jfmt /tmp/jf3", [r"^jfmt: Expecting ',' delimiter: line 1 column 13 \(char 12\)$"], status=1)
    write(guest, "/tmp/jf4", ["'{'", """'  "a": 1'""", """'  "b" 2'""", "'}'"])
    run(guest, "jfmt -q /tmp/jf4", [r"^jfmt: Expecting ',' delimiter: line 3 column 3 \(char 13\)$"], status=1)
    run(guest, "jfmt -i x /tmp/jf1", [r"^Usage: jfmt"], status=2)
    for i in range(1, 5):
        guest.send(f"rm /tmp/jf{i}")
    print("PASS: jfmt indent, compact, sorted, tab and repr numbers as json.dumps, and json.loads error positions.",
          flush=True)


def check_units(guest):
    """Task 693: units conversions in exact arithmetic, checked against
    published values (NIST SP 811, Handbook 44, IAU 2012)."""
    run(guest, "units 1 mi km", [r"^1\.609344 km$"])
    run(guest, "units -40 C F", [r"^-40 F$"])
    run(guest, "units 12 kilometres miles", [r"^7\.456454307 miles$"])
    run(guest, "units ly m", [r"^9\.460730473e\+15 m$"])
    run(guest, "units -d 3 1 pc ly", [r"^3\.26 ly$"])
    run(guest, "units 1 GiB B", [r"^1073741824 B$"])
    write(guest, "/tmp/u1", ["'100 F C'", "'1 gal L'", "'1/3 h min'"])
    run(guest, "units < /tmp/u1", [r"^37\.77777778 C$", r"^3\.785411784 L$", r"^20 min$"])
    run(guest, "units 1 m kg", [r"^units: cannot convert m \(length\) to kg \(mass\)$"], status=1)
    run(guest, "units 1 parsnip m", [r"^units: unknown unit 'parsnip'$"], status=1)
    run(guest, "units -l temperature", [r"^K kelvin \(SI prefixes\) = 1 K$", r"^C "])
    guest.send("rm /tmp/u1")
    print("PASS: units length, temperature, data, prefixes, plurals, batch input and errors.", flush=True)


def check_numfmt(guest):
    """Task 694: numfmt against GNU coreutils 9.0 numfmt, whose output for
    these commands was recorded on the host."""
    run(guest, "numfmt --to=si 1000 999999 1536", [r"^1\.0K$", r"^1\.0M$", r"^1\.6K$"])
    run(guest, "numfmt --to=iec-i 1048576", [r"^1\.0Mi$"])
    run(guest, "numfmt --from=iec 1.5K", [r"^1536$"])
    run(guest, "numfmt --from=auto 2Mi", [r"^2097152$"])
    run(guest, "numfmt --to=si --round=down 1999", [r"^1\.9K$"])
    run(guest, "numfmt --to=si --padding=8 --suffix=B 1234", [r"^   1\.3KB$"])
    # A field that starts with blanks keeps its width; the rest of the line stays.
    write(guest, "/tmp/n1", ["'  4096 a.txt'", "'123456789 b.bin'"])
    run(guest, "numfmt --to=iec < /tmp/n1", [r"^  4\.0K a\.txt$", r"^118M b\.bin$"])
    run(guest, "numfmt 12x", [r"^numfmt: invalid suffix in input: '12x'$"], status=2)
    run(guest, "numfmt --round=sideways 5", [r"^numfmt: invalid argument 'sideways' for '--round'$"], status=1)
    guest.send("rm /tmp/n1")
    print("PASS: numfmt SI, IEC and IEC-i both ways, rounding, padding, suffix, fields and errors as GNU.",
          flush=True)


def check_sort_keys(guest):
    """Task 695: sort -n -k -t -f -s and uniq -i -f -s, with the order GNU
    coreutils 9.0 gives in the C locale (recorded on the host)."""
    write(guest, "/tmp/k1", ["'banana 3'", "'apple 10'", "'Cherry 2'", "'apple 2'"])
    run(guest, "sort -k2,2n /tmp/k1", [r"^Cherry 2$", r"^apple 2$", r"^banana 3$", r"^apple 10$"])
    run(guest, "sort -k1,1 -k2,2nr /tmp/k1", [r"^Cherry 2$", r"^apple 10$", r"^apple 2$", r"^banana 3$"])
    run(guest, "sort -f /tmp/k1", [r"^apple 10$", r"^apple 2$", r"^banana 3$", r"^Cherry 2$"])
    write(guest, "/tmp/k2", ["'root:x:0'", "'user:x:1000'", "'bin:x:1'"])
    run(guest, "sort -t: -k3n /tmp/k2", [r"^root:x:0$", r"^bin:x:1$", r"^user:x:1000$"])
    run(guest, "seq 1 12 | sort -nr", [r"^12$", r"^11$", r"^10$", r"^9$"])
    # The old options keep working: byte order, -r and -u.
    run(guest, "sort -r -u /tmp/k1", [r"^banana 3$", r"^apple 2$", r"^apple 10$", r"^Cherry 2$"])
    write(guest, "/tmp/k3", ["'a 1'", "'b 1'", "'A 2'", "'a 2'"])
    run(guest, "uniq -f1 /tmp/k3", [r"^a 1$", r"^A 2$"])
    write(guest, "/tmp/k4", ["Apple", "apple", "APPLE", "banana"])
    run(guest, "uniq -i -c /tmp/k4", [r"^3 Apple$", r"^1 banana$"])
    write(guest, "/tmp/k5", ["x-one", "y-one", "z-two"])
    run(guest, "uniq -s1 -c /tmp/k5", [r"^2 x-one$", r"^1 z-two$"])
    run(guest, "sort -k0 /tmp/k1", [r"^sort: field number is zero$", r"^Usage: sort"], status=2)
    for i in range(1, 6):
        guest.send(f"rm /tmp/k{i}")
    print("PASS: sort numeric, keyed, separated, folded and stable orders, and uniq -i -f -s, as GNU.", flush=True)


def check_ustats(guest):
    """Task 705: ustats against Python's statistics module (values computed
    on the host with Decimal data)."""
    write(guest, "/tmp/st1", ["'3 1 4 1 5'", "'9 2 6 5 3 5'"])
    run(guest, "ustats -p 25,50,75,90 /tmp/st1", [r"^count 11$", r"^sum 44$", r"^min 1$", r"^max 9$", r"^mean 4$",
                                                   r"^median 4$", r"^mode 5$", r"^stdev 2\.366432$",
                                                   r"^variance 5\.6$", r"^pstdev 2\.256304$",
                                                   r"^pvariance 5\.090909$", r"^p25 2$", r"^p50 4$", r"^p75 5$",
                                                   r"^p90 8\.4$"])
    run(guest, "ustats -i -d 2 -p 10,90 /tmp/st1", [r"^stdev 2\.37$", r"^p10 1$", r"^p90 6$"])
    run(guest, "echo 2.5 | ustats", [r"^count 1$", r"^stdev -$", r"^pstdev 0$", r"^p50 -$"])
    run(guest, "echo 1 x 3 | ustats", [r"^ustats: line 1: 'x' is not a number"], status=1)
    guest.send("rm /tmp/st1")
    print("PASS: ustats mean, median, mode, deviations and percentiles as Python's statistics.", flush=True)


def check_utags(guest):
    """Task 687: utags tags a C file written on OurOS, with line numbers and
    with search patterns, from arguments and from a -L list on a pipe."""
    source = ["#define LIMIT 4", "struct point { int x, y; };",
              "typedef int (*compare_fn)(const void *, const void *);",
              "enum color { RED, GREEN };", "static int twice(int v) { return 2 * v; }"]
    write(guest, "/tmp/t.c", [f"'{line}'" for line in source])
    # Sorted by name in byte order, so capitals come first.
    numbered = [("GREEN", 4, "e"), ("LIMIT", 1, "d"), ("RED", 4, "e"), ("color", 4, "g"),
                ("compare_fn", 3, "t"), ("point", 2, "s"), ("twice", 5, "f")]
    header = [r"^!_TAG_FILE_FORMAT\t2\t/extended format; --format=1 will not append ;\" to lines/$",
              r"^!_TAG_FILE_SORTED\t1\t/0=unsorted, 1=sorted, 2=foldcase/$", r"^!_TAG_PROGRAM_NAME\tutags\t//$"]
    run(guest, "utags -n /tmp/t.c", header + [rf"^{name}\t/tmp/t\.c\t{line};\"\t{kind}$"
                                              for name, line, kind in numbered])
    patterns = [rf"^{name}\t/tmp/t\.c\t/\^{re.escape(source[line - 1])}\$/;\"\t{kind}$"
                for name, line, kind in numbered]
    run(guest, "utags /tmp/t.c", header + patterns)
    run(guest, "echo /tmp/t.c | utags -n -L -", header + [rf"^twice\t/tmp/t\.c\t5;\"\tf$"])
    run(guest, "utags /tmp/none.c", [r"^utags: /tmp/none\.c: cannot open$"], status=1)
    run(guest, "utags -q", [r"^Usage: utags"], status=2)
    guest.send("rm /tmp/t.c")
    print("PASS: utags numbered and pattern tags, -L from a pipe, and errors.", flush=True)


def check_uloc(guest):
    """Task 688: uloc counts a small tree written on OurOS, per file and in
    total, and an assembly file on the boot volume is found by extension."""
    guest.send("mkdir /tmp/u")
    guest.send("mkdir /tmp/u/sub")
    write(guest, "/tmp/u/a.c", ["'/* header */'", "''", "'int x; // note'", "'char *s = \"/* no */\";'"])
    write(guest, "/tmp/u/sub/t.py", ["'\"\"\"Doc.\"\"\"'", "'# comment'", "'x = 1'", "''", "''"])
    write(guest, "/tmp/u/sub/r.md", ["'# Title'", "'<!-- hidden -->'", "'text'"])
    write(guest, "/tmp/u/skip.txt", ["'not counted'"])
    # a.c: 1 blank, 1 comment, 2 code; t.py: 2 blank, 2 comment, 1 code; r.md: 1 comment, 2 code.
    run(guest, "uloc /tmp/u", [r"^language\s+files\s+blank\s+comment\s+code$",
                               r"^C\s+1\s+1\s+1\s+2$", r"^Python\s+1\s+2\s+2\s+1$", r"^Markdown\s+1\s+0\s+1\s+2$",
                               r"^total\s+3\s+3\s+4\s+5$"])
    # Directory order is not sorted, so -f checks one file's line and the total.
    run(guest, "uloc -f /tmp/u/sub", [r"^Python\s+2\s+2\s+1\s+/tmp/u/sub/t\.py$", r"^total\s+2\s+2\s+3\s+3$"])
    run(guest, "uloc /tmp/u/a.c /tmp/u/sub/r.md", [r"^total\s+2\s+1\s+2\s+4$"])
    run(guest, "uloc /tmp/none", [r"^uloc: /tmp/none: path unavailable$"], status=1)
    run(guest, "uloc -x", [r"^Usage: uloc"], status=2)
    for name in ("a.c", "sub/t.py", "sub/r.md", "skip.txt"):
        guest.send(f"rm /tmp/u/{name}")
    guest.send("rmdir /tmp/u/sub")
    guest.send("rmdir /tmp/u")
    print("PASS: uloc per-language totals, -f per-file lines, file arguments and errors.", flush=True)


def check_utest(guest):
    """Task 689: the unit tests of checksums, shuffle and look run on OurOS as
    TAP, and utest -s reads TAP back from a file and from a pipe."""
    names = ["checksums.posix_check_value", "checksums.hello_in_pieces", "checksums.empty_input",
             "checksums.fixture_is_fresh", "shuffle.xoshiro_reference", "shuffle.reproducible_permutation",
             "shuffle.bounded_draws", "look.prefix", "look.fold", "look.dictionary", "look.absent_key"]
    run(guest, "utest", [r"^TAP version 13$", r"^1\.\.11$"] +
        [rf"^ok {i} - {name.replace('.', chr(92) + '.')}$" for i, name in enumerate(names, 1)] +
        [r"^# 11 tests, 11 passed, 0 failed, 0 skipped$"])
    run(guest, "utest -l shuffle", [r"^shuffle\.xoshiro_reference$", r"^shuffle\.reproducible_permutation$",
                                    r"^shuffle\.bounded_draws$"])
    run(guest, "utest look > /tmp/t1")
    run(guest, "utest -s /tmp/t1", [r"^planned 4 tests 4 passed 4 failed 0 skipped 0 todo 0$", r"^PASS$"])
    run(guest, "utest checksums | utest -s", [r"^planned 4 tests 4 passed 4 failed 0 skipped 0 todo 0$", r"^PASS$"])
    write(guest, "/tmp/t2", ["'1..3'", "'ok 1'", "'not ok 2 - broken'", "'ok 3 # SKIP later'"])
    run(guest, "utest -s /tmp/t2", [r"^planned 3 tests 3 passed 1 failed 1 skipped 1 todo 0$", r"^FAIL$"], status=1)
    run(guest, "utest -x", [r"^Usage: utest"], status=2)
    guest.send("rm /tmp/t1")
    guest.send("rm /tmp/t2")
    print("PASS: utest runs 11 library tests as TAP and reads TAP from a file and a pipe.", flush=True)


def maze_rows_check(rows):
    """Reads umaze's text form in Python: whether the maze is perfect (a
    spanning tree of its cells) and whether the '.' cells are exactly one
    shortest path from the top-left cell to the bottom-right one."""
    height, width = len(rows) // 2, len(rows[0]) // 2
    links = {c: [] for c in range(width * height)}
    edges = 0
    for y in range(height):
        for x in range(width):
            c = y * width + x
            if x + 1 < width and rows[2 * y + 1][2 * x + 2] != "#":
                links[c].append(c + 1), links[c + 1].append(c)
                edges += 1
            if y + 1 < height and rows[2 * y + 2][2 * x + 1] != "#":
                links[c].append(c + width), links[c + width].append(c)
                edges += 1
    distance, queue = {0: 0}, [0]
    for c in queue:
        for n in links[c]:
            if n not in distance:
                distance[n] = distance[c] + 1
                queue.append(n)
    perfect = len(distance) == width * height and edges == width * height - 1
    marked = {y * width + x for y in range(height) for x in range(width) if rows[2 * y + 1][2 * x + 1] == "."}
    goal = width * height - 1
    # A path through each marked cell is shortest when each step lowers the distance to the goal.
    back, queue = {goal: 0}, [goal]
    for c in queue:
        for n in links[c]:
            if n not in back:
                back[n] = back[c] + 1
                queue.append(n)
    shortest = bool(marked) and all(distance[c] + back[c] == distance[goal] for c in marked) and \
        len(marked) == distance[goal] + 1
    return perfect, shortest, len(marked)


def check_umaze(guest):
    """Task 690: mazes made on OurOS by both algorithms are perfect, their
    marked paths are shortest (checked in Python), seeds reproduce, and -r
    solves a maze with a loop."""
    for algorithm, size in (("dfs", (12, 8)), ("prim", (9, 11))):
        rows = output_lines(guest, f"umaze -a {algorithm} -s 42 -p {size[0]}x{size[1]}")
        footer = rows.pop()
        perfect, shortest, length = maze_rows_check(rows)
        if len(rows) != 2 * size[1] + 1 or len(rows[0]) != 2 * size[0] + 1 or not perfect or not shortest or \
                footer != f"path {length} cells":
            raise RuntimeError(f"umaze {algorithm}: perfect={perfect} shortest={shortest} {footer!r}")
        if output_lines(guest, f"umaze -a {algorithm} -s 42 {size[0]}x{size[1]}") != \
                [row.replace(".", " ") for row in rows]:
            raise RuntimeError(f"umaze {algorithm}: the seed did not reproduce the maze")
    write(guest, "/tmp/m1", ["'#######'", "'#     #'", "'# ### #'", "'#     #'", "'#######'"])
    # Two paths are shortest; the search looks east before south, so it takes the top row.
    run(guest, "umaze -r /tmp/m1", [r"^#######$", r"^#\.\.\.\.\.#$", r"^# ###\.#$", r"^#    \.#$", r"^#######$",
                                    r"^path 4 cells$"])
    run(guest, "cat /tmp/m1 | umaze -r", [r"^path 4 cells$"])
    write(guest, "/tmp/m2", ["'#####'", "'# # #'", "'#####'"])
    run(guest, "umaze -r /tmp/m2", [r"^umaze: no path$"], status=1)
    run(guest, "umaze 0x5", [r"^Usage: umaze"], status=2)
    guest.send("rm /tmp/m1")
    guest.send("rm /tmp/m2")
    print("PASS: umaze backtracker and Prim mazes perfect with shortest paths, seeds, and -r solving.", flush=True)


def check_ucdecl(guest):
    """Task 706: ucdecl explains C in English and back, from arguments, a
    command file and a pipe, and refuses what cdecl refuses."""
    run(guest, "ucdecl explain 'char *(*f)(int)'", [r"^declare f as pointer to function \(int\) returning pointer to char$"])
    run(guest, "ucdecl 'declare f as pointer to function (int) returning pointer to char'", [r"^char \*\(\*f\)\(int\)$"])
    run(guest, "ucdecl declare p as const pointer to char", [r"^char \*const p$"])
    write(guest, "/tmp/d1", ["'explain int (*daytab)[13]'", "'# a comment'",
                             "'declare x as array 3 of pointer to function returning pointer to array 5 of char'",
                             "'explain void (*signal(int sig, void (*func)(int)))(int)'"])
    signal = (r"^declare signal as function \(sig as int, func as pointer to function \(int\) returning void\) "
              r"returning pointer to function \(int\) returning void$")
    run(guest, "ucdecl /tmp/d1", [r"^declare daytab as pointer to array 13 of int$", r"^char \(\*\(\*x\[3\]\)\(\)\)\[5\]$",
                                  signal])
    run(guest, "cat /tmp/d1 | ucdecl", [r"^declare daytab as pointer to array 13 of int$"])
    run(guest, "ucdecl explain 'int f()[3]'", [r"^ucdecl: function returning array is not allowed$"], status=1)
    write(guest, "/tmp/d2", ["'explain char **argv'", "'declare p pointer to int'"])
    run(guest, "ucdecl /tmp/d2", [r"^declare argv as pointer to pointer to char$", r"^ucdecl: line 2: 'as' expected$"],
        status=1)
    run(guest, "ucdecl -x", [r"^Usage: ucdecl"], status=2)
    guest.send("rm /tmp/d1")
    guest.send("rm /tmp/d2")
    print("PASS: ucdecl explain and declare from arguments, a file and a pipe, and cdecl's errors.", flush=True)

SECTIONS = {"grep": check_grep, "sed": check_sed, "utilities": check_shell_utilities, "columns": check_columns,
            "encodings": check_encodings, "split": check_split, "checksums": check_checksums,
            "filetype": check_filetype, "iconv": check_iconv, "tabulate": check_tabulate, "factor": check_factor,
            "shuf": check_shuf, "look": check_look, "dc": check_dc, "life": check_life,
            "markdown": check_markdown,
            "images": check_images, "json": check_json,
            "xxd": check_xxd, "b2sum": check_b2sum,
            "ukdf": check_ukdf,
            "uhmac": check_uhmac,
            "ushamir": check_ushamir,
            "bech32": check_bech32,
            "qprint": check_qprint,
            "uuencode": check_uuencode,
            "uihex": check_uihex,
            "primes": check_primes,
            "crcsum": check_crcsum,
            "ucert": check_ucert,
            "usudoku": check_usudoku,
            "ugraph": check_ugraph,
            "uhuff": check_uhuff,
            "rgrep": check_rgrep,
            "tree": check_tree,
            "usync": check_usync,
            "upwgen": check_upwgen,
            "jfmt": check_jfmt,
            "units": check_units,
            "numfmt": check_numfmt,
            "sort_keys": check_sort_keys,
            "ustats": check_ustats,
            "utags": check_utags,
            "uloc": check_uloc,
            "utest": check_utest,
            "umaze": check_umaze,
            "ucdecl": check_ucdecl}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--image", type=Path, required=True, help="a boot image built with the current apps")
    parser.add_argument("--kernel", type=Path, default=BUILD / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=ROOT / ".dist/qemu/qemu-system-aarch64.exe")
    parser.add_argument("--only", action="append", choices=sorted(SECTIONS), help="run only these sections")
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").digest()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    BUILD.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="userland-tools-", dir=BUILD) as temp:
        scratch = Path(temp) / "scratch.img"
        shutil.copyfile(image, scratch)
        log = BUILD / "userland-tools.log"
        with NATIVE["Guest"](args.qemu.resolve(strict=True), args.kernel.resolve(strict=True), scratch, port,
                             log) as guest:
            guest.boot()
            guest.shell()
            for name in args.only or SECTIONS:
                SECTIONS[name](guest)
            guest.monitor()
            guest.expect("poweroff", "Poweroff: storage synchronized and idle")
            if guest.process.wait(timeout=10):
                raise RuntimeError("QEMU did not exit cleanly")
    with image.open("rb") as source:
        if hashlib.file_digest(source, "sha256").digest() != before:
            raise RuntimeError("The source image changed")


if __name__ == "__main__":
    main()
