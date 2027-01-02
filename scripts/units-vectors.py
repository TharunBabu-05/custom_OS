"""Expected units conversions (task 693), from exact Python fractions.

The definitions here are derived again from the base ones in NIST SP 811
and Handbook 44 (an inch is 0.0254 m, a US gallon 231 cubic inches, a
pound 0.45359237 kg), not copied from lib/units.c, so the two tables check
each other. Results are rounded half to even with the decimal module and
laid out as printf's %.*g does. Each line is: VALUE FROM TO DIGITS RESULT.

    python scripts/units-vectors.py OUTPUT
"""
from decimal import Decimal, Context, ROUND_HALF_EVEN
from fractions import Fraction as F
import math
import random
import sys

inch = F("0.0254")
ft = 12 * inch
mi = 5280 * ft
LENGTH = {"m": 1, "in": inch, "ft": ft, "yd": 3 * ft, "mi": mi, "nmi": 1852, "mil": inch / 1000,
          "hand": 4 * inch, "ftm": 6 * ft, "link": 66 * ft / 100, "rd": F(33, 2) * ft, "ch": 66 * ft,
          "fur": 660 * ft, "lea": 3 * mi, "angstrom": F(1, 10 ** 10), "micron": F(1, 10 ** 6),
          "au": 149597870700, "ly": 299792458 * F("365.25") * 86400,
          "pc": F(648000) / F(math.pi) * 149597870700}
lb = F("453.59237")
gr = lb / 7000
MASS = {"g": 1, "t": 10 ** 6, "lb": lb, "oz": lb / 16, "st": 14 * lb, "gr": gr, "dr": lb / 256, "ct": F("0.2"),
        "ton": 2000 * lb, "longton": 2240 * lb, "cwt": 100 * lb, "ozt": 480 * gr, "lbt": 12 * 480 * gr,
        "dwt": 24 * gr, "slug": lb * F("9.80665") / F("0.3048")}
year = F("365.25") * 86400
TIME = {"s": 1, "min": 60, "h": 3600, "d": 86400, "wk": 7 * 86400, "fortnight": 14 * 86400, "mo": year / 12,
        "yr": year, "decade": 10 * year, "century": 100 * year, "millennium": 1000 * year}
in3 = F("0.254") ** 3  # litres: a litre is a cubic decimetre
gal = 231 * in3
impgal = F("4.54609")
VOLUME = {"L": 1, "m3": 1000, "dm3": 1, "cm3": F(1, 1000), "mm3": F(1, 10 ** 6), "km3": 10 ** 12, "in3": in3,
          "ft3": 1728 * in3, "yd3": 27 * 1728 * in3, "gal": gal, "qt": gal / 4, "pt": gal / 8, "cup": gal / 16,
          "floz": gal / 128, "tbsp": gal / 256, "tsp": gal / 768, "impgal": impgal, "impqt": impgal / 4,
          "imppt": impgal / 8, "impfloz": impgal / 160, "bbl": 42 * gal, "bu": F("2150.42") * in3,
          "acreft": 43560 * 1728 * in3}
SPEED = {"m/s": 1, "km/h": F(1000, 3600), "km/s": 1000, "cm/s": F(1, 100), "mph": mi / 3600,
         "kn": F(1852, 3600), "ft/s": ft, "ft/min": ft / 60, "in/s": inch, "c": 299792458}
DATA = {"bit": 1, "B": 8, "nibble": 4}
TEMPERATURE = {"K": (1, 0), "C": (1, F("273.15")), "F": (F(5, 9), F("459.67")), "R": (F(5, 9), 0),
               "Re": (F(5, 4), F("218.52"))}
KINDS = [LENGTH, MASS, TIME, VOLUME, SPEED, DATA]
PREFIXED = {"m", "g", "t", "s", "L", "bit", "B", "K"}
SI = {"k": 3, "M": 6, "G": 9, "T": 12, "m": -3, "u": -6, "n": -9, "c": -2, "d": -1, "h": 2, "da": 1, "p": -12,
      "E": 18, "y": -24, "Q": 30, "q": -30}
