"""Keep per-session QEMU evidence alive even if the test process is killed."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


class Evidence:
    def __init__(self, command, name):
        root = os.environ.get("OUROS_QEMU_EVIDENCE")
        self.directory = None
        self.report = None
        if root:
            directory = Path(root)
            directory.mkdir(parents=True, exist_ok=True)
            self.directory = Path(tempfile.mkdtemp(prefix=f"{name}-", dir=directory))
            self.report = {
                "argv": list(map(os.fspath, command)), "fixture_sha256": os.environ.get("OUROS_FIXTURE_SHA256"),
                "last_assertion": None, "status": "starting",
            }
            self.write()

    def write(self):
        path = self.directory / "result.json"
        pending = path.with_suffix(".tmp")
        pending.write_text(json.dumps(self.report, indent=2) + "\n", encoding="utf-8")
        pending.replace(path)

    def start(self, command, **options):
        if not self.directory:
            return subprocess.Popen(command, **options)
        (self.directory / "uart.log").touch()
        with (self.directory / "qemu.stderr.log").open("wb") as stderr:
            options["stderr"] = stderr
            try:
                process = subprocess.Popen(command, **options)
            except OSError as error:
                self.report.update(status="startup failure", error=str(error))
                self.write()
                raise
        self.report.update(status="running", pid=process.pid)
        self.write()
        return process

    def capture(self, stream, emit):
        if not self.directory:
            for line in stream:
                emit(line)
            return
        with (self.directory / "uart.log").open("ab", buffering=0) as uart:
            for line in stream:
                uart.write(line)
                emit(line)

    def assertion(self, expected):
        if self.report is not None:
            self.report["last_assertion"] = expected
            self.write()

    def missing(self, eof):
        if self.report is not None:
            status = "timeout"
            if eof:
                status = "guest exit" if self.report["last_assertion"] else "startup failure"
            self.report["status"] = status
            self.write()

    def finish(self, process, error, killed=False):
        if self.report is None:
            return
        status = "pass"
        if error:
            status = self.report["status"] if self.report["status"] != "running" else "failure"
        self.report.update(status=status, exit_code=process.returncode,
                           killed_by_harness=killed, error=str(error) if error else None)
        self.write()
