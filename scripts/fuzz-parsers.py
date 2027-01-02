"""Compile independent native libFuzzer targets and run deterministic bounded sweeps."""
import argparse
import base64
import json
import os
import re
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CRYPTO = ["lib/pinned_cert.c", "lib/ecdsa.c", "lib/p256.c", "lib/trust_time.c",
          "lib/aes_gcm.c", "lib/aes.c", "lib/crypto.c", "lib/sha256.c", "lib/rsa_verify.c", "lib/sha384.c",
          "lib/sigverify.c"]
TARGETS = {
    "elf": ["kernel/process/elf_app.c"],
    "tls": ["lib/tls13_client.c", "lib/tls13_auth.c", "lib/tls13_keys.c", "lib/chacha_aead.c",
            "lib/x25519.c", *CRYPTO],
    "ssh": ["lib/ssh2.c", *CRYPTO],
    "dns": ["network/dns.c"],
    "firewall": ["network/firewall.c"],
    # Order matters from here on as well: the index is FUZZ_KIND in tests/parser_fuzz.c.
    "usb": ["drivers/usb/usb_descriptors.c"],
    "http": ["lib/http1.c"],
    "dhcp": ["network/dhcp.c"],
    "tcp": ["network/tcp.c", "network/udp.c", "lib/crypto.c", "lib/sha256.c"],
    "fat32": ["filesystem/fat32.c", "drivers/storage/block.c", "drivers/storage/partition.c"],
    "ourfs_v7": ["filesystem/ourfs_v7.c", "drivers/storage/block.c", "lib/sha256.c", "lib/compress.c"],
    "x509": CRYPTO,
    "regex": ["-iquote", "user/runtime/posix", "user/runtime/regex.c"],
    "sed": ["-iquote", "user/runtime/posix", "user/runtime/sed_engine.c", "user/runtime/regex.c"],
    "printf": ["user/runtime/shutil.c"],
    "encode": ["user/runtime/encode.c"],
    "split": ["-iquote", "user/runtime/posix", "user/runtime/filesplit.c", "user/runtime/regex.c"],
    "filetype": ["user/runtime/filetype.c"],
    "iconv": ["user/runtime/charconv.c"],
    "dc": ["-iquote", "user/runtime", "user/runtime/dc_engine.c", "lib/bigint.c"],
    "life": ["user/runtime/life.c"],
    "markdown": ["user/runtime/markdown.c"],
    "netpbm": ["lib/image_pnm.c"],
    "json_patch": ["lib/json_patch.c", "lib/json.c"],
    "xxd": ["user/runtime/xxd_engine.c"],
    "tabulate": ["user/runtime/tabulate.c"],
    "look": ["user/runtime/look.c"],
    "shamir": ["lib/shamir.c"],
    "bech32": ["lib/bech32.c", "lib/sha256.c"],
    "qprint": ["user/runtime/qprint.c"],
    "uucode": ["user/runtime/uucode.c"],
    "hexrec": ["user/runtime/hexrec.c"],
    "crc_model": ["lib/crc_model.c"],
    "x509_info": ["lib/x509_info.c", "lib/sha256.c"],
    "sudoku": ["user/runtime/sudoku.c"],
    "graph": ["user/runtime/graph.c"],
    "huffman": ["user/runtime/huffman.c"],
    "rgrep": ["-iquote", "user/runtime/posix", "user/runtime/rgrep_engine.c", "user/runtime/regex.c"],
    "jfmt": ["lib/json_format.c", "lib/bigint.c"],
    "units": ["lib/units.c", "lib/bigint.c"],
    "numfmt": ["lib/numfmt.c", "lib/bigint.c"],
    "sortkey": ["user/runtime/sortkey.c"],
    "ustats": ["lib/ustats.c", "lib/bigint.c"],
    "utags": ["user/runtime/ctags.c"],
    "uloc": ["user/runtime/sloc.c"],
    "utest": ["user/runtime/utest.c"],
    "umaze": ["user/runtime/maze.c", "user/runtime/shuffle.c"],
    "ucdecl": ["user/runtime/cdecl.c"],
}


