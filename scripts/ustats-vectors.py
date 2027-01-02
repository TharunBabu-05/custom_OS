"""Expected ustats reports (task 705), from Python's statistics module.

The data are Decimals and the context keeps 100 digits, so statistics
computes mean, variance and quantiles exactly for these inputs and the
square roots correctly rounded. Each result is then rounded half to even
to the decimals shown, without trailing zeros. One case per line:
    DECIMALS|METHOD|PERCENTILES|DATA|LINE;LINE;...

    python scripts/ustats-vectors.py OUTPUT
"""
from decimal import Decimal, getcontext, ROUND_HALF_EVEN
import random
import statistics
import sys

getcontext().prec = 100


def shown(value, decimals):
    text = format(value.quantize(Decimal(1).scaleb(-decimals), rounding=ROUND_HALF_EVEN), "f")
    if "." in text:
        text = text.rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def report(data, decimals, method, percentiles):
    values = [Decimal(x) for x in data]
    lines = [("count", str(len(values))),
             ("sum", shown(sum(values, Decimal(0)), decimals)),
             ("min", shown(min(values), decimals)),
             ("max", shown(max(values), decimals)),
             ("mean", shown(statistics.mean(values), decimals)),
             ("median", shown(statistics.median(values), decimals)),
             ("mode", shown(statistics.mode(values), decimals))]
    for sample in (True, False):
        if sample and len(values) < 2:
            lines += [("stdev", "-"), ("variance", "-")]
            continue
        sd = statistics.stdev(values) if sample else statistics.pstdev(values)
        var = statistics.variance(values) if sample else statistics.pvariance(values)
        lines += [("stdev" if sample else "pstdev", shown(sd, decimals)),
                  ("variance" if sample else "pvariance", shown(var, decimals))]
    # Python 3.12 has no quantiles of one value; ustats prints "-" there too.
    cuts = statistics.quantiles(values, n=100, method=method) if len(values) > 1 else None
    lines += [("p%d" % p, shown(cuts[p - 1], decimals) if cuts else "-") for p in percentiles]
    return ";".join("%s %s" % kv for kv in lines)


def main():
    rng = random.Random(705)
    cases = [(["1", "2", "3", "4", "5", "6", "7", "8", "9", "10"], 6, "exclusive", [25, 50, 75]),
             (["2.5"], 6, "exclusive", [1, 50, 99]),
             (["-3", "7"], 6, "inclusive", [1, 10, 50, 90, 99]),
             (["1.5", "1.50", "2", "2.0", "3"], 3, "exclusive", [50]),
             (["0.000000001", "0.000000002", "0.000000004"], 9, "exclusive", [50]),
             (["1e27", "-1e27", "5e26"], 0, "inclusive", [25, 75]),
             (["6.25", "6.25"], 1, "exclusive", [50]),
             # pstdev is exactly 2.5 and 1.5: square roots round half to even too.
             (["0", "5"], 0, "exclusive", [50]),
             (["0", "3"], 0, "exclusive", [50])]
    for _ in range(400):
        n = rng.randint(1, 40)
        places = rng.randint(0, 9)
        pool = [str(Decimal(rng.randint(-10 ** 7, 10 ** 7)).scaleb(-places)) for _ in range(rng.randint(1, n))]
        data = [rng.choice(pool) for _ in range(n)]
        if rng.random() < 0.2:
            data = [d + "e%d" % rng.randint(0, 3) for d in data]
        decimals = rng.choice([0, 2, 6, 6, 6, 9, 12])
        method = rng.choice(["exclusive", "exclusive", "inclusive"])
        percentiles = sorted(rng.sample(range(1, 100), rng.randint(1, 6)))
        cases.append((data, decimals, method, percentiles))
    with open(sys.argv[1], "w", encoding="ascii", newline="\n") as out:
        for data, decimals, method, percentiles in cases:
            out.write("%d|%s|%s|%s|%s\n" % (decimals, method, ",".join(map(str, percentiles)), " ".join(data),
                                            report(data, decimals, method, percentiles)))
    print("ustats vectors: %d reports" % len(cases))


if __name__ == "__main__":
    main()
