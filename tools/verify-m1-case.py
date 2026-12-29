#!/usr/bin/env python3
"""Require every official checker assertion for one named basic program."""

import json
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: verify-m1-case.py CHECKER_JSON CASE", file=sys.stderr)
        return 2
    name = f"test_{sys.argv[2]}"
    matches = [item for item in json.loads(Path(sys.argv[1]).read_text())
               if item["name"] == name]
    if len(matches) != 1:
        raise ValueError(f"missing or duplicated {name}")
    item = matches[0]
    if item["all"] <= 0 or item["passed"] != item["all"] or \
            len(item["results"]) != item["all"] or \
            not all(result["res"] for result in item["results"]):
        raise ValueError(f"checker failure: {item}")
    print(f"{sys.argv[2]}: {item['passed']}/{item['all']}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyError, ValueError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)
