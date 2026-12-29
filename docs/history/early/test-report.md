# 阶段测试报告

> 本页归档 M0 至 M4 的实验条件。历史工具版本、测试路径和阶段结论只适用于当时记录。当前 RV64 环境见[构建与运行](../../build-and-run.md)，M5 和后续复核见[实验目录](../../evidence/README.md)。

# M0 测试报告

以下 M0 记录保留初次开发时的历史环境说明。项目现位于 `E:\OScmp`；用户最新指定的 QEMU 目标为 **10.0.2**，并以 `zhouzhouyi/os-contest:20260510` 容器结果为准。旧的 9.2.1 要求不再是当前验收门。

日期：2026-11-28（Asia/Shanghai）。初次 M0 开发容器镜像：`zhouzhouyi/os-contest:20260510`。交叉编译器：`riscv64-linux-gnu-gcc` 13.3.0。实际 QEMU：10.0.2。

另尝试 `docker pull docker.educg.net/cg/os-contest:20250624`（套件 Makefile 指定镜像）；下载多层后长期无进度，`docker image inspect` 返回 daemon 500，随后 `docker images` 也无响应，均终止（退出 1）。因此未能取得并验证 9.2.1 容器。该环境问题不改变已有 10.0.2 日志的结论。

## 构建与文件检查

在容器 `/code`（映射提交根）执行 `make all`：退出 0；完整输出 `docs/logs/build-m0.log`。`file kernel-rv` 显示 ELF 64-bit、RISC-V、静态链接；`readelf -h kernel-rv` 显示 ELF64/RISC-V、入口 `0x80200000`；`readelf -l kernel-rv` 有两个 `LOAD` 段。专项注入构建用 `make clean && make EXTRA_CFLAGS=-DM0_TEST_TRAP all`，日志 `docs/logs/build-trap.log`；之后执行 `make clean && make all` 恢复标准产物。

## QEMU 实际命令

通用前缀（在容器 `/code`，实际 `{mem}=256M`、`{smp}=1`）：

```sh
timeout 60s qemu-system-riscv64 -machine virt -kernel kernel-rv -m 256M -nographic -smp 1 -bios default \
  -drive file=sdcard-rv.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
  -no-reboot -device virtio-net-device,netdev=net -netdev user,id=net -rtc base=utc
```

| 场景 | 相对上述命令的变更 | QEMU 退出码 | 关键输出与判定 |
|---|---|---:|---|
| 官方 x0、无 x1 | 无 | 0 | `serial-m0.log`：`scan / scripts=0`、musl 12、glibc 12、`total scripts=24 ELF probes=2`、`M0 diagnostic complete; no tests executed`。M0 探测 PASS。 |
| 独立根层 EXT4 | x0 改为 `docs/logs/root-fixture.img` | 0 | `serial-root-fixture.log`：根脚本 1、ELF 1、主动退出。根层发现 PASS。 |
| 双盘 | 追加 `-drive file=docs/logs/aux-blank.img,if=none,format=raw,id=x1 -device virtio-blk-device,drive=x1,bus=virtio-mmio-bus.1` | 0 | `serial-dual-disk.log`：仍是 24/2，x0 身份 PASS。 |
| 无效 EXT4 | x0 改为 `docs/logs/aux-blank.img` | 0 | `serial-invalid-fs.log`：`x0 EXT4 magic missing`、`M0 FAIL`，无通过标记；失败路径 PASS。 |
| trap 注入 | `M0_TEST_TRAP` 构建，x0 为 blank，timeout 30s | 初次 124，修复后 0 | 首次超时；修复后 `serial-trap.log`：`M0 trap cause=...3`、`M0 FAIL`，异常路径 PASS。 |

根层样本由独立 64 MiB `mkfs.ext4` 镜像、临时脚本和从官方镜像只读提取的 RISC-V ELF 组成；未改官方镜像或测例树。生成命令（容器 `/code`）：

```sh
debugfs -R 'dump /musl/netperf docs/logs/probe.elf' sdcard-rv.img
printf '#!/bin/sh\necho probe\n' > docs/logs/probe_testcode.sh
truncate -s 64M docs/logs/root-fixture.img
mkfs.ext4 -q -F docs/logs/root-fixture.img
debugfs -w -R 'write docs/logs/probe_testcode.sh probe_testcode.sh' docs/logs/root-fixture.img
debugfs -w -R 'write docs/logs/probe.elf probe.elf' docs/logs/root-fixture.img
truncate -s 4M docs/logs/aux-blank.img
```

测试用临时镜像和提取文件已在验证后清理，原始串口与构建日志保留。

日志断言命令均退出 0：

```sh
python -B tools/verify-m0.py docs/logs/serial-m0.log --scripts 24 --root-scripts 0 --elf 2
python -B tools/verify-m0.py docs/logs/serial-root-fixture.log --scripts 1 --root-scripts 1 --elf 1
python -B tools/verify-m0.py docs/logs/serial-dual-disk.log --scripts 24 --root-scripts 0 --elf 2
python -B tools/verify-m0.py docs/logs/serial-invalid-fs.log --expect-fail
python -B tools/verify-m0.py docs/logs/serial-trap.log --expect-fail --trap
```

## 覆盖与结论

M0 所要求的启动、trap、串口、真实时钟、只读 EXT4、根层及实际子树入口扫描、ELF 头读取、无 x1/双盘盘位和主动关机，在用户最新指定的 QEMU 10.0.2 容器上完成。M1 已能直接运行部分官方 basic ELF，但尚未运行完整 `run-all.sh`；`M0 diagnostic complete` 不是任何测试组 PASS。

## M1 basic 分支专项（当前目标容器 QEMU 10.0.2）

在 `E:\OScmp` 映射为容器 `/code` 后，用 `make clean && make EXTRA_CFLAGS=-DM1_FS_TEST all`、`-DM1_VM_TEST`、`-DM1_USER_TEST` 分别构建专项，每次运行上述无 x1 QEMU 命令（`timeout 30s` 或 60s），原始输出保留于 `docs/logs/build-m1-*.log`、`docs/logs/serial-m1-*.log`。三个专项构建与 QEMU 均退出 0：

