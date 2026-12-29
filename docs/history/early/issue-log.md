# M0 问题记录

> 早期记录 · `509340a` · [开发历程](../README.md)

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-01 | 开始盘点时根 README.md 称已有 `kernel/`、Makefile、`docs/`、`tools/run-qemu.sh`，但目录实际不存在；不是可运行内核。 | 新建最小 M0 内核及根构建入口；`make all` 退出 0，RV ELF 可读。未改原 README 或规范。 | README 的旧叙述仍不准确，后续维护时更新需先确认其资料属性。 |
| I-02 | 首次 QEMU 日志为 `x0 virtio-blk not found`；驱动只接受 virtio-mmio v2，容器 QEMU 的 bus.0 实际是 v1。 | 加 v1 legacy 队列，同时保留 v2 路径；同镜像读出 24 个入口。 | v2 路径尚未实际运行；目标 9.2.1 需复测。 |
| I-03 | 官方镜像根目录只有 musl/glibc，根层扫描结果为 0。 | 保留必须的根层扫描，并额外枚举真实子树；独立 EXT4 根层样本读出 1 个脚本。 | 子目录只识别本镜像已证实的 musl/glibc，不泛化任意递归布局。 |
| I-04 | 初次 trap 专项 30 秒超时；`trap_handler` 符号为 `0x8020037e`，仅 2 字节对齐，写入 `stvec` 后低位被解释为模式位。 | 强制 4 字节对齐；再次注入 `ebreak`，日志为 `scause=3`，QEMU 主动退出 0。 | 其他 trap 类型未逐一注入。 |
| I-05 | 无效 EXT4 镜像时 QEMU 仍以 0 退出，单看宿主退出码会误报成功。 | 内核打印 `x0 EXT4 magic missing` 和 `M0 FAIL`；`verify-m0.py --expect-fail` 依据诊断判定。 | 后续有用户态失败码时需独立汇总，不可用 QEMU 退出码代替测试结果。 |
| I-06 | 已准备容器的 QEMU 为 10.0.2，比赛要求 9.2.1。 | 在 10.0.2 完成开发回归；尝试拉取套件 Makefile 指定的 `docker.educg.net/cg/os-contest:20250624`，下载层后长期无进度，并行 `docker image inspect` 返回 daemon 500，随后 `docker images` 无响应，已终止这些命令。 | 9.2.1 验收未运行，目标版本结论为 BLOCKED；Docker daemon/镜像需恢复后复测。 |

所有问题均由原始日志或命令输出支持；未将 M0 诊断当成评分通过。

## M1 新发现

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-07 | 当前官方镜像中两套 basic `brk` 均为动态 PIE，带 `/lib/ld-linux-riscv64-lp64d.so.1`；旧 M1 表称“静态 exec”。 | 按镜像实际产物优先，新增 ELF/解释器装载与 auxv；直接执行 `brk` 官方 ELF，checker 3/3。 | 当前仅按开发宏运行单项，尚无完整脚本/execve；不能计 M1 组通过。 |
| I-08 | 首次 Sv39 专项只输出 `M0 FAIL`；`_kernel_end` 位于 `.sbss` 全局变量之前，帧分配覆盖日志长度。 | 链接脚本显式纳入 `.sbss/.sdata`；`nm` 核对 `_kernel_end` 在所有全局变量后，Sv39 专项正常退出。 | 后续新增链接节仍需检查 `_kernel_end` 与 LOAD 段。 |
| I-09 | Git 原忽略规则只跟踪 `kernel/`，合并后缺根 Makefile、工具和文档。 | 最小修正 `.gitignore`，继续忽略镜像、对象与原始日志；`git status` 核对预期文件。 | 新文件仍需正确暂存与提交。 |
| I-10 | 目标 x0 是只读 EXT4，而 basic 的 create/write/mmap、mkdir/unlink 与 mount 要求真实可写对象；单纯增加只读 fd 会导致这些项失败。 | 先让已有文件 `open/read/fstat/getdents` 真实访问 x0，写入请求返回 `-EROFS`；对应直接测例逐断言通过。 | 需要可写 VFS/设备、辅助 FAT 卷与真实 mount，不能以伪成功替代。 |
| I-11 | `sleep` 的 libc 包装调用 `nanosleep`；立即返回会让实际时间断言失败，忙等违反阶段约束。 | 设置真实 OpenSBI TIME deadline，启用 STIE 并 `wfi`，官方直接测例 checker 2/2，QEMU 退出 0。 | 目前无信号中断、取消和多任务 timer 队列。 |
| I-12 | `times` 不能只按 wall-clock 返回假 CPU 使用量。 | 在用户 trap 边界累计实际运行 tick，并排除 `nanosleep` 等待；官方 `times` 6/6，`sleep` 回归 2/2。 | 引入多任务后需按每个 task 记账并归集子进程。 |

