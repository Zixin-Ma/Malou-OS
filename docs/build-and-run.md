# RISC-V64 构建与运行

本页按比赛仓库内核版本 `575e39d` 复核，面向干净的 Linux 工作目录。默认入口为仓库根目录的 [Makefile](../Makefile)，源码清单见 [kernel/Makefile](../kernel/Makefile)。文档、验证程序和报告均不参与内核链接。

## 1　构建条件

| 用途 | 环境与输入 |
|---|---|
| 本轮编译 | Ubuntu 22.04（WSL 2），GNU Make、riscv64-linux-gnu-gcc 11.4.0、binutils、Python 3 |
| 运行 | QEMU 9.2.1 的 `qemu-system-riscv64`，virt，默认 BIOS，raw EXT4 测试盘 |
| 专项 | Bash、coreutils、e2fsprogs、宿主 C 编译器，RV64 静态 libc 开发包 |
| 数据复算 | Python 3.10 及以上，只使用标准库，无需测试盘、Docker 或交叉工具链 |

在 Ubuntu 上可安装基础依赖。QEMU 请使用比赛环境或独立安装的 9.2.1，安装后核对实际执行的版本。

```sh
sudo apt-get update
sudo apt-get install build-essential gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu \
  libc6-dev-riscv64-cross python3 e2fsprogs file
riscv64-linux-gnu-gcc --version
python3 --version
```

如使用容器，可用 `make docker-build DOCKER_IMAGE=本机已准备的镜像名` 在已安装工具链的镜像内构建。根 Makefile 中的默认镜像来自历史开发环境，请在运行前检查容器里的 QEMU 版本。早期报告出现过 10.0.2，本页运行配置为 9.2.1。

## 2　从源码生成内核

在项目根目录执行以下命令。仅构建 RV64 时可显式传入 `LA_CROSS=`。未指定时，Makefile 发现 LoongArch 交叉工具链还会生成另一架构的内核。

```sh
make -j8 all
file kernel-rv disk.img
riscv64-linux-gnu-readelf -h kernel-rv
```

检查根目录 `kernel-rv` 为静态 RISC-V ELF64，入口 `0x80200000`。辅助 FAT 盘 `disk.img` 由 [make-fat-image.py](../tools/make-fat-image.py) 生成。交叉工具链使用另一前缀时可传 `CROSS=路径/前缀-`。在单独工作副本内切换架构或参数，避免覆盖准备提交的产物。

## 3　测试盘与启动

从赛方测试资料取得 pre-20250615 的 RV64 镜像。解压到工作区外，保留只读原件。下表记录归档实验用盘，换盘时记录自己的散列和清单。

| 设备 | 角色 |
|---|---|
| x0 | 官方 raw EXT4，无分区表。归档 SHA-256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8` |
| x1 | 构建生成的辅助 FAT 盘，第二分区供挂载测试使用。无 x1 仍可启动，依赖辅助卷的用例要分开统计 |

设置 `FS` 和 `QEMU` 为本机文件路径。以下命令以单核、1 GiB 为对照配置。`-snapshot` 用于本地测试保护原盘，进程退出后写入不持久化。交付评测按平台实际参数启动。检查写回持久性应使用可丢弃的独立工作盘并去掉该选项。

```sh
export FS=/path/to/sdcard-rv.img
export QEMU=/path/to/qemu-system-riscv64
"$QEMU" --version
sha256sum "$FS"
SMP=1
"$QEMU" -machine virt -kernel kernel-rv -m 1G -nographic -smp "$SMP" -bios default \
  -drive "file=$FS,if=none,format=raw,id=x0" \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
  -drive file=disk.img,if=none,format=raw,id=x1 \
  -device virtio-blk-device,drive=x1,bus=virtio-mmio-bus.1 \
  -device virtio-net-device,netdev=net -netdev user,id=net \
  -rtc base=utc -no-reboot -snapshot >serial.log 2>qemu.stderr
