#!/usr/bin/env python3
"""mssql_backup_apply killed, then run again (spec 089 task 13): the lake is the one an apply left alone makes.

    apply_kill.py --duckdb build/release/duckdb --source 'test/data/backup/chain/chain_c*.[bt][ar][kn]' [--kills 12]

The history is applied once, undisturbed (the reference). Then again and again into a lake of its own, each run's
process group killed (SIGKILL: no destructor, no ROLLBACK) at another moment of it, until --kills runs were killed; the
last is left to end. The first third is killed from an empty lake on; before each later one the lake is brought,
undisturbed, to a version further on, so the kills reach the whole history. Two ways: a table's first load in a commit
of its own (`per_table`), its rows in Parquet files; and in its step's (`atomic`), its rows inlined, every table in
accumulate with its history. Checked:
  - after every kill the lake opens, holds every commit it held before, and its versions are the reference's first ones,
    none twice; those the killed run committed equal the reference's, tables, histories and rows;
  - at the end every version's snapshot equals the reference's, and the registry's tables too;
  - with --late: files of an older part of the history put into its folder while an apply runs, the ATTACH checking it
    by itself (spec 090 C6), so the source's version numbers move under the steps: the versions applied are the
    reference's ones from the first on that was there, each equal to it;
  - with --late too: mssql_backup_cleanup_old_files with one file it may not delete (here for the file permissions, which
    no SQL test can set): the others go, it is named, and the call fails once nothing else is left;
  - with --late too: a repair of every table (`repair := '*'`) killed: the lake is as another writer left it, or
    repaired, never in between;
  - the kills fell inside the work: runs killed after a commit of theirs and before the last version, and under
    `per_table` one between two loads. Where a kill falls is chance, so runs past --kills are killed until they did, up to
    six times --kills; still missed, it is a warning on GitHub's runners and a failure elsewhere. (Whether a kill hit a
    step under way cannot be told from the lake.)
A kill comes between half the time a run with nothing to apply takes and two commits' time after it, both measured first,
so a slower machine kills at like places; --seed repeats the delays, not where they fall.
"""
import argparse
import concurrent.futures
import glob
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time

COMMITS = "SELECT snapshot_id, commit_extra_info FROM ducklake_snapshots('lake') WHERE author = 'mssql_backup_apply' ORDER BY 1"


def sql_string(value):
    return "'" + value.replace("'", "''") + "'"


def ident(name):
    return '"' + name.replace('"', '""') + '"'


class Run:
    def __init__(self, args, directory, load, limit, kept):
        self.args, self.directory, self.load, self.limit, self.kept = args, directory, load, limit, kept

    def attach(self, name, alias, read_only):
        path = os.path.join(self.directory, name)
        options = f"DATA_PATH {sql_string(path + '_files/')}, DATA_INLINING_ROW_LIMIT {self.limit}"
        return f"ATTACH {sql_string('ducklake:' + path + '.ducklake')} AS {alias} ({options}{', READ_ONLY' if read_only else ''});\n"

    def command(self, name, until=None, kept=None, log=None, repair=False):
        more = f", until := {sql_string(until)}" if until else ""
        kept = self.kept if kept is None else kept
        if repair:
            more, kept = ", repair := '*'", []
        if kept:
            names = "[" + ", ".join(sql_string(n) for n in kept) + "]"
            more += (f", modes := map_from_entries(list_transform({names}, lambda n: {{'k': n, 'v': 'accumulate'}})), "
                     f"keep_history := {names}")
        sql = (f"SET memory_limit = '4GB'; SET threads = 4;\n{self.attach(name, 'lake', False)}"
               + ("SET logging_storage = 'memory'; CALL enable_logging(level := 'warning');\n" if log else "") +
               f"ATTACH {sql_string(self.args.source)} AS src (TYPE mssql_backup, history true, recovery true"
               f"{', cache_ttl 1' if log else ''});\n"
               f"COPY (SELECT version, retries FROM mssql_backup_apply('src', 'lake'{'' if repair else ', initial_load := ' + sql_string(self.load)}"
               f"{more})) TO {sql_string(os.path.join(self.directory, name + '_applied.json'))} (FORMAT json, ARRAY true);\n"
               + (f"COPY (SELECT message FROM duckdb_logs) TO {sql_string(log)} (FORMAT csv);\n" if log else ""))
        return [self.args.duckdb, "-no-init", "-bail", "-batch", "-c", sql]

    def start(self, name, until=None, kept=None, log=None, repair=False):
        return subprocess.Popen(self.command(name, until, kept, log, repair), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                                start_new_session=True)

    def query(self, sql, *attached):
        script = "SET memory_limit = '4GB';\n" + "".join(self.attach(n, a, True) for n, a in attached)
        # On stdin: Linux takes no argument past 128 KB, and a whole history's comparison is longer.
        done = subprocess.run([self.args.duckdb, "-no-init", "-bail", "-batch", "-json"], input=script + sql + ";\n",
                              capture_output=True, text=True)
        if done.returncode:
            raise RuntimeError(done.stderr.strip()[-600:])
        return json.loads(done.stdout or "[]")

    def commits(self, name, alias="lake"):
        """The applier's commits as [(snapshot, None or the version's backup set)], a load's having none."""
        rows = self.query(COMMITS, (name, alias))
        out = []
        for r in rows:
            info = json.loads(r["commit_extra_info"])
            out.append((int(r["snapshot_id"]), info.get("backup_set_guid"), "loading" in info))
        return out


