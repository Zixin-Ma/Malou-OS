# M1 HAL 与目录重构（2026-11-28）

> 早期记录 · `509340a` · [开发历程](../README.md)

本轮只调整模块边界和目录，不增加系统调用或 LoongArch 构建目标。基线为 `basic` 分支的 M0 标准诊断及 15 个可直接运行的 basic 单项；完整 `run-all.sh` 仍不属于已通过基线。用户最新指定的验收环境为 `zhouzhouyi/os-contest:20260510` 中 QEMU 10.0.2，覆盖旧文档的 9.2.1 记录。三个 `testsuits-for-oskernel-*` 目录及标准资料未修改。

## 文件映射

| 重构前 | 重构后 | 职责 |
|---|---|---|
| `kernel/boot.S`, `user.S`, `linker.ld` | `kernel/arch/riscv64/` 同名文件 | S-mode 入口、trap/FP 帧、链接布局 |
| `kernel/vm.c` | `kernel/mm/vm.c` + `kernel/arch/riscv64/mmu.c` | VMA/帧/缺页策略与 Sv39 PTE/TLB 分离 |
| `kernel/virtio.c` | `kernel/drivers/virtio_blk.c` | 块设备；寄存器和屏障走 HAL |
| `kernel/main.c` | `kernel/proc/init.c` + `kernel/lib/{string,log}.c` + `kernel/drivers/uart.c` + `kernel/arch/riscv64/{platform,trap}.c` | 启动编排与通用库、设备、固件分离 |
| `kernel/task.c` | `kernel/syscall/dispatch.c` | 当前单任务 syscall 与 fd 实现，trap frame 仅通过 HAL 访问 |
| `kernel/exec.c`, `elf.c` | `kernel/proc/` 同名文件 | 程序装载 |
| `kernel/ext4.c` | `kernel/fs/ext4.c` | EXT4 读取 |
| `kernel/kernel.h` | `kernel/include/kernel.h` | 公共内核契约 |
| 无 | `kernel/include/hal/hal.h`、`kernel/arch/riscv64/include/hal/target.h`、`kernel/arch/riscv64/private.h` | 公共 HAL、目标页几何、私有 trap 帧布局 |

## HAL 契约和依赖

- CPU：`hal_irq_enable/disable/save/restore`、`hal_hart_id`、`hal_wfi`、`hal_mb/rmb/wmb`。设备驱动通过 `hal_mmio_read/write{8,16,32,64}` 访问寄存器。
- Trap：`hal_tf_kind/fault_address/raw_cause`、`hal_tf_syscall_nr/arg/set_ret`、PC/SP/TLS 访问和 `hal_tf_advance_syscall_pc`；`hal_extract_clone_args` 按 RV ABI 归一化 flags、stack、ptid、tls、ctid。`hal_tf_copy_fp` 是未来 clone 的 FP 上下文复制钩子；当前用户 trap 汇编仍完整保存/恢复 32 个 FP 寄存器和 FCSR。
- MMU：公共权限 `HAL_PTE_R/W/X/U` 与硬件位分离；`hal_pt_create/destroy/map/unmap/protect/lookup/activate` 封装 Sv39。`hal_tlb_flush_all/page` 与 `hal_icache_sync` 分开；`HAL_PAGE_SIZE/SHIFT` 由目标架构头定义。EXT4 的 4096 是文件系统块布局，不是公共页大小定义。
- 时钟/平台：`hal_timer_ticks/freq/set_next/wait_until`、`hal_rtc_nanoseconds`、`hal_shutdown`。OpenSBI TIME/SRST、CSR 与 QEMU virt MMIO 基址仅在 `arch/riscv64` 中。

公共层和驱动只包含 `kernel.h` 或 `hal/hal.h`，不包含 `arch/riscv64/private.h`。`mm/vm.c` 把帧分配/释放回调传给 `hal_pt_create`，因此架构页表实现不依赖公共 MM 的具体对象；`proc` 和 `syscall` 调用 MM、FS、设备与 HAL，HAL 不调用上层业务。`arch/riscv64/trap.c` 仅通过启动时传入的 fatal 回调通知上层。当前 `syscall/dispatch.c` 仍承载少量单任务状态，本轮保持逻辑原样，后续进程模型成熟后再拆分，避免仅为目录形式增加接口。

## 验证与局限

命令、退出码及逐项断言见 [阶段测试报告](test-report.md) 的 HAL 重构章节，原始日志在 `docs/logs/hal-*`。`M1_VM_TEST` 还验证 map、protect、lookup、unmap 和 TLB 接口；RV64 私有 trap 帧用编译期 `sizeof/offsetof` 断言锁定汇编槽位。公共层的 asm/CSR/RV 寄存器槽位扫描为零；`mm/vm.c` 的 `0x10000000` 是 mmap 长度限制，`syscall` 的 `4096` 是当前 EXT4 stat 块大小，`fs/ext4.c` 的 4096 是已支持的文件系统块布局。当前仍无完整 basic 全组验收，不能据本次架构重构合并主分支。