def frames(*packets):
    """Length-prefixed frames, the input format of the dhcp and tcp targets."""
    return b"".join(len(p).to_bytes(2, "big") + p for p in packets)


def ipv4(protocol, source, target, payload):
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 1, 0, 64, protocol, 0,
                         bytes(source), bytes(target))
    return header + payload


def ethernet(payload, target=b"\x02\0\0\0\0\x01", source=b"\x02\0\0\0\0\x02"):
    return target + source + b"\x08\0" + payload


def dhcp_reply(kind):
    options = bytes([53, 1, kind, 54, 4, 192, 0, 2, 254, 51, 4, 0, 0, 0x0e, 0x10, 1, 4, 255, 255, 255, 0,
                     3, 4, 192, 0, 2, 254, 6, 4, 192, 0, 2, 53, 255])
    bootp = struct.pack("!BBBBIHH4s4s4s4s16s64s128s", 2, 1, 6, 0, 0, 0, 0, bytes(4),
                        bytes([192, 0, 2, 100]), bytes([192, 0, 2, 254]), bytes(4), bytes(16), bytes(64), bytes(128))
    body = (bootp + b"\x63\x82\x53\x63" + options).ljust(300, b"\0")
    udp = struct.pack("!HHHH", 67, 68, 8 + len(body), 0) + body
    return ethernet(ipv4(17, [192, 0, 2, 254], [255, 255, 255, 255], udp), target=b"\xff" * 6)