def names_by(run, snapshots):
    """The tables a lake's registry names at these snapshots: a call may give a mode to no table past its `until`."""
    at = " UNION ".join(f"SELECT schema_name || '.' || table_name AS n FROM lake.__mssql_backup.tables "
                        f"AT (VERSION => {s})" for s in snapshots)
    return [r["n"] for r in run.query(f"FROM ({at}) ORDER BY 1", ("whole", "lake"))]


def undisturbed(run, name, until=None, kept=None):
    started = time.monotonic()
    p = run.start(name, until, kept)
    err = p.communicate()[1]
    if p.returncode:
        raise RuntimeError(f"an undisturbed run: {err.strip()[-600:]}")
    return time.monotonic() - started


def compare(run, ours, theirs, only=None):
    """Every version both lakes hold (of `only`, if given), by its snapshot in each: the same tables, columns, rows."""
    problems = []
    a, b = ({s: n for n, s, _ in run.commits(name) if s} for name in (ours, theirs))
    tables = ("SELECT lake_schema AS s, unnest([lake_table, history_table]) AS t FROM {}.__mssql_backup.tables "
              "AT (VERSION => {}) WHERE status = 'live' ORDER BY ALL")
    checks = []
    for version, snapshot in a.items():
        if only is not None and version not in only:
            continue
        if version not in b:
            problems.append(f"version {version} is none of the reference's")
            continue
        left, right = (run.query(tables.format("lake", n), (name, "lake")) for name, n in
                       ((ours, snapshot), (theirs, b[version])))
        if left != right:
            problems.append(f"version {version}: tables {left}, the reference's {right}")
            continue
        for t in (t for t in left if t["t"]):
            name = f"{ident(t['s'])}.{ident(t['t'])}"
            x, y = f"FROM o.{name} AT (VERSION => {snapshot})", f"FROM r.{name} AT (VERSION => {b[version]})"
            checks.append(f"SELECT {sql_string(version + ' ' + name)} AS what, (SELECT count(*) FROM ({x} EXCEPT ALL {y})) "
                          f"+ (SELECT count(*) FROM ({y} EXCEPT ALL {x})) AS differ")
    if checks:
        script = ["CREATE TEMP TABLE result (what VARCHAR, differ BIGINT)"] + ["INSERT INTO result " + c for c in checks]
        for r in run.query(";\n".join(script + ["FROM result"]), (ours, "o"), (theirs, "r")):
            if int(r["differ"]):
                problems.append(f"{r['what']}: {r['differ']} rows differ")
    return problems, len(checks)


def wipe(directory, prefix):
    for f in os.listdir(directory):
        path = os.path.join(directory, f)
        if f.startswith(prefix):
            shutil.rmtree(path) if os.path.isdir(path) else os.remove(path)


