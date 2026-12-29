#!/usr/bin/env python3
"""Audit saved RV64 LTP rows and the board's RV columns for two builds."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import runpy
import shlex

here = Path(__file__).resolve().parent
helpers = runpy.run_path(str(here / "verify-ltp.py"))
original, require = helpers["original"], helpers["require"]
read, save = helpers["read"], helpers["save"]
LIBS = {"glibc": 2840, "musl": 2820}
SUITES = "basic busybox lua libctest libcbench netperf iperf cyclictest iozone lmbench ltp".split()
GROUPS = {f"{name}-{lib}" for name in SUITES for lib in LIBS}
UNIX = {"unixbench-glibc", "unixbench-musl"}
# This contest's public board lists libctest-musl only. Keep glibc in the audit.
EXCLUDED = {"libctest-glibc"}
PAIRS = (("full", 1), ("ltp", 8))
HEAD = ["suite", "libc", "name", "before_status", "after_status", "before_raw", "after_raw"]
SCORES = ["group", "before", "after"]


def mapped(group, score):
    if group.startswith("ltp-"):
        return 500 * math.log10(1 + 9 * min(max(score, 0), 10000) / 10000)
    if group in EXCLUDED:
        return 0.0
    return score


def audit_markers(folder, mode, cores, baseline, checkpoint=False):
    command = shlex.split((folder / "command").read_text(encoding="utf-8"))
    require(command[command.index("-smp") + 1] == str(cores), folder)
    require(command[command.index("-m") + 1] == "1G", folder)
    require("-snapshot" in command and "-no-reboot" in command, folder)
    text = (folder / "serial.log").read_text("utf-8", errors="replace")
    matches = re.findall(r"^#### OS COMP TEST GROUP (START|END) (\S+) ####$", text, re.M)
    starts = [g for op, g in matches if op == "START"]
    ends = [g for op, g in matches if op == "END"]
    expected = GROUPS | UNIX if mode == "full" else {"ltp-" + lib for lib in LIBS}
    if checkpoint:
        # The external time limit may fall inside a later group. Preserve
        # every scored LTP case, including errors and individual timeouts.
        sample = (folder / "sampling.log").read_text(encoding="utf8").splitlines()[-1].split()
        require(sample[0] == "observation" and 3600 <= float(sample[1]) < 3601, folder)
        data = (folder / "serial.log").read_bytes()
        require(int(sample[2]) == len(data) and sample[4] == hashlib.sha256(data).hexdigest(), folder)
        require(set(starts) <= expected and len(set(starts)) == len(starts), folder)
        require(len(ends) <= len(starts) <= len(ends) + 1, folder)
        pairs = [(op, g) for g in starts for op in ("START", "END")]
        require(matches == pairs[:len(matches)], ("group order", folder))
        required = {g for g in GROUPS if not g.startswith("lmbench-")}
        require(required <= set(ends), ("incomplete at 3600s", required - set(ends)))
        print(folder.name, "3600s START", len(starts), "END", len(ends), "in progress", starts[len(ends):])
        return
    require(set(starts) == expected and len(starts) == len(expected), (folder, starts))
    # The baseline image can exit UnixBench after a shell error before its END.
    gaps = expected - set(ends)
    require(not gaps or (baseline and gaps <= UNIX), (folder, gaps))
    complete = [(op, g) for op, g in matches if g not in gaps]
    require(complete == [(op, g) for g in starts if g not in gaps
                         for op in ("START", "END")], ("group order", folder))
    print(folder.name, "START", len(starts), "END", len(ends), "missing", sorted(gaps))


def scored_groups(folder):
    rank = json.loads((folder / "result.rank.json").read_bytes())
    groups = json.loads((folder / "result.groups.json").read_bytes())
    require(math.isfinite(float(rank["rank"])) and float(rank["rank"]) > 0, folder)
    require(set(k[:-3] for k in rank if k.endswith("-rv")) == GROUPS, folder)
    for name in GROUPS:
        require(groups[name], ("no results", folder, name))
        score = sum(float(row["score"]) for row in groups[name])
        require(math.isclose(score, float(rank[name + "-rv"]), abs_tol=1e-8),
                ("raw score mismatch", folder, name))
    return {k: rank[k + "-rv"] for k in GROUPS}


def export_logs(folders, checkpoint):
    rows = [HEAD]
    digests = [["suite", "build", "file", "sha256"]]
    for (mode, cores), (old, new) in zip(PAIRS, (folders[:2], folders[2:])):
        for path, build in ((old, "before"), (new, "after")):
            at_limit = checkpoint and mode == "full" and build == "after"
            audit_markers(path, mode, cores, build == "before", at_limit)
            for name in ("serial.log", "result.groups.json", "result.rank.json"):
                digests.append([mode, "after_3600s" if at_limit else build, name, hashlib.sha256((path / name).read_bytes()).hexdigest()])
        for lib in LIBS:
            reader = helpers["completed_rows"] if checkpoint and mode == "full" else original
            a, b = original(old, lib), reader(new, lib)
            require([x[0] for x in a] == [x[0] for x in b], ("different lists", mode, lib))
            for (name, x, s), (_, y, t) in zip(a, b):
                require(s and t, ("unscored row", name))
                rows.append([mode, lib, name, x, y, s, t])
    before, after = map(scored_groups, folders[:2])
    scores = [SCORES] + [[g, str(before[g]), str(after[g])] for g in sorted(GROUPS)]
    return {"ltp.csv": rows, "scores.csv": scores, "sources.csv": digests}


def summarize(files):
    cases = files["ltp.csv"]
    scores = files["scores.csv"]
    require(cases[0] == HEAD and scores[0] == SCORES, "wrong columns")
    require(len(cases) == 1 + len(PAIRS) * sum(LIBS.values()), "record count")
    require(len(scores) == len(GROUPS) + 1 and {r[0] for r in scores[1:]} == GROUPS,
            "missing group")
    raw = {g: [float(a), float(b)] for g, a, b in scores[1:]}
    summary = [["suite", "libc", "rows", "before_raw", "after_raw", "improved", "declined",
                "before_124", "after_124", "recovered_124", "new_124"]]
    canonical = {}
    for mode, _ in PAIRS:
        for lib, count in LIBS.items():
            part = [r for r in cases[1:] if r[:2] == [mode, lib]]
            names = [r[2] for r in part]
            require(len(names) == len(set(names)) == count, (mode, lib))
            require(names == canonical.setdefault(lib, names), ("different case order", lib))
            data = [tuple(map(int, row[3:])) for row in part]
            totals = [sum(i[k] for i in data) for k in (2, 3)]
            if mode == "full":
                require(totals == raw["ltp-" + lib], ("rank mismatch", lib))
            gain = sum(b > a for x, y, a, b in data)
            loss = sum(b < a for x, y, a, b in data)
            old = sum(x == 124 for x, y, a, b in data)
            new = sum(y == 124 for x, y, a, b in data)
            recovered = sum(x == 124 and y != 124 for x, y, a, b in data)
            fresh = sum(x != 124 and y == 124 for x, y, a, b in data)
            summary.append([mode, lib, *map(str, [count, *totals, gain, loss, old, new,
                                                  recovered, fresh])])
    for row in summary:
        print(",".join(row))
    total = [sum(mapped(k, v[i]) for k, v in raw.items()) for i in range(2)]
    limit = any(r[1] == "after_3600s" for r in files["sources.csv"])
    label = "3600s capture" if limit else "full run"
    print(f"Estimated RV scores: base full run {total[0]:.4f}, candidate {label} {total[1]:.4f}")
    return summary


def check_glibc_tail(cases):
    # The earlier runner placed shell tests last. Compare by name, since
    # taking a suffix of the current sorted output would omit some of them.
    archive = read(here.parents[1] / "docs/evidence/ltp-cases.csv")
    old = [r for r in archive[1:] if r[0] == "glibc"]
    first = [r[1] for r in old].index("inode02") + 1
    tail = {r[1] for r in old[first:] if r[5] != ""}
    require(len(tail) == 2084, "historical glibc list changed")
    for mode, _ in PAIRS:
        now = {r[2]: int(r[6]) for r in cases[1:] if r[:2] == [mode, "glibc"]}
        require(tail <= now.keys(), (mode, "missing glibc records", sorted(tail - now.keys())))
        print(mode, "historical glibc tail", len(tail), "scored rows,",
              sum(now[key] > 0 for key in tail), "positive,",
              sum(now[key] for key in tail), "raw points")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--logs", type=Path, nargs=4,
                        metavar=("FULL_OLD", "FULL_NEW", "LTP_OLD", "LTP_NEW"))
    parser.add_argument("--evidence", type=Path,
                        default=here.parents[1] / "docs/evidence/ltp-rv-20261215-round7")
    parser.add_argument("--export", action="store_true", help="create a fresh evidence directory")
    parser.add_argument("--checkpoint", action="store_true",
                        help="FULL_NEW is a 3600-second capture of the default boot")
    args = parser.parse_args()
    if args.checkpoint and not args.logs:
        parser.error("--checkpoint requires --logs")
    if args.export and not args.logs:
        parser.error("--export requires --logs")
    if args.logs:
        files = export_logs(args.logs, args.checkpoint)
    else:
        files = {f: read(args.evidence / f) for f in ("scores.csv", "ltp.csv", "sources.csv")}
    files["summary.csv"] = summarize(files)
    check_glibc_tail(files["ltp.csv"])
    if args.export:
        args.evidence.mkdir(parents=True, exist_ok=False)
        for name, rows in files.items():
            save(args.evidence / name, rows)
    else:
        for name, rows in files.items():
            require(rows == read(args.evidence / name), f"{name} differs")


if __name__ == "__main__":
    main()
