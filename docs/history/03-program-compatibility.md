# 第三阶段：程序兼容与性能组（M2–M4）

## 阶段目标

在 basic 之上运行 BusyBox、Lua、musl/glibc 动态程序与线程，并让网络、调度和性能测试组产生真实结果。

## 增加了什么

- M2 加入 BusyBox/Lua 执行、`/proc` 与 `/dev` 基础路径、信号和 fork 的 COW 路径。进程机制见 [`proc.c`](../../kernel/syscall/proc.c) 和 [`vm.c`](../../kernel/mm/vm.c)。
- M3 扩展动态解释器、TLS、pthread、futex、robust 清理与最小 socket 能力；信号和网络入口分别见 [`signal.c`](../../kernel/syscall/signal.c)、[`net.c`](../../kernel/syscall/net.c)。
- M4 接入实时调度、多核压力及 `iozone`、`unixbench`、`lmbench`、`libcbench` 等性能组；运行队列在 [`core.c`](../../kernel/syscall/core.c)，组驱动在 [`group.c`](../../kernel/proc/group.c)。

## 删除或收敛了什么

fork 逐页全量复制参考路径逐步由 COW 和懒分配机制取代。单任务执行和“所有任务共享同一等待状态”的早期假设被线程组、独立寄存器帧、等待队列与调度状态替换。这里描述的是路径替换，不声称所有旧代码在同一提交完全删除。

## 为什么这样做

动态程序和 pthread 会同时触发装载、TLS、用户浮点、信号、futex 与共享对象语义；仅扩大 syscall 列表无法解决这些共同机制。COW 减少 fork 后立即 exec 的复制成本，同时需要保留用户写入和内核 copyout 两条正确的写时复制路径。

## 验证记录

M2/M3/M4 的原始结果与未通过项在 [逐轮进度](../progress.md) 和 [测试报告](early/test-report.md)。不同 libc、静态/动态及 SMP 配置不能合并为一次“全通过”结论。本轮未重测基准。

[阶段与提交对照](README.md)
