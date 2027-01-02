"""Reference walk for the rgrep host test (task 707).

Builds a small directory tree in memory, then computes what a recursive
grep prints for each case with Python's re and fnmatch, visiting the tree
in the order dir_walk does (each entry, then the directory's contents).
Writes the tree, the cases and the expected output for tests/rgrep_host.c:

    F path          a file; its lines follow as "L text"
    C flags\tposix\tinclude,...    a case: flags from "Eivnlc", "-" for none
    O line          an expected output line
    X status        0 when a line was selected, else 1; ends a case
    G glob\tname\t0|1               a glob case
"""
import fnmatch
import random
import re
import sys

WORDS = ["error", "Error", "ERROR", "warn", "warning", "TODO", "todo", "foo", "fooo", "fo", "abab", "abc",
         "a-c", "a.c", "123", "4567", "#include", "end.", "x", "cdcde", "hello", "world", "int", "main()"]


def lines(rng, count):
    out = []
    for _ in range(count):
        n = rng.randrange(0, 6)
        out.append(" ".join(rng.choice(WORDS) for _ in range(n)))
    return out


def tree(rng):
    """(path, lines) in dir_walk order: a directory's entries in order, each followed by its contents."""
    layout = ("t", [("Makefile", None), ("README.txt", None),
                    ("src", [("main.c", None), ("util.c", None), ("util.h", None),
                             ("deep", [("x.c", None), ("notes.txt", None), ("empty.c", 0)])]),
                    ("docs", [("guide.txt", None), ("a.md", None)]), (".hidden", None), ("data.csv", None)])
    files = []

    def walk(prefix, node):
        name, children = node
        path = prefix + name
        if isinstance(children, list):
            for child in children:
                walk(path + "/", child)
        else:
            files.append((path, lines(rng, rng.randrange(1, 12)) if children is None else []))
    walk("", layout)
    return files


# (flags, POSIX pattern, Python pattern, include globs)
CASES = [
    ("-", "error", "error", []),
    ("n", "error", "error", []),
    ("i", "error", "error", []),
    ("in", "todo", "todo", []),
    ("c", "foo", "foo", []),
    ("l", "abc", "abc", []),
    ("v", "o", "o", []),
    ("vc", "o", "o", ["*.c"]),
    ("E", "warn|end", "warn|end", []),
    ("En", "fo+$", "fo+$", ["*.[ch]"]),
    ("-", r"[0-9]\{3\}", r"[0-9]{3}", ["*.txt", "Makefile"]),
    ("E", "^#", "^#", ["*.c", "*.h"]),
    ("-", "a.c", "a.c", []),
    ("n", r"a\.c", r"a\.c", []),
    ("-", "^$", "^$", []),
    ("c", "x*", "x*", ["?akefile", "*.md"]),
    ("-", "[[:upper:]]", "[A-Z]", []),
    ("E", r"(ab)\1", r"(ab)\1", []),
    ("E", "(ab|cd)+e", "(ab|cd)+e", []),
    ("lc", "hello", "hello", ["[!.]*"]),
    ("il", "WORLD", "WORLD", ["*.c"]),
    ("nv", "[aeiou]", "[aeiou]", ["*.csv"]),
    ("E", "main\\(\\)", r"main\(\)", []),
    ("c", "zzz", "zzz", ["*.txt"]),
    ("-", "int", "int", ["*.py"]),
]


def expected(files, flags, pattern, includes):
    rx = re.compile(pattern, re.ASCII | (re.IGNORECASE if "i" in flags else 0))
    out, selected = [], 0
    for path, content in files:
        name = path.rsplit("/", 1)[-1]
        if includes and not any(fnmatch.fnmatchcase(name, g) for g in includes):
            continue
        count = 0
        for number, line in enumerate(content, 1):
            if bool(rx.search(line)) == ("v" in flags):
                continue
            count += 1
            selected += 1
            if "l" in flags:
                out.append(path)
                break
            if "c" not in flags:
                out.append(f"{path}:{number}:{line}" if "n" in flags else f"{path}:{line}")
        if "c" in flags and "l" not in flags:
            out.append(f"{path}:{count}")
    return out, selected


def globs(rng):
    names = ["main.c", "util.h", "README", "a", "", ".x", "[x]", "a-b", "ab]", "!a", "zz.tar.gz", "Makefile"]
    fixed = [("*.c", "main.c"), ("*.[ch]", "util.h"), ("[!.]*", ".x"), ("[]a]", "]"), ("[!]a]", "b"), ("[a-]", "-"),
             ("[", "["), ("[x", "[x"), ("[]", "[]"), ("a*b*c", "aXbYc"), ("a*b*c", "abcb"), ("*.tar.*", "zz.tar.gz"),
             ("?", ""), ("??", "ab"), ("*", ""), ("[z-a]", "m"), ("[!z-a]", "m"), ("\\", "\\"), ("*a*", "banana")]
    out = list(fixed)
    alphabet = "ab.c-]"
    for _ in range(3000):
        name = "".join(rng.choice("abc.-]") for _ in range(rng.randrange(0, 7)))
        pattern = ""
        for _ in range(rng.randrange(0, 6)):
            r = rng.random()
            if r < 0.2:
                pattern += "*"
            elif r < 0.35:
                pattern += "?"
            elif r < 0.5:
                body = "".join(rng.choice("abc.") for _ in range(rng.randrange(1, 3)))
                if rng.random() < 0.3:
                    body = "a-c"
                pattern += "[" + ("!" if rng.random() < 0.3 else "") + body + "]"
            else:
                pattern += rng.choice(alphabet)
        out.append((pattern, name))
    out += [(p, n) for p in ("*.c", "?ain.c", "[mu]*", "*[!h]") for n in names]
    return out


def main():
    rng = random.Random(707)
    files = tree(rng)
    with open(sys.argv[1], "w", newline="\n") as f:
        for path, content in files:
            f.write(f"F {path}\n")
            for line in content:
                f.write(f"L {line}\n")
        for flags, posix, python, includes in CASES:
            f.write(f"C {flags}\t{posix}\t{','.join(includes)}\n")
            out, selected = expected(files, flags.replace("-", ""), python, includes)
            for line in out:
                f.write(f"O {line}\n")
            f.write(f"X {0 if selected else 1}\n")
        for pattern, name in globs(rng):
            if "\t" in pattern + name:
                continue
            f.write(f"G {pattern}\t{name}\t{int(fnmatch.fnmatchcase(name, pattern))}\n")


if __name__ == "__main__":
    main()
