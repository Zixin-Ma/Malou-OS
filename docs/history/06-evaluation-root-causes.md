# 第六阶段：评测根因与稀疏地址空间（G1–G4）

## 阶段目标

针对自动评测中的真实挂死、对象生命周期错误和短程序批量执行成本，修复根因并减少无效遍历。

## 增加了什么

- G1 让文件 VMA 持有 vnode 引用，阻止 unlink 后映射访问已释放 inode；给 LTP 单例执行加入有界看门狗。相关生命周期见 [`vm.c`](../../kernel/mm/vm.c)、[`dcache.c`](../../kernel/fs/dcache.c)，组执行见 [`group.c`](../../kernel/proc/group.c)。
- G2 补齐 `/proc/self/exe`、`/proc/self/mounts`、`readlinkat`、LTP 的 `PATH` 与 BusyBox applet 路由。见 [`fs.c`](../../kernel/syscall/fs.c) 和 [`group.c`](../../kernel/proc/group.c)。
- G4 将稀疏 Sv39 遍历限制在实际存在的页表范围，目录项修改采用定向 Dcache 失效，EXT4 写入批量更新 inode 元数据。见 [`mmu.c`](../../kernel/arch/riscv64/mmu.c)、[`dcache.c`](../../kernel/fs/dcache.c)、[`ext4.c`](../../kernel/fs/ext4.c)。

## 删除或收敛了什么

消除了 VMA 借用可能提前释放的 vnode 的路径；稀疏地址空间不再按整个虚拟区间逐页空扫描；常规命名空间修改不再总是全量失效 Dcache。G3 是 libc 相关失败的根因核验，原始记录将其归为非内核缺陷，不能写成内核功能修复。

## 为什么这样做

UAF 会造成页缓存归属污染或随机故障，延长超时不能修复。LTP 中大量短进程的启动与销毁会放大空页表扫描、目录重查和重复 inode 写入；应减少真实工作之外的遍历和 I/O，同时保留每例失败输出。

## 验证记录

各阶段的失败复现、修复后结果和 G3 结论见 [逐轮进度](../progress.md) 及 [早期故障记录](early/issue-log.md)。本轮未重放这些评测。

[阶段与提交对照](README.md)
