#!/usr/bin/env python3
"""Check M0 diagnostic logs; this does not score user-space tests."""
import argparse
import re
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("log", type=Path)
    parser.add_argument("--scripts", type=int)
    parser.add_argument("--root-scripts", type=int)
    parser.add_argument("--elf", type=int)
    parser.add_argument("--expect-fail", action="store_true")
    parser.add_argument("--trap", action="store_true")
    args = parser.parse_args()
    text = args.log.read_text(encoding="utf-8", errors="replace")
    checks = {
        "boot": "M0 boot hart=0" in text,
        "real timebase": bool(re.search(r"timebase_hz=[1-9][0-9]* ticks=[0-9]+", text)),
        "no scoring markers": "#### OS COMP TEST GROUP" not in text,
    }
    if args.expect_fail:
        checks["failure reported"] = "M0 FAIL" in text
        checks["no success report"] = "M0 diagnostic complete" not in text
        if args.trap:
            checks["trap diagnosed"] = bool(re.search(r"M0 trap cause=0x0*3 epc=0x[0-9a-f]+", text))
    else:
        checks["virtio x0"] = "virtio-mmio base=" in text and "x0 sectors=" in text
        checks["EXT4"] = "EXT4 block_size=" in text
        checks["active shutdown path"] = "M0 diagnostic complete; no tests executed" in text
        checks["no failure"] = "M0 FAIL" not in text
        if args.scripts is not None:
            checks["script count"] = f"total scripts={args.scripts} " in text
            checks["entry lines"] = len(re.findall(r"^entry /", text, re.M)) == args.scripts
        if args.root_scripts is not None:
            checks["root count"] = f"scan / scripts={args.root_scripts}\n" in text
        if args.elf is not None:
            checks["ELF count"] = len(re.findall(r"^ELF64 RISC-V ", text, re.M)) == args.elf
    for name, ok in checks.items():
        print(f"{'PASS' if ok else 'FAIL'} {name}")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
