#!/usr/bin/env python3
"""Verify each basic group in an unchanged combined QEMU serial log."""

import json
import re
import subprocess
import sys
from pathlib import Path


SUITE = Path("testsuits-for-oskernel-pre-2025/basic/user/src/oscomp")


def expected_tests() -> list[str]:
    script = (SUITE / "run-all.sh").read_text()
    match = re.search(r'tests="([^"]+)"', script)
    if not match:
        raise ValueError("run-all.sh has no tests list")
    return match.group(1).split()


def groups(serial: str) -> list[tuple[str, str]]:
    found = []
    current_name = None
    current_lines = []
    for line in serial.splitlines(keepends=True):
        start = re.fullmatch(r"#### OS COMP TEST GROUP START (\S+) ####\r?\n?", line)
        end = re.fullmatch(r"#### OS COMP TEST GROUP END (\S+) ####\r?\n?", line)
        if start:
            if current_name is not None:
                raise ValueError("nested group START")
            current_name = start.group(1)
            current_lines = [line]
        elif current_name is not None:
            current_lines.append(line)
            if end:
                if end.group(1) != current_name:
                    raise ValueError("group END name mismatch")
                found.append((current_name, "".join(current_lines)))
                current_name = None
                current_lines = []
        elif end:
            raise ValueError("group END without START")
    if current_name is not None:
        raise ValueError("unterminated group")
    found = [(name, content) for name, content in found if name.startswith("basic-")]
    names = [name for name, _ in found]
    if sorted(names) != ["basic-glibc", "basic-musl"]:
        raise ValueError(f"unexpected group names: {names}")
    return found


def main(serial_path: Path) -> None:
    expected = expected_tests()
    total_cases = total_passed = total_assertions = 0
    for name, content in groups(serial_path.read_text(errors="replace")):
        actual = re.findall(r"^Testing ([A-Za-z0-9_.-]+) :\s*$", content, re.MULTILINE)
        if actual != expected:
            raise ValueError(f"{name}: test order differs from run-all.sh: {actual}")
        starts = re.findall(r"^========== START ", content, re.MULTILINE)
        ends = re.findall(r"^========== END ", content, re.MULTILINE)
        if len(starts) != len(expected) or len(ends) != len(expected):
            raise ValueError(f"{name}: START/END {len(starts)}/{len(ends)}, expected {len(expected)}")
        group_log = serial_path.with_name(f"{serial_path.stem}-{name}.log")
        group_json = serial_path.with_name(f"{serial_path.stem}-{name}.json")
        group_log.write_text(content)
        checked = subprocess.run(
            [sys.executable, "-B", str(SUITE / "test_runner.py"), str(group_log.resolve())],
            capture_output=True,
            text=True,
            check=True,
        )
        group_json.write_text(checked.stdout)
        results = json.loads(checked.stdout)
        if len(results) != len(expected):
            raise ValueError(f"{name}: checker returned {len(results)} cases")
        for item in results:
            count = item["all"]
            if not count or item["passed"] != count or len(item["results"]) != count or \
                    any(result.get("res") is not True for result in item["results"]):
                raise ValueError(f"{name}: {item['name']} {item['passed']}/{count}: {item['results']}")
            total_passed += item["passed"]
            total_assertions += count
        total_cases += len(results)
        print(f"{name}: {len(results)} cases, {sum(x['passed'] for x in results)}/{sum(x['all'] for x in results)}")
    print(f"total: {total_cases} cases, {total_passed}/{total_assertions} assertions")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: verify-basic-runall.py SERIAL_LOG")
    main(Path(sys.argv[1]))