echo "QEMU exit $?"
grep -a '#### OS COMP TEST GROUP' serial.log
```

另可用 `make qemu` 或 `make qemu-nox1`。这两个入口直接使用传入的磁盘文件，务必使用独立工作副本。仅运行内存专项时直接转到[内存验证](optimization/cow-and-lazy-allocation.md)，不用先跑全量。

## 4　判断结果

1. 核对预期的 musl、glibc 组名、先后顺序及 START / END，检查串口是否截断、是否主动关机。退出 0 不能单独证明用例通过。
2. 使用赛方对应版本的测试套件和评分脚本复核。`make test-basic` 和 [verify-basic-runall.py](../tools/verify-basic-runall.py) 依赖相对路径 `testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/` 下的官方 `run-all.sh` 和 `test_runner.py`。在独立验证目录只读挂载外部套件，保持原始文件不变。
3. 只对匹配的 basic 串口片段运行 `python3 -B tools/verify-basic-runall.py 日志路径`，核对每项结果和输出。LTP 按[逐项复算方法](optimization/ltp-optimization.md)分别统计开始数、解析数、断言和超时。
4. `tools/run-m4.sh` 依赖容器内 `/code/sdcard-rv.img`、`qemu-img` 和 `docs/logs/`。在单独副本建立日志目录，执行 `make test-m4 GROUP=netperf LIBC=musl SMP=1`。该脚本会清理并重建内核，使用 256 MiB。与本文 1 GiB 的实验分开分析。

<a id="shell"></a>

## 5　RV64 交互终端

在仓库根目录执行以下命令。通过 SSH 直接启动时请分配伪终端，例如使用 `ssh -t`。除第 1 节的工具外，宿主机需要 `debugfs` 和 `mke2fs`。

```sh
export FS=/path/to/sdcard-rv.img
make -s -j4 shell MEM=1G SMP=1
```

出现 `malou:/$` 后，在终端逐行输入命令。可以用退格键修改命令，用上箭头调出上一条命令。

```sh
uname -m
cd /tmp
echo hello > msg
cat msg | wc -c
cat
```

前三条命令会显示架构、切换目录并写入文件。管道输出 `6`，包含末尾换行。运行 `cat` 后键入一行文字并按回车，空行按 Ctrl-D 返回提示符。Ctrl-C 可中断前台命令。输入 `exit` 或在空提示符按 Ctrl-D 可关机。若来宾无响应，可用 QEMU 的 Ctrl-A 再按 X 强制退出。

### 构建与隔离

* `make shell-kernel` 仅生成 `kernel/build/riscv64-shell/kernel-rv` 及其独立对象文件。比赛入口 `make all`、`make qemu` 仍使用原来的内核和测试组发现流程。
* [启动脚本](../tools/run-shell.sh)只读提取官方盘中的 `/musl/busybox`，在临时目录构建 64 MiB EXT4 镜像。交互模式只挂载这份临时盘，使用 QEMU 快照。请将演示文件写入 `/tmp`，退出后不保留数据或命令历史。
* [串口终端](../kernel/syscall/terminal.c)支持单个控制台、行输入、非规范输入、回显、前台进程组及常用终端控制请求。非规范读取支持 `VMIN=0/1`、`VTIME=0`。初始终端大小为 80 列、24 行。未实现多终端、完整 POSIX 行规程或宿主窗口大小自动同步。
* 用户态运行的是镜像中的 BusyBox。可用 `busybox --list` 查看其小程序，使用 `busybox 命令 参数` 执行没有单独链接的命令。`uname` 显示内核提供的 Linux 兼容信息。

### 交互回归

安装 Python 3 的 `pexpect` 后，保留上述 `FS` 环境变量，在宿主机运行[串口测试](../tools/verification/test-shell.py)。它在伪终端里发送实际按键，验证历史命令、编辑、前台信号、管道、重定向和关机。该依赖仅用于自动验证。

```sh
python3 -B tools/verification/test-shell.py
SMP=2 SHELL_TEST_EOF=1 python3 -B tools/verification/test-shell.py
```

[返回资料导航](README.md) · [验证记录](evidence/README.md)
