/*
 * LoongArch64 平台中断、MMIO、时钟和停机 HAL。
 * CPUCFG 提供时钟频率，Goldfish RTC 提供历元；MMIO 经未缓存窗口访问。
 */
#include <hal/hal.h>
#include "private.h"

#define IO_WINDOW 0x8000000000000000UL
#define RTC_BASE 0x100d0100UL
static uint64_t frequency, epoch_ns, epoch_ticks;

/**
 * hal_cpu_init() - 完成当前 LoongArch 平台的 CPU 初始化入口。
 * @hart: 输入只读；硬件核编号，当前实现无需额外设置。
 * Context: 启动路径；不休眠，不获取锁。
 */
void hal_cpu_init(uint64_t hart) { (void)hart; }
/**
 * hal_hart_id() - 读取当前硬件核编号。
 * Context: 任意内核上下文；不休眠，不获取锁。
 * Return: CSR 中的硬件核标识。
 */
uint64_t hal_hart_id(void) { return csr_read(0x20); }
/**
 * irq_exchange() - 原子替换本核中断使能位并返回先前状态。
 * @bits: 输入只读；中断开关位，零为关闭，位 2 为开启。
 * Context: 本核中断控制路径；不休眠。
 * Return: 原中断使能位掩码。
 */
static unsigned long irq_exchange(unsigned long bits) {
    __asm__ volatile("csrxchg %0, %1, 0" : "+r"(bits) : "r"(4UL) : "memory");
    return bits & 4;
}
/**
 * hal_irq_enable() - 开启本核可屏蔽中断。
 * Context: 本核中断控制路径；不休眠。
 */
void hal_irq_enable(void) { irq_exchange(4); }
/**
 * hal_irq_disable() - 关闭本核可屏蔽中断。
 * Context: 本核中断控制路径；不休眠。
 */
void hal_irq_disable(void) { irq_exchange(0); }
/**
 * hal_irq_save() - 保存并关闭本核中断。
 * Context: 临界区入口；不休眠。
 * Return: 原中断状态，必须在同一核恢复。
 */
hal_irq_state hal_irq_save(void) { return irq_exchange(0); }
/**
 * hal_irq_restore() - 恢复先前保存的本核中断状态。
 * @state: 输入只读；同一核 hal_irq_save() 的返回值。
 * Context: 对应临界区出口；不休眠。
 */
void hal_irq_restore(hal_irq_state state) { irq_exchange(state); }
/**
 * hal_wfi() - 等待本核可处理事件唤醒。
 * Context: 空闲或定时等待路径；当前执行流可能阻塞至中断。
 */
void hal_wfi(void) { __asm__ volatile("idle 0" ::: "memory"); }
/**
 * hal_mb() - 排序本核屏障前后的内存与设备访问。
 * Context: 设备和并发同步路径；不休眠。
 */
void hal_mb(void) { __asm__ volatile("dbar 0" ::: "memory"); }
/**
 * hal_rmb() - 阻止屏障后的读取越过先前设备读取。
 * Context: 设备完成队列读取路径；不休眠。
 */
void hal_rmb(void) { hal_mb(); }
/**
 * hal_wmb() - 阻止设备通知越过先前描述符写入。
 * Context: 设备提交路径；不休眠。
 */
void hal_wmb(void) { hal_mb(); }
/**
 * MMIO() - 为指定访问宽度生成 LoongArch MMIO 读写函数。
 * @width: 输入；8、16、32 或 64 位，编译期常量。
 *
 * 生成的函数通过易失访问保持设备寄存器访问；调用者仍须满足设备要求的访问顺序。
 * Context: 编译期展开；运行时访问不可休眠，不获取锁。
 */
#define MMIO(width) \
uint##width##_t hal_mmio_read##width(uintptr_t a) { return *(volatile uint##width##_t *)(IO_WINDOW | a); } \
void hal_mmio_write##width(uintptr_t a, uint##width##_t v) { *(volatile uint##width##_t *)(IO_WINDOW | a) = v; }
MMIO(8)
MMIO(16)
MMIO(32)
MMIO(64)
/**
 * hal_uart_base() - 返回平台 UART 的 MMIO 物理基址。
 * Context: 控制台访问路径；不休眠。
 * Return: 固定 UART 物理地址。
 */
uintptr_t hal_uart_base(void) { return 0x1fe001e0; }
/**
 * hal_timer_ticks() - 读取硬件时间计数器。
 * Context: 任意内核上下文；不休眠。
 * Return: 单调增长的 rdtime.d 计数，单位为硬件 tick。
 */
uint64_t hal_timer_ticks(void) {
    uint64_t t;
    __asm__ volatile("rdtime.d %0, $zero" : "=r"(t));
    return t;
}
/**
 * cpucfg() - 读取指定 CPUCFG 寄存器。
 * @index: 输入只读；CPUCFG 索引。
 * Context: 平台初始化路径；不休眠。
 * Return: 寄存器的 32 位值。
 */
