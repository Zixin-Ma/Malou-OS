# 第一阶段 M0 需求追踪

> 早期记录 · `509340a` · [开发历程](../README.md)

来源与优先级：AGENTS.md §8 显式 M0 验收、§3 运行约束；SUBMISSION.md §2–6 提交门；testsuits-for-oskernel-pre-2025/README.md 总赛题。旧套件 README 要求同时产出 kernel-la，与本次用户及 AGENTS.md 指定的 RV64 当前目标冲突，选择只交付 kernel-rv。根 README.md 描述了当时不存在的文件，作为历史说明，不作为已实现证据。

| 要求/功能点 | 验收标准 | 测试/证据 | 代码模块 | 状态 |
|---|---|---|---|---|
| 根构建入口、RV ELF | `make all` 在根产出 `kernel-rv`；ELF64 RISC-V 可加载 | `docs/logs/build-m0.log`、`file`/`readelf` | `Makefile`, `kernel/Makefile`, `linker.ld` | PASS（容器工具链） |
| boot/S-mode/trap | OpenSBI 进入内核；异常有真实诊断并关机 | `serial-m0.log`、`serial-trap.log` | `boot.S`, `main.c` | PASS（QEMU 10.0.2） |
| 串口与真实时钟 | UART 有序输出；FDT timebase 和 `rdtime` 非伪造 | 四份串口日志、`verify-m0.py` | `main.c` | PASS（QEMU 10.0.2） |
| x0 只读块设备 | 无 x1 也识别官方盘；有 x1 不混淆 | `serial-m0.log`, `serial-dual-disk.log` | `virtio.c` | PASS（v1 实测；v2 未实测） |
| 无分区表 EXT4 | 直接读取超级块、inode/extent、目录 | `serial-m0.log`；无效盘 `serial-invalid-fs.log` | `ext4.c` | PASS（目标镜像布局） |
| 扫根目录 `*_testcode.sh` | 实际枚举，不用硬编码清单 | `serial-root-fixture.log` 显示根 1 项 | `ext4.c` | PASS（独立镜像） |
| musl/glibc 布局与 ELF | 真实入口与 RV64 ELF 头均可读 | `serial-m0.log` 显示 24 脚本、2 ELF | `ext4.c` | PASS（探测，不执行） |
| 主动关机、诊断不计分 | QEMU 自行退出；无伪造组标记 | 四种 QEMU 日志；退出码 0；`verify-m0.py` | `main.c` | PASS（QEMU 10.0.2） |
| 目标版本一致 | 用户最新要求 QEMU 10.0.2 | 指定容器内 `qemu-system-riscv64 --version` = 10.0.2 | 环境 | PASS |

当前 M0 的“读到 ELF”仅为 ELF 头探测，不表示 ELF 加载或执行；后者属于 M1。M0 的所有诊断均不算比赛通过用例。

## M1 增量追踪（尚未过门）

| 要求 | 当前实现 | 容器证据 | 状态 |
|---|---|---|---|
| 从 x0 读取真实 basic ELF | 路径查找、inode 文件读取、ELF/解释器装载 | `serial-m1-elf.log`、`serial-m1-basic-probe.log` | PARTIAL（仅直接单项） |
| 用户页和 ELF 段 | 帧分配、Sv39、VMA/懒分配、PT_LOAD 映射 | `serial-m1-vm.log`、`serial-m1-basic-probe.log` | PARTIAL（无 COW） |
| U-mode/syscall/FP | U-mode 探针、ecall、FP 保存、若干官方基本调用 | `serial-m1-user.log`、单项日志 | PARTIAL（单任务） |
| `basic/run-all.sh` 全部 32 项逐断言 | 尚无脚本运行器、可写 VFS、fork/wait、真实挂载 | 无全组通过日志 | NOT_STARTED |

