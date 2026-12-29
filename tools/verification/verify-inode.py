#!/usr/bin/env python3
"""Check the seven archived inode02 comparisons, retaining failures and unmatched rows."""
import argparse
import csv
import json
import re
from decimal import Decimal
from pathlib import Path

COLUMNS = "version cpus preload_pages libc case start_s end_s status passed total score".split()
ROOT = Path(__file__).resolve().parents[2]
RUNS = {"prev": "3bbb94f", "next": "3d03ad4"}
CONFIGS = {"2": (1, 0), "-warm": (1, 32768), "-hot": (1, 98304), "-smp8": (8, 0)}


def check(cond, msg):
    if not cond:
        raise ValueError(msg)


def collect(folder):
    for prefix, version in RUNS.items():
        for suffix, (cpus, pages) in CONFIGS.items():
            if prefix == "prev" and cpus == 8:
                continue
            base = folder / (prefix + "-short" + suffix)
            check((base / "exit").read_text().strip() == "0", base)
            data = json.loads((base / "result.groups.json").read_bytes())
            lib, pending, done = None, None, []
            for line in (base / "times.tsv").read_text(encoding="utf8").splitlines():
                ts, _, event = line.split("\t", 2)
                if "GROUP START ltp-" in event:
                    check(lib is None, event)
                    lib = event.split("ltp-")[1].split()[0]
                    results = {r["name"]: r for r in data["ltp-" + lib]}
                elif "GROUP END ltp-" in event:
                    check(pending is None and f"ltp-{lib} " in event and not results, event)
                    done.append(lib)
                    lib = None
                elif "RUN LTP CASE " in event:
                    check(lib and pending is None, event)
                    pending = event.split()[-1]
                    start = ts
                elif "FAIL LTP CASE " in event:
                    hit = re.search(r"FAIL LTP CASE (\S+) : (-?\d+)$", event)
                    check(hit and hit[1] == pending, event)
                    score = results.pop(pending, {})
                    yield [version, str(cpus), str(pages), lib, pending, start, ts, hit[2],
                           *[str(score.get(k, "")) for k in ("pass", "all", "score")]]
                    pending = None
            check(done == ["musl", "glibc"], base)


def verify(rows):
    check(len(rows) == 287, "expected 7 runs of 41 cases")
    baseline = {}
    for prefix, version in RUNS.items():
        for cpus, pages in CONFIGS.values():
            if prefix == "prev" and cpus == 8:
                continue
            for lib in ("musl", "glibc"):
                key = [version, str(cpus), str(pages), lib]
                block = [r for r in rows if r[:4] == key]
                names = [r[4] for r in block]
                check(len(names) == len(set(names)) == (20 if lib == "musl" else 21), key)
                check(names == baseline.setdefault(lib, names) and names[-1] == "zram_lib.sh", key)
                check(sum(int(r[10]) for r in block if r[10]) == 1224, key)
                absent = [r[4] for r in block if not r[10]]
                check(absent == (["cpuset_memory_pressure"] if prefix == "prev" and lib == "glibc" else []), key)
                for row in block:
                    check(Decimal(row[6]) >= Decimal(row[5]), row)
                    if row[10]:
                        k = (lib, row[4])
                        check(row[8:] == baseline.setdefault(k, row[8:]), row)
                ix = names.index("inode02")
                check(names[ix+1] == "inotify01", key)
                sample = block[ix]
                check([r[4] for r in block if r[7] == "124"] ==
                      (["inode02"] if prefix == "prev" and pages == 98304 else []), key)
                print(*key, Decimal(sample[6])-Decimal(sample[5]), "exit", sample[7])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, help="read original prev-short* / next-short*")
    parser.add_argument("--export", type=Path, help="write a new CSV from original records")
    args = parser.parse_args()
    if args.export and not args.archive:
        parser.error("--export requires --archive")
    if args.archive:
        rows = list(collect(args.archive))
        verify(rows)
        if args.export:
            with args.export.open("x", newline="", encoding="utf8") as f:
                csv.writer(f, lineterminator="\n").writerows([COLUMNS, *rows])
            return
    with (ROOT / "docs/evidence/inode-cases.csv").open(encoding="utf8", newline="") as f:
        header, *saved = csv.reader(f)
    check(header == COLUMNS, header)
    if args.archive:
        check(rows == saved, "archive mismatch")
    else:
        verify(saved)


if __name__ == "__main__":
    main()
