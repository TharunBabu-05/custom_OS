"""Writes big-integer vectors for the bigint host test (task 670).

Each line is "OP A B C RESULT" in hexadecimal (a leading '-' for negative
numbers, '0' for unused operands), computed with Python's integers.
    python scripts/bigint-vectors.py OUTPUT
"""
import math
import random
import sys


def hexs(n):
    return ("-" if n < 0 else "") + format(abs(n), "X")


def number(rng, bits, signed=True):
    n = rng.getrandbits(rng.randint(1, bits))
    return -n if signed and rng.random() < 0.4 else n


def truncating(a, b):
    q = abs(a) // abs(b)
    q = -q if (a < 0) != (b < 0) else q
    return q, a - q * b


def in_base(n, base):
    digits = "0123456789ABCDEF"
    if n == 0:
        return "0"
    out = []
    m = abs(n)
    while m:
        m, d = divmod(m, base)
        out.append(digits[d])
    return ("-" if n < 0 else "") + "".join(reversed(out))


def main():
    rng = random.Random(670)
    lines = []
    ops = ["add", "sub", "mul", "div", "mod", "pow", "powmod", "gcd", "sqrt", "base"]
    for i in range(1000):
        op = ops[i % len(ops)]
        a, b, c = number(rng, 600), number(rng, 600), 0
        if op == "add":
            r = a + b
        elif op == "sub":
            r = a - b
        elif op == "mul":
            r = a * b
        elif op in ("div", "mod"):
            b = b or 1
            q, rem = truncating(a, b)
            r = q if op == "div" else rem
        elif op == "pow":
            a, b = number(rng, 90), rng.randint(0, 20)
            r = a ** b
        elif op == "powmod":
            b, c = number(rng, 300, signed=False), number(rng, 300) or 7
            r = pow(abs(a), b, abs(c))
            if a < 0 and b % 2 and r:
                r = -r
        elif op == "gcd":
            r = math.gcd(a, b)
        elif op == "sqrt":
            a = abs(a)
            r = math.isqrt(a)
        else:
            b = rng.randint(2, 16)
            lines.append(f"base {hexs(a)} {b:X} 0 {in_base(a, b)}")
            continue
        lines.append(f"{op} {hexs(a)} {hexs(b)} {hexs(c)} {hexs(r)}")
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        out.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
