/*
 * LoongArch64 HAL 的地址空间与用户 ABI 常量。页大小为 4 KiB，
 * DMA 地址从直接映射指针提取低 48 位；本文件不持有运行时状态或锁。
 * 该架构目前作为可选移植目标，当前比赛构建以 RISC-V64 为准。
 */
#ifndef HAL_TARGET_H
#define HAL_TARGET_H
#define HAL_PAGE_SHIFT 12U
#define HAL_PAGE_SIZE (1UL << HAL_PAGE_SHIFT)
#define HAL_USER_TOP (1UL << 38)
#define HAL_DIRECT_OFFSET 0x9000000000000000UL
#define HAL_RAM_DIRECT_BASE HAL_DIRECT_OFFSET
#define HAL_RAM_DIRECT_END (HAL_DIRECT_OFFSET + (1UL << 48))
/**
 * HAL_DMA_ADDRESS() - 从直映指针提取设备可见的物理地址。
 * @p: 输入只读；有效直映区指针，不可为 NULL；设备访问期间须保持映射与缓冲区有效。
 * Context: DMA 描述符构造时；不可休眠；不获取锁。
 * Return: 指针低 48 位表示的 DMA 地址。
 */
#define HAL_DMA_ADDRESS(p) ((uintptr_t)(p) & ((1UL << 48) - 1))
#define HAL_ELF_MACHINE 258
#define HAL_ELF_ABI_MASK 7
#define HAL_MACHINE_NAME "loongarch64"
#define HAL_ELF_LABEL "LoongArch"
#define HAL_LINUX_RELEASE "5.19.0-oscmp"
#define HAL_GLIBC_LOADER "/lib/ld-linux-loongarch-lp64d.so.1"
#define HAL_GLIBC_ALT_LOADER "/lib64/ld-linux-loongarch-lp64d.so.1"
#define HAL_MUSL_LOADER "/lib64/ld-musl-loongarch-lp64d.so.1"
#define HAL_MUSL_ALT_LOADER "/lib/ld-musl-loongarch-lp64d.so.1"
#define HAL_BRK_LIMIT HAL_USER_TOP
#define HAL_VIRTIO_PCI 1
#define HAL_STATX 1
#define HAL_SUITE_LD_ENV "LD_LIBRARY_PATH=/lib:/usr/lib"
#endif
