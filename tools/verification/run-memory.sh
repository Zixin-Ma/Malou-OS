#!/usr/bin/env bash
# Run from the repository root. The official image is opened read-only by debugfs.
set -euo pipefail
: "${FS:?Set FS to a pre-20250615 raw EXT4 image}"
qemu=${QEMU:-qemu-system-riscv64}
smp=${SMP:-1}
cc=${CROSS:-riscv64-linux-gnu-}gcc
test -s kernel-rv && test -r "$FS" || { echo 'Need kernel-rv and FS' >&2; exit 2; }
work=$(mktemp -d /tmp/malou-mm.XXXXXXXX)
echo "Artifacts: $work"
mkdir -p "$work/root/musl"
debugfs -R "dump /musl/busybox $work/root/musl/busybox" "$FS"
test -s "$work/root/musl/busybox"
chmod 755 "$work/root/musl/busybox"
"$cc" -static -O2 tools/m2-cow-probe.c -o "$work/root/cow"
"$cc" -static -O2 tools/verification/lazy.c -o "$work/root/lazy"
"$cc" -static -Wall -Wextra -Werror -O2 tools/verification/mm-policy.c -o "$work/root/policy"
"$cc" -static -Wall -Wextra -Werror -O2 tools/verification/credentials.c -o "$work/root/credentials"
ln -s policy "$work/root/short-link"
slow=long-symbolic-link-on-the-private-extended-filesystem-crosses-sixty-bytes
touch "$work/root/$slow"
ln -s "$slow" "$work/root/long-link"
ln -s absent "$work/root/dangling-link"
cat > "$work/root/memory_testcode.sh" <<'SH'
#!/bin/sh
/cow
echo "cow exit $?"
/lazy
echo "lazy exit $?"
/policy
echo "policy exit $?"
/credentials
echo "credentials exit $?"
SH
chmod 755 "$work/root/memory_testcode.sh"
truncate -s 64M "$work/fixture.img"
mke2fs -q -F -t ext4 -b 4096 -d "$work/root" "$work/fixture.img"
timeout 60s "$qemu" -machine virt -kernel kernel-rv -m 256M -nographic -smp "$smp" -bios default \
  -drive file="$work/fixture.img",if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot \
  -device virtio-net-device,netdev=net -netdev user,id=net -rtc base=utc -snapshot \
  </dev/null >"$work/serial.log" 2>"$work/stderr"
tr -d '\r' < "$work/serial.log" > "$work/lines"
grep -E "^fork pages=" "$work/lines"
grep -E "^single 270 MiB mmap (errno=[0-9]+|accepted)$" "$work/lines"
for expect in 'COW global, anonymous mmap, and kernel copyout PASS' 'cow exit 0' \
  'anonymous maps 2 x 135 MiB, 6 offsets, remap zero PASS' 'lazy exit 0' \
  'EXT4 and unlinked tmpfs symlink descriptors PASS' \
  'Supplementary groups, access checks and capability transitions PASS' 'credentials exit 0' \
  'COW parent and child isolation PASS' \
  'Shared first fault, remap alias and private COW PASS' \
  'VMA advice, fork inheritance, locking and data preservation PASS' 'policy exit 0'; do
    test "$(grep -Fxc "$expect" "$work/lines")" = 1 || { echo "Missing or repeated: $expect" >&2; exit 1; }
    grep -Fx "$expect" "$work/lines"
done
