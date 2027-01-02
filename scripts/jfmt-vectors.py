"""Expected jfmt output (task 692), computed with Python's json and float.

Writes one case per line, as hexadecimal fields:
    F NUMBER REPR       a JSON number with a fraction or an exponent, and
                        json.dumps of the float json.loads makes of it
    D STYLE INPUT OUT   a document and json.dumps of it plus a newline, as
                        python -m json.tool writes it. STYLE is an indent
                        (a number), c (compact) or t (tab), then s for
                        sort_keys and u for ensure_ascii=False.

    python scripts/jfmt-vectors.py OUTPUT
"""
from fractions import Fraction
import json
import math
import random
import struct
import sys

DOCUMENTS = [
    b'{"name": "OurOS", "version": 692, "tags": ["json", "format"], "ok": true, "none": null}',
    b'[]',
    b'{}',
    b'  [ ]  ',
    b'{"a": {}, "b": [], "c": [{}], "d": [[]]}',
    b'"just a string"',
    b'-0',
    b'[0, -0, 1, -1, 12345678901234567890123456789, -98765432109876543210]',
    b'[1.0, 1.5, -2.25, 1e5, 1E+5, 1e-5, 1.5e300, 2.5e-300, 0.1, 0.30000000000000004]',
    b'[1e400, -1e400, 1e-400, -1e-400, 0.0, -0.0, 0e10, 5e-324, 1.7976931348623157e308]',
    b'[123456789012345678901234567890.0, 0.000001, 0.0000001, 1e16, 1e15, 9007199254740993.0]',
    b'{"z": 1, "a": 2, "m": {"y": 3, "b": 4}, "A": 5, "_": 6, "0": 7}',
    b'{"a": 1, "b": 2, "a": 3}',
    b'{"k": {"x": 1}, "k": [2], "j": 0, "k": "last"}',
    b'["\\"quote\\"", "back\\\\slash", "\\/slash", "\\b\\f\\n\\r\\t", "\\u0000\\u001f\\u007f"]',
    '["caf\u00e9", "\u20ac5", "\U0001F600", "\u65e5\u672c\u8a9e", "\u00ff\u0100"]'.encode(),
    b'["\\u00e9", "\\u20AC", "\\ud83d\\ude00", "\\uD834\\uDD1E", "\\u0041\\u0042"]',
    '{"\u00e9": 1, "e": 2, "\U0001F600": 3, "\uffff": 4, "\u00e0": 5, "f": 6}'.encode(),
    b'{"\\ue000": 1, "\\ud83d\\ude00": 2, "\\uffff": 3, "~": 4}',
    b'[true, false, null, [true, [false, [null]]]]',
    b'\t{\r\n  "spaced" :\t[ 1 ,\n 2 ] ,"tight":{"a":[1,{"b":null}]}\n}\r\n',
    b'[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[["deep"]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]',
    b'{"list": [1, [2, [3, [4, {"five": [6, {"seven": {}}]}]]]]}',
    b'[' + b', '.join(b'"%d"' % i for i in range(60)) + b']',
    b'{"long": "' + b'x' * 700 + b'", "n": ' + b'9' * 300 + b'}',
    b'[3.141592653589793, 2.718281828459045, 1.4142135623730951, 6.02214076e23, 6.62607015e-34]',
    b'[100, 100.0, 1e2, 1.00e+02, 0.01e4, 10E1, 123.456e-2, -0.0e-0]',
    b'{"nested": {"b": {"d": 1, "c": 2}, "a": {"f": 3, "e": 4}}, "arr": [{"z": 0, "y": 1}]}',
    b'["\\u002f", "<tag>", "&amp;", "\'", "tab\\there"]',
    b'{"": "", " ": " ", "empty key": {"": []}}',
]

STYLES = ["4", "2s", "0", "c", "cs", "t", "4u", "cu", "1s"]


def dumps(value, style):
    options = {"sort_keys": "s" in style, "ensure_ascii": "u" not in style}
    kind = style.rstrip("su")
    if kind == "c":
        options["separators"] = (",", ":")
    else:
        options["indent"] = "\t" if kind == "t" else int(kind)
    return json.dumps(value, **options) + "\n"


def float_repr(text):
    return json.dumps(json.loads(text))


