
"""Verify the native linker, debugger, allocation tracing, and Wasm on scratch media."""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import socket
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/handoff-test"
Guest = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))["Guest"]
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
        entries.append(field(b"wasi_snapshot_preview1") + field(name.encode()) + b"\x00" + leb(len(types)-1))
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
            constant((rounds*additions*delta + 2**31) % 2**32 - 2**31) + b"\x47\x0b")
    return HEADER + b"".join((section(1,b"\x02"+signature(1,1)+signature(0,1)),section(3,b"\x02\x00\x01"),
                             section(7,b"\x01"+field(b"main")+b"\x00\x01"),
                             section(10,b"\x02"+field(helper)+field(main))))


def fixtures(directory):
    directory.mkdir(parents=True, exist_ok=True)
    files = {
        "QTESTLU.BIN": """
local values = {7, 19, 1}
table.sort(values)
local co = coroutine.create(function(x) return x + 0.25 end)
local ok, value = coroutine.resume(co, values[2])
assert(ok and value == 7.25)
store_text('/data/lua-state', 'lua-5.4-persistent')
print('PASS: upstream Lua tables, coroutine, floating point and durable store')
""",
        "QTESTLR.BIN": "assert(load_text('/data/lua-state') == 'lua-5.4-persistent')\nprint('PASS: Lua restored file after reboot')\n",
        "QTESTCB.BIN": """
int increment(int value);
int apply(int (*callback)(int), int value) { return callback(value); }
int main(void) {
    int (*callback)(int) = increment;
    if (apply(callback, 40) != 41) { return 1; }
    return 0;
}
""",
        "QTESTCI.BIN": "int increment(int value) { return value + 1; }\n",
        "QTESTCX.BIN": """
int increment(int value) { return value + 1; }
int main(void) { int (*callback)(int) = increment; if (callback(9) != 10) { return 1; } return 0; }
""",
        "QTESTSTA.BIN": """
.text
.global _start
.extern main
_start:
 bl main
 mov x8, #0
 svc #0
""",
        "QTESTLIB.BIN": """
.text
.global helper
helper:
 adrp x9, delta
 add x9, x9, :lo12:delta
 ldr w10, [x9]
 add w0, w0, w10
 ret
.rodata
.balign 16
delta: .word 34
""",
        "QTESTDUP.BIN": """
.text
.global unused
.global main
main:
unused:
 mov w0, #99
 ret
""",
        "QTESTC.BIN": """
int helper(int n);
int hosthelper(int n);
int main(void) {
  if (helper(8) == 42 && hosthelper(7) == 14) {
    puts("mixed-link-ok");
    return 0;
  }
  return 1;
}
""",
        "QTESTDBG.BIN": """
.text
.global _start
_start:
 mov w0, #41
 add w0, w0, #1
 nop
 brk #13
 mov w0, #0
 mov x8, #0
 svc #0
""",
        "QTESTOPT.BIN": """
int main(void) {
    int n=0;
    int sum=0;
    while (n<1800000) {
        sum=sum+((3*5+7) * (n % 8));
        n=n+1;
    }
    if (sum==138600000) { return 0; }
    return 1;
    putchar(88);
}
""",
    }
    for name, text in files.items():
        (directory/name).write_bytes(text.lstrip().encode())
    # Independently assembled ET_REL input validates interoperability.
    asm = directory/"gnu-input.s"
    asm.write_text(".text\n.global hosthelper\nhosthelper:\n add w0,w0,w0\n ret\n", encoding="ascii")
    assembler = next((ROOT/".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-as.exe"))
    subprocess.run([assembler,"-o",directory/"QTESTGAS.BIN",asm],check=True)
    asm.unlink()
    watch_object=directory/"watchpoint.o"
    subprocess.run([assembler,"--gdwarf-4","-o",watch_object,ROOT/"tests/aarch64_watchpoint.S"],check=True)
    linker=assembler.with_name("aarch64-none-elf-ld.exe")
    subprocess.run([linker,"-z","max-page-size=4096","-T",ROOT/"tests/aarch64_watchpoint.ld",
                    "-o",directory/"QTESTWAT.BIN",watch_object],check=True)
    watch_object.unlink()

    # Write an iovec to stdout, return the WASI errno.
    vector = struct.pack("<II",32,8)
    data = vector+b"\x00"*(32-len(vector))+b"wasm-ok\n"
    invoke = bytes.fromhex("41 01 41 00 41 01 41 10 10 00")
    (directory/"QTESTWAS.BIN").write_bytes(module(b"\x00"+invoke+b"\x0b",imports=("fd_write",),data=data))
    # Read to the same iovec, then write its actual byte count to the output.
    code = bytes.fromhex("00 41 00 41 00 41 01 41 10 10 00 1a 41 04 41 10 28 02 00 36 02 00")
    code += bytes.fromhex("41 01 41 00 41 01 41 10 10 01 0b")
    (directory/"QTESTWIO.BIN").write_bytes(module(code,imports=("fd_read","fd_write"),data=vector))
    (directory/"QTESTIN.BIN").write_bytes(b"wasmcopy")
    # Increment a local via br_if to a loop, then assert its i32 result.
    loop = bytes.fromhex("01 01 7f 02 40 03 40 20 00 41 01 6a 22 00 41 05 48 0d 00 0b 0b 20 00 41 05 47 0b")
    (directory/"QTESTWLP.BIN").write_bytes(module(loop,False))
    (directory/"QTESTWBD.BIN").write_bytes(module(bytes.fromhex("00 6a 0b"),False))
    (directory/"QTESTWOB.BIN").write_bytes(module(bytes.fromhex("00 41 7f 28 02 00 0b")))
    (directory/"QTESTWFL.BIN").write_bytes(module(bytes.fromhex("00 03 40 0c 00 0b 41 00 0b"),False))
    # Typed table call returns zero through a result-carrying br_table.
    dispatch = bytes.fromhex("00 02 7f 41 00 11 00 00 41 00 0e 00 00 0b 0b")
    callee = bytes.fromhex("00 41 00 0b")
    indirect = HEADER + section(1,b"\x01"+signature(0,1)) + section(3,b"\x02\x00\x00")
    indirect += section(4,b"\x01\x70\x00\x01") + section(7,b"\x01"+field(b"main")+b"\x00\x00")
    indirect += section(9,b"\x01\x00\x41\x00\x0b\x01\x01")
    indirect += section(10,b"\x02"+field(dispatch)+field(callee))
    (directory/"QTESTWIT.BIN").write_bytes(indirect)
    # Store a wide integer and recover it unaligned. Aggregate each comparison
    # into one i32 result so the guest exit status checks every operation.
    wide = 0x1f3123456789abc
    numeric = bytes.fromhex("00 41 01 42") + signed_leb(wide) + bytes.fromhex("37 03 00 41 01 29 00 00 42")
    numeric += signed_leb(wide) + bytes.fromhex("52")
    numeric += float_constant(81, 32) + b"\x91" + float_constant(9, 32) + bytes.fromhex("5c 72")
    numeric += float_constant(2.5, 64) + b"\x9e" + float_constant(2, 64) + bytes.fromhex("62 72")
    numeric += float_constant(0, 32) + float_constant(-0.0, 32) + bytes.fromhex("96 bc 41")
    numeric += signed_leb(-2**31) + bytes.fromhex("47 72")
    numeric += float_constant(4294967297.25, 64) + bytes.fromhex("b0 42")
    numeric += signed_leb(4294967297) + bytes.fromhex("52 72 0b")
    (directory/"QTESTWNM.BIN").write_bytes(module(numeric))
    (directory/"QTESTWTY.BIN").write_bytes(module(bytes.fromhex("00 42 00 41 00 6a 0b"),False))
    bad_conversion = b"\x00" + float_constant(float("nan"),64) + bytes.fromhex("aa 0b")
    (directory/"QTESTWNF.BIN").write_bytes(module(bad_conversion,False))
    (directory/"QTESTWMV.BIN").write_bytes(HEADER)
    (directory/"QTESTJIT.BIN").write_bytes(jit_benchmark())


