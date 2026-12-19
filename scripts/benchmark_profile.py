"""Capture the host affinity and guest settings behind a benchmark."""

import hashlib
import os
from pathlib import Path
import platform
import subprocess


def available_cpus():
    if hasattr(os, "sched_getaffinity"):
        return len(os.sched_getaffinity(0))
    if os.name == "nt":
        import ctypes

        process = ctypes.c_size_t()
        system = ctypes.c_size_t()
        kernel = ctypes.WinDLL("kernel32")
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        query = kernel.GetProcessAffinityMask
        query.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t), ctypes.POINTER(ctypes.c_size_t)]
        if query(kernel.GetCurrentProcess(), ctypes.byref(process), ctypes.byref(system)):
            return process.value.bit_count()
    return os.cpu_count()


def restrict_cpus(count):
    if count < 1 or count > available_cpus():
        raise ValueError(f"Cannot select {count} host CPUs from {available_cpus()}")
    if hasattr(os, "sched_setaffinity"):
        os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:count])
    elif os.name == "nt":
        import ctypes

        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        handle = kernel.GetCurrentProcess()
        process, system = ctypes.c_size_t(), ctypes.c_size_t()
        kernel.GetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t), ctypes.POINTER(ctypes.c_size_t)]
        kernel.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        if not kernel.GetProcessAffinityMask(handle, ctypes.byref(process), ctypes.byref(system)):
            raise ctypes.WinError(ctypes.get_last_error())
        bits = [1 << index for index in range(ctypes.sizeof(process) * 8) if process.value & (1 << index)]
        if not kernel.SetProcessAffinityMask(handle, sum(bits[:count])):
            raise ctypes.WinError(ctypes.get_last_error())
    if available_cpus() != count:
        raise RuntimeError("Host CPU affinity could not be established")


def profile(command, sources):
    def setting(option, default=None):
        return command[command.index(option) + 1] if option in command else default

    executable = Path(command[0])
    machine = setting("-machine", setting("-M"))
    accelerator = setting("-accel") or next((entry.split("=", 1)[1] for entry in machine.split(",")
                                            if entry.startswith("accel=")), "tcg")
    with executable.open("rb") as stream:
        qemu_digest = hashlib.file_digest(stream, "sha256").hexdigest()
    return {
        "qemu": subprocess.check_output([executable, "--version"], text=True).splitlines()[0],
        "qemu_sha256": qemu_digest, "accelerator": accelerator,
        "host_cpu": os.environ.get("PROCESSOR_IDENTIFIER") or platform.processor() or platform.machine(),
        "host_platform": platform.platform(), "available_host_cpus": available_cpus(),
        "guest_machine": machine, "guest_cpu": setting("-cpu"), "guest_cpus": setting("-smp", "1"),
        "guest_memory": setting("-m"), "guest_bootargs": setting("-append"),
        "workload_revision": {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in sources},
    }