## HAL 重构

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-13 | `M1_USER_TEST` 自带探针仍期待 PID=1，但当前 `user_set_mm` 创建的测试任务 PID=2；原始专项日志早于该 PID 调整。 | 只把探针期望改为 2，不改变 syscall；修正后 `user ok`、退出码 0，官方 getpid 单项仍 3/3。 | 无业务行为变更；后续探针应依据任务初始化契约同步更新。 |
| I-14 | 公共 MM、syscall 与驱动含 CSR/Sv39 PTE、寄存器槽位和直接 MMIO，架构依赖散布。 | 将硬件操作归入 RV64 HAL；公共目录 grep 无相关直访，标准构建/M0/15 个 basic 单项回归通过。 | 目前仅 RV64 实现，HAL 的 SMP、clone 与信号场景尚未实测。 |

## M1 第 1 步（2026-11-29）

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-15 | `exit/exit_group` 与用户异常直接调用 `shutdown`，因此同一次启动只能运行一个程序；用户异常还会结束整个内核。 | 新增 RV64 HAL 用户返回路径，任务退出关闭 fd，驱动切回内核页表并销毁 Mm。单次 QEMU 连续运行官方 brk/getpid，各 3/3；U-mode `ebreak` cause 3 后仍运行 getpid 3/3。 | 仅一个 hart、一次一个用户任务；后续并发需每任务上下文和父子生命周期。 |
| I-16 | 首次强制构建的链接输出出现未定义 `memcpy/memset`；新 `char path[64]` 局部初始化被编译器展开为 libc 调用。首次容器命令最后执行 `file`，使整体退出码为 0，不能据此声称构建成功。 | 改用已有 `kmemcpy` 显式组装路径，并在后续容器命令启用 `set -e`。重编退出 0、`file/readelf` 显示 ELF64 RISC-V。 | 后续构建命令仍须保留失败即停止，不能只看最终一条命令的退出码。 |
| I-17 | 内核日志缓冲在关机时才冲出，串行运行时真实用户输出排在内核“开始”诊断前；M1 开发构建仍输出“no tests executed”。 | 程序边界冲刷诊断，M1 专项输出真实的 execution complete/failed；日志中开始→用户 START/END→结束顺序由 `verify-m1-serial.py` 验证。 | 正式评分组尚未运行；未来需保持内核诊断与用户 stdout 隔离。 |
| I-18 | 初次 `docker image inspect` 无法连接 daemon；启动本机 Docker Desktop 后默认沙箱访问管道仍被拒。 | 对指定 daemon 请求受控提升权限；在目标 `zhouzhouyi/os-contest:20260510` 实测 QEMU 10.0.2、构建与回归。 | 根规范仍写 9.2.1，按当前用户指定 10.0.2；完整 M1 尚未通过。 |

## M1 第 2 步（2026-11-29）

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-19 | 初次写文件覆盖层的 `e2fsck -fn` 报组 16 的 unused inode count 不正确，新 inode 被视为未使用，连带位图差异。 | 分配/回收 inode 时按位图最高已用位置更新 `bg_itable_unused` 和组描述符校验和；新覆盖层上的 glibc 文件创建、目录创建、unlink 清理和 musl mmap 均通过只读 fsck。初始失败日志 `fsck-m1-step2-mmap.log` 保留。 | 当前只覆盖已核实布局；写入无 journal 事务。 |
| I-20 | musl `openat` 首次专项在 `exec_prepare` 前失败；ELF 明确请求 `/lib/ld-linux-riscv64-lp64d.so.1`，但 `/musl/lib` 无该文件，实际文件在 `/glibc/lib`。 | 将解释器根目录从程序逻辑根分离为显式装载参数；不改测例和 syscall ABI。重新运行 musl `openat` 4/4，其余四项也全过。初始失败日志 `serial-m1-step2-final-musl-openat.log` 保留。 | 完整组驱动需按实际镜像选择解释器/库路径；不能据此宣称所有 musl 程序已运行。 |
| I-21 | 官方 `mmap/munmap` 实际要求 `MAP_SHARED|PROT_WRITE`，超出只读/私有映射的最低描述。 | 支持文件 VMA 和共享映射在 `munmap`/退出时写回；两套官方用例各 3/3、4/4；U-mode 探针修改映射后重开读到修改字节。 | 无统一页缓存；映射与并发 fd 写入仍可能失去即时一致性。 |
| I-22 | 官方 raw EXT4 是原始资料；直接运行写盘测例会改动它。 | 每次写盘测试新建 qcow2 覆盖层，raw 盘仅作 backing；只读 `e2fsck -fn` 在临时转换后的镜像上执行。 | 当前 EXT4 写入路径不保证断电/崩溃恢复，也不覆盖复杂 extent/目录布局。 |

