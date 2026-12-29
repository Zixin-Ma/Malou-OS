# M1 basic 阶段实施计划

> 早期记录 · `509340a` · [开发历程](../README.md)

M0 基线上已增加用户态 ELF 单项执行和部分 syscall，仍无可写 VFS。验收门为 `AGENTS.md` §8 的 RV basic `run-all.sh` 完成且逐项断言核验，不能以单项日志或 checker 退出码代替。

## 直接证据

- `testsuits-for-oskernel-pre-2025/scripts/basic/basic_testcode.sh` 进入 `./basic` 执行 `run-all.sh`，脚本自身输出组标记。
- `basic/user/src/oscomp/run-all.sh` 列出 32 个程序；`mount.c` 无参要求真实 `/dev/vda2` vfat 挂载，官方 x0 无分区表。
- 当前目标 QEMU 版本以用户最新说明为 10.0.2；`Makefile` 的 `docker` 目标指向 `zhouzhouyi/os-contest:20260510`。旧规范中 9.2.1 不再作为本轮门槛。
- 官方镜像的 `/musl/basic/brk` 与 `/glibc/basic/brk` 均为 `ET_DYN`、入口 `0x1000`，`PT_INTERP=/lib/ld-linux-riscv64-lp64d.so.1`；M1 的静态装载表述不足以运行此实际镜像，解释器必须提前完成。

## 交付节点

1. 从官方镜像核对 basic ELF 类型、程序头和直接使用的 syscall 号；冻结最小 ELF/栈/用户陷入 ABI。当前已完成 ELF 类型/头核对，syscall trace 待做。
2. 实现页表、用户态 trap、帧与 VMA、用户拷贝、ELF 装载；当前 Sv39/VMA/匿名懒分配/真实解释器与若干官方单项执行已经实测，完整进程生命周期仍缺。
3. 实现 fd/open-file 对象、路径/目录/管道、可写文件与基础 syscall；按 `run-all.sh` 顺序逐项归因。
4. 实现 clone/fork/exec/wait、懒分配、COW、时间/调度；提供真实 FAT 辅助卷及 mount 或把该项记为 FAIL，不伪造成功。
5. 容器内清洁构建、完整 basic、checker 逐断言、无 x1 与双盘回归；全部满足后方可合并 `basic` 到 `master`。

## 风险与合并门

当前 M0 到 M1 的主要空缺是脚本调度、可写 VFS、管道、进程生命周期和真实 FAT mount。所有测例树只读；镜像和构建产物留在项目自身目录。未完成的节点在 `docs/progress.md` 保持 PARTIAL/NOT_STARTED，不输出通过标记。合并前检查 `git status`、目标分支和完整日志。
