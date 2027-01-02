"""Writes factorisation vectors for the factor host test (task 667).

Each line is "N F1 F2 ...": numbers built from primes chosen here, so the
factorisation is known by construction, independently of the C code.
    python scripts/numtheory-vectors.py OUTPUT
"""
import random
import sys


def probable_prime(n, rounds=40):
    if n < 2:
        return False
    for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29):
        if n % p == 0:
            return n == p
    d, s = n - 1, 0
    while d % 2 == 0:
        d, s = d // 2, s + 1
    rng = random.Random(n)
    for _ in range(rounds):
        x = pow(rng.randrange(2, n - 1), d, n)
        if x in (1, n - 1):
            continue
        for _ in range(s - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


def random_prime(rng, bits):
    while True:
        n = rng.getrandbits(bits) | (1 << (bits - 1)) | 1
        if probable_prime(n):
            return n


def main():
    rng = random.Random(667)
    small = [p for p in range(2, 5000) if probable_prime(p)]
    lines = []
    while len(lines) < 1000:
        kind = len(lines) % 4
        if kind == 0:  # smooth numbers
            factors, n = [], 1
            while True:
                p = rng.choice(small)
                if n * p >= 1 << 64:
                    break
                factors.append(p)
                n *= p
                if rng.random() < 0.15:
                    break
        elif kind == 1:  # semiprimes of two 32-bit primes
            factors = [random_prime(rng, 32), random_prime(rng, 31)]
        elif kind == 2:  # 64-bit primes
            factors = [random_prime(rng, 64)]
        else:  # a prime square times a small cofactor
            p = random_prime(rng, 28)
            factors = [p, p, rng.choice(small)]
        n = 1
        for f in factors:
            n *= f
        if n >= 1 << 64 or n < 2:
            continue
        lines.append(" ".join(str(x) for x in [n] + sorted(factors)))
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        out.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
