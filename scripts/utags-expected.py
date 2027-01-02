#!/usr/bin/env python3
"""Expected utags entries for chosen sources, taken from Clang (task 687).

Clang's JSON AST gives function definitions, struct, union and enum
definitions, enumerators and typedefs with their lines; `clang -E -dD`
gives the macros. The output is C initializer lines for tests/utags_host.c,
so the expected list comes from a real C front end, not from utags.

    python scripts/utags-expected.py [--clang CLANG] FILE...
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FLAGS = ["-std=c11", "-Iinclude", "-iquote", "user/runtime"]


class Walker:
    """Clang's JSON omits a location's file and line when they repeat the
    previous location's, so the walk keeps the last ones seen."""

    def __init__(self, main):
        self.main = main
        self.file = None
        self.line = None
        self.tags = []

    def location(self, loc):
        if not loc:
            return None
        if "spellingLoc" in loc:
            self.location(loc["spellingLoc"])
            return self.location(loc["expansionLoc"])
        if "file" in loc:
            self.file = loc["file"]
        if "line" in loc:
            self.line = loc["line"]
        return (self.file, self.line)

    def node(self, node, top):
        where = self.location(node.get("loc"))
        span = node.get("range") or {}
        self.location(span.get("begin"))
        self.location(span.get("end"))
        kind, name, inner = node.get("kind"), node.get("name"), node.get("inner", [])
        tag = None
        if kind == "FunctionDecl" and top and any(i.get("kind") == "CompoundStmt" for i in inner):
            tag = "f"
        elif kind == "RecordDecl" and name and node.get("completeDefinition"):
            tag = "s" if node.get("tagUsed") == "struct" else "u"
        elif kind == "EnumDecl" and name and inner:
            tag = "g"
        elif kind == "EnumConstantDecl":
            tag = "e"
        elif kind == "TypedefDecl" and not node.get("isImplicit"):
            tag = "t"
        if tag and where and where[0] and Path(where[0]).resolve() == self.main:
            self.tags.append((tag, name, where[1]))
        # Only file-level declarations and aggregate bodies hold tags.
        if kind in ("TranslationUnitDecl", "RecordDecl", "EnumDecl"):
            for child in inner:
                self.node(child, kind == "TranslationUnitDecl")
        else:
            for child in inner:
                self.skip(child)

    def skip(self, node):
        """Walks a subtree only to keep the file and line state."""
        self.location(node.get("loc"))
        span = node.get("range") or {}
        self.location(span.get("begin"))
        self.location(span.get("end"))
        for child in node.get("inner", []):
            self.skip(child)


def macros(clang, source):
    text = subprocess.run([clang, "-x", "c", *FLAGS, "-E", "-dD", source], cwd=ROOT, check=True,
                          capture_output=True, text=True).stdout
    main, tags, current, line = (ROOT / source).resolve(), [], None, 0
    for raw in text.splitlines():
        if raw.startswith("# ") and raw[2:3].isdigit():
            number, name = raw[2:].split(" ", 2)[:2]
            current, line = Path(json.loads(name)).resolve() if not name.startswith('"<') else None, int(number)
            continue
        if current == main and raw.startswith("#define "):
            name = raw[8:].split("(")[0].split(" ")[0]
            tags.append(("d", name, line))
        line += 1
    return tags


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--clang", default=os.environ.get("OUROS_CLANG", "clang"))
    parser.add_argument("files", nargs="+")
    args = parser.parse_args()
    for source in args.files:
        dump = subprocess.run([args.clang, "-x", "c", *FLAGS, "-fsyntax-only", "-Xclang", "-ast-dump=json", source],
                              cwd=ROOT, check=True, capture_output=True).stdout
        walker = Walker((ROOT / source).resolve())
        walker.node(json.loads(dump), False)
        tags = sorted(set(walker.tags + macros(args.clang, source)), key=lambda t: (t[2], t[1], t[0]))
        print(f"/* {source}: {len(tags)} tags */")
        for kind, name, line in tags:
            print(f"    {{'{kind}', \"{name}\", {line}}},")


if __name__ == "__main__":
    main()