## M1 第 3 步（2026-11-29）

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-23 | 首次运行 checker 用了不存在的 `testsuits-for-oskernel/basic/test_runner.py`；目录实际为 `testsuits-for-oskernel-pre-2025/basic/user/src/oscomp/test_runner.py`。 | 改用目录内实际脚本；`fork` 3/3，后续所有专项均按真实路径检查 JSON。首次错误命令退出 1，未计入通过。 | 测例目录保持只读。 |
| I-24 | `clone` 首次 QEMU 在 ELF 装载前退出失败；镜像中该 ELF 的第 3 个逻辑块为合法稀疏空洞，旧 EXT4 读取将其当作损坏。 | 区分空洞与无效 extent，普通文件空洞零填充；新覆盖层重测 `clone` 4/4，glibc/musl 最终各 4/4。 | 通用 extent 树写入与崩溃恢复仍未实现。 |
| I-25 | 旧单任务 trap 返回路径不能切换父子进程，wait/pipe 无可阻塞对象。 | 每任务独立内核栈和陷入帧，协作调度、zombie 等待、管道端点及唤醒；官方 8 项两套共 56/56。 | 仅单 hart，固定任务/管道容量；满缓冲、线程组信号和嵌套共享 Mm exec 未单独压测。 |
| I-26 | 共享 Mm 的根任务执行新映像，或子任务自身 Mm 池槽仍被共享时，直接覆盖会使其他任务持有悬空页表。 | 此场景 `execve` 返回 `-EBUSY`，保留旧映像；普通官方 `execve` 两套各 3/3。 | 需后续 Mm 引用管理和独立池分配以完整支持共享 Mm exec。 |

## M1 第 4 步（2026-11-29）

| 编号 | 现象与根因 | 解决/验证 | 遗留风险 |
|---|---|---|---|
| I-27 | 首次组驱动构建链接报未定义 `memset`；freestanding 编译器把局部标记数组初始化展开为 libc 调用。 | 标记工作区改为静态缓冲并显式 `kmemcpy`；重编退出 0。失败构建未计入通过。 | 新增局部大对象初始化仍须检查隐式 libc 调用。 |
| I-28 | 首次单盘整组 `mount` 返回 `-ENOSYS` 后用户断言提前终止，缺失 END；官方 checker 将随后 `munmap` 输出归入 mount，造成 mount 2/5、munmap 0/4、umount 0/5。 | 先核实其余测例实际运行，再由源码生成 x1 FAT16，真实验证 MBR/BPB/FAT 和挂载表；最终双盘 mount/umount 通过，munmap 恢复 4/4，两组各 102/102。初始失败 `step4-runall-a.{log,json}` 保留。 | 无 x1 时这些用例按真实错误失败，其他组仍执行；FAT 文件读写未实现。 |
| I-29 | 第一次生成的辅助卷 boot label 没有对应根目录卷标项；`fsck.fat -n` 提示移除标签。 | 保留原生成盘到 `docs/logs/step4-disk-before-label-fix.img`，生成器补充一致的 FAT 卷标目录项；重新生成后 `fsck.fat -n` 退出 0，无修复提示。 | 生成器只覆盖当前受控 8 MiB FAT16 格式。 |
| I-30 | 官方 checker 对同名测例的第二组覆盖第一组结果，直接对双组日志运行只能证明最后一组。 | `verify-basic-runall.py` 检查原始标记与顺序、原样截出每组日志并分别调用官方 checker；musl/glibc 各 32 项 102/102。 | 原始完整日志与派生组片段都需保留以复核。 |

## M2 当前问题（dynamic）