static unsigned cpucfg(unsigned index) {
    unsigned result;
    __asm__("cpucfg %0, %1" : "=r"(result) : "r"(index));
    return result;
}
/**
 * leap_days() - 计算公历起点至给定年份的累计闰年数。
 * @y: 输入只读；包含端点的公历年份。
 * Context: RTC 历元换算路径；不休眠。
 * Return: 累计闰年数。
 */
static unsigned leap_days(unsigned y) { return y / 4 - y / 100 + y / 400; }

/**
 * hal_timer_init() - 从 CPUCFG 与 Goldfish RTC 建立时间频率和历元。
 * @fdt: 输入只读；平台设备树指针，当前实现未使用，可为 NULL。
 *
 * 两次读取年份包围时分秒采样，避免跨年边界产生撕裂的 RTC 值。
 * Context: 启动阶段；调用者必须排除并发初始化；MMIO 不休眠。
 */
void hal_timer_init(const void *fdt) {
    (void)fdt;
    unsigned ratio = cpucfg(5);
    if ((ratio >> 16) != 0)
        frequency = (uint64_t)cpucfg(4) * (ratio & 0xffff) / (ratio >> 16);
    csr_write(0x4, 1UL << 11);
    hal_mmio_write32(RTC_BASE + 0x40, hal_mmio_read32(RTC_BASE + 0x40) | 0x900);
    unsigned year, toy;
    do {
        year = hal_mmio_read32(RTC_BASE + 0x30);
        toy = hal_mmio_read32(RTC_BASE + 0x2c);
    } while (year != hal_mmio_read32(RTC_BASE + 0x30));
    year += 1900;
    unsigned month = toy >> 26, day = (toy >> 21) & 31;
    static const unsigned before_month[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    if (year >= 1970 && month && month <= 12 && day) {
        uint64_t days = (year - 1970) * 365UL + leap_days(year - 1) - leap_days(1969);
        days += before_month[month - 1] + day - 1;
        if (month > 2) days += leap_days(year) - leap_days(year - 1);
        epoch_ns = (days * 86400 + ((toy >> 16) & 31) * 3600 +
                   ((toy >> 10) & 63) * 60 + ((toy >> 4) & 63)) * 1000000000UL;
    }
    epoch_ticks = hal_timer_ticks();
}
/**
 * hal_timer_freq() - 返回已发现的时间计数器频率。
 * Context: 时钟初始化后；不休眠。
 * Return: 每秒 tick 数；尚未初始化时可能为零。
 */
uint64_t hal_timer_freq(void) { return frequency; }
/**
 * hal_rtc_nanoseconds() - 将启动后 tick 增量加到 RTC 历元。
 * Context: 时钟初始化后；不休眠；调用者必须保证频率非零。
 * Return: RTC 时间，单位为纳秒。
 */
uint64_t hal_rtc_nanoseconds(void) {
    uint64_t elapsed = hal_timer_ticks() - epoch_ticks;
    return epoch_ns + elapsed / frequency * 1000000000UL + elapsed % frequency * 1000000000UL / frequency;
}
/**
 * hal_timer_set_next() - 设置本核下次定时器到期时刻。
 * @deadline: 输入只读；绝对硬件 tick；UINT64_MAX 表示关闭定时器。
 * Context: 调度器定时路径；不休眠；调用者必须串行化本核定时器编程。
 */
void hal_timer_set_next(uint64_t deadline) {
    csr_write(0x41, 0);
    csr_write(0x44, 1);
    if (deadline == UINT64_MAX) return;
    uint64_t now = hal_timer_ticks();
    uint64_t delay = deadline > now ? deadline - now : 1;
    csr_write(0x41, ((delay + 3) & ~3UL) | 1);
}
/**
 * hal_timer_wait_until() - 反复空闲等待直到硬件计数达到期限。
 * @deadline: 输入只读；绝对硬件 tick。
 * Context: 允许等待的启动或空闲路径；会在 IDLE 中阻塞。
 */
void hal_timer_wait_until(uint64_t deadline) {
    hal_timer_set_next(deadline);
    /* 全局中断屏蔽期间，局部使能的定时器仍可唤醒 IDLE。 */
    while (hal_timer_ticks() < deadline) hal_wfi();
    hal_timer_set_next(UINT64_MAX);
}
/**
 * hal_shutdown() - 请求平台电源控制寄存器关闭虚拟机。
 * @failed: 输入只读；退出状态，当前设备接口不消费该值。
 * Context: 内核收尾路径；不返回；调用者必须先同步持久化数据。
 */
void hal_shutdown(int failed) {
    (void)failed;
    hal_mmio_write8(0x100e001c, 0x34);
    for (;;) hal_wfi();
}
