# 第二阶段：用户态与基础系统调用（M1）

## 阶段目标

让官方 basic 程序作为真实用户任务执行，并由内核完成地址空间、文件、进程、脚本组和设备挂载的最小闭环。

## 增加了什么

- 加入 Sv39 页表、VMA、匿名懒分配和 ELF `PT_LOAD`/解释器装载，形成用户地址空间。现行实现见 [`vm.c`](../../kernel/mm/vm.c)、[`elf.c`](../../kernel/proc/elf.c) 与 [`exec.c`](../../kernel/proc/exec.c)。
- 实现 U-mode 陷入与浮点状态保存、基本 syscall、fd 表及 EXT4 读写。入口见 [`table.c`](../../kernel/syscall/table.c)，文件路径见 [`fs.c`](../../kernel/syscall/fs.c)。
- 加入进程创建与等待、管道、参数及 auxv 栈、脚本组串行驱动。组发现和执行路径见 [`group.c`](../../kernel/proc/group.c)。
- 为 basic 的挂载用例接入可选 x1 辅助 FAT16 卷。该卷与 x0 官方 EXT4 测试盘分别处理，见 [`fat.c`](../../kernel/fs/fat.c)。

## 删除或收敛了什么

单程序、只读 ELF 探针逐步让位于实际用户任务和脚本组执行；早期只靠内核诊断标记判断完成的做法被逐项 checker 断言取代。提交记录没有证明删除了某个完整旧功能模块。

## 为什么这样做

只实现 syscall 编号和成功返回值无法满足 Linux ABI。必须让程序按真实 ELF 入口运行，使用可重定向的 fd、正确的用户地址和进程生命周期，才能让 musl/glibc basic 断言有意义。FAT 辅助卷单独映射，避免把官方 x0 误当存在第二分区。

## 验证记录

M1 四步记录及当时的 basic checker 数据见 [逐轮进度](../progress.md) 和 [测试报告](early/test-report.md)。历史通过结果限于记录中的 QEMU、镜像与脚本配置。本轮未复测。

[阶段与提交对照](README.md)
