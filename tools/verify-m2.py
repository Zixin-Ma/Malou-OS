#!/usr/bin/env python3
"""Check actual BusyBox/Lua script results, including per-command failures."""

import argparse
import re
from pathlib import Path


def check_group(lines: list[str], group: str, expected: list[str]) -> None:
    start = f"#### OS COMP TEST GROUP START {group} ####"
    end = f"#### OS COMP TEST GROUP END {group} ####"
    starts = [i for i, line in enumerate(lines) if line.strip() == start]
    ends = [i for i, line in enumerate(lines) if line.strip() == end]
    if len(starts) != 1 or len(ends) != 1 or starts[0] >= ends[0]:
        raise ValueError(f"{group}: START/END mismatch {len(starts)}/{len(ends)}")
    body = lines[starts[0] + 1 : ends[0]]
    kind = group.split("-")[0]
    actual = []
    for line in body:
        match = re.search(rf"testcase {kind} (.*?) (success|fail)\s*$", line)
        if match:
            actual.append((re.sub(r"\s+", " ", match[1]).strip(), match[2]))
    wanted = [re.sub(r"\s+", " ", item.replace("\\", "")).strip() for item in expected]
    if len(actual) != len(wanted):
        raise ValueError(f"{group}: {len(actual)} result lines, expected {len(wanted)}")
    for index, (observed, (command, outcome)) in enumerate(zip(wanted, actual), 1):
        if observed != command or outcome != "success":
            raise ValueError(f"{group}: item {index}: {command!r} {outcome}, expected {observed!r} success")
    print(f"{group}: {len(actual)}/{len(wanted)} success")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("log", type=Path)
    parser.add_argument("--group", choices=("busybox", "lua", "all"), default="all")
    parser.add_argument("--libc", choices=("musl", "glibc", "both"), default="both")
    args = parser.parse_args()
    lines = args.log.read_text(errors="replace").splitlines()
    source = Path(__file__).resolve().parent.parent / "testsuits-for-oskernel-pre-2025" / "scripts"
    busybox = [line.strip() for line in (source / "busybox" / "busybox_cmd.txt").read_text().splitlines() if line.strip()]
    lua = [f"{name}.lua" for name in ("date", "file_io", "max_min", "random", "remove", "round_num", "sin30", "sort", "strings")]
    for libc in (("musl", "glibc") if args.libc == "both" else (args.libc,)):
        if args.group in ("busybox", "all"):
            check_group(lines, f"busybox-{libc}", busybox)
        if args.group in ("lua", "all"):
            check_group(lines, f"lua-{libc}", lua)
    if "terminating on signal 15" in "\n".join(lines):
        raise ValueError("QEMU reached host timeout")


if __name__ == "__main__":
    main()
