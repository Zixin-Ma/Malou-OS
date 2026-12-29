# ==============================================================================
# OScmp RISC-V64 内核根目录 Makefile
# 云端评测入口：make / make all -> 产出根目录 kernel-rv 与可选辅助盘 disk.img
# 本地开发入口：make help 查看所有 QEMU 启动、分阶段测试与 Docker 快捷命令
# ==============================================================================

CROSS        ?= riscv64-linux-gnu-
LA_CROSS     ?= $(if $(shell command -v loongarch64-linux-gnu-gcc 2>/dev/null),loongarch64-linux-gnu-,$(if $(wildcard /opt/gcc-13.2.0-loongarch64-linux-gnu/bin/loongarch64-linux-gnu-gcc),/opt/gcc-13.2.0-loongarch64-linux-gnu/bin/loongarch64-linux-gnu-,))
EXTRA_CFLAGS ?=

# QEMU 运行参数（可按需覆写，例如：make qemu MEM=512M SMP=4）
QEMU         ?= qemu-system-riscv64
OS_FILE      ?= kernel-rv
FS           ?= sdcard-rv.img
DISK         ?= disk.img
MEM          ?= 256M
SMP          ?= 1
TIMEOUT      ?= 600s
LOG_DIR      ?= docs/logs

# Docker 开发环境参数
DOCKER_IMAGE ?= zhouzhouyi/os-contest:20260510

# 与云端评测一致的 QEMU 基础启动参数
QEMU_BASE_ARGS := -machine virt -kernel $(OS_FILE) -m $(MEM) -nographic -smp $(SMP) -bios default \
	-drive file=$(FS),if=none,format=raw,id=x0 \
	-device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot \
	-device virtio-net-device,netdev=net -netdev user,id=net \
	-rtc base=utc

# 若 disk.img 存在则自动挂载为 x1（与云端评测机行为保持一致）
QEMU_X1_ARGS := -drive file=$(DISK),if=none,format=raw,id=x1 \
	-device virtio-blk-device,drive=x1,bus=virtio-mmio-bus.1

.PHONY: all kernel-rv kernel-la shell shell-kernel clean docker docker-build qemu qemu-nox1 gdb \
        test-basic test-m2 test-m3 test-m4 help

# 默认目标（云端评测执行 make 或 make all；存在 LoongArch 工具链时同步构建 kernel-la）
all: kernel-rv disk.img
	@if [ -n "$(LA_CROSS)" ]; then \
		$(MAKE) kernel-la; \
	fi

kernel-rv:
	$(MAKE) -C kernel ARCH=riscv64 CROSS=$(CROSS)
	cp kernel/kernel-rv kernel-rv

# 交互内核的目标文件和 ELF 都留在专用目录，不替换比赛用的 kernel-rv。
shell-kernel:
	$(MAKE) -C kernel ARCH=riscv64 CROSS="$(CROSS)" MALOU_SHELL=1

shell: shell-kernel
	@FS="$(FS)" QEMU="$(QEMU)" MEM="$(MEM)" SMP="$(SMP)" bash tools/run-shell.sh

kernel-la:
	@if [ -z "$(LA_CROSS)" ]; then \
		echo "loongarch64-linux-gnu-gcc not found"; exit 1; \
	fi
	$(MAKE) -C kernel ARCH=loongarch64 CROSS=$(LA_CROSS)
	cp kernel/kernel-la kernel-la

disk.img: tools/make-fat-image.py
	python3 -B tools/make-fat-image.py $@

clean:
	$(MAKE) -C kernel clean
	rm -f kernel-rv kernel-la disk.img

# 进入 Docker 交叉编译与 QEMU 运行环境（禁用 MSYS/Git Bash 对 /code 等路径的自动转换）
docker:
	MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL="*" docker run --rm -it --entrypoint /bin/bash -v "$(CURDIR):/code" -w /code $(DOCKER_IMAGE)

# 在宿主机一键复现云端断网评测环境编译（不要放进 all:，避免云端容器内调用 docker 失败或递归）
docker-build:
	MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL="*" docker run --rm --network none \
		--mount "type=bind,source=$(CURDIR),target=/coursegrader/submit" \
		--workdir /coursegrader/submit \
		$(DOCKER_IMAGE) make all

