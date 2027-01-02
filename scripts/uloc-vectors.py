#!/usr/bin/env python3
"""Blank, comment and code lines of OurOS's Python scripts, from Python's
own tokenizer (task 688), so tests/uloc_host.c checks uloc's Python rules
against an independent lexer.

A line of only blanks is blank. A line holding any token other than a
comment, a newline, an indent or a docstring is code. A docstring is a
triple-quoted string that begins a logical line. Other lines are comments.

    python scripts/uloc-vectors.py OUTPUT
"""
import io
import sys
import tokenize
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SKIP = {tokenize.NL, tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT, tokenize.ENDMARKER, tokenize.ENCODING}


def counts(path):
    text = path.read_bytes().decode("utf-8")
    rows = text.split("\n")
    if rows and rows[-1] == "":
        rows.pop()
    code, comment = set(), set()
    logical_start = True
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        kind, value = token.type, token.string
        if kind in SKIP:
            if kind in (tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT):
                logical_start = True
            continue
        spans = range(token.start[0], token.end[0] + 1)
        if kind == tokenize.COMMENT:
            comment.update(spans)
            continue
        body = value.lstrip("rRbBuUfF")
        if kind == tokenize.STRING and logical_start and body[:3] in ('"""', "'''"):
            comment.update(spans)
        else:
            code.update(spans)
        logical_start = False
    blank = sum(1 for row in rows if not row.strip(" \t\r\f\v"))
    lines = [i for i, row in enumerate(rows, 1) if row.strip(" \t\r\f\v")]
    code_lines = sum(1 for i in lines if i in code)
    return blank, len(lines) - code_lines, code_lines


def main():
    files = sorted(p for pattern in ("scripts/*.py", "tests/*.py") for p in ROOT.glob(pattern))
    with open(sys.argv[1], "w", encoding="utf-8", newline="\n") as out:
        for path in files:
            blank, comment, code = counts(path)
            out.write(f"{path.relative_to(ROOT).as_posix()} {blank} {comment} {code}\n")
    print(f"uloc vectors: {len(files)} Python files")


if __name__ == "__main__":
    main()
