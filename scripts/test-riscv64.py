"""Verify the RV64 boot stages and drive the disk-loaded shell over UART."""

from pathlib import Path
import socket
import subprocess
import sys
import time


def main(qemu, kernel, disk):
    label = "boot-image" if kernel.suffix == ".img" else "boot"
    capture = kernel.with_name(f"{label}.log")
    errors = kernel.with_name(f"{label}.stderr.log")
    selftest = kernel.suffix == ".elf"
    expected = {
        "PASS: Sv39 enabled",
        "PASS: PLIC claimed and completed UART receive interrupts",
        "PASS: three SBI supervisor timer interrupts",
        "PASS: shared C run queue chose earliest deadline and dispatched both harts",
        "PASS: two harts started via SBI HSM and exchanged IPIs",
        "PASS: RV64 U-mode write and exit on separate Sv39 roots",
    } if selftest else {"PASS: Sv39 enabled"}
    expected.update({
        "PASS: RV64 VirtIO block mounted read-only FAT32 /boot",
        "PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized",
        "PASS: RV64 native shell exited and restored allocator baseline",
    })
    interaction = [
        ("pwd", r"user:/$ pwd", "/"),
        ("ls /boot", r"user:/$ ls /boot", "SHELL.ELF"),
        ("cat /etc/hostname", r"user:/$ cat /etc/hostname", "ouros"),
        ("run /boot/HELLO.ELF", r"user:/$ run /boot/HELLO.ELF", "Hello from an OurOS EL0 application."),
        ("run /boot/FORKCHK.ELF", r"user:/$ run /boot/FORKCHK.ELF",
         "PASS: RV64 fork resumed a child with private stack and writable ELF data."),
        ("run -t 1 /boot/SPIN.ELF", r"user:/$ run -t 1 /boot/SPIN.ELF", "child exit=124"),
    ]
    with socket.socket() as listener, errors.open("wb") as stderr, capture.open("w", encoding="utf-8") as log:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]
        command = [qemu, "-machine", "virt", "-smp", "2", "-m", "128M", "-display", "none",
                   "-monitor", "none", "-serial", f"tcp:127.0.0.1:{port}", "-kernel", kernel,
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", f"if=none,id=boot,file={disk},format=raw,readonly=on",
                   "-device", "virtio-blk-device,drive=boot"]
        if selftest:
            command += ["-append", "ouros.rv64.selftest=1"]
        with subprocess.Popen(command, stdout=stderr, stderr=stderr) as guest:
            deadline = time.monotonic() + 45
            sent = False
            writes = 0
            step = 0
            confirmed = False
            exits = 0
            try:
                conn, _ = listener.accept()
                with conn, conn.makefile("rb") as serial:
                    def enter(text):
                        for byte in (text + "\r").encode("ascii"):
                            conn.sendall(bytes([byte]))
                            time.sleep(0.004)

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
                        if line.startswith("OurOS EL0 shell."):
                            enter(interaction[0][0])
                        if step < len(interaction):
                            _, echo, marker = interaction[step]
                            confirmed |= line == echo
                            if confirmed and (line == marker or (step == 1 and line.endswith(marker))):
                                step += 1
                                confirmed = False
                                enter(interaction[step][0] if step < len(interaction) else "exit")
                        if line == "child exit=0":
                            exits += 1
                        expected = {marker for marker in expected if not line.startswith(marker)}
                if (guest.wait(timeout=2) or sent != selftest or expected or writes != 2*selftest
                        or step != len(interaction) or exits != 2):
                    raise RuntimeError(f"Missing RV64 checks {sorted(expected)}; step={step}, child exits={exits}")
            except TimeoutError as error:
                raise RuntimeError(f"RV64 guest did not shut down. See {capture} and {errors}.") from error
            finally:
                if guest.poll() is None:
                    guest.kill()
                guest.wait(timeout=5)


if __name__ == "__main__":
    main(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
