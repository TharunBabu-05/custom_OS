"""Checks a PNG written by the png_write host test (task 673) with Python's
zlib: signature, chunk CRCs, IHDR, the zlib stream and every pixel.
    python scripts/png-check.py FILE
"""
import struct
import sys
import zlib

W, H = 37, 23
data = open(sys.argv[1], "rb").read()
assert data[:8] == b"\x89PNG\r\n\x1a\n", "signature"
at, chunks = 8, []
while at < len(data):
    length, kind = struct.unpack(">I4s", data[at:at + 8])
    body = data[at + 8:at + 8 + length]
    crc = struct.unpack(">I", data[at + 8 + length:at + 12 + length])[0]
    assert zlib.crc32(kind + body) == crc, f"CRC of {kind}"
    chunks.append((kind, body))
    at += 12 + length
assert [k for k, _ in chunks] == [b"IHDR", b"IDAT", b"IEND"], chunks
assert struct.unpack(">IIBBBBB", chunks[0][1]) == (W, H, 8, 6, 0, 0, 0)
raw = zlib.decompress(chunks[1][1])
assert len(raw) == H * (1 + 4 * W)
for y in range(H):
    row = raw[y * (1 + 4 * W):(y + 1) * (1 + 4 * W)]
    assert row[0] == 0
    for x in range(W):
        assert tuple(row[1 + 4 * x:5 + 4 * x]) == (x * 7 & 255, y * 11 & 255, (x ^ y) * 3 & 255, 255 - x), (x, y)
print(f"PASS: Python's zlib accepts the PNG: CRCs, IHDR, zlib stream and all {W * H} pixels.")