def one_way(args, load, limit, kept, rng):
    failures = []
    with tempfile.TemporaryDirectory(prefix="apply_kill.") as directory:
        run = Run(args, directory, load, limit, kept)
        took = undisturbed(run, "whole")
        reference = run.commits("whole")
        versions = [s for _, s, _ in reference if s]
        names = [r["n"] for r in run.query("SELECT DISTINCT schema_name || '.' || table_name AS n FROM "
                                           "lake.__mssql_backup.tables ORDER BY 1", ("whole", "lake"))]
        # A run's start, with nothing left to apply, and a commit's time: when a kill comes.
        idle = undisturbed(run, "whole")
        pace = max(0.01, took - idle) / len(reference)
        between_loads = progressed = compared = killed = attempts = early = 0
        first, floor = args.kills // 3, max(1, args.kills // 6)
        held = []
        while attempts < args.kills * 6:
            loading_missed = load == "per_table" and not between_loads
            if killed >= args.kills and progressed >= floor and not loading_missed:
                break
            attempts += 1
            from_empty = early < first or loading_missed
            if from_empty and early >= first and any(c[1] for c in held):
                wipe(directory, "cut")
                held = []
            further = len(versions) * min(killed, args.kills - 1) // args.kills
            if not from_empty and sum(1 for c in held if c[1]) < further:
                kept_by = names_by(run, [n for n, s, _ in reference if s][:further]) if kept else None
                undisturbed(run, "cut", versions[further - 1], kept_by)
                held = run.commits("cut")
            p = run.start("cut")
            try:
                p.wait(timeout=idle * (0.5 + rng.random() * 0.5) + rng.random() * 2 * pace)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    pass  # it ended just now: told by its return code
            err = p.communicate()[1]
            if p.returncode == -signal.SIGKILL:
                killed += 1
                early += from_empty
            else:
                if p.returncode:
                    failures.append(f"run {attempts} failed: {err.strip()[-400:]}")
                    break
                # It ended first: the lake is whole, so another from the start.
                problems, n = compare(run, "cut", "whole")
                failures += problems
                compared += n
                wipe(directory, "cut")
                held = []
                continue
            try:
                now = run.commits("cut") if os.path.exists(os.path.join(directory, "cut.ducklake")) else []
            except RuntimeError as e:
                # Killed while DuckLake made its own tables: no lake yet, which the next run makes. Never once one was.
                if held or not any(w in str(e) for w in ("does not exist", "READ_ONLY", "read-only")):
                    failures.append(f"after kill {killed} the lake does not open: {e}")
                    break
                now = []
            if now[:len(held)] != held:
                failures.append(f"after kill {killed}: commits lost: {len(held)} before, {len(now)} now")
                break
            applied = [s for _, s, _ in now if s]
            if applied != versions[:len(applied)]:
                failures.append(f"after kill {killed}: versions {applied} applied, not the first {len(applied)}")
            made = [s for _, s, _ in now[len(held):] if s]
            if made:
                problems, n = compare(run, "cut", "whole", made)
                failures += problems
                compared += n
            progressed += len(now) > len(held) and len(applied) < len(versions)
            between_loads += not applied and any(loading for _, _, loading in now)
            held = now
        last = run.start("cut")
        err = last.communicate()[1]
        if last.returncode:
            failures.append(f"the last run failed: {err.strip()[-400:]}")
        problems, n = compare(run, "cut", "whole")
        failures += problems
        compared += n
        cut = [s for _, s, _ in run.commits("cut") if s]
        if cut != versions:
            failures.append(f"versions {cut} applied at the end, {versions} by the reference")
        registry = ("SELECT * FROM (SELECT object_id, lake_schema, lake_table, status, key_columns, sorting, partitioning, "
                    "applied_backup_set FROM {0}.__mssql_backup.tables) ORDER BY object_id")
        if (run.query(registry.format("lake"), ("cut", "lake")) != run.query(registry.format("lake"), ("whole", "lake"))):
            failures.append("the registry's tables differ from the reference's")
        # Where the kills fell is chance: a miss says the check saw less, not that the applier is wrong.
        missed = []
        if killed < args.kills:
            missed.append(f"only {killed} of {args.kills} runs killed")
        if progressed < floor:
            missed.append(f"{progressed} runs killed after a commit of theirs: the kills miss the work")
        if load == "per_table" and not between_loads:
            missed.append("no kill fell between two tables' loads")
        if os.environ.get("GITHUB_ACTIONS") == "true":
            for m in missed:
                print(f"::warning::apply_kill {load}: {m}")
        else:
            failures += missed
    for f in failures:
        print(f"  FAIL {load}: {f}")
    print(f"apply_kill: {load}, inlining {limit}: {killed} runs killed ({between_loads} between loads, {progressed} "
          f"after commits of their own), {compared} tables of versions compared, {len(failures)} failures", flush=True)
    return len(failures), names


