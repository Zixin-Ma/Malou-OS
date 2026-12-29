# 第五阶段：架构热路径、等待与多核（R3–R5）

## 阶段目标

缩短用户陷入、上下文切换和 I/O 等待路径，同时把单核可用的页表与页引用协议扩展到多核。

## 增加了什么

- R3 建立 Lazy FPU 状态机、使用 `sstatus.SUM` 的快速用户拷贝与异常表修复、Sv39 ASID、单页 TLB 失效，以及有序 VMA 的二分查找和最近命中缓存。见 [`trap.c`](../../kernel/arch/riscv64/trap.c)、[`mmu.c`](../../kernel/arch/riscv64/mmu.c)、[`vm.c`](../../kernel/mm/vm.c)。
- R4 加入统一 WaitQueue 协议，管道在实际等待者间唤醒；PLIC 外部中断和 VirtIO-Blk 多槽队列减少串行轮询。见 [`waitqueue.c`](../../kernel/syscall/waitqueue.c)、[`virtio_blk.c`](../../kernel/drivers/virtio_blk.c)。
- R5 加入 per-CPU 空闲帧缓存、自旋锁、原子引用及跨核 SBI IPI TLB shootdown。条件受限的 page stealing 路径存在，但默认关闭。见 [`percpu.h`](../../kernel/include/percpu.h)、[`spinlock.h`](../../kernel/include/spinlock.h)、[`vm.c`](../../kernel/mm/vm.c)。

## 删除或收敛了什么

用户陷入不再无条件保存整组浮点寄存器；管道唤醒不再由唤醒者跨 `mm` 代拷贝；只在本地失效 TLB 的假设扩展为远端同步协议。这些是热路径和同步方式的替换，不能理解为删除浮点保存、用户拷贝或页表失效功能。

## 为什么这样做

多数 syscall 不使用浮点，频繁全量保存会拖慢陷入。等待队列避免扫描全部任务，但必须在条件检查、登记和唤醒之间保持一致。多核下更改 PTE 后若远端仍持有旧 TLB，COW 与权限保护会失效，因此优化必须同时覆盖 shootdown。

## 验证记录

R3–R5 的专项和 SMP 记录见 [逐轮进度](../progress.md)。Page stealing 默认关闭，不能把它计入当前性能来源。本轮未运行性能对照。

[阶段与提交对照](README.md)
