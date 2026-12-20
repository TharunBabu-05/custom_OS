"""Qualify portable POSIX core, signed native/Wasm delivery, utilities and SDK debug identity."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
CROSS = SDK["ARCH"]
WASM = runpy.run_path(str(ROOT / "scripts/wasm_fixtures.py"))
REPO = SDK["REPO"]
READ_FILE = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))["read_file"]
UTILITIES = ("GREP", "WC", "HEAD", "TAIL", "CUT", "SORT", "UNIQ", "TR", "CMP", "HEXDUMP", "FORTH", "UWASM")


def build(sdk, target, compiler, destination, *sources, options=()):
    subprocess.run([sys.executable, sdk / "build.py", "--target", target, "--cc", compiler,
                    *options, "-o", destination, *sources], check=True)


def clock_module():
    # WASI clock_time_get(i32, i64, i32) -> i32. Return its errno from main.
    field, section = WASM["field"], WASM["section"]
    return WASM["HEADER"] + b"".join((
        section(1, b"\x02\x60\x03\x7f\x7e\x7f\x01\x7f" + WASM["signature"](0, 1)),
        section(2, b"\x01" + field(b"wasi_snapshot_preview1") + field(b"clock_time_get") + b"\x00\x00"),
        section(3, b"\x01\x01"), section(5, b"\x01\x01\x01\x01"),
        section(7, b"\x01" + field(b"main") + b"\x00\x01"),
        section(10, b"\x01" + field(bytes.fromhex("00 41 01 42 00 41 00 10 00 0b")))))


def verify(args, work):
    sdk = work / "sdk"
    with ZipFile(args.sdk) as archive:
        archive.extractall(sdk)
    project = work / "empty-project"
    subprocess.run([sys.executable, sdk / "build.py", "init", project], check=True)
    fixtures = work / "fixtures"
    WASM["write_core_wasm_fixtures"](fixtures)
    (fixtures / "CLOCK.BIN").write_bytes(clock_module())
    (fixtures / "SOCKET.BIN").write_bytes(WASM["module"](b"\x00\x41\x00\x0b", imports=("sock_recv",)))
    tcp_code = bytes.fromhex("01 01 7f 41 00 41 18 41 01 41 10 10 00 1a"
                             "41 03 41 00 41 01 41 10 10 00 22 00 04 40 20 00 0f 0b"
                             "41 01 41 00 41 01 41 10 10 01 0b")
    vectors = struct.pack("<II",32,8) + bytes(16) + struct.pack("<II",40,1)
    (fixtures / "TCP.BIN").write_bytes(WASM["module"](tcp_code, imports=("fd_read", "fd_write"), data=vectors))
    (fixtures / "HELLO.TXT").write_bytes(b"hello")
    (fixtures / "WORDS.TXT").write_bytes("zeta\nalpha\nalpha\ncafé\n".encode())
    (fixtures / "SCRIPT.FTH").write_text(": square dup * ; 7 square 49 = assert 49 . cr\n", encoding="ascii")
    native = {}
    for arch in CROSS["ARCH"]:
        folder = work / arch
        folder.mkdir()
        cc = args.arm_gcc if arch == "aarch64" else args.clang
        build(sdk, arch, cc, folder / "PROJECT.ELF", project / "main.c", project / "message.c")
        build(sdk, arch, cc, folder / "PXCORE.ELF", ROOT / "tests/sdk_posix_core.c", options=("--posix",))
        build(sdk, arch, cc, folder / "PKGAPPLY.ELF", *sorted((sdk / "src").glob("*.c")))
        build(sdk, arch, cc, folder / "DBGCORE.ELF", ROOT / "user/applications/portdiag.c", options=("--debug",))
        build(sdk, arch, cc, folder / "WPEER.ELF", ROOT / "tests/sdk_wasm_peer.c")
        native[arch] = folder / "PROJECT.ELF"

    openssl = REPO["default_openssl"]()
    key = work / "test.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    manifests = work / "catalog.json"
    compat = work / "compat.txt"
    compat.write_text("sdk=1\nabi=1\narch=any\nrequires=native\n", encoding="ascii")
    entries = [{"name": "portable", "version": "1", "arch": arch,
                "files": {"main.elf": str(path), "compat.txt": str(compat)}} for arch, path in native.items()]
    manifests.write_text(json.dumps({"packages": entries}), encoding="ascii")
    catalog, pin = REPO["build"](manifests, key, openssl)
    (fixtures / "NATIVE.OPR").write_bytes(catalog)
    compat.write_text("abi=2\nrequires=unavailable_device\n", encoding="ascii")
    (fixtures / "BADABI.OPR").write_bytes(REPO["build"](manifests, key, openssl)[0])
    compat.write_text("abi=1\nrequires=unavailable_device\n", encoding="ascii")
    (fixtures / "BADFEAT.OPR").write_bytes(REPO["build"](manifests, key, openssl)[0])
    compat.write_text("abi=1\nrequires=native\n", encoding="ascii")
    manifests.write_text(json.dumps({"packages": [entries[0]]}), encoding="ascii")
    (fixtures / "ARM.OPR").write_bytes(REPO["build"](manifests, key, openssl)[0])
    compat.write_text("sdk=1\nabi=1\narch=any\nrequires=wasm\n", encoding="ascii")
    manifests.write_text(json.dumps({"packages": [{"name": "portable", "version": "1", "arch": "any",
        "files": {"main.wasm": str(fixtures / "QTESTWIO.BIN"), "compat.txt": str(compat)}}]}), encoding="ascii")
    wasm_catalog = REPO["build"](manifests, key, openssl)[0]
    (fixtures / "WASM.OPR").write_bytes(wasm_catalog)
    (fixtures / "BADWASM.OPR").write_bytes(wasm_catalog[:-1] + bytes([wasm_catalog[-1] ^ 1]))
    (fixtures / "PIN.TXT").write_text(pin, encoding="ascii")
    results = {}
    for arch in CROSS["ARCH"]:
        folder = work / arch
        apps = ROOT / "build" / SDK["BUILDS"][arch]
        source, disk = folder / "source.img", folder / "guest.img"
        SDK["make_disk"](arch, source, [*folder.glob("*.ELF"), *fixtures.iterdir(),
                                       *(apps / f"{name}.ELF" for name in UTILITIES)])
        SDK["V7"]["format_copy"](source, disk, 32, path_cow=True)
        with CROSS["start"](arch, disk, args.output / f"{arch}.log", serial_socket=True, network=True) as guest:
            if arch == "aarch64":
                guest.boot(data_expected="/data: OurFS v7", net=True)
                guest.expect("appshell", "OurOS EL0 shell")
            else:
                CROSS["shell"](guest, arch, True)
            guest.app("run /boot/PROJECT.ELF", r"^PASS: OurOS SDK project\.$")
            guest.app("run /boot/PXCORE.ELF /boot/HELLO.TXT", "PASS: POSIX core")
            guest.send("cat /boot/WORDS.TXT | sort | uniq")
            for line in ("alpha", "café", "zeta"):
                guest.wait(f"^{line}$")
            guest.wait(r"^pipeline exit=0$")
            guest.app("grep absent /boot/WORDS.TXT", status=1)
            guest.app("forth /boot/SCRIPT.FTH", r"^49\s*$")
            apply = "run /boot/PKGAPPLY.ELF"
            native_tail = "/boot/PIN.TXT portable 1 /data/native.elf"
            guest.app(f"{apply} /boot/NATIVE.OPR {native_tail}", "Signed service installed")
            guest.app(f"{apply} /boot/BADABI.OPR {native_tail}", "Package incompatible", status=5)
            guest.app(f"{apply} /boot/BADFEAT.OPR {native_tail}", "missing capability unavailable_device", status=5)
            if arch != "aarch64":
                guest.app(f"{apply} /boot/ARM.OPR {native_tail}", "No matching package architecture", status=2)
            guest.app("run /data/native.elf", r"^PASS: OurOS SDK project\.$")
            wasm_tail = "/boot/PIN.TXT portable 1 /data/portable.wasm"
            guest.app(f"{apply} /boot/WASM.OPR {wasm_tail}", "Signed Wasm module installed")
            guest.app(f"{apply} /boot/BADWASM.OPR {wasm_tail}", "Invalid catalog or signing key", status=1)
            guest.app("uwasm /data/portable.wasm /boot/QTESTIN.BIN /data/wasm-copy")
            guest.app("uwasm /boot/CLOCK.BIN", status=76)
            guest.app("uwasm --clock /boot/CLOCK.BIN")
            guest.app("uwasm -v /boot/SOCKET.BIN", "unsupported module", status=1)
            guest.app("uwasm /boot/TCP.BIN", status=8)
            guest.expect("/boot/WPEER.ELF | /boot/UWASM.ELF --tcp 127.0.0.1 7143 /boot/TCP.BIN -", r"^wasmnet$")
            guest.wait(r"^pipeline exit=0$")
            guest.app("uwasm --jit /boot/QTESTWLP.BIN", r"native_calls=0 interpreted_calls=1")
            guest.app("uwasm /boot/QTESTWOB.BIN", "execution trap or resource limit", status=1)
            guest.send("run /boot/DBGCORE.ELF")
            digest = guest.wait(r"^Core image SHA256 ([0-9a-f]{64})$")[1]
            pc = guest.wait(r"^Core fault PC (0x[0-9a-f]{16})$")[1]
            guest.wait(r"^child exit=0$")
            elf = folder / "DBGCORE.ELF"
            assert digest == hashlib.sha256(elf.read_bytes()).hexdigest()
            command = [sys.executable, sdk / "build.py", "symbolize", elf, pc,
                       "--addr2line", args.addr2line, "--build-id", digest]
            symbols = subprocess.check_output(command, text=True)
            assert "portdiag.c:" in symbols and "fault_test" in symbols, symbols
            bad = subprocess.run([*command[:-1], "0" * 64], capture_output=True, text=True)
            assert bad.returncode and "build ID mismatch" in bad.stderr
            CROSS["stop"](guest, arch)
        assert READ_FILE(disk, "wasm-copy")[0] == b"wasmcopy", f"{arch}: Wasm output differs"
        assert READ_FILE(disk, "portable.wasm")[0] == (fixtures / "QTESTWIO.BIN").read_bytes(), f"{arch}: Wasm module differs"
        assert READ_FILE(disk, "native.elf")[0] == native[arch].read_bytes(), f"{arch}: installed native ELF differs"
        results[arch] = {"outcome": "PASS", "debug_build_id": digest, "source": symbols.strip(),
                         "wasm_catalog_sha256": hashlib.sha256(wasm_catalog).hexdigest()}
        print(f"PASS: {arch} portable application profile", flush=True)
    (args.output / "portable-apps.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("sdk", "arm-gcc", "clang", "addr2line", "output"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    for name, value in vars(args).items():
        setattr(args, name, value.resolve())
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as raw:
        verify(args, Path(raw))


if __name__ == "__main__":
    main()
