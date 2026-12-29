# 第七阶段：LTP 覆盖与执行效率（L1–L5、opt A–F）

## 阶段目标

在有限评测时间内执行更多真实 LTP 用例，并补齐多用例共用的 Linux 语义，而不通过跳过工作制造性能数字。

## 增加了什么

- L1 优先执行 ELF 测例，给单例设置看门狗，并将只读 ELF 整页与统一页缓存共享。见 [`group.c`](../../kernel/proc/group.c)、[`elf.c`](../../kernel/proc/elf.c)。
- L2–L5 加入虚拟 `/etc`、`/proc`、`/sys` 路径及凭据入口，扩展 epoll、eventfd、memfd、tmpfs 链接、SysV 消息/信号量、xattr、timerfd、splice 等常见系统调用。入口分发见 [`table.c`](../../kernel/syscall/table.c)，实现分布在 [`fs.c`](../../kernel/syscall/fs.c)、[`ipc.c`](../../kernel/syscall/ipc.c)、[`proc.c`](../../kernel/syscall/proc.c)。
- opt A–F 将任务表扫描限制到高水位，EXT4 CRC32C 改为查表、位图按机器字扫描，并增大块缓存。见 [`core.c`](../../kernel/syscall/core.c) 与 [`ext4.c`](../../kernel/fs/ext4.c)。

## 删除或收敛了什么

组发现不再把非 ELF、非 POSIX shell 的数据文件误当可执行测例；任务创建和重置不再每次清零完整任务表；块分配避免逐位扫描。测试预算与看门狗是执行策略调整，不能当作单个 syscall 提速。

## 为什么这样做

LTP 覆盖率既依赖实际语义，也受每例启动、装载、清理成本制约。共享 ELF 文件页和减少 O(全表) 工作可提高有效执行时间；补齐共用对象语义则让不同测试使用同一可靠实现。

## 验证记录

原始样本、预算和不同阶段的计分口径见 [逐轮进度](../progress.md) 与 [性能设计证据](../optimization/README.md)。raw TPASS 与性能分的统计口径不同。

[阶段与提交对照](README.md)
