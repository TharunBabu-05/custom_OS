#!/usr/bin/env python3
"""Merge kernel coverage maps from QEMU suites and enforce a floor (task 618).

A scripts/build.ps1 -KernelCoverage kernel calls __sanitizer_cov_trace_pc
at the start of every basic block; the call's return address selects a bit
in kcov_map. scripts/kcov/sitecustomize.py saves the map from each QEMU
guest into OUROS_KCOV_DIR. This script finds every such call in the ELF's
.text (a BL to __sanitizer_cov_trace_pc), assigns it to a source through the
linker map (one input section per function), ORs all saved maps, and reports
blocks reached per source and per function.

The shared core (kernel/process, kernel/syscall, kernel/scheduler) must stay
at or above the block-weighted total and the per-file floors in
docs/kernel-coverage-floor.json. --update raises floors to a margin below this
run (5 points per file, 2 for the total), never lowering one.

    python scripts/kernel-coverage.py --elf build/handoff-test/kernel.elf \\
        --dumps build/kcov-dumps [--report build/kernel-coverage] [--update]
"""

import argparse
import bisect
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FLOOR = ROOT / "docs/kernel-coverage-floor.json"
CORE = ("kernel/process/", "kernel/syscall/", "kernel/scheduler/")
FILE_MARGIN, TOTAL_MARGIN = 5, 2


def elf_tables(data):
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise SystemExit("FAIL: expected a little-endian ELF64 kernel")
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
    names_offset = sections[shstrndx][4]

    def name_at(base, offset):
        start = base + offset
        return data[start:data.index(b"\0", start)].decode("ascii", "replace")

    named = {name_at(names_offset, s[0]): s for s in sections}
    symbols = {}
    for section in sections:
        if section[1] != 2:
            continue
        strings = sections[section[6]][4]
        for at in range(section[4], section[4] + section[5], section[9]):
            name_offset, _info, _other, _shndx, value, size = struct.unpack_from("<IBBHQQ", data, at)
            symbols[name_at(strings, name_offset)] = (value, size)
    return named, symbols


def call_sites(data, text, target):
    """Addresses of BL instructions in .text that call target."""
    _name, _kind, _flags, address, offset, size, *_ = text
    sites = []
    for at, (word,) in zip(range(address, address + size, 4), struct.iter_unpack("<I", data[offset:offset + size])):
        if word & 0xFC000000 == 0x94000000:
            imm = word & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 1 << 26
            if at + imm * 4 == target:
                sites.append(at)
    return sites


def sources_by_object():
    """Build object names (scripts/build.ps1: path with / and . as _) to sources."""
    listed = subprocess.run(["git", "ls-files", "*.c", "*.S"], cwd=ROOT, capture_output=True, text=True, check=True)
    return {re.sub(r"[/\\.]", "_", path) + ".o": path for path in listed.stdout.split()}


def function_ranges(map_text, objects):
    """(start, end, source, function) for each .text input section in a GNU ld map."""
    ranges = []
    pending = None
    pattern = re.compile(r"^\s*(?:(\.text\.\S+)\s+)?0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+\.o)\s*$")
    for line in map_text.splitlines():
        if re.match(r"^ \.text\.\S+$", line):
            pending = line.strip()
            continue
        match = pattern.match(line)
        if match and (match.group(1) or pending):
            section = match.group(1) or pending
            start, size = int(match.group(2), 16), int(match.group(3), 16)
            source = objects.get(Path(match.group(4)).name)
            if size and start and source:  # discarded sections sit at 0
                ranges.append((start, start + size, source, section[len(".text."):]))
        pending = None
    ranges.sort()
    return ranges


