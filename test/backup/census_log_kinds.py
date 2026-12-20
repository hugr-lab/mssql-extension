"""Spec 090 C4 (acceptance 9): the kinds of log record a version's backups hold, against the ones recovery knows.

    python3 -I test/backup/census_log_kinds.py --duckdb build/release/duckdb /tmp/bak/2022

Every set of DIR's sets.txt (a log backup's log, a data backup's tail; positions.txt's set by its position) is read
with mssql_backup_transaction_records, and each (operation, context) it holds -- the boot page's row (a MODIFY_ROW on
1:9) a kind of its own, its context written `<context> on 1:9` -- must be a line of
test/backup/log_record_kinds.txt (KINDS), which says what recovery does with it (RecordKindOf; the C++ test checks
the file against the code). A kind not listed fails the run, naming the sets it is in: what recovery does with it is
then decided and written there. An encrypted set with no key (no mssql_backup_key secret) is named and passed over;
any other set whose log does not read fails the run (its kinds would go uncounted). Exits 1 on a kind not listed, a
set not read, or when no set was read.
"""
import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


def read_kinds(path):
    """{(operation, context): kind} of the list (operation|context|kind|why, '#' comments)."""
    kinds = {}
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line.strip() or line.startswith("#"):
                continue
            parts = line.split("|")
            if len(parts) != 4:
                sys.exit(f"census: {path}:{n}: not operation|context|kind|why")
            kinds[(parts[0], parts[1])] = parts[2]
    return kinds


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("--kinds", default=os.path.join(HERE, "log_record_kinds.txt"))
    parser.add_argument("dirs", nargs="+", help="generate.sh's OUT directories (sets.txt, positions.txt, the files)")
    args = parser.parse_args()
    known = read_kinds(args.kinds)
    met = {}  # (operation, context) -> the sets it is in
    read, skipped, failed = 0, [], []
    for directory in args.dirs:
        positions = {}
        if os.path.exists(os.path.join(directory, "positions.txt")):
            with open(os.path.join(directory, "positions.txt")) as f:
                positions = dict(line.strip().split("|", 1) for line in f if "|" in line)
        with open(os.path.join(directory, "sets.txt")) as f:
            sets = [line.strip().split("|", 1) for line in f if "|" in line]
        for name, files in sets:
            listing = "[" + ", ".join(sql_string(os.path.join(directory, x)) for x in files.split(",") if x) + "]"
            position = f", position := {positions[name]}" if name in positions else ""
            # The boot page's row (a MODIFY_ROW on 1:9, IsBootPageRecord) is its own kind, its context named "on 1:9".
            script = ("SET enable_logging = false;\n.mode json\n"
                      "SELECT operation, context || CASE WHEN operation = 'LOP_MODIFY_ROW' AND page = '1:9' THEN "
                      "' on 1:9' ELSE '' END AS context, count(*) AS n FROM "
                      f"mssql_backup_transaction_records({listing}{position}) GROUP BY ALL;\n")
            run = subprocess.run([args.duckdb, "-no-agent", "-bail"], input=script, capture_output=True, text=True)
            if run.returncode != 0:
                error = (run.stderr.strip() or run.stdout.strip() or "no output").splitlines()[0][:300]
                (skipped if "no mssql_backup_key secret" in error else failed).append(f"{name}: {error}")
                continue
            try:
                rows = json.loads(run.stdout) if run.stdout.strip() else []
            except json.JSONDecodeError as e:
                failed.append(f"{name}: not JSON ({e}): {run.stdout[:200]!r}")
                continue
            read += 1
            for r in rows:
                met.setdefault((r["operation"], r["context"]), []).append(name)
    for s in skipped:
        print(f"  not read (encrypted, no key): {s}")
    for s in failed:
        print(f"  FAILED {s}")
    unknown = sorted(k for k in met if k not in known)
    for k in unknown:
        where = met[k]
        print(f"  NOT LISTED {k[0]}|{k[1]}: in {len(where)} set(s): {', '.join(where[:8])}"
              f"{', ...' if len(where) > 8 else ''}")
    unmet = sorted(k for k in known if k not in met)
    print(f"  census: {read} sets read, {len(skipped)} encrypted with no key, {len(failed)} failed, {len(met)} kinds, "
          f"{len(unknown)} not listed in {os.path.basename(args.kinds)}; {len(unmet)} listed kinds not met here")
    return 1 if unknown or failed or read == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
