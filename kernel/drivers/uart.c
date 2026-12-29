/*
 * QEMU virt 16550 UART 的同步控制台输出。
 * 所属子系统：drivers/console；通过 HAL MMIO 接口访问 UART。
 * 调用者必须串行化多个任务的输出；轮询期间不可休眠，本文件不持有锁。
 */
#include "kernel.h"

#ifdef MALOU_SHELL
/* 16550 LSR.DR 置位才读接收寄存器。无输入时交回调度器。 */
int console_try_getc(void) {
    uintptr_t base = hal_uart_base();
    if (!(hal_mmio_read8(base + 5) & 1U)) return -1;
    return hal_mmio_read8(base);
}
#endif

/**
 * console_putc() - 等待发送寄存器就绪并写出一个字节。
 * @c: 输入只读；待输出的字节，按无符号 8 位值写入 UART。
 *
 * Context: 可在内核或陷入上下文调用；不可休眠；调用者必须串行化控制台写入。
 */
void console_putc(char c) {
    uintptr_t base = hal_uart_base();
    while (!(hal_mmio_read8(base + 5) & 0x20)) { }
    hal_mmio_write8(base, (uint8_t)c);
}
/**
 * console_drain() - 等待 UART 移位寄存器发完已排队的字节。
 *
 * Context: 可在内核上下文调用；不可休眠；调用者必须串行化控制台访问。
 */
void console_drain(void) {
    uintptr_t base = hal_uart_base();
    while (!(hal_mmio_read8(base + 5) & 0x40)) { }
}
