#!/usr/bin/env bash
# Run from the project root. Only read the contest disk through debugfs.
set -euo pipefail
: "${FS:?Set FS to a raw EXT4 image with /musl/busybox}"
qemu=${QEMU:-qemu-system-riscv64}
kernel=kernel/build/riscv64-shell/kernel-rv
[[ -r "$FS" && -s "$kernel" ]] || { echo "Missing FS or shell kernel" >&2; exit 2; }
for tool in "$qemu" debugfs mke2fs truncate; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 2; }
done
work=$(mktemp -d /tmp/malou-shell.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
root="$work/root"
mkdir -p "$root"/{bin,dev/shm,tmp,proc,etc,usr/bin}
debugfs -R "dump /musl/busybox $root/busybox" "$FS" >"$work/debugfs.log" 2>&1
if [[ ! -s "$root/busybox" ]]; then
    cat "$work/debugfs.log" >&2
    echo "Cannot extract /musl/busybox from $FS" >&2
    exit 1
fi
chmod 755 "$root/busybox"
for app in busybox sh ash ls cat uname pwd head tail ps wc mkdir grep date echo rm touch id sleep \
           sort cut tr cp mv test env printf seq sed awk find stat clear stty tty kill \
           true false rmdir ln readlink du df free uptime whoami yes xargs tee more; do
    ln -s ../busybox "$root/bin/$app"
done
truncate -s 64M "$work/shell.img"
mke2fs -q -F -t ext4 -b 4096 -d "$root" "$work/shell.img"
# QEMU owns the host terminal while the guest runs. Ctrl-A X exits the emulator.
"$qemu" -machine virt -kernel "$kernel" -m "${MEM:-256M}" -smp "${SMP:-1}" \
    -nographic -bios default -no-reboot -rtc base=utc -snapshot \
    -drive "file=$work/shell.img,if=none,format=raw,id=x0" \
    -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
