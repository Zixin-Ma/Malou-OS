# M0 总体设计（2025-pre RV64）

> 早期记录 · `509340a` · [开发历程](../README.md)

## 边界与来源

以下首段记录 M0 基线：boot、trap、串口、真实时钟、只读 EXT4、入口扫描和关机。提交根为本目录。当前 M1 增量见文末；M0 诊断输出不计比赛通过分。

资料优先级：当前用户约束及 AGENTS.md 的显式 M0 门，高于 testsuits-for-oskernel-pre-2025/README.md 中的旧双架构描述。根 README.md 所述代码和脚本在开始盘点时不存在；本轮据真实文件新增最小内核，不把 README 当作已有功能证据。

## 总体设计部：结构与接口

```text
OpenSBI -> boot.S -> main.c (时钟、trap、日志、关机)
                         | block_init/read (virtio.c)
                         v
                    ext4.c (超级块、inode、extent、目录)
                         |
                         +-> 根目录及 musl/glibc 入口目录 -> 脚本和 ELF 头诊断
```

| 模块 | 职责 | 公共契约 | 失败行为 |
|---|---|---|---|
| `boot.S`, `linker.ld` | OpenSBI S-mode 入口、栈、固定链接地址 | `kernel_main(hart, fdt)` | 不返回 |
| `main.c` | FDT timebase、`rdtime`、trap、日志、SBI SRST | `log_*`, `clock_ticks_per_second`, `shutdown` | 记录真实错误，排空串口，关机 |
| `virtio.c` | x0 virtio-mmio 探测、版本 1/2 队列、只读 512B 扇区 | `block_init`, `block_read`；0 成功，-1 失败 | 超时/状态错误，不返回假数据 |
| `ext4.c` | 只读 EXT4 超级块、inode、extent、目录、脚本与 ELF 头 | `ext4_init`, `ext4_probe`；0 成功，-1 失败 | 非支持布局/损坏记录报错 |
| `tools/verify-m0.py` | 独立检查串口诊断、计数与失败分流 | 输入原始 QEMU 日志 | 不把诊断当测试通过 |

依赖方向为 `main -> block -> EXT4` 的调用编排；EXT4 只依赖块读取和日志接口，不访问 virtio 寄存器。`kernel.h` 明确跨模块接口。块缓冲、队列和目录目录表为静态对象，M0 单核串行执行，不发生并发所有权转移。读操作使用一个请求队列，完成后才复用 DMA 缓冲；超时立即失败，不释放仍可能被设备持有的静态缓冲。目录解析先收集入口，再读取各 inode，避免读文件覆盖当前目录块。失败路径不会改写 x0 或产出通过组标记。

日志先写入独立 8 KiB 有界内核缓冲，关机前串行写 UART，并等待发送器空。M0 不存在用户 stdout。后续引入用户进程时，内核日志需改用独立输出通道或可控级别，不能混入评测 stdout。

## 从定性到定量与迭代验证

M0 成功条件转为：`make all` 退出 0；`readelf` 显示 RV64 ELF 和可加载段；QEMU 无 x1 启动退出 0 且日志有真实 timebase、EXT4、脚本与 ELF 行；根目录独立镜像扫描得到 1 个脚本；双盘配置仍从 x0 得到 24 个脚本；无效 EXT4 和 trap 专项产生失败诊断并主动退出。`tools/verify-m0.py` 检查日志，原始结果在 `docs/logs/`。

## 整体权衡、风险与阶段计划

选择 C 的无运行时静态内核，便于在现有交叉编译器中快速验证寄存器和设备接口；代价是边界检查和内存安全须手工审查。EXT4 仅支持当前真实镜像的 4 KiB block、extent 与已知 incompat feature；未知布局失败，避免默默误读。目录表限定 96 个脚本，溢出即失败，M1 应替换成可增长的 VFS 目录对象。virtio v1/v2 均有路径，但当前容器只运行过 v1。设备通过 QEMU virt 的 MMIO 槽探测并按首个块设备选择 x0；双盘回归验证本次盘位，后续应从 FDT 建立明确设备拓扑。