| 专项 | 关键可观察结果 | 限制 |
|---|---|---|
| FS/ELF | 两套 `/basic/brk` 为 ET_DYN、入口 0x1000、PHDR 0x40、解释器 `/lib/ld-linux-riscv64-lp64d.so.1` | 只解析，不运行 |
| Sv39/装段 | RAM end `0x90000000`，页表启动后仍读 x0，入口 `0x11000` 的字节与 ELF 文件一致 | 无 VMA/缺页/动态装载 |
| U-mode/syscall | `user ok` 来自 fd1 用户写入；`getpid`、`-ENOSYS`、FP 跨 ecall、`exit(0)` 探针通过 | 自带源码探针，不是官方 basic 程序 |

官方 `basic/run-all.sh` 和逐断言 checker 尚未通过，M1 不能记为完成或合并。
标准入口已恢复：`make clean && make all` 退出 0，`readelf -h kernel-rv` 显示 ELF64/RISC-V；同容器 QEMU 无 x1 退出 0，`python3 -B tools/verify-m0.py docs/logs/serial-m1-standard.log --scripts 24 --root-scripts 0 --elf 2` 退出 0。证据为 `build-m1-standard.log` 和 `serial-m1-standard.log`。此命令只核验 M0 回归，仍无 basic 全组执行。

### M1 官方 basic 单项直接执行（非 run-all 验收）

统一命令在指定容器内执行：`make clean && make EXTRA_CFLAGS="-DM1_BASIC_TEST -DM1_TEST_NAME=<name>" all`；随后用本报告上方的无 x1 QEMU 启动命令，将输出重定向到 `docs/logs/serial-m1-<name>.log`，再运行 `python3 -B testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/test_runner.py docs/logs/serial-m1-<name>.log`。每次构建和 QEMU 退出码均为 0；checker 退出码 0 之外还逐项检查 JSON `results/res`。

| 官方程序 | checker 断言 | 原始证据 |
|---|---:|---|
| brk、getpid、getppid、write、gettimeofday、uname | 3/3、3/3、2/2、2/2、3/3、2/2 | `serial-m1-basic-probe.log`、`serial-m1-{getpid,getppid,write,gettimeofday,uname}.log` |
| open、read、fstat、getcwd | 3/3、3/3、3/3、2/2 | `serial-m1-{open,read,fstat,getcwd}.log` |
| getdents、dup、dup2 | 5/5、2/2、2/2 | `serial-m1-{getdents,dup,dup2}.log` |
| sleep | 2/2，`sleep success.` | `serial-m1-sleep.log`、`checker-m1-sleep.json` |
| times | 6/6；trap 边界计时，`sleep` 复测仍 2/2 | `serial-m1-times.log`、`checker-m1-times.json` |
| yield | 0/4 | `serial-m1-yield.log`，尚无调度/fork |

其余 basic 项仍未逐项验证。当前标准构建不执行这些测试程序，只打印 M0 诊断；不能把单项通过算成 M1 通过。

## HAL 与目录重构回归（2026-11-28，`basic` 分支）

目标容器 `zhouzhouyi/os-contest:20260510` 的 QEMU 为 10.0.2。重构前在根目录 `make clean && make all`，按 SUBMISSION.md 的无 x1 参数运行 QEMU，并执行 `python3 -B tools/verify-m0.py docs/logs/hal-before-m0.log --scripts 24 --root-scripts 0 --elf 2`：构建、QEMU、验证均退出 0。

重构后同样执行 `make clean && make all`，`test -f kernel-rv`、`readelf -h kernel-rv`、QEMU、`verify-m0.py` 均退出 0；`readelf` 显示 ELF64/RISC-V。使用 `-smp 1`、`-smp 2` 各运行一次，M0 均扫描 24 个脚本和 2 个 ELF，主动关机；两次 QEMU/验证退出码均为 0。原始输出为 `hal-final-build.log`、`hal-final-readelf.txt`、`hal-final-m0-smp{1,2}.log` 及相应 `-check.txt`。

每个 M1 单项分别执行 `make clean && make EXTRA_CFLAGS="-DM1_BASIC_TEST -DM1_TEST_NAME=<name>" all`，用相同无 x1 QEMU 命令启动，随后运行 `python3 -B testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/test_runner.py docs/logs/hal-after-<name>.log` 并检查目标行 `passed==all>0` 且每条 `res=true`。构建和 QEMU 全部退出 0：

| 单项 | 逐断言结果 |
|---|---:|
| brk、getpid、getppid、write、gettimeofday、uname | 3/3、3/3、2/2、2/2、3/3、2/2 |
| open、read、fstat、getcwd、getdents | 3/3、3/3、3/3、2/2、5/5 |
| dup、dup2、sleep、times | 2/2、2/2、2/2、6/6 |

合计 15 个此前通过的直接单项、43/43 条断言；日志与 checker JSON 均为 `docs/logs/hal-after-<name>*`。`M1_FS_TEST` 输出两套真实 ELF 信息，`M1_VM_TEST` 含 map/protect/lookup/unmap/TLB 验证，`M1_USER_TEST` 输出 `user ok` 与退出 0；三项 QEMU 退出 0。`M0_TEST_TRAP` 产生预期 trap 诊断与 `M0 FAIL` 后主动退出 0。用户探针旧预期 PID=1 与当前内核 PID=2 冲突，仅修正探针期望，见问题记录。

在容器中对 `kernel/proc syscall mm fs drivers lib include` 运行 `grep -RInE` 扫描 `__asm__`、CSR、`sfence.vma`、`fence.i`、`frame->x/sepc/sstatus/scause/stval` 和私有架构路径，结果为空，grep 退出 1（预期无匹配），外层命令退出 0。常数扫描只剩 EXT4 块布局、`stat` 块大小及 mmap 长度限制，详见 `hal-common-constants-scan.txt`。完整 basic `run-all.sh` 仍未通过，不在本轮重构验收结论内。

## M1 第 1 步：同启双程序与故障隔离（2026-11-29）

环境：`E:\OScmp` 映射 `/code`；镜像 `zhouzhouyi/os-contest:20260510`；容器内 `qemu-system-riscv64 --version` 为 10.0.2；QEMU 使用 `-machine virt -m 256M -nographic -smp 1 -bios default`、x0 官方 `sdcard-rv.img`、无 x1、`-no-reboot`、virtio-net、UTC RTC。以下每次启动均用 `timeout 60s`，退出码为 0，未依赖超时关机。构建与运行命令在容器 `/code` 执行；均用 `set -e`，日志存于 `docs/logs/`。