def load_maps(directory, elf_digest, size):
    combined = bytearray(size)
    used = 0
    for meta in sorted(directory.glob("*.json")):
        info = json.loads(meta.read_text(encoding="utf-8"))
        if info.get("elf_sha256") != elf_digest:
            continue
        for dump in sorted(directory.glob(meta.stem + "-*.bin")):
            data = dump.read_bytes()[:size]
            for i, byte in enumerate(data):
                if byte:
                    combined[i] |= byte
            used += 1
    return combined, used


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--elf", type=Path, required=True)
    cli.add_argument("--map", type=Path, help="linker map (default: kernel.map beside the ELF)")
    cli.add_argument("--dumps", type=Path, required=True)
    cli.add_argument("--report", type=Path, default=ROOT / "build/kernel-coverage")
    cli.add_argument("--floor", type=Path, default=FLOOR)
    cli.add_argument("--update", action="store_true")
    args = cli.parse_args()
    data = args.elf.read_bytes()
    sections, symbols = elf_tables(data)
    for needed in ("__sanitizer_cov_trace_pc", "__text_start", "kcov_map"):
        if needed not in symbols:
            raise SystemExit(f"FAIL: {args.elf} is not a -KernelCoverage kernel (no {needed})")
    text_start = symbols["__text_start"][0]
    sites = call_sites(data, sections[".text"], symbols["__sanitizer_cov_trace_pc"][0])
    ranges = function_ranges((args.map or args.elf.with_name("kernel.map")).read_text(errors="replace"),
                             sources_by_object())
    starts = [r[0] for r in ranges]
    bitmap, used = load_maps(args.dumps, hashlib.sha256(data).hexdigest(), symbols["kcov_map"][1])
    if not used:
        raise SystemExit(f"FAIL: no coverage map in {args.dumps} matches {args.elf}")
    files, functions = {}, {}
    unassigned = 0
    for site in sites:
        index = bisect.bisect_right(starts, site) - 1
        if index < 0 or site >= ranges[index][1]:
            unassigned += 1
            continue
        _start, _end, source, function = ranges[index]
        slot = (site + 4 - text_start) >> 2
        hit = bool(bitmap[slot >> 3] >> (slot & 7) & 1) if slot >> 3 < len(bitmap) else False
        total, reached = files.get(source, (0, 0))
        files[source] = (total + 1, reached + hit)
        total, reached = functions.get((source, function), (0, 0))
        functions[(source, function)] = (total + 1, reached + hit)
    all_blocks = sum(t for t, _ in files.values())
    all_hit = sum(h for _, h in files.values())
    core = {path: value for path, value in files.items() if path.startswith(CORE)}
    core_blocks = sum(t for t, _ in core.values())
    core_hit = sum(h for _, h in core.values())
    if not core_blocks:
        raise SystemExit("FAIL: no shared-core blocks found; is the shared core instrumented?")
    percent = lambda pair: 100.0 * pair[1] / pair[0] if pair[0] else 100.0
    core_percent = 100.0 * core_hit / core_blocks

    args.report.mkdir(parents=True, exist_ok=True)
    report = {
        "elf": str(args.elf), "maps": used, "blocks": all_blocks, "reached": all_hit,
        "unassigned_blocks": unassigned, "shared_core": {"blocks": core_blocks, "reached": core_hit},
        "files": {path: {"blocks": t, "reached": h} for path, (t, h) in sorted(files.items())},
        "unreached_functions": sorted(f"{s}:{f}" for (s, f), (t, h) in functions.items()
                                      if not h and s.startswith(CORE)),
    }
    (args.report / "kernel-coverage.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    lines = [f"# Kernel coverage\n", f"{used} saved maps; {all_hit} of {all_blocks} blocks "
             f"({100.0 * all_hit / all_blocks:.1f}%) in the kernel; shared core {core_hit} of {core_blocks} "
             f"({core_percent:.1f}%).\n", "| Source | Blocks | Reached |", "| --- | ---: | ---: |"]
    for path, pair in sorted(files.items(), key=lambda item: (-item[1][0], item[0])):
        lines.append(f"| {path} | {pair[0]} | {percent(pair):.1f}% |")
    (args.report / "kernel-coverage.md").write_text("\n".join(lines) + "\n", encoding="utf-8")

    floor = json.loads(args.floor.read_text(encoding="utf-8")) if args.floor.exists() else {
        "description": __doc__.splitlines()[0], "shared_core": 0, "files": {}}
    problems = []
    for path, value in sorted(core.items()):
        print(f"{path}: {percent(value):.1f}% of {value[0]} blocks (floor {floor['files'].get(path, 0)})")
        if percent(value) + 1e-9 < floor["files"].get(path, 0):
            problems.append(f"{path} fell to {percent(value):.1f}% (floor {floor['files'][path]})")
    for path in floor["files"]:
        if path not in core:
            problems.append(f"{path} has a floor but no instrumented blocks")
    if core_percent + 1e-9 < floor["shared_core"]:
        problems.append(f"shared core fell to {core_percent:.1f}% (floor {floor['shared_core']})")
    if args.update:
        # Guests run with different timing each time, so floors sit a margin
        # below this run: 5 points per file, 2 for the total.
        floor["files"] = {path: max(floor["files"].get(path, 0), int(percent(value)) - FILE_MARGIN, 0)
                          for path, value in sorted(core.items())}
        floor["shared_core"] = max(floor["shared_core"], int(core_percent) - TOTAL_MARGIN)
        args.floor.write_text(json.dumps(floor, indent=2) + "\n", encoding="utf-8")
        print(f"Updated {args.floor}")
    if problems and not args.update:
        for problem in problems:
            print(f"FAIL: {problem}")
        return 1
    print(f"PASS: shared core {core_percent:.1f}% of {core_blocks} blocks (floor {floor['shared_core']}); "
          f"kernel {100.0 * all_hit / all_blocks:.1f}% of {all_blocks} blocks from {used} maps; "
          f"report in {args.report}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