| 编号 | 现象与根因 | 解决与实际验证 | 遗留风险 |
|---|---|---|---|
| I-31 | 静态 BusyBox 无 PT_INTERP，ELF 两个 PT_LOAD 共页；低地址 RTC 主管映射与合法用户 ELF `0x101000` 冲突。 | 静态入口直用主 ELF，段页权限合并，RTC 改高 Sv39 别名；`m2-probe-i.log` 已进入真实脚本。 | 重叠页权限为并集，后续须评估 W^X 取舍。 |
| I-32 | musl BusyBox `openat` 带 O_LARGEFILE 被拒；glibc 在 `mprotect`、`fcntl(F_DUPFD_CLOEXEC)` 失败后退出。 | 增加标志、VMA/PTE 权限与 fcntl 子命令；`m2-probe-i.log` 真实四组标记出现。 | `mprotect` 复杂并发和完整 fcntl 锁未覆盖。 |
| I-33 | Lua `./test.sh` 为 shebang 脚本，原 exec 仅 ELF，九项报 Exec format error。 | 解析 `#!` 并组装解释器 argv；`m2-lua-only.log` 两套 9/9。 | 解释器路径目前有官方布局 `/bin/busybox` 到套件根 BusyBox 的兼容映射。 |
| I-34 | BusyBox 命令列表由 `cat ... | while read` 驱动，`ppoll(73)` 未实现造成只有组标记。 | 管道就绪/EOF 唤醒后 `m2-busybox-new.log` 出现逐项真实 success。 | 超时/多对象 ppoll 与信号中断尚不完整。 |
| I-35 | BusyBox `df/dmesg/free/ps/hwclock/touch/mv/which` 缺少对应内核对象；`free` 仅解析 MemAvailable 而总量为 0。 | 从真实 EXT4 超级块、帧池、RTC 与任务表填充 statfs/syslog/sysinfo/proc/dev；独立 fixture 的 df/dmesg/touch/mv/rmdir/free/ps/hwclock/which status 0。 | 虚拟节点种类与链接语义仍为当前阶段子集。 |
| I-36 | 后台 shell 关闭 fd0 后，`openat(/dev/null)` 固定从 3 分配；之后 `sleep` 同步占用内核，kill 时进程已退出。 | open 改为最低空闲 fd，nanosleep 改为可调度定时等待；`m2-fixture-signal-e.log` 的 kill status 0。 | 信号处理函数、sigreturn、可中断 ppoll 等仍未实现。 |
| I-37 | 首次 COW 专项退出 6，子进程实际退出 3；静态 glibc 的 gettimeofday 包装改用 clock_gettime，内核未实现。 | 根据 trace 实现真实 RTC/单调 clock_gettime 与 copyout；`m2-fixture-cow-c.log` 全局/匿名映射/copyout PASS。 | SMP shootdown 尚未实现；不能将两核 QEMU 的单 hart 实际执行当跨核并发。 |
| I-38 | 单盘 M1 回归的 mount 缺少 x1 FAT 卷，官方 checker 32/31；不是 COW 回归。 | 按标准附加源码生成 x1 盘；最终 `m2-default.log` 双盘双核同启 basic 两套 102/102 与 M2 四组全部通过。 | 无此项遗留；缺 x1 时 mount 仍按真实 `-ENODEV` 返回。 |
| I-39 | glibc BusyBox 的 `du/ls/find` 用 `O_NONBLOCK|O_DIRECTORY|O_CLOEXEC` 打开目录，原 `openat` 将 `O_NONBLOCK` 判为无效。 | 接受该文件状态标志；`m2-glibc-quiet.log` 55/55，`m2-final.log` 与默认 `m2-default.log` 的两套 BusyBox 均各 55/55，QEMU/checker 0。 | 目录遍历覆盖约 1.4 GB LTP 树，整组耗时数分钟；尚未优化目录缓存。 |
| I-40 | 默认构建增加 M2 后，旧 `verify-basic-runall.py` 对含 Lua/BusyBox 组的完整日志报 `unexpected group names`；运行中日志还会报 `unterminated group`。 | 校验器仍先验证所有组标记成对，再只抽取 `basic-musl/basic-glibc` 并逐条调用官方 checker；旧 `m2-m1-dual.log` 回归 204/204，最终 `m2-default.log` 也 204/204。完整日志结束后才运行校验。 | 无此项遗留；其他组由 `verify-m2.py` 独立逐项校验。 |
## M3 开发问题（2026-11-30）