def compile_and_link(guest):
    guest.app("uasm -c /boot/QTESTSTA.BIN -o /data/start.o")
    guest.app("uasm -c /boot/QTESTLIB.BIN -o /data/helper.o")
    guest.app("uasm -c /boot/QTESTDUP.BIN -o /data/unused.o")
    guest.app("ucc -c /boot/QTESTC.BIN -o /data/main.o")
    guest.app("uar -c /data/dev.a /data/unused.o /data/helper.o")
    guest.app("uar -t /data/dev.a",r"^helper.o$")
    guest.app("uld -o /data/mixed.elf /data/start.o /data/main.o /data/dev.a",r"undefined symbol hosthelper",status=1)
    guest.app("uld -o /data/mixed.elf /data/start.o /data/main.o /boot/QTESTGAS.BIN /data/dev.a")
    guest.app("run /data/mixed.elf",r"^mixed-link-ok$")
    guest.app("uld -o /data/mixed.elf /data/start.o /data/main.o /data/unused.o",r"duplicate symbol main",status=1)
    guest.app("run /data/mixed.elf",r"^mixed-link-ok$")
    print("PASS: GNU-compatible ET_REL, native archive and lazy extraction, mixed C/asm relocation and link errors.",flush=True)
    guest.app("ucc -O0 /boot/QTESTOPT.BIN -o /data/plain.elf")
    guest.app("ucc /boot/QTESTOPT.BIN -o /data/opt.elf")
    result = guest.app("run -t 60 perf ucc /data/plain.elf /data/opt.elf",
                       r"PERF ucc baseline_us=(\d+) optimized_us=(\d+) samples=5 ratio=(\d+)%",timeout=70)
    print(result.group(),flush=True)
    if int(result.group(2))>=int(result.group(1)):
        raise RuntimeError("The constant-heavy optimization fixture did not run faster")


