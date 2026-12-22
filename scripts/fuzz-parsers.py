"""Compile independent native libFuzzer targets and run deterministic bounded sweeps."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CRYPTO = ["lib/pinned_cert.c", "lib/ecdsa.c", "lib/p256.c", "lib/trust_time.c",
          "lib/aes_gcm.c", "lib/aes.c", "lib/crypto.c", "lib/sha256.c", "lib/rsa_verify.c"]
TARGETS = {
    "elf": ["kernel/process/elf_app.c"],
    "tls": ["lib/tls13_client.c", "lib/tls13_auth.c", "lib/tls13_keys.c", "lib/chacha_aead.c",
            "lib/sha384.c", "lib/x25519.c", *CRYPTO],
    "ssh": ["lib/ssh2.c", *CRYPTO],
    "dns": ["network/dns.c"],
    "firewall": ["network/firewall.c"],
}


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
    else:
        yield "ipv4", bytes(12)+b"\x08\0\x45\0\0\x1c\0\1\0\0\x40\x11\0\0"+bytes(16)
        yield "ipv6", bytes(12)+b"\x86\xdd\x60\0\0\0\0\x08\x2c\x40"+bytes(32)+b"\x11\0\0\x01\0\0\0\1"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clang", default=os.environ.get("OUROS_CLANG", "clang"))
    parser.add_argument("--runs", type=int, default=10000)
    parser.add_argument("--output", type=Path, default=ROOT / "build/parser-fuzz")
    args = parser.parse_args()
    if not 1 <= args.runs <= 1000000:
        parser.error("runs must be between 1 and 1000000")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        for kind, (name, sources) in enumerate(TARGETS.items()):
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
                      [str(binary), str(corpus), f"-runs={args.runs}", "-seed=512", "-timeout=5",
                       "-max_len=1048576" if name == "elf" else "-max_len=16384",
                       f"-artifact_prefix={output.as_posix()}/{name}-"])
            with (output / (name + ".log")).open("w", encoding="utf-8") as log:
                subprocess.run(replay, cwd=ROOT, stdout=log,
                               stderr=subprocess.STDOUT, check=True, timeout=180)
            print(f"PASS: {name} {'sanitized native' if standalone else 'libFuzzer'} sweep ({args.runs} runs)", flush=True)


if __name__ == "__main__":
    main()
