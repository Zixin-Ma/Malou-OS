#!/usr/bin/env python3
"""Recompute the paired RV64 LTP comparison from saved rows or the original logs."""
import argparse
import csv
import json
import math
import re
from pathlib import Path

EVIDENCE = Path(__file__).resolve().parents[2] / "docs/evidence"
LIBS = ("glibc", "musl")
VERSIONS = (("7516856", "ref"), ("3bbb94f", "round5final"))


def require(ok, why):
    if not ok:
        raise ValueError(why)


def original(folder, lib):
    require((folder / "exit").read_text().strip() == "0", folder)
    require(not (folder / "stderr").stat().st_size, folder)
    return completed_rows(folder, lib)


def completed_rows(folder, lib):
    """Check one closed LTP group, including in a time-limited capture."""
    group = "ltp-" + lib
    text = (folder / "serial.log").read_text("utf-8", errors="replace")
    start, end = (f"#### OS COMP TEST GROUP {k} {group} ####" for k in ("START", "END"))
    require(text.count(start) == text.count(end) == 1 and text.index(start) < text.index(end), folder)
    body = text.split(start)[1].split(end)[0]
    names = re.findall(r"^RUN LTP CASE (\S+)", body, re.M)
    exits = re.findall(r"FAIL LTP CASE (\S+) : (-?\d+)$", body, re.M)
    require(names == [name for name, _ in exits] and len(names) == len(set(names)), folder)
    results = json.loads((folder / "result.groups.json").read_bytes())[group]
    scores = {r["name"]: str(r["score"]) for r in results}
    require(len(scores) == len(results) and list(scores) == [n for n in names if n in scores], folder)
    rank = json.loads((folder / "result.rank.json").read_bytes())
    require(float(rank[group+"-rv"]) == sum(map(int, scores.values())), folder)
    return [(n, status, scores.get(n, "")) for n, status in exits]


def collect(root):
    for lib in LIBS:
        runs = [original(root / f"{prefix}-{lib}", lib) for _, prefix in VERSIONS]
        require(len(runs[0]) == len(runs[1]), lib)
        for (n, old, a), (m, new, b) in zip(*runs):
            require(n == m, (n, m))
            yield [lib, n, old, new, a, b]


def save(path, rows):
    with path.open("w", encoding="utf-8", newline="") as f:
        csv.writer(f, lineterminator="\n").writerows(rows)


def read(path):
    with path.open(encoding="utf-8", newline="") as f:
        return list(csv.reader(f))


def tables(rows):
    summary = [["version", "libc", "started", "parsed", "raw", "exit124", "mapped"]]
    changes = [["libc", "case", "old_exit", "new_exit", "old_score", "new_score"]]
    require(len(rows) == 5660, "unexpected number of runs")
    for lib, expected in zip(LIBS, (2840, 2820)):
        cases = [r for r in rows if r[0] == lib]
        require(len(cases) == len({r[1] for r in cases}) == expected, lib)
        for i, (rev, _) in enumerate(VERSIONS):
            missing = [r[1] for r in cases if not r[4+i]]
            require(missing == (["cpuset_memory_pressure"] if lib == "glibc" else []), missing)
            scores = [int(r[4+i]) for r in cases if r[4+i]]
            total = sum(scores)
            timeouts = sum(int(r[2+i]) == 124 for r in cases)
            mapped = 500 * math.log10(1 + 9 * total / 10000)
            summary.append([rev, lib, str(len(cases)), str(len(scores)), str(total),
                            str(timeouts), f"{mapped:.8f}"])
        changes.extend(r for r in cases if (r[2] == "124") != (r[3] == "124"))
    return summary, changes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, help="root with ref-* and round5final-* logs")
    parser.add_argument("--export", type=Path, help="export to an empty directory")
    args = parser.parse_args()
    if args.export and not args.archive:
        parser.error("--export requires --archive")
    header = ["libc", "case", "old_exit", "new_exit", "old_score", "new_score"]
    saved = None if args.export else read(EVIDENCE / "ltp-cases.csv")
    rows = list(collect(args.archive)) if args.archive else saved[1:]
    summary, changes = tables(rows)
    if args.export:
        args.export.mkdir(parents=True, exist_ok=True)
        require(not any(args.export.iterdir()), "export directory must be empty")
        save(args.export / "ltp-cases.csv", [header, *rows])
        save(args.export / "baseline-comparison.csv", summary)
        save(args.export / "timeout-comparison.csv", changes)
    else:
        require(saved == [header, *rows], "archived cases differ")
        require(summary == read(EVIDENCE / "baseline-comparison.csv"), "score or status mismatch")
        require(changes == read(EVIDENCE / "timeout-comparison.csv"), "timeout changes differ")
    for row in summary:
        print(",".join(row))
    print(f"{len(rows)} matched cases, {len(changes)-1} timeout transitions")


if __name__ == "__main__":
    main()