| 命令/场景 | 退出码和关键结果 | 原始证据 |
|---|---|---|
| `make -B -C kernel EXTRA_CFLAGS=-DM1_SERIAL_TEST`；复制 `kernel/kernel-rv` 到根；上述 QEMU 命令；官方 `test_runner.py`；`python3 -B tools/verify-m1-serial.py docs/logs/serial-m1-serial.log docs/logs/checker-m1-serial.json brk getpid` | 构建 0、QEMU 0、checker 0、验证 0；同一次启动 brk 3/3、getpid 3/3，真实 START/END 依次出现，最后 `M1 execution complete`。 | `build-m1-serial.log`、`serial-m1-serial.log`、`checker-m1-serial.json` |
| `make -B -C kernel EXTRA_CFLAGS="-DM1_SERIAL_TEST -DM1_SERIAL_FAULT_TEST"`；QEMU；官方 checker；`verify-m1-case.py ... getpid` 与故障顺序检查 | 构建/QEMU/checker/验证退出 0；U-mode `ebreak` cause 3，故障任务结束后 getpid 3/3，主动关机。 | `build-m1-fault.log`、`serial-m1-fault.log`、`checker-m1-fault.json` |
| 对 brk、getpid、getppid、write、gettimeofday、uname、open、read、fstat、getcwd、getdents、dup、dup2、sleep、times 各执行 `make -B -C kernel EXTRA_CFLAGS="-DM1_BASIC_TEST -DM1_TEST_NAME=<name>"`、QEMU、官方 checker、`verify-m1-case.py` | 全部构建、QEMU、checker 和逐断言检查退出 0；按序为 3/3、3/3、2/2、2/2、3/3、2/2、3/3、3/3、3/3、2/2、5/5、2/2、2/2、2/2、6/6，总计 43/43。 | `build-m1-step1-<name>.log`、`serial-m1-step1-<name>.log`、`checker-m1-step1-<name>.json` |
| `make -B -C kernel EXTRA_CFLAGS=-DM1_USER_TEST`；QEMU | 构建/QEMU 退出 0；`user ok`、exit code 0、`M1 execution complete`，覆盖 U-mode/FP 保存路径。 | `build-m1-step1-probe.log`、`serial-m1-step1-probe.log` |
| 根目录 `make -B all` 后 `make all`；`file kernel-rv`、`readelf -h kernel-rv`；QEMU；`python3 -B tools/verify-m0.py docs/logs/serial-m1-step1-standard.log --scripts 24 --root-scripts 0 --elf 2` | 均退出 0；ELF64 RISC-V；M0 验证 11 项 PASS，24 个脚本和 2 个 ELF 探测，主动关机。标准产物已恢复。 | `build-m1-step1-standard.log`、`serial-m1-step1-standard.log` |

首次串行专项编译曾因局部初始化生成未提供的 `memcpy/memset` 而**链接失败**；修复后重编成功。首次复合命令的最终退出码为 0 是因为末尾 `file` 成功，不能代表该次构建通过；后续命令使用 `set -e`，上表只计修复后的有效运行。Docker daemon 初始不可连接，启动本机 Docker Desktop 并在受控权限下访问后完成上述测试。官方 checker 的 `SyntaxWarning` 出自只读测例 Python 文件，未改测例，断言结果按 JSON 核对。

本段只证明第 1 步和当时既有单项无退化；当时尚无可写 VFS，后续第 2 步实测见下文。完整 `basic/run-all.sh`、fork/wait/pipe、真实 mount 的通过证据仍不存在，M1 阶段门未满足。

## M1 第 2 步：EXT4 写、目录与文件映射（2026-11-29）

环境沿用目标容器 `zhouzhouyi/os-contest:20260510`、QEMU 10.0.2、`-machine virt -m 256M -nographic -smp 1 -bios default -no-reboot -rtc base=utc`。写盘专项的 x0 为**每次新建**的 qcow2 覆盖层，backing 为 `/code/sdcard-rv.img`；通过 `qemu-img create -f qcow2 -F raw -b /code/sdcard-rv.img docs/logs/<name>.qcow2` 创建，QEMU 使用 `-drive file=docs/logs/<name>.qcow2,if=none,format=qcow2,id=x0 -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0`。原始 raw 镜像未直接用于写盘测例。QEMU 均由 `timeout 60s` 包裹；下表有效运行的构建、QEMU、checker 与逐断言验证退出码均为 0。

| 命令/测试 | 实际结果 | 日志 |
|---|---|---|
| 每项 `make -B -C kernel EXTRA_CFLAGS="-DM1_BASIC_TEST -DM1_TEST_NAME=<name>"`；复制 ELF 到根；QEMU；`python3 -B .../test_runner.py <serial>`；`python3 -B tools/verify-m1-case.py <checker.json> <case>` | glibc `openat` 4/4、`mkdir_`（checker 名 `mkdir`）3/3、`unlink` 2/2、`mmap` 3/3、`munmap` 4/4，合计 16/16；均真实 START/END 和 exit 0。 | `docs/logs/{build,serial,checker}-m1-step2-final-glibc-<name>.*` |
| 同上，额外编译 `-DM1_BASIC_MUSL_TEST`，解释器根显式设置为实际存在的 `/glibc` | musl 相同五项分别 4/4、3/3、2/2、3/3、4/4，合计 16/16。首次 musl `openat` 装载失败，修正解释器根后重新运行 4/4；初始失败日志保留。 | `*-m1-step2-musl-openat-loader.*`、`*-m1-step2-musl2-<name>.*`；失败 `serial-m1-step2-final-musl-openat.log` |
| `make -B -C kernel EXTRA_CFLAGS=-DM1_VFS_TEST`；QEMU 跑独立 U-mode 探针 | `vfs roundtrip ok`、`M1 user exit code=0`、`M1 execution complete`；真实检查创建写入、关闭重开、unlink 后旧 fd 读取、`O_TRUNC`、共享映射修改、`munmap` 写回与再重开读取。 | `build-m1-step2-roundtrip2.log`、`serial-m1-step2-roundtrip2.log` |
| 对覆盖层执行 `qemu-img convert -f qcow2 -O raw -S 4096 <overlay> /tmp/<name>.raw`，随后 `e2fsck -fn /tmp/<name>.raw` | glibc 文件创建、目录创建、unlink、往返探针和 musl mmap 的只读 fsck 均退出 0、无错误。 | `fsck-m1-step2-{mmap-fsck2,mkdir-fsck2,unlink-fsck2,roundtrip2,musl-mmap}.log` |
| 第 1 步串行回归及 15 个原直接单项，分别强制重编、QEMU、官方 checker、逐断言检查 | 同启 brk/getpid 3/3+3/3；15 项原矩阵 43/43，全部退出 0。 | `serial-m1-step2-serial-regress.log`、`*-m1-step2-regress-<name>.*` |
| 根目录 `make -B all` 后 `make all`；`file/readelf -h kernel-rv`；标准 raw x0 QEMU；`python3 -B tools/verify-m0.py docs/logs/serial-m1-step2-standard.log --scripts 24 --root-scripts 0 --elf 2` | 均退出 0；根产物为 ELF64 RISC-V；M0 验证 11 项 PASS，24 脚本、2 ELF，主动关机。 | `build-m1-step2-standard.log`、`serial-m1-step2-standard.log` |

