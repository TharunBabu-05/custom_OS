"""uuencode vectors (task 697), each line "KIND HEX HEX" built with Python's binascii.

E: data, then the traditional encoding ("begin 644 f", b2a_uu lines of 45 bytes with backticks,
   "`", "end"). B: data, then the base64 encoding ("begin-base64 644 f", b2a_base64 lines of 45
   bytes, "===="). D: encoded text, then the data it decodes to (space for zero, stripped
   trailing spaces, CRLF, 57-byte base64 lines and text around the file).
"""
import binascii
import random
import sys


def traditional(data, name="f", backtick=True):
    lines = [b"begin 644 " + name.encode() + b"\n"]
    for at in range(0, len(data), 45):
        lines.append(binascii.b2a_uu(data[at:at + 45], backtick=backtick))
    lines.append(binascii.b2a_uu(b"", backtick=backtick) + b"end\n")
    return b"".join(lines)


def base64(data, name="f", width=45):
    lines = [b"begin-base64 644 " + name.encode() + b"\n"]
    for at in range(0, len(data), width):
        lines.append(binascii.b2a_base64(data[at:at + width]))
    return b"".join(lines) + b"====\n"


def main():
    rng = random.Random(697)
    sizes = [0, 1, 2, 3, 4, 44, 45, 46, 89, 90, 91, 134, 135, 136, 500, 1000]
    cases = []
    for size in sizes + [rng.randrange(1, 2000) for _ in range(8)]:
        data = bytes(rng.randrange(256) for _ in range(size))
        cases.append(("E", data, traditional(data)))
        cases.append(("B", data, base64(data)))
        cases.append(("D", traditional(data), data))
        cases.append(("D", base64(data), data))
        # Spaces for zero with the trailing spaces stripped, as mail transports do.
        spaced = b"\n".join(line.rstrip(b" ") for line in traditional(data, backtick=False).split(b"\n"))
        cases.append(("D", spaced, data))
        cases.append(("D", traditional(data).replace(b"\n", b"\r\n"), data))
        cases.append(("D", b"From: someone\nSubject: x\n\n" + base64(data, width=57) + b"-- \n", data))
    zeros = bytes(100)
    cases.append(("E", zeros, traditional(zeros)))
    cases.append(("D", traditional(zeros, backtick=False), zeros))
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        for kind, source, expected in cases:
            out.write(f"{kind} {source.hex() or '-'} {expected.hex() or '-'}\n")


if __name__ == "__main__":
    main()
