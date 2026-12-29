# 第八阶段：错误语义与网络、文件扩展（L6–L8、opt I–M）

## 阶段目标

针对 LTP 的错误路径、父子同步、网络地址族和文件控制语义继续收敛，实现结果可由真实用户程序观察。

## 增加了什么

- L6–L8 扩展 core dump 状态、`waitid`、interval timer、`shmctl`、`madvise`、`statx`、inotify、消息队列和 pidfd 等路径。进程/信号见 [`proc.c`](../../kernel/syscall/proc.c)、[`signal.c`](../../kernel/syscall/signal.c)，文件和 IPC 见 [`fs.c`](../../kernel/syscall/fs.c)、[`ipc.c`](../../kernel/syscall/ipc.c)。
- opt I–M 修正跨进程共享 futex 的物理页键和时钟选项，加入 loop 设备与动态 `/proc/mounts`，扩展 IPv6、AF_UNIX 命名及抽象地址、`sendmsg`/`mmsg`、OFD 锁和 memfd seals。相关实现见 [`net.c`](../../kernel/syscall/net.c)、[`fs.c`](../../kernel/syscall/fs.c)、[`proc.c`](../../kernel/syscall/proc.c)。

## 删除或收敛了什么

逐项替换无效的空成功、错误 errno 或缺失的状态更新；提交记录没有足够证据证明删除了完整模块。这里的“收敛”是让同一对象在 `read/write/poll/close/wait` 等入口下维持一致语义，而不是按测试名称返回预设结果。

## 为什么这样做

只覆盖成功路径会在权限、超时、关闭、重入和跨进程唤醒时失分。消息、套接字和文件锁共用描述符生命周期与等待机制，修正一个入口时必须核对其他入口的可观察状态。

## 验证记录

该阶段原稿记录 RV64 LTP musl+glibc 合计 8,069 raw。这是当时提交的历史口径，应以 [逐轮进度](../progress.md) 和原始日志复核，不能视为本轮重测或性能超分。

[阶段与提交对照](README.md)