| 现象 | 根因 | 已处理与验证 | 遗留风险 |
|---|---|---|---|
| `libctest_testcode.sh` 内直接运行 `./run-static.sh`/`./run-dynamic.sh` 报 not found | 官方镜像中的两个 run 脚本没有 shebang | 组驱动从真实入口发现脚本，再让 BusyBox `sh` 解释原脚本；`m3-pread-zero.log` 已出现 107/107 静态项 | 仍须完整四矩阵验证 |
| 大量用例报 `sigtimedwait Function not implemented` | `runtest.exe` fork 后阻塞 SIGCHLD 并以 `rt_sigtimedwait` 等待 | 实现 SIGCHLD pending/wakeup/timeout 后 `m3-core-static.log` 得 93/107，证明逐项真实执行 | 通用信号投递和 sigreturn 尚缺 |
| musl 动态 ELF 报 Exec format error，`dlopen` 报 Invalid argument | PT_INTERP 路径与镜像文件名不符；MM 拒绝 `MAP_FIXED` | 加 musl libc.so 解释器回退及固定地址文件映射；`m3-fixed-dynamic.log` 中 `dlopen` Pass | 固定映射重叠和失败回滚需压力验证 |
| `fflush_exit`、`syscall_sign_extend`、`utime` 失败 | 缺 `pread`、`/dev/zero`；`utimensat` 以路径更新已 unlink 的 tmpfile，且 EXT4 epoch 高位未读写 | `m3-pread-zero.log` 静态 95/107，前两项转通过；`m3-futex-static.log` 中 `utime` Pass | 纳秒精度与其他 inode 格式未覆盖 |
| `pthread_create` 返回 EAGAIN | 真实 musl clone flags `0x7d0f00` 含已废弃的 `CLONE_DETACHED`；clone 原拒绝该位 | `m3-clone-trace.log` 捕获 flags；允许此无效位，并实现共享 FS/fd 表及基本 futex | 取消信号和 robust 尚未实现 |
| 线程版完整静态清单停在 `pthread_cancel`，QEMU timeout 124 | `pthread_cancel` 使用尚不支持的线程信号，测试进程留下等待线程；旧 exit_group/kill 仅结束单 task | 补线程组清理；`m3-group-exit-static.log` 正在复测 | 若仍超时须继续跟踪 signal/wait 状态；不得声称清单通过 |
| 切换 `EXTRA_CFLAGS` 后日志仍运行上一测试模式 | Makefile 不把命令行 CFLAGS 作为对象依赖 | 每次切换模式先 `make -C kernel clean`，并检查日志 `entry-static`/`entry-dynamic` | 测试命令必须保留 clean 步骤 |
| socket 用例原报 ENOSYS | 无网络 syscall/对象 | 增加 AF_INET 回环 UDP/TCP 最小对象；`m3-socket-probe.log` 官方静态单项 Pass，QEMU 退出 0 | 仅目标单项覆盖；完整数据流/阻塞/poll/外网未实现 |
| robust pshared 偶发超时，`pthread_mutex_timedlock` 收不到 owner-died 唤醒 | `sys_futex` 对 WAIT/WAKE 不使用的第 5 个参数也检查为零；musl 的 WAKE 带非零寄存器值，内核误回 `ENOSYS`，诊断日志记录 word 已变为 `0x40000000` 却未唤醒 | 对当前支持的 WAIT/WAKE 忽略该参数；`m3-robust-confirm.log` 官方单项 Pass、QEMU 0；随后 musl 静态 106/107、动态 109/110 | 尚需更多 futex 操作、跨地址空间共享键及双核验证 |
| futex 实时绝对等待偶发错误超时 | `CLOCK_REALTIME` 从纳秒转 ticks 时先截成整秒 | 保留纳秒余量换算；构建 0，robust 单项 Pass | 单独未证明该修正解决任何一项失败；大时间值和非 10 MHz 频率待验证 |
| musl `pthread_cancel_points` 最后的 `shm_open` 场景失败 | `m3-cancel-open.log` 证实 `openat("/dev/shm/testshm", flags=0xa8842)` 被误回 `-EINVAL`：`O_NOFOLLOW` 漏于白名单；镜像的 libc 根目录也没有 `/dev/shm`。先前的信号时序日志不足以单独解释失败 | 接受 `O_NOFOLLOW`，对符号链接返回 `ELOOP`；M3 运行前用真实 BusyBox 在测试根建立 `/dev/shm`，不改原始 raw 镜像；`m3-cancel-shm.log` 同一官方聚焦用例 `Pass!`、`openat` 返回 fd 3、QEMU 0 | 仍需无诊断宏的完整 musl static/dynamic 清单及 glibc 聚焦复测；其它 shm 文件系统属性未验证 |
| glibc M3 组启动前失败 | `/glibc/busybox mkdir -p /tmp` 在自行 `mprotect(0x1df000,0x8000,READ)` 后写 `0x1e65b8`，故障 PC `0xd084e`；M2 的 glibc BusyBox shell 已能进入官方组，问题局限于此入口路径，原因尚未定 | M3 准备 `/tmp` 改由镜像自带 `/musl/busybox` 执行；glibc 官方 `run-static.sh` 和真实 glibc 测试 ELF 不变；90 秒诊断日志已进入 glibc 组 | glibc 完整静态/动态结果未得；该辅助程序选择需在最终设计中明确记录 |
| glibc `pthread_create` 在 clone 前返回 EINVAL | glibc 通过 `mmap` 申请线程栈时带 `MAP_STACK=0x20000`；`m3-glibc-pthread-flags.log` 记录 flags `0x20022`，原白名单拒绝 | 接受 Linux 的 MAP_STACK 提示位；`m3-glibc-pthread-stack.log` 已记录真实 clone flags `0x3d0f00` | glibc 取消线程仍超时，不把 clone 成功当 pthread 全部通过 |
| glibc robust 线程报 “futex facility returned an unexpected error code” | futex 操作校验掩码 `0x17f` 漏掉 `FUTEX_PRIVATE_FLAG=0x80`；`m3-glibc-futex-result.log` 的 WAIT/WAKE `0x80/0x81` 均误回 `-EINVAL` | 允许 0x80 与 0x100 标志；`m3-glibc-futex-private.log` WAIT 进入等待、WAKE 返回 1，官方 `pthread_robust_detach` 输出 Pass、QEMU 0 | glibc 其他 futex/取消/条件变量项仍待完整回归 |
| glibc dynamic 110 项全部在 `libm.so.6` 装载时退出 127 | loader 的文件映射 flags 为 `0x802`，其中历史 `MAP_DENYWRITE=0x800` 被 `sys_mmap` 误判为 EINVAL；`m3-glibc-dynamic-mmap.log` 记录每次拒绝 | 在已有文件映射路径接受但忽略该提示位；`m3-glibc-dynamic-denywrite.log` 45 秒诊断窗口内 `argv`、`basename`、`clock_gettime`、`dirname`、`dlopen` 等真实 Pass | 该诊断 QEMU 124，不作为整组通过；完整 glibc dynamic 正在重测 |
| musl 条件变量在 PRIVATE 标志修正后超时 | musl 在私有条件变量唤醒路径调用 `FUTEX_REQUEUE`；原 syscall 对操作 3 返回 ENOSYS，等待者留在旧 futex 地址。`m3-musl-shm-all.log` 静态/动态各有 `pthread_cond`、`pthread_cond_smasher` 两项失败 | 在现有任务等待记录中实现 REQUEUE/CMP_REQUEUE 的唤醒与迁移；`m3-cond-requeue.log` 官方条件变量单项 Pass，`m3-musl-requeue.log` 静态 107/107、动态 110/110，QEMU/核验器均 0 | 共享键当前仅同一 Mm；PI、跨进程 futex 尚无证据 |
| 首次 M3 后默认双盘双核回归停在 OpenSBI 后 | `m3-regress.log` 连续数分钟无内核/组输出且容器 CPU 约 0.02%；根因未确定，不能将该次视为通过 | 停止临时容器并保留日志；单核定位显示内核能运行 basic/Lua/BusyBox，独立覆盖层双核重试 `m3-regress-dual2.log` QEMU 0，basic 204/204、BusyBox 两套各 55/55、Lua 两套各 9/9 | 启动停滞未稳定复现，仍应保留 QEMU 超时保护并关注再次出现 |
| glibc 最终清单仍有静态 20、动态 21 项失败 | `m3-glibc-final.log` 为完整逐项运行，核验器退出 1；动态 `pthread_cancel_points`、`pthread_cancel`、`pthread_exit_cancel` 报 `libgcc_s.so.1 must be installed`。只读 `debugfs` 查看官方镜像 `/glibc/lib` 可见 libc/loader，未见 libgcc；其它失败含 locale/格式化、时间与取消语义，不能全部归因为同一问题 | 保留完整日志并按原因拆分；本轮没有修改只读镜像或伪造跳过。musl 217/217 和 M1/M2 回归均通过 | glibc 四清单阶段门仍不满足；需进一步确认动态依赖实际路径，并分别定位内核时间/线程与 libc 行为差异 |