下一节点 M1 应先建立 MM/VMA、task、fd/VFS 和 ELF 执行的对象模型，再实现 syscall，不能把 M0 的只读探针直接当完整 VFS。此结构使设备、文件系统和控制流能分别测试；可扩展性来自接口和失败语义，维护成本控制在当前阶段所需的四个代码模块内。

## M1 基础机制增量（未完成）

`ext4_open_path/read_file` 将只读磁盘对象与调用者隔开；`elf_inspect/map_image` 分离 ELF 验证和段落装入；`vm.c` 分配帧与页表；`user.S` 保存整数和浮点上下文；`task.c` 将 syscall 入口连到单任务的 fd 表。依赖方向仍由任务/装载器调用 MM、文件系统，而非让设备驱动理解进程。当前内存分配器避开 FDT，页表保留内核 identity mapping 和 MMIO supervisor 映射。段映射失败由调用者销毁未发布的 Mm；正式 exec 还须实现事务替换、VMA、COW 与回滚。

`exec.c` 已按目标镜像的 PIE、PT_INTERP 和 auxv 启动官方单项 ELF；`task.c` 仍是单任务对象，文件路径在规范化后映射至只读 EXT4，`open_file` 维护共享 offset，fd 项单独存 CLOEXEC。`ext4.c` 保留磁盘 inode 元数据并按物理目录 cookie 枚举记录，`getdents64` 序列化目标 ABI。写入请求在只读挂载返回 `-EROFS`。这样同一 inode 的 read/fstat/目录行为来自真实盘，后续可写 VFS 能替换文件操作，测试仍可独立按 ELF 运行。代价是当前路径仅覆盖已证实的目录与普通文件，无符号链接、写回和并发锁协议。

当前整体仍缺脚本执行、可写文件、管道、fork/wait、真实 FAT mount；单项官方断言不能扩大成 M1 通过声明。继续实现公共 VFS 与进程对象时，应让各 syscall 依赖统一文件对象，避免每个用例单独开捷径。

单任务 `nanosleep` 通过目标 timebase 换算 deadline，调用 OpenSBI TIME 定时器并以 `wfi` 等待；临时 supervisor trap 入口只关闭 STIE，返回后恢复用户 trap 入口。实际 wall-clock 到期后才成功，避免忙等。当前没有信号/取消路径，后续任务调度须把定时等待迁移到统一 WaitQueue 与 timer 队列。

`user.S` 在用户陷入前后调用任务计时接口，以真实 `rdtime` tick 分别累计用户态与内核态运行；`nanosleep` 等待段从内核 CPU 时间扣除。`times` 转为 USER_HZ=100 的实际计数，当前无子进程，子进程字段为零。后续引入调度后须在上下文切换处延续计时并汇总已回收子进程。

## HAL 重构后的边界

现行目录与接口见 [HAL 重构](hal-refactor.md)，关键取舍见 [HAL 决策记录](../adr/0003-rv64-hal-boundary.md)。公共 MM 负责 VMA/帧/缺页策略，RV64 HAL 负责 Sv39 页表编码、TLB、指令缓存；公共 syscall 只读写 HAL trap frame 语义字段。驱动使用 HAL MMIO 与屏障，RV64 平台封装 UART/VirtIO 基址、时钟、OpenSBI 和中断。公共层因此可在保持现有对象模型的前提下替换架构实现；本轮未实现 LoongArch，也未改变当前 M1 功能范围。

## M1 第 1 步：串行用户任务生命周期

控制流为 `kernel_main → exec_prepare → mm_activate → user_set_mm → hal_enter_user → user_trap → task_finish → hal_leave_user → hal_pt_deactivate → mm_destroy → 下一程序`。`hal_enter_user` 在 RV64 汇编中保存内核调用上下文（含 ABI 要求的整数/浮点被调用者保存寄存器、`fcsr` 与状态），`hal_leave_user` 从当前用户 trap 返回内核调用者。公共 syscall 层只依赖这两个语义接口，退出或非法用户异常统一关闭 fd 并返回真实状态；硬件页表切换在 HAL，内存回收在公共 MM。活跃页表在解除激活前不得销毁。