| 要求/子操作 | 验收断言 | 测试日志与 checker | 代码模块 | 状态 |
|---|---|---|---|---|
| 基础只读文件 `openat/read/close/fstat` | 官方 `open/read/fstat` 分别 3/3、3/3、3/3 | `serial-m1-{open,read,fstat}.log`、同名 `checker-*.json` | `kernel/ext4.c`, `kernel/task.c` | PARTIAL：只读对象 |
| 当前目录 `getcwd` | 官方 2/2 | `serial-m1-getcwd.log`、checker | `kernel/task.c` | PARTIAL：仅现有目录 |
| EXT4 目录记录 `getdents64` | 官方 5/5 | `serial-m1-getdents.log`、checker | `kernel/ext4.c`, `kernel/task.c` | PARTIAL：只读目录 |
| 打开对象共享 `dup/dup3` | 官方 `dup` 2/2、`dup2` 2/2 | `serial-m1-{dup,dup2}.log`、checker | `kernel/task.c` | PARTIAL：单任务 |
| 真实定时等待 `nanosleep` | 官方 `sleep` 2/2，输出 `sleep success.` | `serial-m1-sleep.log`、checker | `kernel/task.c`, `kernel/user.S` | PARTIAL：单任务定时器 |
| 真实 CPU 计时 `times` | 官方 `times` 6/6；`sleep` 仍 2/2 | `serial-m1-times.log`、checker | `kernel/task.c`, `kernel/user.S` | PARTIAL：无子任务记账 |

重构后的现行代码路径与这些历史行的对应关系记录在 [HAL 重构](hal-refactor.md)。15 个已通过的直接单项在 QEMU 10.0.2 容器重新核对为 43/43；HAL 变更未提升完整 M1 `run-all.sh` 状态。

## M1 第 1 步追踪（2026-11-29）

来源：用户最新粘贴任务第 1 步、`AGENTS.md` §5/§8、`SUBMISSION.md` §4–5、官方 `basic/user/src/oscomp/run-all.sh`、`brk.c/getpid.c` 与对应 checker。当前用户指定 QEMU 10.0.2 容器，覆盖历史文档的 9.2.1 版本要求。

| 要求与功能点 | 验收/可观察量 | 测试与结果 | 代码模块 | 状态 |
|---|---|---|---|---|
| 用户 `exit/exit_group` 返回内核驱动 | 同一 QEMU 启动先 brk 后 getpid，各有真实 START/END，最后主动关机 | `serial-m1-serial.log`、`checker-m1-serial.json`，3/3 + 3/3；`verify-m1-serial.py` 退出 0 | `kernel/arch/riscv64/user.S`, `kernel/syscall/dispatch.c`, `kernel/proc/init.c` | PASS（串行开发专项） |
| 用户非页异常隔离 | U-mode cause 3 后下一真实程序仍运行 | `serial-m1-fault.log`、`checker-m1-fault.json`，后续 getpid 3/3 | 同上 | PASS（专项） |
| 用户资源回收 | 退出关闭 fd，切离页表再销毁 Mm；下一程序独立装载 | 同启双程序与故障专项成功；未做长期循环/泄漏计数 | `kernel/syscall/dispatch.c`, `kernel/arch/riscv64/mmu.c`, `kernel/mm/vm.c` | PARTIAL（单核串行） |
| 原有功能零退化 | 15 个既有直接单项逐断言不低于 43/43；U-mode/FP、M0 保持 | `checker-m1-step1-<name>.json` 共 43/43；`serial-m1-step1-probe.log`、`serial-m1-step1-standard.log` | HAL、MM、syscall、构建入口 | PASS（既有矩阵） |
| 完整 M1 basic 组 | 官方 32 程序、真实 mount 和逐断言全过 | 尚未运行完整 `run-all.sh` | 后续 VFS、进程、脚本驱动 | PARTIAL；不称 M1 完成 |

## M1 第 2 步追踪（2026-11-29）

来源：最新用户任务第 2 步，`AGENTS.md` §5/§8、`SYSCALLS.md` §3 与 §4、官方 `openat.c/mkdir_.c/unlink.c/mmap.c/munmap.c` 及同名 checker。官方 `mmap` 源码使用 `MAP_SHARED|PROT_WRITE`，因此按真实测例扩大了最低映射支持。写盘测试均在新的 qcow2 覆盖层上运行，原始 raw 镜像只读。