IEC = {"Ki": 10, "Mi": 20, "Gi": 30, "Ti": 40, "Pi": 50}
WORDS = {"mile": "mi", "miles": "mi", "inches": "in", "feet": "ft", "pounds": "lb", "hours": "h",
         "kilometres": "km", "millilitre": "mL", "kibibytes": "KiB", "degC": "C", "\u00b0F": "F", "gallons": "gal",
         "microseconds": "us", "megabits": "Mbit", "knots": "kn", "centuries": "century", "hrs": "h"}


def factor(kind, name):
    if name in kind:
        return F(kind[name])
    for symbol, power in list(SI.items()) + list(IEC.items()):
        base = name[len(symbol):]
        if name.startswith(symbol) and base in kind and base in PREFIXED:
            if symbol in IEC and kind is not DATA:
                continue
            return F(kind[base]) * (F(2) ** power if symbol in IEC else F(10) ** power)
    raise KeyError(name)


def kind_of(name):
    for kind in KINDS:
        if name in kind:
            return kind
    for kind in KINDS:
        try:
            factor(kind, name)
            return kind
        except KeyError:
            pass
    raise KeyError(name)


def layout(value, digits):
    """value rounded to digits significant digits, half to even, as %.*g."""
    if value == 0:
        return "0"
    exact = Context(prec=400).divide(Decimal(value.numerator), Decimal(value.denominator))
    rounded = Context(prec=digits, rounding=ROUND_HALF_EVEN).plus(exact)
    return "%.*g" % (digits, float(rounded))


def names(kind, rng):
    name = rng.choice(sorted(kind))
    if name in PREFIXED and rng.random() < 0.5:
        prefixes = list(SI) + (list(IEC) if kind is DATA else [])
        name = rng.choice(prefixes) + name
    return name


def main():
    rng = random.Random(693)
    lines = []

    def case(value, source, target, digits):
        lines.append("%s %s %s %d %s" % (value, source, target, digits, expected(value, source, target, digits)))

    def expected(value, source, target, digits):
        x = F(value) if "/" not in value else F(*map(F, value.split("/")))
        source, target = WORDS.get(source, source), WORDS.get(target, target)
        if source in TEMPERATURE or source.endswith("K"):
            scale, offset = TEMPERATURE.get(source) or (factor({"K": 1}, source), 0)
            kelvin = (x + offset) * scale
            scale, offset = TEMPERATURE.get(target) or (factor({"K": 1}, target), 0)
            return layout(kelvin / scale - offset, digits)
        kind = kind_of(source)
        return layout(x * factor(kind, source) / factor(kind, target), digits)

    for _ in range(3000):
        kind = rng.choice(KINDS + [TEMPERATURE])
        digits = rng.choice([10, 10, 10, 10, 1, 3, 6, 12, 15])
        mantissa = str(rng.randint(1, 10 ** rng.randint(1, 12)))
        point = rng.randint(0, len(mantissa))
        value = (mantissa[:point] or "0") + ("." + mantissa[point:] if mantissa[point:] else "")
        if rng.random() < 0.3:
            value += "e%d" % rng.randint(-12, 12)
        if rng.random() < 0.2:
            value = "-" + value
        if kind is TEMPERATURE:
            source, target = rng.choice(sorted(kind)), rng.choice(sorted(kind) + ["mK", "kK"])
        else:
            source, target = names(kind, rng), names(kind, rng)
        case(value, source, target, digits)
    for word, symbol in WORDS.items():
        kind = TEMPERATURE if symbol in TEMPERATURE else kind_of(symbol)
        other = "K" if kind is TEMPERATURE else sorted(kind)[0]
        case("2.5", word, other, 10)
        case("7", other, word, 10)
    for value in ("1/3", "-22/7", "1e-300", "123456789012345678901234567890"):
        case(value, "m", "ft", 10)
    with open(sys.argv[1], "w", encoding="utf-8", newline="\n") as out:
        out.write("\n".join(lines) + "\n")
    print("units vectors: %d conversions" % len(lines))


if __name__ == "__main__":
    main()