def tcp_segment(flags, seq, ack, data=b"", options=b""):
    header = struct.pack("!HHIIBBHHH", 40000, 80, seq, ack, (5 + len(options) // 4) << 4, flags, 1024, 0, 0)
    return ethernet(ipv4(6, [192, 0, 2, 2], [192, 0, 2, 1], header + options + data))


def x509_seeds():
    """A real root, CRL and leaf when OpenSSL is present, else DER skeletons."""
    item = lambda data: len(data).to_bytes(2, "big") + data
    skeleton = bytes.fromhex("3082010a3081f3a003020102020101300a06082a8648ce3d040302")
    yield "skeleton", item(skeleton) + item(b"\x30\x03\x02\x01\x01") + item(skeleton)
    openssl = shutil.which("openssl")
    if not openssl:
        return
    with tempfile.TemporaryDirectory() as raw:
        work = Path(raw)
        run = lambda *args: subprocess.run([openssl, *args], cwd=work, check=True, capture_output=True)
        try:
            run("req", "-new", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                "-subj", "/CN=fuzz root", "-days", "3650", "-keyout", "root.key", "-out", "root.pem",
                "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
            run("req", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                "-subj", "/CN=fixture.test", "-keyout", "leaf.key", "-out", "leaf.csr")
            (work / "leaf.ext").write_text("subjectAltName=DNS:fixture.test\nkeyUsage=digitalSignature\n"
                                           "nameConstraints=permitted;DNS:fixture.test\n")
            run("x509", "-req", "-in", "leaf.csr", "-CA", "root.pem", "-CAkey", "root.key", "-set_serial", "7",
                "-days", "3650", "-extfile", "leaf.ext", "-out", "leaf.pem")
            (work / "index.txt").write_text("")
            (work / "ca.cnf").write_text("[ca]\ndefault_ca=d\n[d]\ndatabase=index.txt\ndefault_md=sha256\n"
                                         "default_crl_days=3650\n")
            run("ca", "-config", "ca.cnf", "-keyfile", "root.key", "-cert", "root.pem", "-gencrl", "-out", "crl.pem")
            parts = [run("x509", "-in", name, "-outform", "DER").stdout for name in ("root.pem", "leaf.pem")]
            crl = run("crl", "-in", "crl.pem", "-outform", "DER").stdout
        except subprocess.CalledProcessError:
            return
    yield "chain", item(parts[0]) + item(crl) + item(parts[1])


def seeds(name):
    if name == "elf":
        header = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01", 2, 183, 1,
                             0x2000000000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
        program = struct.pack("<IIQQQQQQ", 1, 5, 4096, 0x2000000000, 0, 4, 4, 4096)
        yield "load.elf", (header + program).ljust(4096, b"\0") + b"\xc0\x03\x5f\xd6"
        for filename in ("HELLO.ELF", "LD-OUROS.SO", "LIBC.SO"):
            path = ROOT / "build/apps" / filename
            if path.is_file() and path.stat().st_size <= 1024*1024:
                yield filename, path.read_bytes()
    elif name == "tls":
        hello = b"\x03\x03" + bytes(32) + b"\0\0\x02\x13\x01\x01\0\0\x07\0\x2b\0\x03\x02\x03\x04"
        handshake = b"\x01" + len(hello).to_bytes(3, "big") + hello
        yield "hello", b"\x16\x03\x03" + len(handshake).to_bytes(2, "big") + handshake
        yield "truncated", b"\x16\x03\x03\xff\xff"
    elif name == "ssh":
        yield "packet", b"\0\0\0\x0c\x0a\x02" + bytes(10)
        yield "kex", b"\0\0\0\x0c\x0a\x14" + bytes(10)
    elif name == "dns":
        query = b"\x07fixture\x04test\0\0\1\0\1"
        body = struct.pack("!6H", 0x3113, 0x8180, 1, 1, 0, 0) + query
        body += b"\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\xc0\0\x02\x01"
        yield "answer", len(body).to_bytes(2, "big") + body
        yield "compression-cycle", len(body).to_bytes(2, "big") + body.replace(b"\xc0\x0c", b"\xc0\x1e")
    elif name == "firewall":
        yield "ipv4", bytes(12)+b"\x08\0\x45\0\0\x1c\0\1\0\0\x40\x11\0\0"+bytes(16)
        yield "ipv6", bytes(12)+b"\x86\xdd\x60\0\0\0\0\x08\x2c\x40"+bytes(32)+b"\x11\0\0\x01\0\0\0\1"
    elif name == "usb":
        yield "device", bytes([18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1])
        yield "storage-config", bytes([9, 2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 2, 8, 6, 0x50, 0,
                                       7, 5, 2, 2, 0, 2, 0, 7, 5, 0x81, 2, 0, 2, 0])
        yield "hub", bytes([9, 0x29, 4, 0, 0, 50, 0, 0, 0xff])
        yield "keyboard-report", bytes.fromhex(
            "05010906a101050719e029e71500250175019508810295017508810195057501050819012905910295017503910195067508"
            "150025650507190029658100c0")
        yield "mouse-report", bytes.fromhex(
            "05010902a1010901a100050919012903150025019503750181029501750581010501093009311581257f750895028106c0c0")
    elif name == "http":
        yield "length", b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nETag: \"v1\"\r\n\r\nhello"
        yield "chunked", b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"
        yield "redirect", b"HTTP/1.1 301 Moved\r\nLocation: https://other.test:8443/next?x=1\r\nContent-Length: 0\r\n\r\n"
        yield "range", b"HTTP/1.1 206 Partial\r\nContent-Range: bytes 4-7/20\r\nContent-Length: 4\r\n\r\nwxyz"
        yield "request", b"GET /index.html HTTP/1.1\r\nHost: fixture.test\r\nConnection: close\r\n\r\n"
    elif name == "dhcp":
        yield "offer-ack", frames(dhcp_reply(2), dhcp_reply(5))
        yield "nak", frames(dhcp_reply(2), dhcp_reply(6))
    elif name == "tcp":
        mss = b"\x02\x04\x05\xb4\x01\x03\x03\x07"
        yield "syn", frames(tcp_segment(0x02, 1000, 0, options=mss))
        timestamp = b"\x01\x01\x08\x0a" + struct.pack("!II", 123, 0)
        yield "syn-timestamp", frames(tcp_segment(0x02, 1000, 0, options=mss + timestamp))
        newer_timestamp = b"\x01\x01\x08\x0a" + struct.pack("!II", 124, 1)
        yield "timestamp-stream", frames(tcp_segment(0x02, 1000, 0, options=mss + timestamp),
                                         tcp_segment(0x18, 1001, 1, b"hello", newer_timestamp),
                                         tcp_segment(0x18, 1006, 1, b"stale", timestamp),
                                         tcp_segment(0x11, 1006, 1, options=newer_timestamp))
        yield "syn-data-fin", frames(tcp_segment(0x02, 1000, 0, options=mss), tcp_segment(0x18, 1001, 1, b"hello"),
                                     tcp_segment(0x11, 1006, 1), tcp_segment(0x04, 1007, 0))
    elif name == "x509":
        yield from x509_seeds()
    elif name == "regex":
        # Flags byte (low nibble: REG_EXTENDED|ICASE|NOSUB|NEWLINE; high: NOTBOL|NOTEOL), pattern, NUL, text.
        yield "ere-groups", b"\x01^([a-z]+)@([a-z]+)\\.(com|org)$\0bob@example.org"
        yield "bre-backref", b"\x00\\(a*\\)*\\1b\0aaaab"
        yield "brackets", b"\x03[[:alpha:][.-.]]{2,5}|x*\0ab-cd"
        yield "newline", b"\x19^b.$\0a\nbc\nb"
    elif name == "sed":
        yield "substitute", rb"s/\(a\)l/\1L/g;2d;$a end"
        yield "hold", rb":a;N;$!ba;s/\n/,/g;h;G;x"
        yield "ranges", rb"/alpha/,/gamma/{s/[[:digit:]]\+/<&>/;y/abc/xyz/};=;1i head"
    elif name == "printf":
        yield "conversions", b"%-5s|%+08.3f|%#x|%*d|%b\0word\0003.14159\0255\0004\0007\0a\\tb\\c"
        yield "seq", b"1.5\0-0.25\0-2"
        yield "general", b"%g %G %e %c %%\0001e-5\0001234567\0002.5\0x"
    elif name == "encode":
        yield "base64", b"Zm9v\nYmFy\nZg==\n"
        yield "base32", b"MZXW6YTBOIFA===="
        yield "check", b"a" * 64 + b"  /tmp/file"
    elif name == "split":
        yield "lines", b"3\0{2}"
        yield "patterns", b"/alpha/+1\0%beta%\0/gamma/"
        # Regression: a long offset once overflowed a signed long (found by libFuzzer on Linux).
        yield "offset-overflow", b"/a/+99999999999999999999999\0{99999999999999999999}"
    elif name == "filetype":
        yield "elf", b"\x7fELF\x02\x01\x01" + bytes(9) + b"\x02\x00\xb7\x00" + bytes(44) + b"hello strings\0"
        yield "png", b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\x02\x80\0\0\x01\xe0"
        yield "text", "#!/bin/sh\nh\u00e9llo\r\n".encode()
    elif name == "iconv":
        yield "utf8", "h\u00e9\u20ac\U0001F600 text".encode()
        yield "utf16", "h\u00e9\U0001F600".encode("utf-16-le")
        yield "invalid", b"a\xff\xe2\x82"
    elif name == "dc":
        yield "arithmetic", b"2 300^ 7 ~ f 16o p 4 13 497|p"
        yield "registers", b"42 sa la la * v p _17 5/p 16i FFp"
    elif name == "life":
        yield "glider", b"#N Glider\nx = 3, y = 3, rule = B3/S23\nbo$2bo$3o!"
        yield "highlife", b"x = 3, y = 3, rule = B36/S23\n3o$o$bo!"
    elif name == "markdown":
        yield "document", b"# Title\n\nSome *text* and **more** `code` [a](/b \"t\") <http://x.y>\n\n> quote\n> - a\n\n1. one\n2. two\n   - nested\n\n```c\nint x;\n```\n---\n"
        yield "emphasis", b"***a** b* _c_d_ **e*f*g** \\*h*\n"
    elif name == "netpbm":
        yield "p3", b"P3\n# comment\n2 2\n255\n255 0 0 0 255 0 0 0 255 255 255 255\n"
        yield "p6", b"P6 2 1 65535\n" + bytes(12)
        bmp = bytearray(54 + 8)
        bmp[0:2] = b"BM"
        bmp[10], bmp[14], bmp[18], bmp[22], bmp[26], bmp[28] = 54, 40, 2, 1, 1, 24
        yield "bmp", bytes(bmp)
    elif name == "json_patch":
        yield "patch", b'{"foo":{"bar":"baz","waldo":"fred"},"qux":[1,2]}\0[{"op":"move","from":"/foo/waldo","path":"/qux/-"},{"op":"test","path":"/qux/2","value":"fred"},{"op":"copy","from":"/foo","path":"/x"}]'
        yield "merge", b'{"a":{"b":"c"},"l":[1]}\0{"a":{"b":null,"d":"\\u00e9"},"l":null}'
    elif name == "xxd":
        yield "binary", bytes(range(256))
        yield "dump", b"00000000: 6865 6c6c 6f0a                           hello.\n00000010: 41  A\n"
    elif name == "tabulate":
        yield "table", b"\x01,;name,size\nkernel,512\nshell,64\n"
        yield "pairs", b"\x04shirt tie tie jacket socks shoes pants shoes\nbelt jacket a b b a a c"
    elif name == "look":
        yield "plain", b"\x00ca\napple\ncab\ncar\ncat\ndog\n"
        yield "fold", b"\x03Ca\nApple\ncab\nCar\ncat\nDog\n"
    elif name == "shamir":
        yield "shares", b"1-1fc582ff23f0a335d382d524f0e64880\n3-7e938a0e97338e4a8fa4369e39d5f5c2\n5-f4dd73181b96979af7975e23aa9646e0\n"
        yield "mixed", b"255-00FF\n1-ab\n0-00\n01-00\n7-zz\n200-0102\n200-0304\r\n"
    elif name == "bech32":
        yield "bech32", b"abcdef1qpzry9x8gf2tvdw0s3jn54khce6mua7lmqqqxw"
        yield "bech32m", b"abcdef1l7aum6echk45nj3s0wdvt2fg8x9yrzpqzd3ryx"
        yield "address", b"bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqzk5jj0"
        yield "v0", b"BC1QW508D6QEJXTDG4Y5R3ZARVARY0C5XW7KV8F3T4"
        yield "base58check", b"1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa"
        yield "wif", b"5HueCGU8rMjxEXxiPuD5BDku4MkFqeZyd4dZ1jvhTVqvbTLvyTJ"
    elif name == "qprint":
        yield "text", b"caf\xc3\xa9 = cr\xc3\xa8me \t\nline two\r\n" + b"x" * 90 + b" \n.\n"
        yield "encoded", b"caf=C3=A9 =3D soft=\nbreak=\r\n=4g =\rskip\nend_=20"
        yield "binary", bytes(range(256))
    elif name == "uucode":
        yield "traditional", b"begin 644 a b\n#86)C\n`\nend\nbegin 600 c\n,:&5L;&\\*=V]R;&0*\n`\nend\n"
        yield "base64", b"From: x\n\nbegin-base64 644 f\naGVsbG8Kd29ybGQK\nYQ==\n====\n-- \n"
        yield "binary", bytes(range(256))
    elif name == "hexrec":
        yield "ihex", (b":10010000214601360121470136007EFE09D2190140\n:100110002146017E17C20001FF5F16002148011928\n"
                       b":10012000194E79234623965778239EDA3F01B2CAA7\n:100130003F0156702B5E712B722B732146013421C7\n"
                       b":020000040001F9\n:02FFFF00AABB9B\n:0400000500001234B1\n:00000001FF\n")
        yield "segment", b":020000021000EC\n:04FFFE0001020304F5\n:0400000312340010A3\n:00000001FF\n"
        yield "srec", (b"S00F000068656C6C6F202020202000003C\n"
                       b"S11F00007C0802A6900100049421FFF07C6C1B787C8C23783C6000003863000026\n"
                       b"S11F001C4BFFFFE5398000007D83637880010014382100107C0803A64E800020E9\n"
                       b"S111003848656C6C6F20776F726C642E0A0042\nS5030003F9\nS9030000FC\n")
    elif name == "crc_model":
        yield "crc32", b"32,04c11db7,ffffffff,1,1,ffffffff"
        yield "crc5", b"5,0x05,0x1f,1,1,0x1f"
        yield "crc64", b"64,42F0E1EBA9EA3693,FFFFFFFFFFFFFFFF,0,1,0"
    elif name == "x509_info":
        source = (ROOT / "tests/x509_info_host.c").read_text(encoding="utf-8")
        fixtures = source.split("FIXTURES[] = {")[1].split("\n};")[0]
        for index, block in enumerate(fixtures.split("-----BEGIN CERTIFICATE-----")[1:]):
            body = block.split("-----END CERTIFICATE-----")[0]
            pem = "".join(line.split('"')[1] for line in body.splitlines() if line.count('"') >= 2)
            der = base64.b64decode(pem.replace("\\n", ""))
            yield f"der{index}", der
            yield f"pem{index}", b"-----BEGIN CERTIFICATE-----\n" + base64.encodebytes(der) + b"-----END CERTIFICATE-----\n"
    elif name == "sudoku":
        yield "line", b"53..7....6..195....98....6.8...6...34..8.3..17...2...6.6....28....419..5....8..79\n"
        yield "grid", b"# Inkala\n8 . . | . . . | . . .\n. . 3 | 6 . . | . . .\n. 7 . | . 9 . | 2 . .\n------+-------+------\n. 5 . | . . 7 | . . .\n. . . | . 4 5 | 7 . .\n. . . | 1 . . | . 3 .\n------+-------+------\n. . 1 | . . . | . 6 8\n. . 8 | 5 . . | . 1 .\n. 9 . | . . . | 4 . .\n"
        yield "sparse", b"000000010400000000020000000000050407008000300001090000300400200050100000000806000\n" + b"0" * 81 + b"\n"
        yield "unsolvable", b".....5.8....6.1.43..........1.5........1.6...3.......553.....61........4.........\n"
    elif name == "graph":
        yield "weighted", b"\x01\ns t 10\ns y 5\nt x 1\nt y 2\ny t 3\ny x 9\ny z 2\nx z 4\nz x 6\nz s 7\n"
        yield "undirected", b"a b 4\na h 8\nb c 8\nb h 11\nc d 7 # comment\nc f 4\nc i 2\nd e 9\nd f 14\ne f 10\nlone\nf g -2\ng h +1\n"
        yield "loops", b"a a\na b\nb a 3\nc d 1000000000000\nd c 1000000000001\n"
    elif name == "huffman":
        # aaaaaaaabbbbccde, whose code is forced (a=0 b=10 c=110 d=1110 e=1111).
        yield "forced", bytes.fromhex("5548463110000000000000006c5112620404010101616263646500aadbbc")
        yield "one-byte", b"UHF1\x02" + bytes(7) + bytes.fromhex("a11bd924") + b"\x00\x01z\x00"
        yield "text", b"It was a bright cold day in spring, and the clocks were striking nine.\n" * 4
        yield "binary", bytes(range(256)) * 3
    elif name == "rgrep":
        yield "basic", b"*.c\nerr[o]r\nno error here\nerror: line 2\n\nwarn\n"
        yield "extended", b"\x2b[!a-c]*.[ch]\n(ab|cd)+e$\nababe\ncdx\n"
        yield "globs", b"[]a]?*[!]-z]\n^$\n]aq-\n[\n\n"
    elif name == "jfmt":
        yield "document", b'{"b": [1, -0, 1.5e300, 2.5E-310, 1e400, 9007199254740993.0], "a": {"\\ud83d\\ude00": "\\u00e9\\n", "a": null, "a": true}}'
        yield "numbers", b"[0.1, 1e23, 5e-324, 123456789012345678901234567890e-10, -0.0, 7e22, 4.9406564584124654e-324]"
        yield "finite", b'{"z": [1e308, 2.2250738585072011e-308, "\\u0000\\u001f\\u007f", "\\ud800x"], "y": {}}'
        yield "invalid", b'{"a": [1, 2,\n "b" "\\ud800\\u12"'
    elif name == "units":
        yield "miles", b"12.5e3\0miles\0km\0\x0a"
        yield "temperature", b"-40\0degF\0\xc2\xb0C\0\x28"
        yield "fraction", b"-22/7\0kibibytes\0Mbit\0\x05"
        yield "tiny", b"1e-400\0\xc2\xb5s\0millennia\0\x28"
    elif name == "numfmt":
        yield "to-si", b"\x01" + b"999999 rest of line"
        yield "from-auto", b"\x04" + b"  1.5Mi"
        yield "long", b"\x3b" + b"-123456789012345678901234567.123"
        yield "suffix", b"\xc6" + b"12KB x"
    elif name == "sortkey":
        yield "numeric", b"-k2,2n -k1,1r\nb 10\na -2.5\nc 007\nd -0\ne .5\nf 1e3\n"
        yield "fields", b"-t: -k3,3nr -s\nroot:x:0:0\nbin:x:1:1\nuser:x:1000:1000\n"
        yield "blanks", b"-bf -k1.2b,1.3 -u -f1 -s1 -w2 -i\n  b 2\n a 1\n\tc 3\nB 1\n"
    elif name == "ustats":
        yield "small", b"\x06" + b"1 2 3 4 5 6 7 8 9 10\n2.5 -3e2 0.000000001"
        yield "extremes", b"\x8c" + b"9999999999999999999999999999.999999999 -9999999999999999999999999999.999999999 0"
        yield "mode", b"\x1e" + b"1.5 1.50 2 2.0 3 1e27 .5 -0"
    elif name == "utags":
        yield "declarations", b"#define A(x) x\nstruct s { union u { int a; } u; enum e { X, Y = 2 } e; };\ntypedef int (*fn)(int), t[3];\nstatic int f(void) { return '}'; }\nvoid (*g(int n))(int) { return 0; }\n"
        yield "preprocessor", b"#if 0\nint h(void) {}\n#elif B\nint i(void) {\n#else\nint i(int x) {\n#endif\n return 0; }\nextern \"C\" { typedef char c; }\n/* { */ char *s = \"{\\\"\";\n"
    elif name == "uloc":
        yield "c", b"#include <a.h>\n/* block\n\n */ int x; // c\nchar *s = \"/* no\\\n*/\";\n"
        yield "scripts", b"#!/bin/sh\n\"\"\"doc\"\"\"\ncat <<EOF\n# x\nEOF\n$h = @'\n<# y\n'@\n<!-- z -->\nx = ('''a''' # b\n)\n"
    elif name == "utest":
        yield "stream", b"TAP version 13\n1..4\nok 1 - a\nnot ok 2 - b\n  ---\n  message: x\n  ...\nok 3 # SKIP c\nnot ok 4 # TODO d\n"
        yield "odd", b"ok 1\r\nok\r\nnot ok 3 - \\# x\r\nBail out! e\r\n1..3\r\n1..3"
    elif name == "umaze":
        yield "maze", b"#######\n#.  # #\n#.### #\n#.....#\n#######\n"
        yield "loop", b"#######\r\n#     #\r\n# ### #\r\n#     #\r\n#######"
    elif name == "ucdecl":
        yield "c", b"void (*signal(int sig, void (*func)(int)))(int);"
        yield "english", b"declare x as array 3 of const pointer to function (n as size_t, ...) returning pointer to struct node"
    else:
        # Storage targets XOR the input onto seven metadata sectors; zeros are the clean volume.
        yield "clean", bytes(7 * 512)
        yield "boot-sector", bytes(512 + 11) + b"\x01" + bytes(6 * 512 - 12)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clang", default=os.environ.get("OUROS_CLANG", "clang"))
    parser.add_argument("--runs", type=int, default=10000)
    parser.add_argument("--output", type=Path, default=ROOT / "build/parser-fuzz")
    parser.add_argument("--only", help="comma-separated target names (default: every target)")
    parser.add_argument("--list", action="store_true", help="print the target names as a JSON list and stop")
    parser.add_argument("--seed", type=int, default=512, help="libFuzzer mutation seed")
    parser.add_argument("--budget", type=int, default=180,
                        help="seconds one target's sweep may take before it counts as a failure")
    args = parser.parse_args()
    if args.list:
        print(json.dumps(list(TARGETS)))
        return
    if not 1 <= args.runs <= 1000000:
        parser.error("runs must be between 1 and 1000000")
    if not 1 <= args.budget <= 21000:
        parser.error("budget must be between 1 and 21000 seconds")
    chosen = set(TARGETS)
    if args.only:
        chosen = set(args.only.split(","))
        unknown = sorted(chosen - set(TARGETS))
        if unknown:
            parser.error("unknown targets: " + ", ".join(unknown))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        for kind, (name, sources) in enumerate(TARGETS.items()):
            # The kind is the target's index in TARGETS, so skip rather than filter the list.
            if name not in chosen:
                continue
            binary = work / (name + (".exe" if os.name == "nt" else ""))
            # Clang's Windows GNU target supports ASan/UBSan but rejects
            # -fsanitize=fuzzer. Exercise the identical entry point with a
            # deterministic native driver on that target.
            standalone = os.name == "nt"
            sanitizer = "-fsanitize=address,undefined" if standalone else "-fsanitize=fuzzer,address,undefined"
            command = [args.clang, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                       sanitizer, "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                       f"-DFUZZ_KIND={kind}", "tests/parser_fuzz.c", *sources, "-o", str(binary)]
            if standalone:
                command.append("-DFUZZ_STANDALONE")
            subprocess.run(command, cwd=ROOT, check=True, timeout=180)
            corpus = work / (name + "-corpus")
            corpus.mkdir()
            for filename, data in seeds(name):
                (corpus / filename).write_bytes(data)
            replay = ([str(binary), str(args.runs), *map(str, sorted(corpus.iterdir()))] if standalone else
                      [str(binary), str(corpus), f"-runs={args.runs}", f"-seed={args.seed}", "-timeout=5",
                       "-max_len=1048576" if name == "elf" else "-max_len=16384",
                       f"-artifact_prefix={output.as_posix()}/{name}-"])
            log_path = output / (name + ".log")
            with log_path.open("w", encoding="utf-8") as log:
                subprocess.run(replay, cwd=ROOT, stdout=log,
                               stderr=subprocess.STDOUT, check=True, timeout=args.budget)
            if not standalone:
                # libFuzzer ends a clean sweep with "Done N runs in S second(s)": prove the count was reached.
                done = re.findall(r"^Done (\d+) runs in (\d+) second", log_path.read_text(encoding="utf-8",
                                  errors="replace"), re.M)
                if not done or int(done[-1][0]) < args.runs:
                    raise SystemExit(f"FAIL: {name} stopped before {args.runs} runs; see {log_path}")
            print(f"PASS: {name} {'sanitized native' if standalone else 'libFuzzer'} sweep ({args.runs} runs)", flush=True)


if __name__ == "__main__":
    main()