def debug(guest):
    guest.app("uasm -g /data/debug.map /boot/QTESTDBG.BIN -o /data/debug.elf")
    guest.send("udbg /data/debug.elf /data/debug.map /boot/QTESTDBG.BIN")
    entry=guest.wait(r"entry pc=0x([0-9a-f]+)").group(1)
    guest.wait(r"^4  .*mov w0, #41$")
    guest.wait(r"^regs \| .*dis \[ADDRESS\]")
    guest.send("dis")
    guest.wait(r"^0x[0-9a-f]+ .*movz$")
    guest.send("peek 0")
    guest.wait(r"address is outside executable text")
    guest.send("step")
    guest.wait(r"step pc=0x[0-9a-f]+ .*x0=0x29")
    guest.send("break 0x"+format(int(entry,16)+8,"x"))
    guest.wait("breakpoint updated")
    guest.send("cont")
    guest.wait(r"breakpoint pc=0x[0-9a-f]+ .*x0=0x2a")
    guest.send("step")
    guest.wait(r"step pc=0x[0-9a-f]+ .*x0=0x2a")
    guest.send("cont")
    guest.wait(r"breakpoint pc=0x[0-9a-f]+ .*x0=0x2a")
    guest.send("skip")
    guest.wait("breakpoint pc")
    guest.send("cont")
    guest.wait(r"^debuggee exit=0$")
    guest.wait(r"^child exit=0$")
    guest.app("runlim 0 udbg /data/debug.elf",r"udbg: cannot start traced child",status=1)
    print("PASS: traced child, mapped source, private RX breakpoint, hardware single-step, native BRK, exit, and restricted launch.",flush=True)


def trace_and_wasm(guest):
    guest.send("export UOS_MALLOC_TRACE=1")
    guest.app("run /boot/LIBCCHK.ELF trace",r"^malloc trace: leaks=1 bytes=43 invalid=1 bounds=1$")
    if not any(re.search(r"bounds error", line) for line in guest.lines) or not any(
            re.search(r"double free", line) for line in guest.lines) or not any(
            re.search(r"leak ptr=.*bytes=43 stack=0x[1-9a-f]", line) for line in guest.lines):
        raise RuntimeError("The heap report omitted bounds, double-free, or allocation stack evidence")
    guest.app("run /boot/DYNCHK.ELF trace",r"^malloc trace: leaks=1 bytes=19 invalid=0 bounds=0$")
    guest.send("unsetenv UOS_MALLOC_TRACE")
    guest.app("uwasm /boot/QTESTWAS.BIN",r"^wasm-ok$")
    guest.app("uwasm /boot/QTESTWLP.BIN")
    guest.app("uwasm /boot/QTESTWIT.BIN")
    guest.app("uwasm /boot/QTESTWNM.BIN")
    guest.app("uwasm -v /boot/QTESTWMV.BIN",r"^uwasm: valid WebAssembly module$")
    guest.app("uwasm /boot/QTESTWIO.BIN /boot/QTESTIN.BIN /data/wasm-copy")
    guest.app("cmp /data/wasm-copy /boot/QTESTIN.BIN")
    guest.app("uwasm /boot/QTESTWBD.BIN",r"invalid or unsupported module",status=1)
    guest.app("uwasm /boot/QTESTWTY.BIN",r"invalid or unsupported module",status=1)
    guest.app("uwasm /boot/QTESTWNF.BIN",r"execution trap or resource limit",status=1)
    guest.app("uwasm /boot/QTESTWOB.BIN",r"execution trap or resource limit",status=1)
    guest.app("uwasm /boot/QTESTWFL.BIN",r"execution trap or resource limit",status=1,timeout=25)
    benchmark_jit(guest)
    print("PASS: heap diagnostics, Wasm file/stdout I/O, typed integer/FP execution, control flow, validation and traps.",flush=True)


