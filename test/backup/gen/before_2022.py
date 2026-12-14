#!/usr/bin/env python3
"""Spec 088 task 8: a columnstore fixture script rewritten for a server older than SQL Server 2022.

    before_2022.py MAJOR < script.sql > rewritten.sql

generate.sh pipes the columnstore scripts through this when the server's major version is below 16, so their sets
are made, and compared in the oracle lane, on 2017 and 2019 too; on 2022 and 2025 the scripts run as they are, so
the committed fixtures (made on 2022) do not change. Two rewrites:
  - GENERATE_SERIES (2022 on), below 16;
  - a UTF-8 collation (`..._UTF8`, 2019 on), below 15: the same collation's code page (`Latin1_General_100_CI_AS_SC`
    for `Latin1_General_100_CI_AS_SC_UTF8`), the table's twins (SELECT ... INTO) taking it with the rows. The scripts'
    values of such a column are of its code page (cs_str.c_utf8: Latin and the euro sign), so the rows are the same.

GENERATE_SERIES(a, b), a and b integer literals, becomes a derived table of the same rows, column `value` an int as
GENERATE_SERIES gives it for int arguments:

    (SELECT TOP (b - a + 1) CAST(a - 1 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS int) AS value
     FROM sys.all_columns c1 CROSS JOIN sys.all_columns c2) <alias>

where <alias> is the alias the call already had (`GENERATE_SERIES(1, 12) s`) or `gs` (a derived table needs one).
The rows come in no promised order, as GENERATE_SERIES's do not either: the oracle compares by value, and the scripts'
rowgroups are made by REBUILD or REORGANIZE under MAXDOP 1. Reads stdin, writes stdout, both as bytes, the script
decoded and encoded as UTF-8 whatever the host's locale (the scripts carry Cyrillic and CJK literals; the review of
#765), its newlines kept; a call of any other form is an error, so a script is never run half rewritten.

Only the script's code is rewritten: its comments (`--` to the line's end, `/* */`, nested as T-SQL nests them), its
string literals (`'...'`, `''` inside) and delimited identifiers (`[...]`, `"..."`) are passed through as they are, so
a call named in a comment is neither rewritten nor refused, and a `--` inside a literal does not hide the code after it
(the review of #765). A call inside a literal (dynamic SQL) is refused: it would run as written.
"""
import re
import sys

# Words that may follow a table source and are not an alias of it.
KEYWORDS = {
    "OPTION", "WHERE", "ORDER", "GROUP", "HAVING", "JOIN", "INNER", "LEFT", "RIGHT", "FULL", "CROSS", "OUTER", "ON",
    "UNION", "EXCEPT", "INTERSECT", "FOR", "WITH", "AS",
}
# An alias only on the call's own line: a word on the next one is the next clause or statement (T-SQL needs no `;`).
CALL = re.compile(r"GENERATE_SERIES\(\s*(-?\d+)\s*,\s*(-?\d+)\s*\)([ \t]+(?:AS[ \t]+)?([A-Za-z_][A-Za-z0-9_]*))?",
                  re.IGNORECASE)


def pieces(text):
    """The script as (kind, text) pieces, in order: "code", "comment", "literal" (a string, or a `"..."` identifier,
    which is a string under QUOTED_IDENTIFIER OFF) or "identifier" (`[...]`). An unterminated comment or literal runs
    to the end, as the server reads it."""
    out, code, i, n = [], 0, 0, len(text)
    while i < n:
        if text.startswith("--", i):
            end = text.find("\n", i)
            end = n if end < 0 else end
        elif text.startswith("/*", i):
            depth, end = 1, i + 2
            while end < n and depth:
                if text.startswith("/*", end):
                    depth, end = depth + 1, end + 2
                elif text.startswith("*/", end):
                    depth, end = depth - 1, end + 2
                else:
                    end += 1
        elif text[i] in "'[\"":
            # A literal, or a delimited identifier (`[it's]`, `"a--b"`): its closing character doubled inside it.
            close = "]" if text[i] == "[" else text[i]
            end = i + 1
            while end < n:
                if text[end] == close:
                    if text.startswith(close * 2, end):
                        end += 2
                        continue
                    end += 1
                    break
                end += 1
        else:
            i += 1
            continue
        if code < i:
            out.append(("code", text[code:i]))
        kind = "comment" if text[i] in "-/" else ("identifier" if text[i] == "[" else "literal")
        out.append((kind, text[i:end]))
        code = i = end
    if code < n:
        out.append(("code", text[code:]))
    return out


def rewrite(text):
    count = 0

    def one(m):
        nonlocal count
        count += 1
        first, last = int(m.group(1)), int(m.group(2))
        if last < first:
            raise ValueError(f"GENERATE_SERIES({first}, {last}): an empty series")
        alias, trailing = "gs", ""
        if m.group(4):
            if m.group(4).upper() in KEYWORDS:
                trailing = m.group(3)  # not an alias: kept as it was, after the derived table's own
            else:
                alias = m.group(4)
        return (f"(SELECT TOP ({last - first + 1}) CAST({first - 1} + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS int)"
                f" AS value FROM sys.all_columns c1 CROSS JOIN sys.all_columns c2) {alias}{trailing}")

    out = []
    for kind, piece in pieces(text):
        if kind == "code":
            piece = CALL.sub(one, piece)
        # Any call left is of a form not rewritten (not two integer literals, a comment inside it), or in a literal
        # (dynamic SQL, which the old whole-text rewrite reached and this does not): refuse rather than run it on 2017.
        left = re.search(r"GENERATE_SERIES\s*\(.*", piece, re.IGNORECASE) if kind in ("code", "literal") else None
        if left:
            raise ValueError(f"a GENERATE_SERIES call not rewritten: {left.group(0).strip()}")
        out.append(piece)
    return "".join(out), count


def collations(text):
    """A UTF-8 collation of the code into its code page's (below 15)."""
    out, count = [], 0
    for kind, piece in pieces(text):
        if kind == "code":
            piece, k = UTF8.subn(r"\1", piece)
            count += k
        out.append(piece)
    return "".join(out), count


UTF8 = re.compile(r"(COLLATE\s+[A-Za-z0-9_]+?)_UTF8\b", re.IGNORECASE)


def main():
    if len(sys.argv) != 2 or not sys.argv[1].isdigit():
        sys.exit("usage: before_2022.py MAJOR < script.sql > rewritten.sql")
    major = int(sys.argv[1])
    out = sys.stdin.buffer.read().decode("utf-8")
    calls = utf8 = 0
    if major < 16:
        try:
            out, calls = rewrite(out)
        except ValueError as e:
            sys.exit(f"before_2022: {e}")
    if major < 15:
        out, utf8 = collations(out)
    sys.stdout.buffer.write(out.encode("utf-8"))
    sys.stderr.write(f"before_2022: {calls} GENERATE_SERIES call(s), {utf8} UTF-8 collation(s) rewritten\n")


if __name__ == "__main__":
    main()