首次 glibc mmap 覆盖层的 `e2fsck -fn` **退出 1**，报组 16 `bg_itable_unused` 未随新 inode 更新；修复后在新覆盖层复测并获得退出 0。失败证据 `fsck-m1-step2-mmap.log` 未删除。首次 musl openat 因解释器文件不在 `/musl/lib` 而在装载前失败；显式传入实际解释器根后复测通过，未改测例或原始镜像。

此步验收的 5 个官方程序在两套镜像中各自通过；完整 `basic/run-all.sh` 尚未运行。写入路径尚无 journal 事务恢复、通用 extent 树扩展、统一页缓存和并发锁；这些不在本报告的通过范围。完整 M1 阶段门仍未达成。

最后针对错误码与解除映射收尾做了小幅修正，并分别复测 glibc `openat/mkdir/unlink` 为 4/4、3/3、2/2（`*-m1-step2-errno-<name>.*`），`munmap` 为 4/4（`*-m1-step2-unmap-final.*`），共享映射往返探针仍打印 `vfs roundtrip ok` 且 exit 0（`serial-m1-step2-roundtrip-final.log`）；unlink 最终覆盖层的 `e2fsck -fn` 退出 0（`fsck-m1-step2-unlink-final.log`）。最后一次根目录 `make -B all`、`make all`、`file/readelf`、标准 raw x0 QEMU、`verify-m0.py` 均退出 0，日志为 `build-m1-step2-standard-delivery.log`、`serial-m1-step2-standard-delivery.log`；根目录 `kernel-rv` 已恢复为标准构建产物。

补充映射模式专项：`make -B -C kernel EXTRA_CFLAGS=-DM1_VFS_TEST`、QEMU、转换覆盖层及 `e2fsck -fn` 均退出 0。U-mode 探针先读取只读私有映射，再修改可写私有映射并解除，随后从共享映射确认原字节未变；共享映射修改后解除，再重开确认新字节。输出 `vfs roundtrip ok`、退出 0；`fsck-m1-step2-mapping-modes.log` 无错误。最终再次执行根 `make -B all`、`make all`、QEMU 和 `verify-m0.py`，均退出 0，证据为 `build-m1-step2-standard-final.log`、`serial-m1-step2-standard-final.log`；根 `kernel-rv` 为标准构建产物。

## M1 第 3 步：进程、管道与 exec（2026-11-29）

环境：`zhouzhouyi/os-contest:20260510`，QEMU 10.0.2。所有 QEMU 运行均以原始 `/code/sdcard-rv.img` 为只读 backing，为每项建立独立 `docs/logs/step3-*.qcow2`；参数为 `-machine virt -kernel kernel-rv -m 256M -nographic -smp 1 -bios default -drive file=<overlay>,if=none,format=qcow2,id=x0 -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot -rtc base=utc`。`set -e` 使构建、QEMU、checker、逐断言验证任一步非零立即停止。官方 checker 入口为只读 `testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/test_runner.py`。

| 命令/范围 | 退出码与关键输出 | 证据 |
|---|---|---|
| 对 glibc 与 musl 各 8 项执行 `make -s -B -C kernel EXTRA_CFLAGS="-DM1_BASIC_TEST -DM1_TEST_NAME=<name> [ -DM1_BASIC_MUSL_TEST ]"`，复制 ELF 到根，`timeout 45s qemu-system-riscv64 ...`，`python3 -B <官方 test_runner.py> <log>`，`python3 -B tools/verify-m1-case.py <json> <name>` | 每项构建/QEMU/checker/逐断言均退出 0；两套各为 fork 3/3、wait 4/4、waitpid 4/4、clone 4/4、exit 2/2、yield 4/4、pipe 4/4、execve 3/3，合计 56/56。日志均有真实用户 START/END、exit 0 和主动关机。 | `docs/logs/step3-final-{glibc,musl}-{fork,wait,waitpid,clone,exit,yield,pipe,execve}.{log,json}` |
| `make clean && make all; file kernel-rv`（容器内实际命令用 `set -e; make clean; make all; file kernel-rv`） | 每条退出 0；`kernel-rv: ELF 64-bit LSB executable, UCB RISC-V`。 | 终端输出；根 `kernel-rv` |
| 标准构建后 QEMU；`python3 -B tools/verify-m0.py docs/logs/step3-standard.log --scripts 24 --root-scripts 0 --elf 2` | 退出 0；boot、timebase、virtio x0、EXT4、主动关机、24 脚本、2 ELF 等 11 项 PASS。 | `docs/logs/step3-standard.log` |
| 对第 2 步五项 glibc/musl 重新强制构建、QEMU、官方 checker、`verify-m1-case.py`；最后 `make -s -B all` | 全部退出 0；每套 openat 4/4、mkdir 3/3、unlink 2/2、mmap 3/3、munmap 4/4；两套共 32/32。最后恢复标准构建产物。 | `docs/logs/step3-regress-{glibc,musl}-{openat,mkdir_,unlink,mmap,munmap}.{log,json}` |

失败记录：首次尝试的 checker 路径不存在，命令退出 1，改为仓库真实路径后通过。首次 `clone` 单项在 ELF 装载前失败，checker 为 0/4；发现目标 ELF 稀疏块并修复读取后，新的覆盖层上 4/4。失败证据保留在 `step3-clone-a.{log,json}`，通过证据在 `step3-clone-b.*` 和最终双库日志。上述 56/56 仅为第 3 步指定官方单项；尚未执行完整 `run-all.sh`，也未独立压力验证满管道、线程组信号或共享 Mm 的嵌套 exec。

收尾时加入孤儿任务清理与共享 Mm 的安全失败条件；随后在新覆盖层重新强制构建并运行 glibc `fork` 3/3、`pipe` 4/4、`execve` 3/3，全部命令退出 0，证据为 `docs/logs/step3-delivery-{fork,pipe,execve}.{log,json}`。最后 `make -s -B all` 退出 0，`file kernel-rv` 确认标准 ELF64 RISC-V 产物。