| 要求与功能点 | 验收/可观察量 | 测试与结果 | 代码模块 | 状态 |
|---|---|---|---|---|
| 创建/截断/读写普通文件 | `O_CREAT/O_WRONLY/O_RDWR/O_TRUNC`；关闭重开后字节、长度一致 | `serial-m1-step2-roundtrip2.log` 中 `vfs roundtrip ok`、exit 0；`fsck-m1-step2-roundtrip2.log` 无错误；两套 `openat` 各 4/4 | `kernel/syscall/dispatch.c`, `kernel/fs/ext4.c`, `kernel/drivers/virtio_blk.c` | PASS（目标镜像子集） |
| `mkdirat` | 新目录可按 `O_DIRECTORY` 打开；元数据可检查 | 两套 `mkdir` 各 3/3；`fsck-m1-step2-mkdir-fsck2.log` 无错误 | syscall、EXT4 目录/inode/bitmap | PASS（basic 路径） |
| `unlinkat` 与打开引用 | 名字删除后查找失败，旧 fd 仍能读，最后回收 | 两套 `unlink` 各 2/2；往返探针；`fsck-m1-step2-unlink-fsck2.log` 无错误 | syscall、EXT4 目录/inode/收尾 | PASS（basic 路径） |
| 文件 `mmap`/`munmap` | 写入内容可映射读取；私有修改不写回；共享修改在解除后可重开读取；真正解除 VMA/PTE | 两套 `mmap` 各 3/3、`munmap` 各 4/4；`serial-m1-step2-mapping-modes.log`；`fsck-m1-step2-mapping-modes.log` 无错误 | `kernel/mm/vm.c`, syscall、EXT4 | PASS（basic/映射模式专项）；通用缓存一致性 PARTIAL |
| 旧通过项无退化 | 第 1 步双程序及此前 15 项 43/43 | `serial-m1-step2-serial-regress.log`、`checker-m1-step2-regress-<name>.json`；标准 M0 日志 | HAL、MM、syscall、FS | PASS（现有矩阵） |
| 完整 M1 basic 组 | 32 个程序逐断言、真实 mount | 未运行全组；第 3/4 步尚缺 | 进程、管道、驱动 | PARTIAL |

## M1 第 3 步追踪（2026-11-29）

来源：用户最新粘贴任务第 3 步、`SYSCALLS.md` 的进程与 IPC 条目、只读官方 `basic/user/src/oscomp/{fork,wait,waitpid,clone,exit,yield,pipe,execve}.c` 及对应 checker。当前用户指定的容器和 QEMU 10.0.2 优先于根历史文档的 9.2.1。每项均为真实官方 ELF，独立覆盖层，checker JSON 逐断言验证。

| 要求与功能点 | 验收量与测试 | 代码模块 | 状态 |
|---|---|---|---|
| fork/clone 的独立任务帧、栈和地址空间 | `fork` 3/3、`clone` 4/4，glibc/musl 各一轮；`step3-final-<libc>-<case>.{log,json}` | `kernel/arch/riscv64/user.S`, `trap.c`, `kernel/mm/vm.c`, `kernel/syscall/dispatch.c` | PASS（官方用法）；复杂 clone 标志专项未覆盖 |
| wait/waitpid、退出状态、任务回收 | `wait` 4/4、`waitpid` 4/4、`exit` 2/2，各两套 | syscall 调度/任务状态 | PASS（官方用法） |
| 管道端点、阻塞、EOF | `pipe` 4/4，各两套，真实父子读写与 EOF | syscall 文件对象/环形缓冲 | PASS（官方用法）；满缓冲压力未覆盖 |
| `execve` ELF 与 argv/envp/auxv 替换 | `execve` 3/3，各两套，实际运行 `test_echo` | `kernel/proc/exec.c`, syscall、MM | PASS（官方用法）；共享 Mm 复杂执行未覆盖 |
| `sched_yield` 让多个子任务轮流运行 | `yield` 4/4，各两套 | syscall 调度器、HAL 返回路径 | PASS（官方用法） |
| 稀疏 ELF 块读取 | 首次 clone 装载前失败；修复后 `clone` 4/4，各两套 | `kernel/fs/ext4.c` | PASS（目标镜像） |
| 旧 M0/M1 无退化 | 标准 `make clean && make all`、ELF64、M0 11 项 PASS；第 2 步五项两套各 16/16 | 根构建、FS/MM/HAL/syscall | PASS（已复测矩阵） |
| 完整 basic 组与合并主分支 | 尚未执行 `run-all.sh`，第 4 步未开始 | 后续组驱动 | PARTIAL，不合并 |

## M1 第 4 步追踪（2026-11-29）

