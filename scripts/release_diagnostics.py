"""Record reproducible release commands without dumping the process environment."""
from collections import deque
import json
import os
from pathlib import Path
import subprocess


class GuestBootError(RuntimeError):
    """The guest exited or timed out before reaching its boot prompt."""


def event(kind, command, **fields):
    destination = os.environ.get("OUROS_RELEASE_COMMANDS")
    if destination:
        record = {"event": kind, "argv": [os.fspath(arg) for arg in command],
                  "cwd": str(Path.cwd()), **fields}
        with open(destination, "a", encoding="utf-8") as stream:
            stream.write(json.dumps(record) + "\n")


def run(command, log, *, cwd=None, env=None):
    stderr = log.with_suffix(".stderr.log")
    fields = {"stdout": str(log), "stderr": str(stderr), "cwd": str(cwd or Path.cwd())}
    event("start", command, **fields)
    with log.open("wb") as out, stderr.open("wb") as err:
        result = subprocess.run(command, cwd=cwd, env=env, stdout=out, stderr=err)
    event("exit", command, status=result.returncode, **fields)
    try:
        result.check_returncode()
    except subprocess.CalledProcessError as error:
        for path in (log, stderr):
            with path.open(encoding="utf-8", errors="replace") as stream:
                tail = "".join(deque(stream, maxlen=20)).strip()
            if tail:
                error.add_note(f"Last lines of {path}:\n{tail}")
        raise


def failure(output, target, stage, error):
    commands = output / "commands.jsonl"
    records, invalid_lines = [], []
    if commands.exists():
        for number, line in enumerate(commands.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            try:
                record = json.loads(line)
                if not isinstance(record, dict) or not isinstance(record.get("argv"), list) or not record["argv"] or not isinstance(record["argv"][0], str):
                    raise ValueError("invalid command record")
                records.append(record)
            except (ValueError, TypeError):
                invalid_lines.append(number)
    qemu = next((entry for entry in reversed(records)
                 if Path(entry["argv"][0]).name.startswith("qemu-system-") and "uart" in entry), None)
    last_exit = next((entry for entry in reversed(records) if entry.get("event") == "exit"), None)
    status = getattr(error, "returncode", None)
    report = {"target": target, "stage": stage, "error": str(error),
              "exit_status": status if status is not None else 1,
              "last_process": qemu if status is None and qemu else last_exit,
              "commands": commands.name if commands.exists() else None,
              "invalid_command_lines": invalid_lines,
              "logs": sorted(path.relative_to(output).as_posix() for path in output.rglob("*.log")
                             if all(not part.startswith("tmp") for part in path.relative_to(output).parts[:-1]))}
    (output / "failure.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
