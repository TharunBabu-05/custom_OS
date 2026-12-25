"""Report twelve seeded memory bugs with the whole-kernel sanitizer (task 565).

The -DebugMemory handoff-test kernel shadows RAM at a fixed offset, so the
compiler's stack redzones, registered globals and freed pages are checked as
well as the heap. `kasantest` runs twelve seeded bugs in an instrumented
object (kernel/memory/kasan_probes.c): heap overflow, underflow and use after
free, heap and page double free, page use after free, global overflow,
stack overflow and stack use after return. Each must be reported as its own
kind with the faulting access (kind, read or write, size, address, pc). Heap
and page bugs must carry an allocation backtrace (and a free backtrace for
use after free and double free) that resolves, with the kernel ELF, to the
probe that made the object. Globals must be named and stack bugs must name
the probe's frame. The kernel must contain every probe and keep answering,
on two CPUs.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
ADDR2LINE = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-addr2line.exe"), None)
# (reported kind, probe function, needs an allocation trace, needs a free trace)
PROBES = [
    ("heap-buffer-overflow", "heap_overflow_write", True, False),
    ("heap-buffer-overflow", "heap_overflow_read", True, False),
    ("heap-buffer-underflow", "heap_underflow", True, False),
    ("heap-use-after-free", "heap_use_after_free_read", True, True),
    ("heap-use-after-free", "heap_use_after_free_write", True, True),
    ("double-free", "heap_double_free", True, True),
    ("page-use-after-free", "page_use_after_free", True, True),
    ("page-double-free", "page_double_free", True, True),
    ("global-buffer-overflow", "seeded_global", False, False),
    ("global-buffer-overflow", "seeded_table", False, False),
    ("stack-buffer-overflow", "stack_overflow", False, False),
    ("stack-use-after-return", "returned_frame", False, False),
]
# The function making the bad access, where it is not the probe named above.
ACCESSOR = {"seeded_global": "global_overflow_write", "seeded_table": "global_overflow_read",
            "returned_frame": "stack_use_after_return"}


def functions(elf, pcs):
    if not pcs:
        return []
    tool = str(ADDR2LINE) if ADDR2LINE else "aarch64-none-elf-addr2line"
    output = subprocess.run([tool, "-f", "-e", str(elf), *pcs], capture_output=True, text=True, check=True).stdout
    return output.splitlines()[0::2]


def collect(guest, timeout=120):
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(1, deadline - time.monotonic()))
        lines.append(line)
        if "kasantest reported" in line:
            return lines
    raise RuntimeError("kasantest did not finish:\n" + "\n".join(lines))


def reports(lines):
    """Split the KASAN lines into one block per probe result line."""
    blocks, current = [], []
    for line in lines:
        if line.startswith("KASAN: "):
            current.append(line)
        elif re.match(r"(FAIL: )?kasantest \d+ ", line):
            blocks.append((line, current))
            current = []
    return blocks


def run(kernel, elf):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "2",
            "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            info = guest.check("kasaninfo", "KASAN whole-kernel shadow", 20)
            time.sleep(0.5)
            guest.send("kasantest")
            lines = collect(guest)
            time.sleep(0.5)
            after = guest.check("kasaninfo", "KASAN whole-kernel shadow", 20)
        finally:
            process.kill()
            process.wait()
    fields = dict(re.findall(r"(\w+)=(\S+)", info))
    assert int(fields["ram_bytes"]) == 256 << 20 and int(fields["globals"]) > 1000, info
    assert fields["use_after_return"] == "on" and int(fields["modules"]) > 100, info
    assert "use_after_return=on" in after, after
    assert any("PASS: kasantest reported 12/12 seeded bugs." in line for line in lines), "\n".join(lines)
    blocks = reports(lines)
    assert len(blocks) == len(PROBES), "\n".join(lines)
    for index, ((result, block), (kind, probe, alloc, freed)) in enumerate(zip(blocks, PROBES), 1):
        assert result == f"kasantest {index} {kind} reported", (result, block)
        head = re.match(r"KASAN: (\S+) (read|write|free) of size (\d+) at 0x([0-9a-f]+) pc=0x([0-9a-f]+)$", block[0])
        assert head and head[1] == kind, block
        pcs = {label: re.findall(r"pc=0x([0-9a-f]+)", line)
               for line in block for label in ("allocated by:", "freed by:", "frame of pc=", "accessed from:")
               if label in line}
        if alloc:
            assert probe in functions(elf, pcs.get("allocated by:", [])), (probe, block)
        if freed:
            assert probe in functions(elf, pcs.get("freed by:", [])), (probe, block)
        if kind == "global-buffer-overflow":
            assert any(f"KASAN: global {probe} at " in line and "kasan_probes.c" in line for line in block), block
        if kind.startswith("stack-"):
            assert functions(elf, pcs.get("frame of pc=", [])) == [probe], (probe, block)
        if head[2] != "free":
            assert functions(elf, [head[5]]) == [ACCESSOR.get(probe, probe)], (probe, block)
    print(f"PASS: the whole-kernel sanitizer reported all {len(PROBES)} seeded bugs with the faulting access; heap "
          "and page bugs carried allocation and free backtraces that resolve to their probes, globals were named "
          f"and stack frames found; {fields['globals']} globals in {fields['modules']} modules are registered and "
          "the kernel kept answering.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/debug-memory/handoff-test/kernel.bin")
    options = parser.parse_args()
    kernel = options.kernel.resolve()
    run(kernel, kernel.with_suffix(".elf"))