来源：用户最新粘贴任务第 4 步、根 `AGENTS.md` §3/§8、`SUBMISSION.md` §2–5、只读镜像中的 `/musl/basic_testcode.sh`、`/glibc/basic_testcode.sh` 与两份 `/basic/run-all.sh`，官方 `test_runner.py`。镜像实际脚本各列 32 项；组名分别为 `basic-musl` 和 `basic-glibc`。本次实际 QEMU 为 10.0.2，根文档的 9.2.1 尚未复测。

| 要求与功能点 | 可观察验收 | 代码/脚本 | 状态 |
|---|---|---|---|
| 从扫描结果驱动，不写死测例清单 | `ext4_probe` 目录记录 → 真实 `basic_testcode.sh` → `run-all.sh` 的 32 名；顺序与实际脚本一致 | `kernel/fs/ext4.c`, `kernel/proc/group.c` | PASS，`step4-final.log`、`verify-basic-runall.py` |
| 真实组标记、串行执行与日志隔离 | 两组各一对真实脚本标记、各 32 个 Testing/START/END；内核诊断串不在评分输出；下一个顶层任务等待前一任务及子任务收尾 | 组驱动、`kernel/lib/log.c`、任务调度 | PASS，`step4-final.log`；`rg` 公共诊断 0 命中 |
| x0 官方 EXT4 与 x1 真实 FAT16 | x1 MBR 第 2 分区、BPB/FAT 验证；mount/umount 返回真实 0；无 x1 返回 `-ENODEV`；两盘 fsck 退出 0 | `kernel/drivers/virtio_blk.c`, `kernel/fs/fat.c`, `kernel/syscall/dispatch.c`, `tools/make-fat-image.py` | PASS（basic 用法）；FAT 完整文件操作未覆盖 |
| `basic` 两组逐条断言 | 官方 checker 各自 32 项、102/102；合计 64 项、204/204，所有 `res=true`、`all>0` | `tools/verify-basic-runall.py` 只提取原始组片段并运行官方 checker | PASS，`step4-final-basic-{musl,glibc}.json` |
| 根构建、主动关机与原 M0 | `make clean; make all` ELF64；QEMU 在超时前主动退出码 0；M0 11 项 PASS；x0 无 x1 仍运行两组 | 根/内层 Makefile、HAL、组驱动 | PASS；9.2.1 未验证 |
| 合并主分支 | 第 4 步报告后按用户逐步确认规则暂停 | Git `basic` 分支 | 待后续确认 |

## M2 追踪（dynamic 分支，进行中）

来源：`AGENTS.md` §8 M2 行与 §9–10、`SYSCALLS.md` 相关入口、只读 `testsuits-for-oskernel-pre-2025/scripts/busybox/busybox_testcode.sh`、`busybox_cmd.txt`、`scripts/lua/lua_testcode.sh`、`test.sh`，以及实际官方镜像 `/musl`、`/glibc` 的同名入口。用户指定 QEMU 10.0.2 容器为本轮判定环境。

| 要求 → 功能点 | 验收标准 → 测试用例/命令 | 代码模块 | 状态 |
|---|---|---|---|
| 静态程序与脚本执行 → ELF 重叠页、shebang argv、实际 BusyBox shell | 四组真实 START/END，Lua 九项与 BusyBox 每条 success；`verify-m2.py` 不允许 fail | `kernel/proc/{elf,exec,group}.c`、`kernel/syscall/dispatch.c`、RV HAL MMU | PASS：`m2-final.log`，BusyBox 两套各 55/55、Lua 两套各 9/9；QEMU/checker 0 |
| BusyBox 文件与重定向 → open 最低 fd、fcntl、readv/writev、pipe/ppoll、rename、utimensat | 官方 `busybox_cmd.txt` 每条 status success；独立 fixture 的 df/dmesg/touch/mv/rmdir status 0 | `kernel/syscall/dispatch.c`、`kernel/fs/ext4.c` | PASS（官方脚本使用的子集）；`m2-final.log` 两套各 55/55，通用 ppoll 超时/多对象仍未覆盖 |
| proc/dev → mounts/meminfo/pid、null/RTC、statfs/sysinfo/syslog | `df/ps/free/hwclock/dmesg` 实际输出与 status；`m2-fixture-proc-d.log` 中 free/ps/hwclock/which status 0 | syscall 路径与 fd、`kernel/fs/ext4.c`、`kernel/mm/vm.c`、HAL RTC | PARTIAL；节点子集已测，广义 proc/dev 未测 |
| 信号与等待 → SIGTERM、disposition/mask、定时睡眠 | 官方后台 sleep+kill 应返回 success；`m2-fixture-signal-e.log` status 0 | `kernel/syscall/dispatch.c`、HAL timer/trap | PARTIAL；用户处理函数信号帧、sigreturn 未实现 |
| COW → fork 共享私有页，用户写和 copyout 均隔离 | `m2-cow-probe.c` 父子全局/匿名映射/clock_gettime copyout，`-smp 2` 输出 PASS、status 0；M1 无回归 | `kernel/mm/vm.c`、HAL MMU、`kernel/syscall/dispatch.c` | PASS（专项及既有回归）；跨核 TLB shootdown 未测 |
| 既有 M1 不退化，默认构建同启 M2 | 根 `make clean && make all` 生成 ELF64/RISC-V；双盘 `-smp 2` 官方 basic 各 32 项 102/102，同时 M2 两套 BusyBox 55/55、Lua 9/9；QEMU 与两 checker 0 | 根/内层 Makefile、`kernel/proc/init.c`、全内核、`tools/verify-basic-runall.py`、`tools/verify-m2.py` | PASS：`m2-default.log`，基本断言 204/204；四个 M2 组全部 success |
## M3 需求追踪（进行中）