def late_files(args):
    """An apply stopped (SIGSTOP) after one ninth of its data files, two, ..., past cache_ttl, while older
    files arrive."""
    late = [f for f in sorted(glob.glob(args.late)) if os.path.basename(f) in args.late_names.split(",")]
    first = [f for f in sorted(glob.glob(args.late)) if f not in late]
    long_ago = time.time() - 7200  # a check takes a file nothing modified for a while
    parts = 8

    def lake_of(directory, name):
        folder = os.path.join(directory, name + "_source")
        os.mkdir(folder)
        source = os.path.join(folder, "*.[bt][ar][kn]")
        return folder, Run(argparse.Namespace(duckdb=args.duckdb, source=source), directory, "per_table", 0, [])

    def put(files, folder):
        for f in files:
            to = os.path.join(folder, os.path.basename(f))
            shutil.copyfile(f, to + ".part")
            os.utime(to + ".part", (long_ago, long_ago))
            os.rename(to + ".part", to)

    def data_files(directory, name):
        return len(glob.glob(os.path.join(directory, name + "_files", "**", "*.parquet"), recursive=True))

    def tell(p, what):
        if p.returncode is None:
            try:
                os.killpg(p.pid, what)
            except (ProcessLookupError, PermissionError):
                pass  # it ended just now

    def stop(p):
        """SIGSTOP, and every thread of it stopped: that takes up to tens of ms on a busy machine, in which a check
        of the folder would find some of the files put next and not the others (a chain with a hole, applied as one)."""
        tell(p, signal.SIGSTOP)
        if p.returncode is None:
            _, status = os.waitpid(p.pid, os.WUNTRACED)
            if not os.WIFSTOPPED(status):
                p.returncode = os.waitstatus_to_exitcode(status)

    with tempfile.TemporaryDirectory(prefix="apply_late.") as directory:
        folder, run = lake_of(directory, "few")
        put(first, folder)
        undisturbed(run, "few")
        whole = data_files(directory, "few")
        few = [s for _, s, _ in run.commits("few") if s]
        folder, run = lake_of(directory, "whole")
        put(first + late, folder)
        undisturbed(run, "whole")
        versions = [s for _, s, _ in run.commits("whole") if s]
        if versions[-len(few):] != few or len(versions) == len(few):
            print(f"  FAIL late: the late files are not an older part of the history: {few} of {versions}")
            return 1

        def one(part):
            """One apply stopped at `part`: its failures, whether it saw the numbers move, the tables compared."""
            name = f"late{part}"
            folder, run = lake_of(directory, name)
            put(first, folder)
            log = os.path.join(directory, name + ".log")
            p = run.start(name, log=log)
            # Once so many data files are there: it has read the versions, and further on committed some.
            while p.poll() is None and data_files(directory, name) < max(1, whole * part // (parts + 1)):
                time.sleep(0.002)
            stop(p)
            try:
                put(late, folder)
                time.sleep(1.2)
            finally:
                tell(p, signal.SIGCONT)
            err = p.communicate()[1]
            if p.returncode:
                return [f"stopped at {part}/9: the apply failed: {err.strip()[-400:]}"], False, 0
            with open(log, encoding="utf-8") as f:
                told = "other numbers" in f.read()
            # All of them when the files came before its first version's commit, else those it began with.
            applied = [s for _, s, _ in run.commits(name) if s]
            moved = told and applied == few  # between its versions
            problems, n = compare(run, name, "whole")
            if applied not in (few, versions):
                problems.append(f"stopped at {part}/9: versions {applied} applied, of {versions}")
            return problems, moved, n

        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            results = list(pool.map(one, range(1, parts + 1)))
    failures = [f for r in results for f in r[0]]
    moved = sum(r[1] for r in results)
    if not moved:
        # A slow stop can miss the last ones: chance, as where a kill falls.
        if os.environ.get("GITHUB_ACTIONS") == "true":
            print("::warning::apply_kill late: no apply saw the numbers move between its versions")
        else:
            failures.append("no apply saw the numbers move between its versions")
    for f in failures:
        print(f"  FAIL late: {f}")
    print(f"apply_kill: late files: {moved} of {parts} applies saw the numbers move between their versions, "
          f"{sum(r[2] for r in results)} tables of versions compared, {len(failures)} failures", flush=True)
    return len(failures)


def killed_repairs(args, rng):
    """Every live table loses and doubles rows by another writer's hand, then `repair := '*'` is killed: the lake is as
    it was written, or repaired, whole; at last a repair left alone makes it what it was."""
    failures, whole_after, killed, attempts = [], 0, 0, 0
    with tempfile.TemporaryDirectory(prefix="apply_repair.") as directory:
        run = Run(args, directory, "per_table", 0, [])
        undisturbed(run, "lake")
        good = int(run.query("SELECT max(snapshot_id) AS m FROM ducklake_snapshots('lake')", ("lake", "lake"))[0]["m"])
        tables = [f"lake.{ident(t['s'])}.{ident(t['t'])}" for t in run.query(
            "SELECT lake_schema AS s, lake_table AS t FROM lake.__mssql_backup.tables WHERE status = 'live' ORDER BY ALL",
            ("lake", "lake"))]

        def write():
            script = "SET memory_limit = '4GB';\n" + run.attach("lake", "lake", False) + "".join(
                f"DELETE FROM {t} WHERE rowid % 3 = 0; INSERT INTO {t} SELECT * FROM {t} WHERE rowid % 3 = 1;\n" for t in tables)
            done = subprocess.run([args.duckdb, "-no-init", "-bail", "-batch"], input=script, capture_output=True, text=True)
            if done.returncode:
                raise RuntimeError(done.stderr.strip()[-600:])

        def differing():
            """The tables that are not what they were before another writer came."""
            sql = " UNION ALL ".join(
                f"SELECT {sql_string(t)} AS t, (SELECT count(*) FROM (FROM {t} EXCEPT ALL FROM {t} AT (VERSION => {good}))) + "
                f"(SELECT count(*) FROM (FROM {t} AT (VERSION => {good}) EXCEPT ALL FROM {t})) AS n" for t in tables)
            return {r["t"] for r in run.query(f"SELECT t FROM ({sql}) WHERE n > 0", ("lake", "lake"))}

        def repaired():
            started = time.monotonic()
            p = run.start("lake", repair=True)
            err = p.communicate()[1]
            if p.returncode:
                raise RuntimeError(f"a repair: {err.strip()[-600:]}")
            return time.monotonic() - started

        write()
        written = differing()
        took = repaired()
        if not written or differing():
            failures.append(f"an undisturbed repair: {len(written)} tables written, {len(differing())} still differ")
        idle = repaired()  # everything compared, nothing written
        write()
        written = differing()
        while killed < args.kills // 2 and attempts < args.kills * 3 and not failures:
            attempts += 1
            p = run.start("lake", repair=True)
            try:
                p.wait(timeout=idle * 0.3 + rng.random() * max(took - idle * 0.3, 0.05))
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    pass  # it ended just now
            err = p.communicate()[1]
            if p.returncode not in (0, -signal.SIGKILL):
                failures.append(f"repair {attempts} failed: {err.strip()[-400:]}")
                break
            killed += p.returncode != 0
            now = differing()
            if now and now != written:
                failures.append(f"after kill {killed}: {len(now)} of {len(written)} written tables still differ")
            elif not now:
                whole_after += p.returncode != 0
                write()
                written = differing()
        if not failures:
            repaired()
            if differing():
                failures.append("the last repair left differences")
        if killed < args.kills // 2:
            failures.append(f"only {killed} repairs killed")
    for f in failures:
        print(f"  FAIL repair: {f}")
    print(f"apply_kill: {killed} repairs killed ({whole_after} once committed), {len(tables)} tables compared after each, "
          f"{len(failures)} failures", flush=True)
    return len(failures)


def undeletable_file(args):
    """mssql_backup_cleanup_old_files over a file whose directory is read-only."""
    if os.name == "nt" or os.geteuid() == 0:
        print("apply_kill: a file that cannot be deleted: not checked, this user may delete every file")
        return 0
    first, *others = args.late_names.split(",")
    with tempfile.TemporaryDirectory(prefix="apply_cleanup.") as directory:
        folders = {n: os.path.join(directory, "source", n) for n in ("closed", "open")}
        for folder in folders.values():
            os.makedirs(folder)
        for f in glob.glob(args.late):
            shutil.copy(f, folders["closed" if os.path.basename(f) == first else "open"])
        run = Run(argparse.Namespace(duckdb=args.duckdb, source=os.path.join(directory, "source", "*", "*.[bt][ar][kn]")),
                  directory, "per_table", 0, [])
        undisturbed(run, "lake")
        log = os.path.join(directory, "log.json")
        clean = (f"SET memory_limit = '4GB';\n{run.attach('lake', 'lake', True)}SET logging_storage = 'memory'; CALL enable_logging(level := 'warning');\n"
                 f"COPY (SELECT parse_filename(path) AS file FROM mssql_backup_cleanup_old_files('lake', cleanup_all := true)) "
                 f"TO {sql_string(log + '.rows')} (FORMAT json, ARRAY true);\n"
                 f"COPY (SELECT message FROM duckdb_logs) TO {sql_string(log)} (FORMAT json, ARRAY true);\n")

        def cleaned():
            done = subprocess.run([args.duckdb, "-no-init", "-bail", "-batch", "-c", clean], capture_output=True, text=True)
            if done.returncode:
                raise RuntimeError(done.stderr.strip()[-600:])
            with open(log + ".rows", encoding="utf-8") as rows, open(log, encoding="utf-8") as said:
                return sorted(r["file"] for r in json.load(rows)), said.read()

        failures = []
        os.chmod(folders["closed"], 0o500)
        try:
            gone, said = cleaned()
            if gone != sorted(others) or any(os.path.exists(os.path.join(folders["open"], n)) for n in others):
                failures.append(f"{gone} listed, {sorted(others)} were to go")
            if first not in said or "could not be deleted" not in said:
                failures.append(f"no warning names {first}")
            try:
                cleaned()
                failures.append("nothing could be deleted, and no error")
            except RuntimeError as error:
                if "no file could be deleted" not in str(error):
                    raise
        finally:
            os.chmod(folders["closed"], 0o700)
        gone, _ = cleaned()
        if gone != [first]:
            failures.append(f"{gone} listed once {first} could be deleted")
    for f in failures:
        print(f"  FAIL cleanup: {f}")
    print(f"apply_kill: a file that cannot be deleted: {len(failures)} failures", flush=True)
    return len(failures)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("--source", help="a history's files, a glob: the kills")
    parser.add_argument("--kills", type=int, default=12)
    parser.add_argument("--late", help="another history's files, a glob: the check of files that arrive under an apply")
    parser.add_argument("--late-names", default="", help="those of --late that arrive late, by name, comma-separated")
    parser.add_argument("--seed", type=int, default=None)
    args = parser.parse_args()
    if not args.source and not args.late:
        parser.error("--source, --late or both")
    if args.kills < 6:
        parser.error("--kills must be at least 6: fewer do not reach every part of a history")
    seed = args.seed if args.seed is not None else random.SystemRandom().randrange(1 << 30)
    print(f"apply_kill: seed {seed}")
    rng = random.Random(seed)
    failures = 0
    if args.source:
        failures, names = one_way(args, "per_table", 0, [], rng)
        failures += one_way(args, "atomic", 1000, names, rng)[0]
    if args.late:
        failures += late_files(args)
        failures += killed_repairs(argparse.Namespace(duckdb=args.duckdb, source=args.late, kills=args.kills), rng)
        failures += undeletable_file(args)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
