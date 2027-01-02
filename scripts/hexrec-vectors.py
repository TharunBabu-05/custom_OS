"""Intel HEX and S-record vectors (task 699), built with Python's own record arithmetic.

W FORMAT RECLEN WIDTH ADDRESS START HEADER DATA TEXT: DATA at ADDRESS written as records of
  RECLEN bytes (S-records with WIDTH address bytes), START the entry point or "-", HEADER
  the S0 text in hex or "-"; TEXT is the expected file. Intel HEX records never cross a
  64 KiB boundary and a type 04 record comes before the first record of each new upper half.
R FILL TEXT LOW DATA START: TEXT read back and laid out from LOW with gaps of FILL.
Hex fields are "-" when empty.
"""
import random
import sys


def ihex_line(kind, offset, data):
    body = bytes([len(data), offset >> 8, offset & 255, kind]) + data
    return ":" + (body + bytes([-sum(body) & 255])).hex().upper() + "\n"


def srec_line(kind, address, width, data):
    body = bytes([width + len(data) + 1]) + address.to_bytes(width, "big") + data
    return f"S{kind}" + (body + bytes([255 - (sum(body) & 255)])).hex().upper() + "\n"


def chunks(address, data, reclen, wrap):
    at = 0
    while at < len(data):
        n = min(reclen, len(data) - at)
        if wrap:
            n = min(n, 0x10000 - ((address + at) & 0xFFFF))
        yield address + at, data[at:at + n]
        at += n


def ihex(address, data, reclen, start):
    out, upper = [], 0
    for at, piece in chunks(address, data, reclen, True):
        if at >> 16 != upper:
            upper = at >> 16
            out.append(ihex_line(4, 0, upper.to_bytes(2, "big")))
        out.append(ihex_line(0, at & 0xFFFF, piece))
    if start is not None:
        out.append(ihex_line(5, 0, start.to_bytes(4, "big")))
    return "".join(out) + ":00000001FF\n"


def srec(address, data, reclen, width, start, header):
    out = [srec_line(0, 0, 2, header)]
    count = 0
    for at, piece in chunks(address, data, reclen, False):
        out.append(srec_line(width - 1, at, width, piece))
        count += 1
    if count <= 0xFFFF:
        out.append(srec_line(5, count, 2, b""))
    else:
        out.append(srec_line(6, count, 3, b""))
    out.append(srec_line(11 - width, start or 0, width, b""))
    return "".join(out)


def field(data):
    return data.hex() if data else "-"


def main():
    rng = random.Random(699)
    lines = []
    writes = [("ihex", 16, 2, 0, None, b"", 0), ("ihex", 16, 2, 0x100, None, b"", 300),
              ("ihex", 32, 2, 0x1FFF0, 0x80000, b"", 100), ("ihex", 255, 2, 0xFFFF00, 0x1234, b"", 1000),
              ("ihex", 7, 2, 0x12345, None, b"", 61), ("srec", 16, 2, 0, None, b"hello", 50),
              ("srec", 32, 3, 0x7F0000, 0x7F0000, b"", 200), ("srec", 16, 4, 0x08000000, 0x08000123, b"boot", 333),
              ("srec", 250, 4, 0xFFFFF000, None, b"", 4096), ("srec", 28, 2, 0xFF00, 0xFF00, b"x", 256)]
    for fmt, reclen, width, address, start, header, size in writes:
        data = bytes(rng.randrange(256) for _ in range(size))
        text = ihex(address, data, reclen, start) if fmt == "ihex" else srec(address, data, reclen, width, start, header)
        lines.append(f"W {fmt} {reclen} {width} {address:x} {'-' if start is None else f'{start:x}'} {field(header)} "
                     f"{field(data)} {field(text.encode())}")
    # Reading: records out of order with gaps, segment and linear addresses, lower case and CRLF.
    image = {}
    records = []
    for base in (0x0, 0x400, 0x10010):
        for i in range(6):
            address = base + 24 * i + rng.randrange(0, 4)
            data = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 20)))
            for k, b in enumerate(data):
                image[address + k] = b
            records.append((address, data))
    rng.shuffle(records)
    text, upper = [], None
    for address, data in records:
        if address >> 16 != upper:
            upper = address >> 16
            text.append(ihex_line(4, 0, upper.to_bytes(2, "big")))
        text.append(ihex_line(0, address & 0xFFFF, data))
    text.append(ihex_line(5, 0, (0x10010).to_bytes(4, "big")))
    text.append(":00000001FF\n")
    low, high = min(image), max(image) + 1
    expected = bytes(image.get(a, 0xFF) for a in range(low, high))
    lines.append(f"R ff {field(''.join(text).lower().replace(chr(10), chr(13) + chr(10)).encode())} {low:x} "
                 f"{field(expected)} 10010")
    # Segment addresses (type 02), a record that wraps inside its segment, and a CS:IP start.
    data = bytes(rng.randrange(256) for _ in range(40))
    seg = ihex_line(2, 0, (0x1000).to_bytes(2, "big")) + ihex_line(0, 0xFFF0, data[:32]) + \
        ihex_line(0, 0x0010, data[32:]) + ihex_line(3, 0, bytes([0x12, 0x34, 0x00, 0x10])) + ":00000001FF\n"
    image = {0x10000 + 0xFFF0 + k: b for k, b in enumerate(data[:16])}
    image.update({0x10000 + k: b for k, b in enumerate(data[16:40])})
    low, high = min(image), max(image) + 1
    expected = bytes(image.get(a, 0) for a in range(low, high))
    lines.append(f"R 00 {field(seg.encode())} {low:x} {field(expected)} {0x1234 * 16 + 0x10:x}")
    # S-records with S2 addresses out of order and an S8 start.
    image, text = {}, [srec_line(0, 0, 2, b"gap")]
    parts = [(0x20000 + 64 * i, bytes(rng.randrange(256) for _ in range(rng.randrange(1, 33)))) for i in range(8)]
    rng.shuffle(parts)
    for address, data in parts:
        image.update({address + k: b for k, b in enumerate(data)})
        text.append(srec_line(2, address, 3, data))
    text.append(srec_line(5, len(parts), 2, b""))
    text.append(srec_line(8, 0x20040, 3, b""))
    low, high = min(image), max(image) + 1
    expected = bytes(image.get(a, 0xA5) for a in range(low, high))
    lines.append(f"R a5 {field(''.join(text).encode())} {low:x} {field(expected)} 20040")
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        out.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