## M1 第 4 步：完整 basic 组（2026-11-29）

实际环境：`zhouzhouyi/os-contest:20260510`，`qemu-system-riscv64 --version` 输出 **10.0.2**。根 `AGENTS.md`、`SUBMISSION.md` 仍写 9.2.1，本次未在 9.2.1 运行。真实 x0 为官方 raw EXT4 的只读 backing，新建 qcow2 `docs/logs/step4-final-x0.qcow2`；x1 为源码生成 `disk.img` 的只读 backing，新建 qcow2 `docs/logs/step4-final-x1.qcow2`。两盘均通过 `virtio-blk-device`，分别在 `virtio-mmio-bus.0/.1`。`-machine virt -m 256M -smp 1 -bios default -nographic -no-reboot -device virtio-net-device,netdev=net -netdev user,id=net -rtc base=utc`；`timeout 180s` 仅作失败保护，实际 QEMU 自行退出码 0。

| 命令/检查 | 退出码与关键结果 | 证据 |
|---|---|---|
| 容器 `/code` 下 `make clean; make all; file kernel-rv; readelf -h kernel-rv` | 全部退出 0；根产物 ELF64、Machine RISC-V；`make all` 从 `tools/make-fat-image.py` 生成 `disk.img`。最后 M0 回归后又执行 `make -s -B all` 恢复默认产物，退出 0。 | 终端输出、根 `kernel-rv` |
| `qemu-system-riscv64 ... -drive file=step4-final-x0.qcow2,...,id=x0 ... -drive file=step4-final-x1.qcow2,...,id=x1 ... > docs/logs/step4-final.log` | 退出 0，双组各一对真实标记，32 项按脚本顺序执行；内核诊断串 `rg` 0 命中；主动关机。 | `step4-final.log` |
| `python3 -B tools/verify-basic-runall.py docs/logs/step4-final.log`；每组实际调用只读官方 `test_runner.py`，逐条检查 JSON `results/res` 与 `passed/all` | 退出 0：`basic-musl: 32 cases, 102/102`；`basic-glibc: 32 cases, 102/102`；合计 **64 项、204/204**，所有 `all>0`、`res=true`。原始日志不改；两段派生日志仅为 checker 隔离同名测例。 | `step4-final-basic-{musl,glibc}.{log,json}`、`step4-final-combined.json` |
| x0 覆盖层 `qemu-img convert -f qcow2 -O raw -S 4096` 后 `e2fsck -fn`；x1 分区复制到临时文件后 `fsck.fat -n` | 两者退出 0；EXT4 6447/262144 files、769309/1048576 blocks；FAT16 1 卷标项、0/16223 clusters，无修复提示。 | `step4-final-x0-fsck.log`、`step4-final-x1-fsck.log` |
| 无 x1 的同一默认内核 QEMU | 退出 0，两组仍结束；四次 `mount` 返回真实 `-ENODEV`，无假成功。 | `step4-no-x1.log` |
| `make -s -B -C kernel EXTRA_CFLAGS=-DM0_ONLY`、单盘 QEMU、`python3 -B tools/verify-m0.py docs/logs/step4-m0.log --scripts 24 --root-scripts 0 --elf 2` | 均退出 0，M0 11 项 PASS；最后恢复默认根构建。 | `step4-m0.log` |

失败过程保留：首次组驱动构建因隐式 `memset` 链接失败，修复后重编；首次无 x1 的组日志 `step4-runall-a.log` 显示 mount/umount 真实失败，`mount` 提前断言还让官方 checker 错归随后 `munmap`，并非 `munmap` 实际未运行。首次生成的 FAT 卷标不一致，经备份原盘并补齐根目录卷标后，`fsck.fat -n` 无提示。最终双盘日志和两份独立官方 checker JSON 为本步通过证据。当前 FAT 仅提供 basic 所需的挂载与只读根目录语义，不宣称完整 FAT 文件系统；9.2.1、SMP 与更广系统调用组未运行。

## M2 在 dynamic 分支的验证（2026-11-29）

容器：`zhouzhouyi/os-contest:20260510`，QEMU 10.0.2；命令在 `/code` 执行。M2 专项构建使用 `make -s -B -C kernel EXTRA_CFLAGS='-DM2_GROUP_TEST -DM2_LUA_ONLY'` 或 `-DM2_BUSYBOX_ONLY`，均退出 0。官方 x0 raw 镜像始终是 qcow2 只读 backing；独立 fixture 是新建 EXT4，不改官方测例。所有 QEMU 命令为 `qemu-system-riscv64 -machine virt -kernel <专项 ELF> -m 256M -nographic -smp 2 -bios default -drive file=<x0 qcow2>,if=none,format=qcow2,id=x0 -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot -rtc base=utc`，宿主 timeout 仅作失败保护。

