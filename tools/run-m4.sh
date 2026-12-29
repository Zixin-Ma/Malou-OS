#!/bin/bash
# M4 单组运行脚本（在 zhouzhouyi/os-contest 容器内、仓库根目录执行）
# 用法：tools/run-m4.sh <group> <musl|glibc> [smp=1] [timeout=600]
# 例：  tools/run-m4.sh libcbench musl 1 300
# 日志写入 docs/logs/m4-<group>-<libc>-smp<smp>.log；官方 sdcard-rv.img 仅作只读 backing，不改写。
set -u
group=$1; libc=$2; smp=${3:-1}; limit=${4:-600}
log=docs/logs/m4-${group}-${libc}-smp${smp}.log
overlay=/tmp/m4-$$.qcow2
make -s clean
make -s all EXTRA_CFLAGS="-DM4_GROUP_TEST -DM4_FILTER=\"\\\"${group}\\\"\" -DM4_TRACE_ENOSYS -DM4_$(echo "$libc" | tr a-z A-Z)_ONLY" || exit 2
qemu-img create -f qcow2 -b /code/sdcard-rv.img -F raw "$overlay" >/dev/null
start=$(date +%s)
timeout "${limit}s" qemu-system-riscv64 -machine virt -kernel kernel-rv -m 256M -nographic \
  -smp "$smp" -bios default \
  -drive file="$overlay",if=none,format=qcow2,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
  -no-reboot -device virtio-net-device,netdev=net -netdev user,id=net -rtc base=utc > "$log" 2>&1
status=$?
echo "qemu_status=$status elapsed=$(( $(date +%s) - start ))s log=$log"
rm -f "$overlay"
exit $status
