# ADR 0009：M3 动态装载、任务共享与回环网络边界

> 早期记录 · `509340a` · [开发历程](../README.md)

状态：进行中；2026-11-30；`musl` 分支。

## 背景

官方 M3 需要分别执行 musl/glibc 的 static/dynamic 清单，兼顾 M1/M2 已通过项。镜像中的 run 脚本无 shebang，musl 动态 ELF 的 PT_INTERP 路径与实际 `libc.so` 文件名不一致；现有 MM 拒绝 `MAP_FIXED`，线程创建 flags、fd/FS 共享、futex 和 `socket.c` 所需回环语义均不完整。

## 备选方案

1. 修改镜像脚本或预先改写测试文件：违反只读测试输入约束。
2. 按测试名返回固定结果：违反真实执行与判分输出约束。
3. 在内核通用对象模型中补足真实语义，并让组驱动执行原脚本清单：选用。

## 决策与理由

组驱动只负责发现、解释脚本和标记；真实 ELF、syscall、文件和网络状态由内核承担。固定地址映射归 MM，解释器路径归 exec；共享 fd 表、FS 上下文使用引用计数；futex 按地址/Mm 登记等待者；M3 已选网络用例先使用受限 AF_INET 回环对象。这样需求、测试和模块一一对应，并为后续完整信号、网络模块和共享缓存留出明确边界。

2026-12-01 补充：当前仅支持的 futex WAIT/WAKE 家族不使用第 5 个 syscall 参数，必须忽略其值；逐项诊断证明 musl 的 robust WAKE 会传非零值。对 `FUTEX_CLOCK_REALTIME` 的绝对超时换算保留纳秒余量。运行 glibc M3 清单前创建 `/tmp` 时，仅使用镜像自带的 `/musl/busybox` 辅助程序；真正的 glibc 组脚本与测试 ELF 仍来自 `/glibc`。此选择使启动前的辅助命令不因 `/glibc/busybox mkdir` 的只读页故障阻断清单，问题记录与失败日志保留。

同日补充：`MAP_STACK` 在当前匿名映射实现中作为 Linux 提示位接受，映射仍由 MM 统一管理；glibc 真实参数为 `0x20022`，修正后 `clone` 已发生。futex 的 `FUTEX_PRIVATE_FLAG=0x80` 必须进入允许位掩码（原掩码 `0x17f` 误拒绝）；glibc robust 单项在修正后由 abort 转为 Pass。这些变更只扩展已存在操作的标准参数解码，不新增调度层或内存管理框架。

glibc 动态装载还使用历史 `MAP_DENYWRITE=0x800`；Linux 忽略该位，内核仅在 mmap 参数白名单接受它，仍由现有文件映射路径执行。修正前 110/110 动态用例都在 `libm.so.6` 映射时报 EINVAL；修正后短时诊断中首批真实程序可运行，完整回归仍是必需验收门。

`shm_open` 在 musl 的非取消点测试中真实使用 `/dev/shm` 与 `O_NOFOLLOW`。镜像未预建该目录，M3 组准备同时以 BusyBox `mkdir -p` 建立 `/tmp` 和 `/dev/shm`，所有文件仍通过现有 EXT4 对象执行；`openat` 接受 `O_NOFOLLOW` 且遇符号链接返回 `ELOOP`。这是当前阶段最小可验证的共享内存命名空间，代价是尚非独立 tmpfs，后续若验收要求跨进程 POSIX shm 属性、挂载类型或生命周期，需要独立 VFS 对象而非继续扩展组驱动。官方 `pthread_cancel_points` 聚焦用例在此修正后 Pass。

同日条件变量修正：接受 `FUTEX_PRIVATE_FLAG` 后，musl 的 `FUTEX_REQUEUE` 不再被标志校验提前拒绝；原实现返回 ENOSYS，导致 cond 等待者停在旧地址。选择在现有任务等待记录上实现标准 REQUEUE/CMP_REQUEUE：先唤醒 `val` 个，再将至多 `val2` 个等待键改到 `uaddr2`，CMP 版本先比较源 futex 值。没有引入额外等待队列层。代价是键仍限同一 Mm，未覆盖跨进程共享 futex；`m3-cond-requeue.log` 聚焦 Pass，`m3-musl-requeue.log` 静态 107/107、动态 110/110，QEMU 与清单核验器均退出 0。

## 代价与风险

现有固定任务/文件/VMA 池未扩容。当前 futex、线程取消与 robust 未达到完整 POSIX/Linux 语义；回环对象也尚无完整 TCP 数据流、阻塞等待及 poll 集成。`MAP_FIXED` 仍需更多重叠/回滚压力用例。M3 阶段门只有在四套清单与 M1/M2 回归均有通过证据后才能标记 PASS。
