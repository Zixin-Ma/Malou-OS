# Malou OS

**面向 Linux 应用兼容的 RISC-V64 内核设计与实现**

本项目由 **Malou 队伍**开发，是面向操作系统内核赛题的 C 语言模块化宏内核。内核把进程、内存管理、VFS、文件页缓存、等待队列和系统调用放在公共层，以 HAL 隔离架构相关的启动、陷入、页表、时钟和设备访问。仓库提供 **RISC-V64** 与 **LoongArch64** 两套架构实现。默认产物为 RISC-V64 的 ELF `kernel-rv`，检测到 LoongArch64 交叉工具链时 `make all` 也会构建 `kernel-la`。

[设计报告 PDF](docs/design-report.pdf) · [答辩 PPT](docs/defense/Malou_内核_20261215.pptx) · [解说视频（2 分 59 秒）](docs/defense/Malou-RV64-Design-20261215.mp4) · [项目来源与 AI 使用](docs/ai-usage.md)

[构建与运行](docs/build-and-run.md) · [优化验证](docs/optimization/README.md) · [全部文档](docs/README.md)

## 内核亮点

| 设计 | 做法与收益 | 源码 |
|---|---|---|
| COW 与懒分配 | `fork` 为私有驻留页建立写时复制映射。匿名 `mmap` 和堆增长先登记 VMA，访问时再分配物理页，减少不必要的复制与占用。 | [内存管理](kernel/mm/vm.c)、[进程管理](kernel/syscall/proc.c) |
| 统一文件页缓存 | 同一文件页由页缓存维护权威内容，文件读写与映射共用页。Dentry/Inode 缓存减少重复路径查找。 | [页缓存](kernel/mm/pagecache.c)、[目录项缓存](kernel/fs/dcache.c)、[VFS](kernel/fs/vfs.c) |
| 调度与对象分配 | 页式 slab、分块 fd 表、实时优先级位图和有序睡眠队列减少热路径的分配与全表扫描。 | [slab](kernel/mm/slab.c)、[任务与调度](kernel/syscall/core.c) |
| 架构热路径 | RISC-V64 使用按需保存的浮点上下文、SUM 用户拷贝、Sv39 ASID 和稀疏页表遍历；跨核页表修改通过 TLB shootdown 同步。 | [陷入处理](kernel/arch/riscv64/trap.c)、[页表](kernel/arch/riscv64/mmu.c) |
| 等待与块设备 | 统一 WaitQueue 协调阻塞和唤醒。VirtIO-Blk 使用多槽队列及中断完成请求。 | [等待队列](kernel/syscall/waitqueue.c)、[块设备](kernel/drivers/virtio_blk.c) |
| 双架构共用内核机制 | 架构层分别实现 RISC-V64 与 LoongArch64 的 HAL 接口，公共 syscall、文件系统和内存机制保持同一份源码。 | [RISC-V64](kernel/arch/riscv64/)、[LoongArch64](kernel/arch/loongarch64/)、[构建清单](kernel/Makefile) |

条件页转移默认关闭，未计入性能收益。

## 在 QEMU 中运行

```bash
git clone https://github.com/Zixin-Ma/Malou-OS.git
cd Malou-OS
make -j4 all LA_CROSS=
```

准备好包含 `/musl/busybox` 的官方 RV64 EXT4 镜像和 QEMU 9.2.1 后，运行 `make shell FS=/path/to/sdcard-rv.img`。在 `malou:/$` 提示符下可以试用 `uname -m` 和 `ls /bin | wc -l`。输入 `exit` 关机。交互终端使用临时盘，退出后清理本次写入的文件。

比赛模式使用 `make qemu`，请先按[构建与运行指南](docs/build-and-run.md)准备测试盘的工作副本。测试镜像和交叉编译器由使用者自行准备。

## 开源许可

© 2026 Malou 队伍

- 内核源码、构建脚本和配套工具采用 [Apache License 2.0（Apache-2.0）](LICENSE)。
- 技术文档（含设计报告）和答辩材料（含汇报幻灯片、演示视频）采用 [知识共享署名-相同方式共享 4.0 国际许可协议（CC BY-SA 4.0）](docs/LICENSE)。

以上许可适用于 Malou 队伍有权授权的内容。第三方代码、引用资料和音视频素材按其各自的许可或授权使用。