| 命令/日志 | 退出码和关键输出 | 覆盖与未覆盖 |
|---|---|---|
| `timeout 300s qemu-system-riscv64 ... > docs/logs/m2-lua-only.log`；`python tools/verify-m2.py docs/logs/m2-lua-only.log --group lua` | QEMU 0，checker 0；`lua-musl: 9/9 success`，`lua-glibc: 9/9 success`，两对 START/END。 | 官方九项 Lua 全部通过；不代表 BusyBox 或 M2 总门通过。 |
| `riscv64-linux-gnu-gcc -static -O2 ... tools/m2-cow-probe.c`，`timeout 90s qemu-system-riscv64 ... > docs/logs/m2-fixture-cow-c.log` | 编译 0，QEMU 0；`COW global, anonymous mmap, and kernel copyout PASS`、`fixture cow status=0`。 | COW 私有页、匿名映射及内核 copyout；尚无真正两 hart 并发写压测。 |
| 独立 fixture QEMU：`m2-fixture.log`、`m2-fixture-proc-d.log`、`m2-fixture-signal-e.log` | 各 QEMU 0；df/dmesg/touch/mv/rmdir/free/ps/hwclock/which/后台 kill 对应 status 0。 | syscall 子路径；fixture 不能替代官方 BusyBox 全脚本。 |
| `timeout 600s ... > docs/logs/m2-busybox-long.log`（旧实现） | 宿主超时，容器命令退出 1；前段 `df/dmesg/which/ps/free/hwclock/touch/mv` fail，至 find 时无 END。 | 初始失败定位；不计通过。 |
| `make -s -C kernel clean && make -s -C kernel EXTRA_CFLAGS=-DM2_GROUP_TEST`；`file/readelf -h kernel/kernel-rv`；`timeout 1800s qemu-system-riscv64 ... -smp 2 ... > docs/logs/m2-final.log`；`python3 -B tools/verify-m2.py docs/logs/m2-final.log` | 构建、QEMU、checker 均退出 0，ELF64/RISC-V；`busybox-musl` 55/55、`busybox-glibc` 55/55、`lua-musl` 9/9、`lua-glibc` 9/9，均有一对真实 START/END，QEMU 在 timeout 前主动关机。 | 官方 M2 四组全部逐项通过；`false` 的脚本预期为 success。没有宣称完整 POSIX 信号或多 hart 并发。 |
| `qemu-img convert -f qcow2 -O raw -S 4096 docs/logs/m2-final-x0.qcow2 /tmp/m2-final.raw`；`e2fsck -fn /tmp/m2-final.raw` | 两命令退出 0；五阶段检查无错误，6437/262144 files、769301/1048576 blocks。 | 官方 x0 原始 raw 不写入；本次 M2 完成后的覆盖层只读一致性检查。 |
| `make -s -B all; file kernel-rv`；双盘 `-smp 2` QEMU `> docs/logs/m2-m1-dual.log`；`python3 -B tools/verify-basic-runall.py docs/logs/m2-m1-dual.log` | 构建 0，ELF64 RISC-V；QEMU 0，checker 0：64 项、204/204。 | 中途 M1 回归；最终源码的同启结果见下一行。 |
| 根目录 `make -s clean && make -s all`；`file kernel-rv`、`readelf -h kernel-rv`；双 qcow2 覆盖层 x0/x1、`-smp 2`、virtio-net、UTC RTC，`timeout 2100s qemu-system-riscv64 ... -kernel kernel-rv > docs/logs/m2-default.log`；`python3 -B tools/verify-basic-runall.py docs/logs/m2-default.log`；`python3 -B tools/verify-m2.py docs/logs/m2-default.log` | 清洁构建、ELF 检查、QEMU 与两校验器全部退出 0；basic musl/glibc 各 32 项 102/102，共 204/204；BusyBox musl/glibc 各 55/55；Lua musl/glibc 各 9/9；QEMU 主动关机。 | 最终默认根产物同启 M1+M2 全部指定组；`m2-default-{basic-musl,basic-glibc}.json` 保存官方逐断言结果。原始 raw 盘仅作覆盖层 backing。 |

**M2 阶段验收门 PASS**：独立 M2 四组、COW 专项、最终默认根构建的 M1+M2 双盘双核回归均有命令与退出码证据。`tools/verify-m2.py` 检查真实组内逐项结果，不只看 QEMU 退出码或脚本组标记。此结论限于官方脚本和专项覆盖；用户态信号处理函数/`sigreturn`、完整 `ppoll` 超时/取消、多 hart 实际并发及 TLB shootdown 未获通过证据，不写成完整 Linux 语义。
## M3 开发测试记录（2026-11-30，阶段门未通过）

环境：`zhouzhouyi/os-contest:20260510` 容器中的 QEMU 10.0.2；官方 raw `sdcard-rv.img` 仅作为 qcow2 backing；内核启动参数为 `virt`、`-m 256M`、`-smp 1`、默认 BIOS、UTC RTC、`-no-reboot`。切换 `EXTRA_CFLAGS` 前执行 `make -s -C kernel clean`。`runtest.exe` 即使输出 Pass 仍可返回 1，因此以逐项输出/清单校验器为准。

| 构建/运行与核验 | 退出码 | 关键输出/验收覆盖 |
|---|---:|---|
| `make -s -C kernel clean && make -s -C kernel EXTRA_CFLAGS="-DM3_GROUP_TEST -DM3_MUSL_ONLY -DM3_STATIC_ONLY"`、`file kernel/kernel-rv` | 0 | ELF64 RISC-V；仅专项构建，不是根默认门 |
| QEMU musl static，`m3-core-static.log` | 0 | 107/107，93 Pass、14 FAIL；覆盖初始完整清单 |
| QEMU musl static，`m3-pread-zero.log`；`python3 -B tools/verify-m3.py ... --libc musl --mode static` | QEMU 0、核验 1 | 107/107，95 Pass、12 FAIL；`fflush_exit`、`syscall_sign_extend` 转 Pass |
| QEMU musl dynamic，`m3-core-dynamic.log` | 0 | 110/110，92 Pass、18 FAIL；动态解释器已工作，`dlopen` 尚失败 |
| QEMU musl dynamic，`m3-fixed-dynamic.log` | 124 | 99/110 后超时；`dlopen` 实际 Pass，不能作为全组通过 |
| QEMU musl static，`m3-futex-static.log`；M3 核验器 | QEMU 0、核验 1 | 107/107，94 Pass、13 FAIL；`utime` Pass；与另一 QEMU 同时运行时两个用例额外超时，未归因为功能退化 |
| QEMU musl static，`m3-thread-static.log`；M3 核验器 | QEMU 124、核验 1 | 15/107 完成后停在 `pthread_cancel`；实际 trace 显示 `pthread_cancel_points` 的取消信号 ENOSYS |
| QEMU musl socket 单项，`m3-socket-probe.log` | 0 | 官方 `entry-static.exe socket` 输出 Pass!，QEMU 主动关机；仅单项 |

### 2026-12-01 单独运行的 M3 回归

以下构建与 QEMU 均在 `zhouzhouyi/os-contest:20260510` 容器内执行。每次切换 `EXTRA_CFLAGS` 前先运行 `make -s -C /code/kernel clean`；QEMU 使用官方 raw x0 的独立 qcow2 覆盖层、QEMU 10.0.2、`-smp 1`、`-m 256M`、UTC RTC。组校验命令为 `python3 -B tools/verify-m3.py <日志> --libc musl --mode static|dynamic`。