本步只有一个 hart 和一个同时运行的用户程序，RV64 HAL 的返回槽因此仅有一份。串行驱动在每个程序结束后释放 Mm，然后为下一项创建新的 Mm 和 fd 表；失败仍继续执行下一项并在最后汇总失败。这样能独立验证资源收尾和异常隔离，也避免把用户异常升级成整机故障。代价是它还不是调度器：后续 fork/并发需要每任务内核返回上下文和正式进程生命周期对象，不能复用全局槽并行运行。现有日志为开发诊断，尚无正式 basic 组标记；完整脚本调度留待后续步骤。

## M1 第 2 步：目标 EXT4 的写入与文件映射

数据流为 `sys_openat/mkdirat/unlinkat/write → ext4 目录与 inode → block_write → virtio x0`；`sys_mmap → mm_reserve_file → VMA → 缺页读取真实 inode 数据 → munmap/退出写回`。公共 syscall 层只持有文件 inode 身份、打开对象偏移和权限；EXT4 管磁盘目录项、inode、extent、位图与校验和；MM 管 VMA、驻留页和解除映射。用户态仍通过正常 syscall ABI，不按测试名改变行为。`openat` 的 fd 共享 offset，关闭/重开会重新读 inode；unlink 移除名字后，已打开 fd 仍按 inode 访问，关机收尾回收零链接 inode。

写入只在已实测的 4 KiB block、256B inode、64B group descriptor、`metadata_csum`、无目录 htree 标志的目录上启用。新增块与 inode 更新位图、组描述符计数和校验和、超级块计数和校验和、inode 校验和与目录块尾校验和；文件数据支持内联 extent 新增和已有 extent 修改。写入测例使用以官方 raw 镜像为 backing 的独立 qcow2 覆盖层，并在正常关机后转换为临时 raw 运行只读 `e2fsck -fn`。这种边界让不支持的布局显式失败，避免破坏官方盘；代价是尚无 journal 事务、通用 extent 树扩展、跨 fd 统一页缓存和并发锁。后续阶段若要支持更广泛文件系统行为，应扩展文件缓存与事务机制，不能在 syscall 层复制磁盘格式逻辑。

目标镜像 `/musl/basic` ELF 实际请求 glibc 动态解释器，而 `/musl/lib` 缺少该文件。装载器由调用者显式传入解释器根目录，本步两套直接测例均用已核实存在的 `/glibc/lib`；用户逻辑根目录仍按 suite 分别设置。这保持装载策略与路径命名空间分离，也使后续组驱动能依据镜像目录选择解释器，不在 syscall 中添加程序名特判。

## M1 第 3 步：进程、管道与重新执行

控制流为用户陷入 → `user_trap` 保存当前任务帧 → syscall 修改任务/管道状态 → 单核协作调度选取可运行任务 → HAL 以目标任务的独立内核栈和 trap frame 恢复用户态。架构公共层只调用 `hal_tf_*` 语义接口；RV64 的寄存器与保存格式仍在 `arch/riscv64`。每任务独立内核栈避免多进程共享陷入帧；调度入口集中在 syscall 返回边界，使 `wait4`、管道阻塞和 `sched_yield` 使用同一状态机。当前最多 16 个同时存在的任务，单 hart，无时钟抢占。

`clone` 从 HAL 获取参数；普通 fork 逐页复制已驻留用户页和 VMA 元数据，页表独立，避免在本节点引入 COW 写保护和引用计数。`CLONE_VM` 共享 Mm，TLS 与 TID 写入/清除使用目标任务地址空间；`CLONE_VFORK` 暂停父任务直到子任务执行新映像或退出。打开文件描述在 fork 后共享 offset，fd 表分别复制。等待以 zombie 状态保留退出码，状态按 `(code & 255) << 8` 编码，父任务阻塞后在子任务退出时完成返回值。管道为 4 KiB 环形缓冲，读空且仍有写端时阻塞；写满时阻塞，读端释放空间后续写；最后写端关闭返回 EOF，最后读端关闭使写端返回 `EPIPE`。这些对象边界让任务调度、文件对象和 MM 能独立扩展，避免在 syscall 编号分支中复制生命周期逻辑。

