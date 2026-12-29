#!/usr/bin/env bash
# Host-only ELF loader regression. Never modify the checked-in reference CSV.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -f -- "$out/elf-probe" "$out/elf-map.csv"; rmdir -- "$out"' EXIT
"${HOSTCC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 \
    -ffunction-sections -fdata-sections \
    -Ikernel/include -Ikernel/arch/riscv64/include \
    tools/verification/elf-map.c kernel/proc/elf.c \
    -Wl,--gc-sections -o "$out/elf-probe"
"$out/elf-probe" > "$out/elf-map.csv"
diff -u docs/evidence/elf-map.csv "$out/elf-map.csv"
cat "$out/elf-map.csv"