| 日志与模式 | 构建 | QEMU | 校验器 | 实际结果 |
|---|---:|---:|---:|---|
| `m3-resume-static.log`，musl static，撤回定时器重设试验后 | 0 | 0 | 1 | 107/107，104 Pass、3 FAIL：`pthread_cancel_points`、`fgets_eof` 超时、`pthread_robust_detach`；后两项具有时序敏感性。 |
| `m3-robust-confirm.log`，官方 robust 静态单项，修正 futex 第五参数检查后 | 0 | 0 | 不适用（聚焦单项） | `pthread_robust_detach` 输出 `Pass!`。此前 `m3-robust-debug3.log` 记录 WAKE 因无关第五参数被拒，待唤醒者未被唤醒。 |
| `m3-futex-static.log`，musl static，修正 futex 后 | 0 | 0 | 1 | 107/107，106 Pass、1 FAIL：`pthread_cancel_points` 的 `shm_open` 场景。 |
| `m3-futex-dynamic.log`，musl dynamic，修正 futex 后 | 0 | 0 | 1 | 110/110，109 Pass、1 FAIL：同一取消场景。 |
| `m3-cancel-light.log`，取消聚焦单项 | 0 | 0 | 不适用 | 官方用例 status 1，`shm_open` 场景得到 `PTHREAD_CANCELED`；信号最初在非取消点送达。 |
| `m3-glibc-static.log`，原 glibc BusyBox `mkdir -p /tmp` | 0 | 0 | 1 | 组标记 0/0，BusyBox 在 `mprotect` 后写只读页故障；该尝试不能算作 glibc 清单执行。 |
| `m3-glibc-mkdir-musl.log`，仅用 `/musl/busybox` 创建 `/tmp`，随后执行 glibc 官方 run 脚本 | 0 | 124 | 未执行（组未完成） | 已输出 glibc 组标记和多项真实 `START`；90 秒诊断窗口不构成完整结果。 |
| `m3-glibc-static-full.log`，glibc static，加入 MAP_STACK/PRIVATE 修正前 | 0 | 0 | 1 | 107/107，78 Pass、29 FAIL；包括线程、locale/文本及格式化相关失败。完整失败名单由 `verify-m3.py` 输出保存在命令记录中。 |
| `m3-glibc-pthread-flags.log`，glibc 取消聚焦 | 0 | 0 | 不适用 | `mmap` 真实 flags `0x20022`，原内核返回 EINVAL，`pthread_create` 失败。 |
| `m3-glibc-pthread-stack.log`，允许 MAP_STACK 后 | 0 | 0 | 不适用 | 真实 clone flags `0x3d0f00`，`pthread_cancel` 仍超时。 |
| `m3-glibc-futex-result.log`，glibc robust 聚焦、修正 PRIVATE 前 | 0 | 0 | 不适用 | WAIT/WAKE `0x80/0x81` 均返回 `-22`，用例 abort。 |
| `m3-glibc-futex-private.log`，允许 FUTEX_PRIVATE_FLAG 后 | 0 | 0 | 不适用 | WAIT 进入等待、WAKE 唤醒 1 项；官方 `pthread_robust_detach` 输出 `Pass!`。 |
| `m3-glibc-static-private.log`，glibc static，MAP_STACK/PRIVATE 修正后 | 0 | 0 | 1 | 107/107，87 Pass、20 FAIL；与修正前相同清单相比增加 9 个通过项。仍失败的有取消、locale/文本格式化及个别文件用例；不判为阶段通过。 |
| `m3-glibc-dynamic-private.log`，glibc dynamic，MAP_DENYWRITE 修正前 | 0 | 0 | 1 | 110/110，0 Pass、110 FAIL，均在 `libm.so.6` 映射时 status 127；这是装载阻塞，不代表所有程序各自逻辑失败。 |
| `m3-glibc-dynamic-mmap.log`，动态 mmap 诊断 | 0 | 124 | 未执行 | 首项 `mmap` flags `0x802` 被拒为 `-22`；30 秒超时，只用于定位。 |
| `m3-glibc-dynamic-denywrite.log`，接受 MAP_DENYWRITE 后的诊断 | 0 | 124 | 未执行 | 45 秒内 `argv`、`basename`、`clock_gettime`、`dirname`、`dlopen` 等输出 Pass；全组结果待后续长时运行。 |
| `m3-glibc-dynamic-map.log`，glibc dynamic，接受 MAP_DENYWRITE 后 | 0 | 0 | 1 | 110/110，89 Pass、21 FAIL；共同装载失败消失，仍有取消、locale、文本/格式化、文件等失败。 |
| `m3-cancel-open.log`，musl 取消聚焦、修正前 | 0 | 0 | 不适用 | 最后线程 `openat("/dev/shm/testshm",0xa8842)` 返回 `-22`，用例 status 1。 |
| `m3-cancel-shm.log`，接受 O_NOFOLLOW 并以用户态创建 `/dev/shm` 后 | 0 | 0 | 不适用 | 同一官方 `pthread_cancel_points` 聚焦用例 `Pass!`；`openat` 返回 fd 3。诊断宏尚在该次构建中，完整清单正在无诊断宏下复测。 |

`m3-rearm-cancel.log` 的 10 ms 定时器重设试验使取消聚焦用例超时，已撤回。`m3-robust-debug2.log` 因诊断日志放大 robust 遍历而超时，诊断插桩已删除。`m3-cancel-caller` 的诊断构建因 HAL 文件内误用公共日志函数退出 2，未运行 QEMU，该插桩已撤回。上述失败尝试均不计通过。当前 M3 阶段门**未通过**；还需完整 glibc 静态/动态、M1/M2 最终回归、根构建和取消场景修复。

### 2026-12-01 条件变量与 musl 完整回归

在已有 `FUTEX_PRIVATE_FLAG` 支持上，musl 条件变量开始使用 `FUTEX_REQUEUE`，原内核返回 ENOSYS。`m3-musl-shm-all.log` 的完整静态/动态清单均为 2 FAIL：`pthread_cond` 超时、`pthread_cond_smasher` 失败；取消点已 Pass。实现 `FUTEX_REQUEUE`、`FUTEX_CMP_REQUEUE` 的唤醒与等待键迁移后，先以 `-DM3_GROUP_TEST -DM3_MUSL_ONLY -DM3_STATIC_ONLY -DM3_COND_PROBE` 清洁构建，QEMU `m3-cond-requeue.log` 退出 0、官方 `pthread_cond` 输出 `Pass!`。随后清洁构建 `EXTRA_CFLAGS="-DM3_GROUP_TEST -DM3_MUSL_ONLY"` 退出 0；`timeout 900s qemu-system-riscv64 ... > docs/logs/m3-musl-requeue.log` 退出 0，`python3 -B tools/verify-m3.py docs/logs/m3-musl-requeue.log --libc musl` 退出 0：**musl static 107/107、dynamic 110/110，均 0 FAIL**。`pthread_cond_smasher` 和 `pthread_cancel_points` 在两套清单中均为 `Pass!`。原始 x0 使用独立 qcow2 覆盖层 `m3-musl-requeue-x0.qcow2`。