def exact(value):
    """The exact decimal value of a finite double, as a JSON number: a
    double is n / 2^k, which is n * 5^k / 10^k."""
    fraction = Fraction(value)
    k = fraction.denominator.bit_length() - 1
    return "%de-%d" % (fraction.numerator * 5 ** k, k) if k else "%d.0" % fraction.numerator


def number_cases(rng):
    """Numbers whose repr Python knows: forms of random doubles, random
    decimals, and hard cases around rounding boundaries."""
    yield from ["1.0", "0.1", "1e23", "8.98846567431158e307", "1.7976931348623157e308",
                "1.7976931348623158e308", "1.7976931348623159e308", "2.2250738585072011e-308",
                "2.2250738585072014e-308", "4.9406564584124654e-324", "2.4703282292062327e-324",
                "2.4703282292062328e-324", "9007199254740993.0", "9007199254740993.0000000000000000001",
                "1e-324", "1e-323", "3e-324", "7e-324", "1e308", "1e309", "1e310", "-0.0", "0e999999999",
                "1e-99999999999999999999", "1e99999999999999999999", "123.456", "1.5e16", "1e16", "1e15",
                "0.0001", "0.00001", "9999999999999999.0", "99999999999999999.0", "0.3", "2.5e-5"]
    # 2^53 + 1 written with 800 more digits: a halfway case decided past 767 digits.
    yield "9007199254740993." + "0" * 800 + "1"
    yield "9007199254740993." + "0" * 800
    yield "0." + "0" * 300 + "1" + "7" * 700 + "e10"
    for _ in range(600):
        bits = rng.getrandbits(64)
        value = struct.unpack("<d", struct.pack("<Q", bits))[0]
        if not math.isfinite(value):
            continue
        text = repr(value)
        if "e" not in text and "." not in text:
            continue
        yield text
        yield "%.17e" % value
        yield "%.25e" % value
        yield "%.3e" % value
    for _ in range(300):
        digits = "".join(rng.choice("0123456789") for _ in range(rng.randint(1, 40)))
        point = rng.randint(0, len(digits))
        text = (digits[:point] or "0") + "." + (digits[point:] or "0")
        text = text.lstrip("0") or "0"
        if text.startswith("."):
            text = "0" + text
        yield text + "e%d" % rng.randint(-340, 320)
    # Decimals exactly halfway between two doubles (5e22, 7e22 and 1e23 are),
    # and their neighbours. The exact expansion of each double has more than
    # 15 digits, so it takes the big-integer path to the shortest digits.
    for n in range(-30, 40):
        for c in (1, 3, 5, 7, 9, 11, 25, 125):
            d = Fraction(c) * Fraction(10) ** n
            low = float(d)
            if not math.isfinite(low) or low == 0:
                continue
            yield "%de%d" % (c, n)
            for value in (low, math.nextafter(low, 0), math.nextafter(low, math.inf)):
                if math.isfinite(value) and value:
                    yield repr(value)
                    yield exact(value)
    # Powers of two, where the gap below is half the gap above.
    for e in range(-1074, 1024):
        yield repr(2.0 ** e)
        if e % 7 == 0:
            yield exact(2.0 ** e)
    for _ in range(100):
        yield exact(struct.unpack("<d", struct.pack("<Q", rng.getrandbits(63)))[0])


def main():
    rng = random.Random(692)
    lines = []
    for text in number_cases(rng):
        if text.startswith("-") and not text[1:2].isdigit():
            continue
        json.loads(text)
        lines.append("F %s %s" % (text.encode().hex(), float_repr(text).encode().hex()))
    for document in DOCUMENTS:
        value = json.loads(document)
        for style in STYLES:
            if "u" in style:
                try:
                    json.dumps(value, ensure_ascii=False).encode("utf-8")
                except UnicodeEncodeError:
                    continue
            lines.append("D %s %s %s" % (style.encode().hex(), document.hex(), dumps(value, style).encode().hex()))
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        out.write("\n".join(lines) + "\n")
    print("jfmt vectors: %d numbers, %d documents" % (sum(1 for l in lines if l[0] == "F"),
                                                       sum(1 for l in lines if l[0] == "D")))


if __name__ == "__main__":
    main()