def benchmark_jit(guest):
    guest.app("run /boot/VMCHK.ELF jit",r"^PASS: one-way JIT W\^X")
    pattern=r"uwasm: elapsed_us=(\d+) native_calls=(\d+) interpreted_calls=(\d+)"
    timings=[]
    for mode, calls in (("--profile",0),("--jit",1800)):
        guest.app(f"uwasm {mode} /boot/QTESTJIT.BIN",pattern)
        elapsed,native,interpreted=map(int,next(re.search(pattern,line) for line in reversed(guest.lines)
                                                 if re.search(pattern,line)).groups())
        if native!=calls or interpreted!=1801-calls or elapsed<=0:
            raise RuntimeError(f"Incorrect Wasm backend accounting for {mode}")
        timings.append(elapsed)
    if timings[0]<=timings[1]*2:
        raise RuntimeError(f"Expected a 2x Wasm JIT speedup, observed {timings}")
    print(f"PASS: Wasm JIT result and dispatch accounting matched; {timings[0]} us interpreted, {timings[1]} us JIT.")
    guest.app("uwasm --jit /boot/QTESTWOB.BIN",r"execution trap or resource limit",status=1)


def check_callbacks(guest):
    guest.app("ucc /boot/QTESTCX.BIN -o /data/callback.elf")
    guest.app("run /data/callback.elf")
    guest.app("uasm -c /boot/QTESTSTA.BIN -o /data/cbstart.o")
    guest.app("ucc -c /boot/QTESTCB.BIN -o /data/cbcall.o")
    guest.app("ucc -c /boot/QTESTCI.BIN -o /data/cbimpl.o")
    guest.app("uld -o /data/cblink.elf /data/cbstart.o /data/cbcall.o /data/cbimpl.o")
    guest.app("run /data/cblink.elf")
    print("PASS: generated native indirect calls and linked a function address across ELF objects.")


def check_lua(image):
    qemu=runpy.run_path(str(ROOT/"scripts/perf-bench.py"))
    with tempfile.TemporaryDirectory(dir=OUT,prefix="lua-") as directory:
        disk=Path(directory)/"lua.qcow2"
        phases=(("QTESTLU.BIN","PASS: upstream Lua tables, coroutine, floating point and durable store"),
                ("QTESTLR.BIN","PASS: Lua restored file after reboot"))
        for index,(fixture,marker) in enumerate(phases):
            with qemu["guest_machine"](qemu["QEMU"],OUT/"kernel.bin",image,disk,reuse=bool(index)) as (guest,_):
                guest.check("appshell","OurOS EL0 shell")
                guest.check(f"run -t 20 /boot/LUA54.ELF /boot/{fixture}",marker,25)
                guest.wait("child exit=0")
                guest.check("exit","App resources restored")
                guest.check("fileinfo","Open files: 0/16")
                guest.check("poweroff","Poweroff: storage synchronized and idle")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("QEMU exited unsuccessfully")
                print(marker)


def run(image, wasm_only=False):
    qemu=ROOT/".dist/qemu/qemu-system-aarch64.exe"
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        port=sock.getsockname()[1]
    with tempfile.TemporaryDirectory(dir=OUT,prefix="toolchain-") as directory:
        scratch=Path(directory)/"scratch.img"
        shutil.copyfile(image,scratch)
        with Guest(qemu,OUT/"kernel.bin",scratch,port,OUT/"toolchain-qemu.log") as guest:
            guest.boot()
            guest.shell()
            if wasm_only:
                benchmark_jit(guest)
            else:
                check_callbacks(guest)
                compile_and_link(guest)
                debug(guest)
                trace_and_wasm(guest)
                guest.app("run /boot/GOVCHK.ELF filter",r"^PASS: irreversible syscall filters")
            guest.monitor()
            guest.expect("fileinfo","Open files: 0/16")
            guest.expect("poweroff","Poweroff: storage synchronized and idle")
            if guest.process.wait(timeout=10):
                raise RuntimeError("QEMU exited unsuccessfully")


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    args=cli.add_mutually_exclusive_group(required=True)
    args.add_argument("--fixtures",type=Path)
    args.add_argument("--image",type=Path)
    suite=cli.add_mutually_exclusive_group()
    suite.add_argument("--wasm-only",action="store_true")
    suite.add_argument("--lua-only",action="store_true")
    options=cli.parse_args()
    if options.fixtures:
        fixtures(options.fixtures)
    elif options.lua_only:
        check_lua(options.image.resolve(strict=True))
    else:
        run(options.image.resolve(strict=True), options.wasm_only)
