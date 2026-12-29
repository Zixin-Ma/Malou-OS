/*
 * RISC-V64 HAL 的公共地址空间尺寸定义。
 * 所属子系统：arch/riscv64 与架构无关的 HAL 接口。
 * 对外接口：页大小、用户地址上界与内核物理内存直映窗口。
 * 架构假设：采用 4 KiB 页及 Sv39 用户地址空间的低半区；
 * 本文件仅提供常量，不管理共享状态或锁。
 */
#ifndef HAL_TARGET_H
#define HAL_TARGET_H

/* Selected architecture's public geometry; no Sv39 encoding escapes here. */
/* HAL_PAGE_SHIFT 表示页大小的二进制位移量，单位为位。 */
#define HAL_PAGE_SHIFT 12U
/* HAL_PAGE_SIZE 表示页大小，单位为字节。 */
#define HAL_PAGE_SIZE (1UL << HAL_PAGE_SHIFT)
/* HAL_USER_TOP 是用户虚拟地址的排他上界，单位为字节。 */
#define HAL_USER_TOP (1UL << 38)
/* 每个用户页表都保留的内核物理内存恒等映射。 */
#define HAL_RAM_DIRECT_BASE 0x80000000UL
#define HAL_RAM_DIRECT_END  0xc0000000UL

#define HAL_DIRECT_OFFSET 0UL
/**
 * HAL_DMA_ADDRESS() - 将直映区指针解释为 VirtIO DMA 地址。
 * @p: 输入只读；位于恒等映射物理窗口的有效指针，不可为 NULL。
 * Context: 设备描述符构造时；不可休眠；调用者须保证缓冲区在设备访问期间有效。
 * Return: 与物理地址相同的机器字 DMA 地址。
 */
#define HAL_DMA_ADDRESS(p) ((uintptr_t)(p))
#define HAL_ELF_MACHINE 243
#define HAL_MACHINE_NAME "riscv64"
#define HAL_ELF_LABEL "RISC-V"
#define HAL_LINUX_RELEASE "5.15.0"
#define HAL_MUSL_LOADER "/lib/ld-musl-riscv64.so.1"
#define HAL_MUSL_ALT_LOADER "/lib/ld-musl-riscv64-sf.so.1"
#define HAL_GLIBC_LOADER "/lib/ld-linux-riscv64-lp64d.so.1"
#define HAL_GLIBC_ALT_LOADER "/lib/ld-linux-riscv64-lp64.so.1"
#define HAL_BRK_LIMIT 0x20000000UL
#define HAL_LAZY_FP 1
#define HAL_USER_COPY_FAST 1
#define HAL_PLIC 1
#define HAL_STATX 1

#endif
