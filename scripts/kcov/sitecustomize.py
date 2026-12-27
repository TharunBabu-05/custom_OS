"""Save kernel coverage maps from QEMU guests (task 618).

Python imports this module at startup when scripts/kcov is on PYTHONPATH.
It does nothing unless OUROS_KCOV_DIR is set. Then every qemu-system-aarch64
started through subprocess whose -kernel has a kernel.elf with a kcov_map
symbol (a scripts/build.ps1 -KernelCoverage build) gets a QMP socket and
-no-shutdown. One watcher thread per guest saves the map with pmemsave every
two seconds, when the harness kills or terminates QEMU, and when the guest
powers off (QEMU then pauses instead of exiting; the watcher saves and sends
quit, so the harness still sees QEMU exit with status 0). The kernel is
identity-mapped, so the symbol address is the physical address. Bits are only
ever set, so scripts/kernel-coverage.py ORs every saved file.
"""

import os

if os.environ.get("OUROS_KCOV_DIR"):
    import hashlib
    import itertools
    import json
    from pathlib import Path
    import socket
    import struct
    import subprocess
    import threading
    import time

    _DIRECTORY = Path(os.environ["OUROS_KCOV_DIR"]).resolve()
    _COUNTER = itertools.count()
    _ORIGINAL = subprocess.Popen
    _PERIOD = 2.0

    def _symbols(path, wanted):
        """Return {name: (value, size)} for the wanted ELF64 symbols."""
        data = path.read_bytes()
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            return {}
        shoff, = struct.unpack_from("<Q", data, 0x28)
        shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
        found = {}
        for _name, kind, _flags, _addr, offset, size, link, _info, _align, entsize in sections:
            if kind != 2:  # SHT_SYMTAB
                continue
            strings = sections[link]
            for at in range(offset, offset + size, entsize):
                name_offset, _info, _other, _shndx, value, symbol_size = struct.unpack_from("<IBBHQQ", data, at)
                start = strings[4] + name_offset
                name = data[start:data.index(b"\0", start)].decode("ascii", "replace")
                if name in wanted:
                    found[name] = (value, symbol_size)
        return found

    def _plan(args):
        if not isinstance(args, (list, tuple)) or not args:
            return None
        if "qemu-system-aarch64" not in Path(os.fspath(args[0])).name.lower():
            return None
        words = [os.fspath(a) for a in args]
        if "-kernel" not in words or "-qmp" in words:
            return None
        kernel = Path(words[words.index("-kernel") + 1])
        elf = kernel if kernel.suffix == ".elf" else kernel.with_name("kernel.elf")
        if not elf.is_file():
            return None
        symbols = _symbols(elf, {"kcov_map"})
        if "kcov_map" not in symbols or symbols["kcov_map"][1] < 64:
            return None
        address, size = symbols["kcov_map"]
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        _DIRECTORY.mkdir(parents=True, exist_ok=True)
        stem = f"{os.getpid()}-{next(_COUNTER)}-{int(time.time() * 1000)}"
        (_DIRECTORY / f"{stem}.json").write_text(json.dumps({
            "elf": str(elf), "elf_sha256": hashlib.sha256(elf.read_bytes()).hexdigest(),
            "map": address, "bytes": size, "argv": words}, indent=2) + "\n", encoding="utf-8")
        return {"port": port, "address": address, "size": size, "stem": stem}

    class _Qmp:
        """One QMP connection, used only by its watcher thread."""

        def __init__(self, port, deadline, alive):
            self.socket = None
            self.buffer = b""
            self.shutdown = False
            while time.monotonic() < deadline and alive():
                try:
                    self.socket = socket.create_connection(("127.0.0.1", port), timeout=2)
                    break
                except OSError:
                    time.sleep(0.05)
            if self.socket is None:
                raise OSError("QMP did not accept a connection")
            self.message(5)  # greeting
            self.call({"execute": "qmp_capabilities"})

        def message(self, timeout):
            """The next message, or None when none arrives within timeout."""
            self.socket.settimeout(timeout)
            while b"\n" not in self.buffer:
                try:
                    chunk = self.socket.recv(4096)
                except socket.timeout:
                    return None
                if not chunk:
                    raise OSError("QMP closed")
                self.buffer += chunk
            line, self.buffer = self.buffer.split(b"\n", 1)
            message = json.loads(line)
            if message.get("event") == "SHUTDOWN":
                self.shutdown = True
            return message

        def call(self, command):
            self.socket.sendall(json.dumps(command).encode("ascii") + b"\r\n")
            while True:
                message = self.message(10)
                if message is None:
                    raise OSError("QMP did not answer")
                if "event" not in message:
                    if "error" in message:
                        raise OSError(f"QMP error: {message['error']}")
                    return message

        def close(self):
            try:
                self.socket.close()
            except OSError:
                pass

    class _CoveragePopen(_ORIGINAL):
        def __init__(self, args, *rest, **options):
            plan = _plan(args)
            if plan:
                args = list(args) + ["-qmp", f"tcp:127.0.0.1:{plan['port']},server=on,wait=off", "-no-shutdown"]
            super().__init__(args, *rest, **options)
            self._kcov = plan
            self._kcov_request = threading.Event()
            self._kcov_done = threading.Event()
            self._kcov_saves = 0
            self._kcov_thread = None
            if plan:
                self._kcov_thread = threading.Thread(target=self._kcov_watch, daemon=True)
                self._kcov_thread.start()

        def _kcov_save(self, qmp):
            target = _DIRECTORY / f"{self._kcov['stem']}-{self._kcov_saves % 2}.bin"
            qmp.call({"execute": "pmemsave", "arguments": {
                "val": self._kcov["address"], "size": self._kcov["size"], "filename": str(target)}})
            self._kcov_saves += 1

        def _kcov_watch(self):
            alive = lambda: self.poll() is None
            try:
                qmp = _Qmp(self._kcov["port"], time.monotonic() + 30, alive)
            except (OSError, ValueError):
                self._kcov_done.set()
                return
            due = time.monotonic()
            try:
                while alive():
                    qmp.message(0.2)
                    if time.monotonic() >= due:
                        # A power-off before the connection sent no event.
                        state = qmp.call({"execute": "query-status"}).get("return", {})
                        qmp.shutdown = qmp.shutdown or state.get("status") == "shutdown"
                    if qmp.shutdown:
                        # The guest powered off; QEMU waits paused for us.
                        self._kcov_save(qmp)
                        qmp.socket.sendall(b'{"execute": "quit"}\r\n')
                        break
                    if self._kcov_request.is_set() or time.monotonic() >= due:
                        self._kcov_save(qmp)
                        due = time.monotonic() + _PERIOD
                        if self._kcov_request.is_set():
                            break
            except (OSError, ValueError):
                pass
            finally:
                qmp.close()
                self._kcov_done.set()

        def _kcov_final(self):
            if self._kcov_thread is not None and self._kcov_thread.is_alive():
                self._kcov_request.set()
                self._kcov_done.wait(10)

        def kill(self):
            self._kcov_final()
            super().kill()

        def terminate(self):
            self._kcov_final()
            super().terminate()

    subprocess.Popen = _CoveragePopen