根目录 `make -s clean && make -s all` 退出 0，`file kernel-rv` 为 ELF64 RISC-V，`readelf -h` 的 Machine 为 RISC-V。首次双盘双核 QEMU 运行 `m3-regress.log` 在 OpenSBI 后无内核/组输出，容器 CPU 约 0.02%、日志和覆盖层连续数分钟不变化；手动停止该临时容器，**不计通过**。单盘单核定位 `m3-regress-single.log` 在 180 秒超时前进入两套 basic、Lua 和 BusyBox；QEMU 124、缺 x1 时 basic mount 报错，不能判为回归通过。重新以独立双盘覆盖层启动 `m3-regress-dual2.log`，已进入两套 basic、Lua 和 BusyBox；最终 QEMU 和核验器结果仍待完成。

双盘双核重试最终结果：`timeout 1500s qemu-system-riscv64 ... > docs/logs/m3-regress-dual2.log` 退出 0、主动关机；`python3 -B tools/verify-basic-runall.py docs/logs/m3-regress-dual2.log` 退出 0，musl/glibc basic 各 32 项、102/102，合计 204/204；`python3 -B tools/verify-m2.py docs/logs/m3-regress-dual2.log` 退出 0，BusyBox musl/glibc 各 55/55、Lua musl/glibc 各 9/9。x0/x1 均为独立 qcow2 覆盖层，`-smp 2`。此前停滞运行保留为失败尝试，不混入通过结论。

最终 glibc 清单：清洁构建 `EXTRA_CFLAGS="-DM3_GROUP_TEST -DM3_GLIBC_ONLY"` 退出 0；`timeout 900s qemu-system-riscv64 ... > docs/logs/m3-glibc-final.log` 退出 0；`python3 -B tools/verify-m3.py docs/logs/m3-glibc-final.log --libc glibc` 退出 **1**。静态 107/107 中 87 Pass、20 FAIL；动态 110/110 中 89 Pass、21 FAIL。动态线程取消三项输出 `libgcc_s.so.1 must be installed`；其它失败有 locale/格式化、`stat` 时间、`daemon_failure`、正则与超时项。失败名单由该核验器输出，原始日志保留。**M3 阶段门未通过。**最后再次执行根 `make -s clean && make -s all`、`file`、`readelf -h`、`git -c core.whitespace=cr-at-eol diff --check`，均退出 0；根 `kernel-rv` 已恢复默认 ELF64/RISC-V 产物。

## 2026-12-01 续作验证（glibc 修复与中文注释）

- `glibc` 修复后全清单（`EXTRA_CFLAGS="-DM3_GROUP_TEST -DM3_GLIBC_ONLY"`，日志 `docs/logs/m3-glibc-fix2.log`）：QEMU 退出 0，`python3 -B tools/verify-m3.py docs/logs/m3-glibc-fix2.log --libc glibc` 退出 1。static **89/107**（新增通过 `stat`、`pthread_cancel`），dynamic **90/110**（新增通过 `stat`）。动态取消三项仍报缺 `libgcc_s.so.1`，其余失败为 `libc-test` 的 musl 特定行为/UTF-8 locale 缺失。
- `musl` 修复后全清单回归（`EXTRA_CFLAGS="-DM3_GROUP_TEST -DM3_MUSL_ONLY"`，日志 `docs/logs/m3-musl-after-fix.log`）：QEMU 与 `verify-m3.py --libc musl` 均退出 0，static **107/107**、dynamic **110/110**（217/217 全通过）。
- 默认根构建双盘双核回归（`docs/logs/m3-regress-after-fix.log`）：`basic` 32 项（102/102）、`busybox-musl` 55/55、`lua-musl` 9/9 通过（`busybox-glibc` 阶段因单次 600s 超时窗口中断，未跑完）。

## 2026-12-01 M4 阶段验证记录（schedule 分支）

- `libcbench`（musl）：`tools/run-m4.sh libcbench musl 1 300`，日志 `docs/logs/m4-libcbench-musl-smp1.log`，退出 0（14s），全部基准有效输出，`b_stdio_putcgetc` 从 62.8s 优化至 1.2s（EXT4 块缓存命中 73,640 / 缺失 616）。
- `cyclictest`（musl）：`tools/run-m4.sh cyclictest musl 1 120`，日志 `docs/logs/m4-cyclictest-musl-smp1.log`，退出 0（32s），`NO_STRESS_P1`/`NO_STRESS_P8`/`STRESS_P1`/`STRESS_P8`（400 进程 `hackbench`）与 `kill hackbench` 全部 `success`。
- `netperf`（musl）：`tools/run-m4.sh netperf musl 1 120`，日志 `docs/logs/m4-netperf-musl-smp1.log`，退出 0（14s），`UDP_STREAM`/`TCP_STREAM`/`UDP_RR`(5620.70)/`TCP_RR`(5723.02)/`TCP_CRR`(3136.81) 5/5 `success`。
- `iperf`（musl）：`tools/run-m4.sh iperf musl 1 120`，日志 `docs/logs/m4-iperf-musl-smp1.log`，退出 0（24s），`BASIC_UDP`/`BASIC_TCP`/`PARALLEL_UDP`/`PARALLEL_TCP`/`REVERSE_UDP`/`REVERSE_TCP` 6/6 `success`。
- `iozone`（musl）：`tools/run-m4.sh iozone musl 1 300`，日志 `docs/logs/m4-iozone-musl-smp1.log`，退出 0（125s），4MiB 自动 13 列与 7 组 `-t 4` 多进程吞吐 8/8 完成，块缓存命中 1,635,741 / 缺失 7,524（99.54%）。
- `unixbench`（musl）：`docs/logs/m4-unixbench-musl-smp1.log`（180s 探测窗口），前 10 项均正常输出有效指标，后续项因脚本固定总时长（~390s）未跑完。
- `lmbench`（musl）：`docs/logs/m4-lmbench-musl-smp1.log`（180s 探测窗口），仅见 `Simple stat: 766.3750 microseconds`，待进一步排查。
- `-smp 8` 回归：`docs/logs/m4-basic-smp8.log` 双盘 `-smp 8` 退出 0，`basic` 官方 checker 32/32 项、102/102 断言通过；根 `make clean && make all` 退出 0，`kernel-rv` 为 ELF64 RISC-V 静态可执行文件。
