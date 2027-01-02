"""Quoted-printable vectors (task 698), each line "KIND FLAGS HEX HEX", from Python's quopri.

E: data, then quopri.encodestring(data, quotetabs, header) (binascii.b2a_qp with istext=False
   for flag b). D: text, then quopri.decodestring(text, header). FLAGS holds t (quotetabs),
   h (header) and b (binary), or "-".
"""
import binascii
import quopri
import random
import sys

TEXTS = [
    b"",
    b"\n",
    b"Hello, world!\n",
    b"plain text without a newline",
    b"a=b and c=d\n",
    b"trailing space \nand tab\t\nend",
    b"space at the very end ",
    b"tab at the very end\t",
    b"caf\xc3\xa9 na\xc3\xafve r\xc3\xa9sum\xc3\xa9\n",
    b"x" * 75 + b"\n",
    b"x" * 76 + b"\n",
    b"x" * 77 + b"\n",
    b"y" * 200,
    b"z" * 74 + b"=" + b"z" * 10 + b"\n",
    b"z" * 73 + b"\xff\xfe" + b"\n",
    b"\xff" * 60,
    b"line one\r\nline two\r\nline three\r\n",
    b"crlf first\r\nthen lf\nthen crlf\r\n",
    b"lf first\nthen crlf\r\n",
    b"a lone\rcarriage return\n",
    b".\nA dot alone on a line\n.\n",
    b".",
    b"..\n. \n",
    b"nul\x00byte and \x01\x1f controls\n",
    b"\ttabs\tinside\tand\tspaces  inside\n",
    b"spaces before crlf   \r\nnext\r\n",
    b"w" * 70 + b"     \n",
    b"v" * 74 + b" \n",
    b"under_score and spaces for headers\n",
    b"=\n==\n===\n",
    b"long " * 40 + b"\n",
    b"-" * 80 + b"\r\n" + b"+" * 80 + b"\r\n",
]


def main():
    rng = random.Random(698)
    alphabet = b"abcdefgh  \t\t\n\n\r.=_\xe9\x00~"
    texts = TEXTS + [bytes(rng.choice(alphabet) for _ in range(rng.randrange(1, 300))) for _ in range(30)]
    texts += [bytes(rng.randrange(256) for _ in range(rng.randrange(1, 500))) for _ in range(5)]
    cases = []
    for data in texts:
        cases.append(("E", "-", data, quopri.encodestring(data)))
        cases.append(("E", "t", data, quopri.encodestring(data, quotetabs=True)))
        cases.append(("E", "h", data, quopri.encodestring(data, header=True)))
        cases.append(("E", "b", data, binascii.b2a_qp(data, istext=False)))
        encoded = quopri.encodestring(data)
        cases.append(("D", "-", encoded, quopri.decodestring(encoded)))
    malformed = [b"=4", b"=G1", b"=4G", b"=\r\nsoft", b"=\nsoft", b"= \nnot soft", b"=", b"abc=", b"=41=42",
                 b"==41", b"=\rxyz\nabc", b"=4a=4A", b"under_score", b"=\r", b"a=\r\r\nb", b"=3D=3d=3",
                 b"tail=20 \n", b"=e9t=E9", b"=0", b"x=\n=\ny"]
    for text in malformed:
        cases.append(("D", "-", text, quopri.decodestring(text)))
        cases.append(("D", "h", text, quopri.decodestring(text, header=True)))
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        for kind, flags, source, expected in cases:
            out.write(f"{kind} {flags} {source.hex() or '-'} {expected.hex() or '-'}\n")


if __name__ == "__main__":
    main()