来源：根 `AGENTS.md` 第 8、10 节；根 `SYSCALLS.md` clone/futex/网络契约；官方只读 `testsuits-for-oskernel-pre-2025/libc-test/{static,dynamic}.txt` 与目标镜像 `/musl`、`/glibc` 的 `run-*.sh`、`libctest_testcode.sh`。用户指定容器内 QEMU 10.0.2 优先于 AGENTS.md 中旧版本号。

| 要求 | 功能/验收项 | 测试用例或命令 | 代码模块 | 当前状态 |
|---|---|---|---|---|
| 真实清单执行 | 两套 libc 各 107 静态、110 动态，逐项 START/END/Pass，组标记完整 | `python3 -B tools/verify-m3.py <log>`；官方 `run-static.sh`、`run-dynamic.sh` | `kernel/proc/group.c`、`tools/verify-m3.py` | PARTIAL：musl static 107/107、dynamic 110/110，QEMU/核验器 0；最终 glibc static 87/107、dynamic 89/110，QEMU 0、核验器 1 |
| 动态装载/TLS | musl/glibc 动态 ELF、PT_INTERP、`dlopen`、TLS 用例 | `dynamic.txt` 中 `dlopen`、`tls_*` | `kernel/proc/exec.c`、`kernel/mm/vm.c`、`kernel/syscall/dispatch.c` | PARTIAL：musl 动态的 `dlopen` 与 `tls_*` Pass；glibc `MAP_DENYWRITE` 修正后动态清单已跑 110/110，相关装载/TLS 用例 Pass，但全组 21 FAIL |
| 文件与资源语义 | `/tmp`、`pread`、`lseek`、`/dev/zero`、rlimit、`utime` | `fflush_exit`、`syscall_sign_extend`、`rlimit_open_files`、`utime` 等 | `kernel/proc/group.c`、`kernel/fs/ext4.c`、`kernel/syscall/dispatch.c` | PARTIAL：musl 两套完整清单中相关用例 Pass；glibc 尚未完整验证 |
| pthread/条件等待/robust | clone 共享状态、futex、取消信号、robust owner-died | `pthread_*`、`sem_init`、`tls_*`；`m3-musl-requeue.log` | `kernel/syscall/dispatch.c`、`kernel/arch/riscv64/trap.c` | PARTIAL：musl 两套清单全部 Pass，含条件变量、取消点及 robust；glibc robust 单项 Pass，取消单项仍超时 |
| 最小网络 | `socket.c` 的 UDP 回环、端口 0、TCP 建连/accept、socket flags | 官方 `socket` 单项、完整清单 | `kernel/syscall/dispatch.c` | PARTIAL：`m3-futex-static.log`、`m3-futex-dynamic.log` 的 musl `socket` 均 Pass；glibc 待完整验证 |
| 零退化 | M1 basic 及 M2 BusyBox/Lua 保持通过 | 根 `make clean && make all`、双盘双核 QEMU、`verify-basic-runall.py`、`verify-m2.py` | 全内核 | PASS：`m3-regress-dual2.log`，basic 204/204、BusyBox 各 55/55、Lua 各 9/9；本轮未重跑 COW 独立专项 |