# 按云端评测完全一致的命令运行 QEMU（存在 disk.img 时自动挂载 x1）
qemu: all
	@if [ -f "$(DISK)" ]; then \
		$(QEMU) $(QEMU_BASE_ARGS) $(QEMU_X1_ARGS); \
	else \
		$(QEMU) $(QEMU_BASE_ARGS); \
	fi

# 强制不挂载 disk.img（x1）启动，用于验证无辅助盘兼容性
qemu-nox1: kernel-rv
	$(QEMU) $(QEMU_BASE_ARGS)

# 启动 QEMU GDB 调试桩（端口 1234，暂停等待 gdb-multiarch 连接）
gdb: all
	$(QEMU) $(QEMU_BASE_ARGS) $(QEMU_X1_ARGS) -s -S

# 本地分阶段快捷测试目标（建议在 Docker 容器内运行）
test-basic: disk.img
	mkdir -p $(LOG_DIR)
	$(MAKE) -C kernel clean
	$(MAKE) -C kernel CROSS=$(CROSS) EXTRA_CFLAGS="-DM1_GROUP_TEST"
	cp kernel/kernel-rv kernel-rv
	timeout 120s $(QEMU) $(QEMU_BASE_ARGS) $(QEMU_X1_ARGS) > $(LOG_DIR)/local-basic.log 2>&1
	python3 -B testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/test_runner.py $(LOG_DIR)/local-basic.log

test-m2: disk.img
	mkdir -p $(LOG_DIR)
	$(MAKE) -C kernel clean
	$(MAKE) -C kernel CROSS=$(CROSS) EXTRA_CFLAGS="-DM2_GROUP_TEST"
	cp kernel/kernel-rv kernel-rv
	timeout 180s $(QEMU) $(QEMU_BASE_ARGS) $(QEMU_X1_ARGS) > $(LOG_DIR)/local-m2.log 2>&1
	grep -aE "OS COMP TEST GROUP|success|fail" $(LOG_DIR)/local-m2.log | tail -n 40

test-m3: disk.img
	mkdir -p $(LOG_DIR)
	$(MAKE) -C kernel clean
	$(MAKE) -C kernel CROSS=$(CROSS) EXTRA_CFLAGS="-DM3_GROUP_TEST"
	cp kernel/kernel-rv kernel-rv
	timeout 240s $(QEMU) $(QEMU_BASE_ARGS) $(QEMU_X1_ARGS) > $(LOG_DIR)/local-m3.log 2>&1
	grep -aE "OS COMP TEST GROUP" $(LOG_DIR)/local-m3.log

# 例：make test-m4 GROUP=netperf LIBC=musl SMP=1
GROUP ?= netperf
LIBC  ?= musl
test-m4: disk.img
	bash tools/run-m4.sh $(GROUP) $(LIBC) $(SMP)

help:
	@echo "OScmp 常用命令："
	@echo "  make shell FS=镜像路径   使用独立临时盘启动 RV64 交互终端，exit 关机"
	@echo "  make / make all          编译生成 kernel-rv 与 disk.img（云端评测默认入口）"
	@echo "  make clean               清理内核构建产物、kernel-rv 与 disk.img"
	@echo "  make docker              启动交互式评测容器（自动挂载当前目录到 /code）"
	@echo "  make docker-build        在断网云端同款容器中一键执行 make all（宿主机用）"
	@echo "  make qemu                按云端评测完整命令运行 QEMU（支持 MEM=512M SMP=4）"
	@echo "  make qemu-nox1           不挂载 disk.img 运行 QEMU（验证无 x1 启动）"
	@echo "  make gdb                 以 -s -S 启动 QEMU 等待 GDB 调试"
	@echo "  make test-basic          运行 M1 basic 全组并调用官方 checker 校验"
	@echo "  make test-m2             运行 M2 busybox + lua 测试组"
	@echo "  make test-m3             运行 M3 libctest 测试组"
	@echo "  make test-m4 [GROUP=...] 运行 M4 单组测试（默认 GROUP=netperf LIBC=musl）"