`execve` 先在未发布的 Mm 中验证并加载 ELF/解释器、构造含 argv/envp/auxv 的 16 字节对齐用户栈；成功后关闭 CLOEXEC fd、切离旧页表、替换映像并恢复用户态。失败时保留旧进程。EXT4 读取现在把合法稀疏块填零；此前官方 clone ELF 的第 3 个逻辑块空洞会被误判为 I/O 错误。此处保留错误码区分，使损坏的 extent 结构仍失败。

权衡与后续边界：官方进程与管道八项在 glibc/musl 均通过，但没有独立压力验证管道满缓冲区、共享 Mm 上的嵌套 exec、线程组 signal/exit_group 或多核并发。共享 Mm 且发起 exec 的任务为根任务，或其自身 Mm 池槽仍被其他任务使用时，目前返回 `EBUSY`，避免覆盖仍在使用的页表。下一阶段如需这些语义，应引入 Mm 引用管理、线程组对象、等待队列和抢占计时；不应把当前固定大小任务池伪装成无限扩容调度器。完整 `basic/run-all.sh` 仍待第 4 步组驱动实际验证。

## M1 第 4 步：脚本驱动的整组运行与辅助 FAT 卷

默认 `make all` 构建组运行内核，并从随源码的 `tools/make-fat-image.py` 生成 `disk.img`。启动时 EXT4 扫描器记录真实 `*_testcode.sh` 的目录与名字；组驱动只选择扫描到的 `basic_testcode.sh`，读取其中的组标记、`cd ./basic` 与 `./run-all.sh` 入口，再读取对应 `run-all.sh` 的 `tests="..."` 列表，验证文件名并按脚本顺序逐个加载真实 ELF。C 源码没有 32 个测试名数组。组标记取自磁盘脚本文本，直接执行 ELF 时由驱动原样围住真实输出；每个顶层任务及其子任务完全结束后才开始下一项。解析期间路径根对应 `/musl` 或 `/glibc`，执行期间用户逻辑 cwd 为 `/basic`，物理路径仍由 `root_prefix + logical` 生成。

内核诊断保存在独立 8 KiB 有界缓冲，组构建不冲入评分串口。单 hart 下 UART 的轮询写入串行化用户输出；fd 1/2 仍经任务 fd 表。组结束后执行 EXT4 同步、排空串口，并经 RV64 HAL 的 SBI SRST 主动关机。完整日志由 `tools/verify-basic-runall.py` 检查组标记、实际脚本顺序、32 对 START/END；该工具仅从原始日志提取两段未改写的组输出，分别调用只读官方 checker 并检查非空 `results`、`all>0`、`passed==all` 与所有 `res=true`。官方 checker 对第二次同名测例覆盖第一次结果，因此必须分别核验两组。

挂载设备模型为 x0 官方无分区 EXT4、x1 可选辅助盘。x1 的 MBR 第 2 项由提交源码生成 FAT16 文件系统；兼容路径 `/dev/vda2` **显式绑定 x1 的第 2 分区**，绝不解释成 x0 的分区。`mount(vfat)` 读取 x1 的 MBR、FAT16 BPB、FAT 头与根目录位置并验证后，把一个实际存在的 EXT4 目录挂成只读 FAT 根；已挂根可 `openat/chdir/fstat/getdents64`，`umount2` 拒绝仍有打开引用的挂载。当前 FAT 驱动只提供根目录与 8.3 目录项读取；文件内容写入、长文件名和完整 FAT 路径遍历不在 basic 用例覆盖范围。无 x1 时返回 `-ENODEV`，仍运行其余测试并主动关机。此边界把块设备身份、文件系统识别和 syscall 命名空间分开，后续可以扩展 FAT 对象而不改脚本驱动。

整体取舍：用源码生成约 9 MiB 辅助盘，避免提交预编译二进制或假成功；用真实脚本解析代替在内核实现 shell，保留本阶段需要的顺序与输出。完整双盘 basic 在 QEMU 10.0.2 下两组共 64 项、204/204 条断言通过，x0 EXT4 与 x1 FAT16 的只读 fsck 均退出 0。根规范仍写 QEMU 9.2.1；本次未在该版本验证，不能将 10.0.2 的结果外推。

