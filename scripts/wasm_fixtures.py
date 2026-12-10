"""Generate shared WebAssembly test modules for AArch64, x86_64 and RV64 QEMU checks."""

import argparse
from pathlib import Path
import re
import struct

HEADER = b"\x00asm\x01\x00\x00\x00"


def leb(number):
    data = bytearray()
    while number >= 128:
        data.append((number & 127) | 128)
        number >>= 7
    data.append(number)
    return bytes(data)


def field(data):
    return leb(len(data)) + data


def section(tag, body):
    return bytes([tag]) + field(body)


def signed_leb(number):
    data = bytearray()
    while True:
        low = number & 127
        number >>= 7
        if (number == 0 and low < 64) or (number == -1 and low >= 64):
            return bytes(data + bytes([low]))
        data.append(low | 128)


def float_constant(number, width):
    return b"\x43" + struct.pack("<f", number) if width == 32 else b"\x44" + struct.pack("<d", number)


def signature(params, returns):
    return b"\x60" + field(b"\x7f" * params) + field(b"\x7f" * returns)


def module(instructions, memory=True, imports=(), data=b""):
    types = [signature(0, 1)]
    entries = []
    for name in imports:
        types.append(signature(4, 1))
        entries.append(field(b"wasi_snapshot_preview1") + field(name.encode()) + b"\x00" + leb(len(types) - 1))
    parts = [section(1, leb(len(types)) + b"".join(types))]
    if entries:
        parts.append(section(2, leb(len(entries)) + b"".join(entries)))
    parts.append(section(3, b"\x01\x00"))
    if memory:
        parts.append(section(5, b"\x01\x01\x01\x02"))
    parts.append(section(7, b"\x01" + field(b"main") + b"\x00" + leb(len(imports))))
    parts.append(section(10, b"\x01" + field(instructions)))
    if data:
        parts.append(section(11, b"\x01\x00\x41\x00\x0b" + field(data)))
    return HEADER + b"".join(parts)


def jit_benchmark():
    rounds, additions, delta = 1800, 160, 12345
    constant = lambda n: b"\x41" + signed_leb(n)
    helper = b"\x00\x20\x00" + (constant(delta) + b"\x6a") * additions + b"\x0b"
    main = (b"\x01\x02\x7f\x03\x40\x20\x01\x10\x00\x21\x01\x20\x00" + constant(1) +
            b"\x6a\x22\x00" + constant(rounds) + b"\x49\x0d\x00\x0b\x20\x01" +
            constant((rounds * additions * delta + 2**31) % 2**32 - 2**31) + b"\x47\x0b")
    return HEADER + b"".join((section(1, b"\x02" + signature(1, 1) + signature(0, 1)), section(3, b"\x02\x00\x01"),
                             section(7, b"\x01" + field(b"main") + b"\x00\x01"),
                             section(10, b"\x02" + field(helper) + field(main))))


def _s32(value):
    value &= 0xFFFFFFFF
    return value - 0x100000000 if value & 0x80000000 else value


def _calc_expected(a, b):
    u32 = lambda x: x & 0xFFFFFFFF
    l2 = u32(a + b)
    l3 = u32(u32(l2 - 0x12345678) * b)
    x = u32(l3 ^ u32(-0x12345))
    y = u32(u32(l2 & 0x0F0F0F0F) | x)
    z = u32(y << (5 & 31))
    z = u32(z) >> (3 & 31)
    w = u32(_s32(b) >> (4 & 31))
    r = u32(z ^ w)
    shift = 35 & 31
    return u32((r >> shift) | (r << ((32 - shift) & 31)))


def jit_opcodes_module():
    constant = lambda n: b"\x41" + signed_leb(_s32(n))
    calc = (b"\x01\x02\x7f"
            b"\x20\x00\x20\x01\x6a\x21\x02"
            b"\x20\x02" + constant(0x12345678) + b"\x6b\x22\x03\x20\x01\x6c\x21\x03"
            b"\x20\x02" + constant(0x0F0F0F0F) + b"\x71"
            b"\x20\x03" + constant(-0x12345) + b"\x73\x72"
            + constant(5) + b"\x74" + constant(3) + b"\x76"
            b"\x20\x01" + constant(4) + b"\x75\x73"
            + constant(35) + b"\x78"
            + constant(999) + b"\x1a\x01\x0b")
    pair1 = (0x13572468, 0x80000013)
    pair2 = (0xFFFFFFFF, 0x20)
    main = (b"\x00"
            + constant(pair1[0]) + constant(pair1[1]) + b"\x10\x00"
            + constant(_calc_expected(*pair1)) + b"\x47"
            + constant(pair2[0]) + constant(pair2[1]) + b"\x10\x00"
            + constant(_calc_expected(*pair2)) + b"\x47\x72\x0b")
    return HEADER + b"".join((section(1, b"\x02" + signature(2, 1) + signature(0, 1)), section(3, b"\x02\x00\x01"),
                             section(7, b"\x01" + field(b"main") + b"\x00\x01"),
                             section(10, b"\x02" + field(calc) + field(main))))


