#!/usr/bin/env python3
"""Check M3 serial output against the official libc-test manifests."""

import argparse
import collections
import pathlib
import re
import sys


ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "testsuits-for-oskernel-pre-2025" / "libc-test"
START = re.compile(r"^========== START entry-(static|dynamic)\.exe (\S+) ==========$")
END = re.compile(r"^========== END entry-(static|dynamic)\.exe (\S+) ==========$")
GROUP_START = re.compile(r"^#### OS COMP TEST GROUP START libctest-(musl|glibc) ####$")
GROUP_END = re.compile(r"^#### OS COMP TEST GROUP END libctest-(musl|glibc) ####$")


def expected(mode):
    return [pathlib.PurePosixPath(line.strip()).stem.replace("-", "_") for line in
            (MANIFEST / f"{mode}.txt").read_text().splitlines() if line.strip()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=pathlib.Path)
    parser.add_argument("--libc", choices=("musl", "glibc", "both"), default="both")
    parser.add_argument("--mode", choices=("static", "dynamic", "both"), default="both")
    args = parser.parse_args()
    requested = {"musl", "glibc"} if args.libc == "both" else {args.libc}
    modes = {"static", "dynamic"} if args.mode == "both" else {args.mode}
    raw = args.log.read_bytes().decode("utf-8", errors="replace")
    lines = raw.splitlines()
    seen = collections.defaultdict(list)
    group_starts = collections.Counter()
    group_ends = collections.Counter()
    active_group = None
    active_case = None
    errors = []
    for line in lines:
        if match := GROUP_START.fullmatch(line):
            active_group = match.group(1)
            group_starts[active_group] += 1
        elif match := GROUP_END.fullmatch(line):
            if active_case:
                errors.append(f"unfinished case {active_case}")
            active_case = None
            if active_group != match.group(1):
                errors.append(f"mismatched group end: {line}")
            group_ends[match.group(1)] += 1
            active_group = None
        elif match := START.fullmatch(line):
            if active_case:
                errors.append(f"nested case {active_case}")
            active_case = [active_group, match.group(1), match.group(2), []]
        elif match := END.fullmatch(line):
            if not active_case or active_case[1:3] != [match.group(1), match.group(2)]:
                errors.append(f"mismatched case end: {line}")
            else:
                seen[(active_case[0], active_case[1])].append(active_case)
            active_case = None
        elif active_case:
            active_case[3].append(line)
    if active_case:
        errors.append(f"unfinished case {active_case[:3]}")
    for libc in sorted(requested):
        if group_starts[libc] != 1 or group_ends[libc] != 1:
            errors.append(f"{libc}: group markers {group_starts[libc]}/{group_ends[libc]}")
        for mode in sorted(modes):
            want = expected(mode)
            cases = seen[(libc, mode)]
            names = [item[2] for item in cases]
            passed = sum("Pass!" in item[3] and not any(s.startswith("FAIL ") for s in item[3])
                         for item in cases)
            failed = [(item[2], next((s for s in item[3] if s.startswith("FAIL ")), "no Pass!"))
                      for item in cases if "Pass!" not in item[3] or
                      any(s.startswith("FAIL ") for s in item[3])]
            print(f"{libc}/{mode}: {len(cases)}/{len(want)} cases, {passed} pass, "
                  f"{len(failed)} fail")
            if names != want:
                missing = list((collections.Counter(want) - collections.Counter(names)).elements())
                extra = list((collections.Counter(names) - collections.Counter(want)).elements())
                errors.append(f"{libc}/{mode}: manifest mismatch, missing={missing}, extra={extra}")
            for name, reason in failed:
                print(f"  FAIL {name}: {reason}")
            if failed:
                errors.append(f"{libc}/{mode}: {len(failed)} failing cases")
    for error in errors:
        print(f"ERROR {error}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
