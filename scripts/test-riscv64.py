"""Feed the RV64 serial IRQ test through QEMU's UART and verify boot."""

from pathlib import Path
import socket
import subprocess
import sys
import time


def main(qemu, kernel):
    label = "boot-image" if kernel.suffix == ".img" else "boot"
    capture = kernel.with_name(f"{label}.log")
    errors = kernel.with_name(f"{label}.stderr.log")
    expected = {
        "PASS: Sv39 enabled",
        "PASS: PLIC claimed and completed UART receive interrupts",
        "PASS: three SBI supervisor timer interrupts",
        "PASS: shared C run queue chose earliest deadline and dispatched both harts",
        "PASS: two harts started via SBI HSM and exchanged IPIs",
        "PASS: RV64 U-mode write and exit on separate Sv39 roots",
    }
    with socket.socket() as listener, errors.open("wb") as stderr, capture.open("w", encoding="utf-8") as log:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]
        command = [qemu, "-machine", "virt", "-smp", "2", "-m", "128M", "-display", "none",
                   "-monitor", "none", "-serial", f"tcp:127.0.0.1:{port}", "-kernel", kernel]
        with subprocess.Popen(command, stdout=stderr, stderr=stderr) as guest:
            deadline = time.monotonic() + 20
            sent = False
            writes = 0
            try:
                conn, _ = listener.accept()
                with conn, conn.makefile("rb") as serial:
                    while True:
                        remaining = deadline-time.monotonic()
                        if remaining <= 0:
                            raise TimeoutError
                        conn.settimeout(remaining)
                        try:
                            raw = serial.readline()
                        except ConnectionResetError:
                            break  # QEMU on Windows may reset the socket when it exits.
                        if not raw:
                            break
                        line = raw.decode("ascii", errors="replace").rstrip()
                        print(line)
                        print(line, file=log, flush=True)
                        if line.startswith("FAIL:"):
                            raise RuntimeError(line)
                        if line == "RV64 UART ready" and not sent:
                            conn.sendall(b"rx64")
                            sent = True
                        if line == "RV64 user ecall write":
                            writes += 1
                        expected = {marker for marker in expected if not line.startswith(marker)}
                if guest.wait(timeout=2) or not sent or expected or writes != 2:
                    raise RuntimeError(f"Missing RV64 checks {sorted(expected)} or wrong user write count {writes}")
            except TimeoutError as error:
                raise RuntimeError(f"RV64 guest did not shut down. See {capture} and {errors}.") from error
            finally:
                if guest.poll() is None:
                    guest.kill()
                guest.wait(timeout=5)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(strict=True))