def numeric_module():
    wide = 0x1F3123456789ABC
    numeric = bytes.fromhex("00 41 01 42") + signed_leb(wide) + bytes.fromhex("37 03 00 41 01 29 00 00 42")
    numeric += signed_leb(wide) + bytes.fromhex("52")
    numeric += float_constant(81, 32) + b"\x91" + float_constant(9, 32) + bytes.fromhex("5c 72")
    numeric += float_constant(2.5, 64) + b"\x9e" + float_constant(2, 64) + bytes.fromhex("62 72")
    numeric += float_constant(0, 32) + float_constant(-0.0, 32) + bytes.fromhex("96 bc 41")
    numeric += signed_leb(-2**31) + bytes.fromhex("47 72")
    numeric += float_constant(4294967297.25, 64) + bytes.fromhex("b0 42")
    numeric += signed_leb(4294967297) + bytes.fromhex("52 72")
    numeric += float_constant(0.5, 32) + b"\x8e" + float_constant(0.0, 32) + bytes.fromhex("5c 72")
    numeric += float_constant(-0.5, 32) + b"\x8e" + float_constant(-1.0, 32) + bytes.fromhex("5c 72")
    numeric += float_constant(0.5, 64) + b"\x9c" + float_constant(0.0, 64) + bytes.fromhex("62 72")
    numeric += float_constant(-0.5, 64) + b"\x9b\xbd\x42" + signed_leb(-2**63) + bytes.fromhex("52 72")
    numeric += float_constant(0.5, 64) + b"\x9e" + float_constant(0.0, 64) + bytes.fromhex("62 72")
    numeric += float_constant(0.75, 64) + b"\x9e" + float_constant(1.0, 64) + bytes.fromhex("62 72")
    numeric += float_constant(-2.5, 64) + b"\x9d" + float_constant(-2.0, 64) + bytes.fromhex("62 72 0b")
    return module(numeric)


def write_core_wasm_fixtures(directory):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    loop = bytes.fromhex("01 01 7f 02 40 03 40 20 00 41 01 6a 22 00 41 05 48 0d 00 0b 0b 20 00 41 05 47 0b")
    bad_conversion = b"\x00" + float_constant(float("nan"), 64) + bytes.fromhex("aa 0b")
    vector = struct.pack("<II", 32, 8)
    io_code = bytes.fromhex("00 41 00 41 00 41 01 41 10 10 00 1a 41 04 41 10 28 02 00 36 02 00")
    io_code += bytes.fromhex("41 01 41 00 41 01 41 10 10 01 0b")
    (directory / "QTESTWLP.BIN").write_bytes(module(loop, False))
    (directory / "QTESTWNM.BIN").write_bytes(numeric_module())
    (directory / "QTESTWOB.BIN").write_bytes(module(bytes.fromhex("00 41 7f 28 02 00 0b")))
    (directory / "QTESTWNF.BIN").write_bytes(module(bad_conversion, False))
    (directory / "QTESTWIO.BIN").write_bytes(module(io_code, imports=("fd_read", "fd_write"), data=vector))
    (directory / "QTESTIN.BIN").write_bytes(b"wasmcopy")
    (directory / "QTESTJIT.BIN").write_bytes(jit_benchmark())
    (directory / "QTESTJOP.BIN").write_bytes(jit_opcodes_module())


def verify_jit_profiles(lines, expect_jop=True):
    pattern = re.compile(r"uwasm: elapsed_us=(\d+) native_calls=(\d+) interpreted_calls=(\d+)")
    samples = [tuple(map(int, match.groups())) for line in lines if (match := pattern.search(line))]
    if expect_jop:
        if len(samples) < 4:
            raise RuntimeError(f"Expected 4 Wasm profile samples (JOP + JIT), got {samples}")
        jop_prof, jop_jit, bench_prof, bench_jit = samples[-4:]
        if (jop_prof[1], jop_prof[2]) != (0, 3) or (jop_jit[1], jop_jit[2]) != (2, 1):
            raise RuntimeError(f"Unexpected JOP dispatch counts: profile={jop_prof} jit={jop_jit}")
    else:
        if len(samples) < 2:
            raise RuntimeError(f"Expected 2 Wasm profile samples, got {samples}")
        bench_prof, bench_jit = samples[-2:]
    if (bench_prof[1], bench_prof[2]) != (0, 1801) or (bench_jit[1], bench_jit[2]) != (1800, 1):
        raise RuntimeError(f"Unexpected JIT dispatch counts: profile={bench_prof} jit={bench_jit}")
    if bench_prof[0] <= 0 or bench_jit[0] <= 0 or bench_prof[0] <= bench_jit[0] * 2:
        raise RuntimeError(f"Expected a 2x Wasm JIT speedup, observed {bench_prof[0]} us vs {bench_jit[0]} us")
    return bench_prof[0], bench_jit[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", help="Output directory for core WebAssembly fixtures")
    args = parser.parse_args()
    write_core_wasm_fixtures(args.directory)


if __name__ == "__main__":
    main()