## M2 进行中：静态 ELF、COW、脚本依赖

数据流为官方 x0 EXT4 扫描入口 → 组驱动读取真实脚本路径 → 静态 BusyBox shell 解释命令 → `execve` 装载 ELF 或解析 shebang → syscall 的任务、MM、fd 和文件系统对象 → 串口真实输出。默认根构建先运行 M1 basic 组，再运行已发现的 M2 BusyBox/Lua 组；VM 仅初始化一次，组间仍串行。驱动仅负责选择已发现的阶段组，不在内核伪造 `testcase` 结果。宿主 `tools/verify-m2.py` 按只读官方命令表和九个 Lua 名称逐行检查组标记、顺序与 success/fail。

MM 边界：帧分配器维护页引用数，VMA 维护授权区间，HAL 页表维护具体 PTE。私有 fork 共享物理页并双侧写保护；用户写陷入与内核 copyout 都经 `mm_fault` 处理 COW。`mprotect` 分裂 VMA 并更新已驻留 PTE，TLB 由 HAL 刷新。ELF 段按页合并重叠权限，装载后仍以 VMA 限制实际授权。这样把架构位布局留在 HAL，后续可添加页缓存和 LoongArch 页表实现而不让 syscall 直接读写 RV PTE。

文件与设备边界：普通路径仍由逻辑 cwd/root 映射到 EXT4；`/proc/mounts`、`/proc/meminfo`、`/proc/<pid>` 和 `/dev/null`、RTC 是虚拟对象，使用同一 fd 生命周期。`statfs` 读取真实 EXT4 超级块计数，`sysinfo` 读取当前帧池；RTC 通过 HAL 时间源转换日历。`/bin` 的已知 BusyBox applet 别名指向套件实际 BusyBox ELF，仅用于虚拟工具目录，不按当前进程名改写路径。当前这些对象仍集中在 syscall 文件，后续在扩展 proc 节点前应抽出独立文件操作接口。

控制流：任务在管道读、`ppoll` 和 `nanosleep` 中进入等待态；管道变化与定时器事件使等待任务可运行。`kill` 当前仅处理默认终止信号子集，并编码信号退出状态。完整用户信号帧、可中断阻塞调用及 SMP shootdown 尚未实现，作为 M2 阶段风险而非完成项。选择小范围直接扩展现有任务模型，避免为未出现的网络或跨架构构建引入框架。
## M3 设计增量（musl 分支，进行中）

M3 以官方镜像中 `/musl`、`/glibc` 的 `libctest_testcode.sh` 为发现入口。组驱动核对脚本内的 `run-static.sh` 与 `run-dynamic.sh`，用 BusyBox `sh` 执行实际清单，并保留镜像提供的组标记和 `runtest.exe` 的逐项输出。镜像中的两个 run 脚本没有 shebang，因此由 shell 显式解释。`tools/verify-m3.py` 对照只读 `static.txt`（107 项）和 `dynamic.txt`（110 项）核对顺序、START/END、Pass/FAIL 与组结束；QEMU 退出码本身不代表通过。

动态 ELF 装载继续使用现有 exec/MM 边界。musl PT_INTERP `/lib/ld-musl-riscv64.so.1` 在镜像中由 `/musl/lib/libc.so` 提供；解释器回退集中在 exec 装载器。`MAP_FIXED` 在 MM 层先校验 VMA 容量，再解除目标区间映射和放入文件/匿名 VMA；`mmap` syscall 只负责参数和文件权限。此分工让动态库装载与未来共享页缓存使用同一映射语义，也让固定地址映射错误在 MM 层可独立检查。

任务继续采用单 hart 协作调度。`CLONE_FS` 共享有引用计数的 cwd/root 对象，`CLONE_FILES` 共享有引用计数的 fd 表；普通 fork 则复制 fd 表并增加打开文件引用。`execve` 在关闭 CLOEXEC 之前拆分共享 fd 表。`futex` 当前只实现同一 Mm 中的基本 WAIT/WAKE/BITSET 等待和唤醒，`clear_child_tid` 在退出时清零并唤醒；线程组退出集中清理成员。这样可以保留现有文件对象生命周期，但线程信号投递、robust owner-died、PI 与跨 Mm 共享 futex 尚未完成，不得把这部分标记为完整 pthread 支持。

