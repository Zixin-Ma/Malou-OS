#!/usr/bin/env python3
"""Check that selected official basic programs ran in order in one QEMU boot."""

import json
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) < 4:
        print("usage: verify-m1-serial.py SERIAL_LOG CHECKER_JSON CASE...", file=sys.stderr)
        return 2
    log = Path(sys.argv[1]).read_text(errors="replace")
    results = {item["name"]: item for item in json.loads(Path(sys.argv[2]).read_text())}
    cases = sys.argv[3:]
    cursor = 0
    for name in cases:
        for marker in (
            f"M1 serial begin {name}\n",
            f"========== START test_{name} ==========" ,
            f"========== END test_{name} ==========" ,
            f"M1 serial end {name} status=0\n",
        ):
            if log.count(marker) != 1:
                raise ValueError(f"expected exactly one {marker!r}")
            position = log.find(marker, cursor)
            if position < 0:
                raise ValueError(f"out-of-order {marker!r}")
            cursor = position + len(marker)
        item = results[f"test_{name}"]
        if item["all"] <= 0 or item["passed"] != item["all"] or \
                len(item["results"]) != item["all"] or \
                not all(result["res"] for result in item["results"]):
            raise ValueError(f"checker failure for {name}: {item}")
        print(f"{name}: {item['passed']}/{item['all']}")
    if "M1 execution complete\n" not in log[cursor:] or "M1 user fault" in log:
        raise ValueError("missing clean completion or unexpected user fault")
    print("serial order and active completion: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyError, ValueError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)