设备侧新增最小 AF_INET 回环对象，维护真实绑定端口、UDP 数据报队列和 TCP listen/connect/accept 状态；不支持的地址/协议返回错误。它覆盖本阶段已选中的 `socket.c`，不宣称外部网络或完整 TCP 数据传输。当前实现仍在 syscall 文件中，待 M4 网络扩展时应抽出独立 socket 模块，并通过 fd 对象接口接入 read/write/poll；本阶段避免引入全套网络栈和无测例驱动。

EXT4 时间戳由 inode 号更新，可处理已 unlink 但仍打开的 tmpfile；读写 inode extra 字段中的 epoch 高位以覆盖目标 `utime` 的 2^32 秒检查。`/dev/zero`、`pread`、`lseek`、`RLIMIT_NOFILE/STACK` 使用现有 fd、VFS 和资源限制状态。优点是文件操作、动态装载、测试驱动共享同一真实状态；代价是现有固定大小 fd/任务/VMA 池仍会限制并发规模，完整时间纳秒精度、文件页缓存一致性和多核同步仍待后续阶段。

线程同步补充：futex 的 WAIT/WAKE 参数解码只读取对应操作实际使用的字段，不以无关寄存器值拒绝调用；等待键当前是共享 Mm 内的用户虚拟地址，任务退出时 robust 链表与 clear-child-tid 通过同一唤醒入口通知等待者。`FUTEX_CLOCK_REALTIME` 使用纳秒余量计算绝对期限。`FUTEX_REQUEUE` 和 `FUTEX_CMP_REQUEUE` 先唤醒指定数量，再把其余等待任务的键移至目标地址，保留原超时；musl 条件变量在唤醒后依赖这一步转到 mutex 的 futex。该实现只扩展现有任务等待记录，没有新增队列框架。musl 官方静态、动态全清单和 robust 单项已验证当前路径；跨进程共享键与 PI 仍未覆盖。

组启动补充：`/tmp` 是当前 libc-test 运行脚本的前置目录，由官方镜像中的 `/musl/busybox mkdir -p /tmp` 在用户态创建；随后仍以对应 libc 子树的原始 `run-static.sh`/`run-dynamic.sh` 和测试 ELF 运行。此辅助命令选择隔离了 glibc BusyBox `mkdir` 的当前只读页故障，避免把测试驱动与某一个 BusyBox applet 的异常绑定。它不修改镜像中的脚本或测试程序；glibc 组仍需完整清单结果和独立缺陷定位。

glibc 线程栈以匿名 `mmap` 带 `MAP_STACK` 提示位申请；MM 接受该位但继续按普通匿名私有 VMA 管理。futex 操作位掩码接受 `FUTEX_PRIVATE_FLAG`，等待键在当前单进程线程组内仍以共享 Mm 与地址配对。这样两套 libc 走同一 clone、VMA 和 futex 对象，避免给 glibc 增设私有实现；相关官方 robust 单项已 Pass，但取消、条件变量及其它 glibc 用例仍须逐项回归。

glibc 动态 loader 以 `MAP_PRIVATE|MAP_DENYWRITE` 映射 `libm.so.6`。后者是兼容提示位，M3 在 mmap 参数解码处接纳并忽略，仍执行既有 VMA/文件映射权限与生命周期逻辑。这样不会形成另一条 loader 专用映射路径，后续页缓存或文件映射扩展仍有单一入口。

`shm_open` 通过 libc 映射到 `/dev/shm`，因此组准备阶段在各自根目录通过 BusyBox 创建 `/dev/shm`，内核仍按普通 EXT4 文件路径处理 open/unlink。`O_NOFOLLOW` 在 syscall 层接受并对符号链接拒绝。此方案复用已有文件对象、fd 与 EXT4 一致性路径，当前聚焦测试可验证；完整 tmpfs 挂载属性与跨进程共享 mmap 不在该证据内，不能把目录存在当成通用 POSIX shm 完成。
