/*
 * RISC-V64 平台硬件抽象层实现
 * 包含：Hart 标识、中断开关、内存屏障、MMIO 读写、FDT 时钟解析、SBI 定时器、Goldfish RTC 与关机。
 */
#include <hal/hal.h>

#define SBI_SRST 0x53525354UL  /* SBI 系统复位/关机扩展号 */
#define SBI_TIME 0x54494d45UL  /* SBI 定时器扩展号 */
static uint64_t timebase;      /* 从 FDT 解析出的定时器基准频率（Hz） */

/* 将启动核号存入 tp 寄存器，供 hal_hart_id 快速读取 */
/**
 * hal_cpu_init() - 初始化当前核的每核寄存器标识（RV64 写入 tp）。
 * @boot_hart: 输入只读；OpenSBI 传入的当前核 hart ID。
 *
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_cpu_init(uint64_t boot_hart) { __asm__ volatile("mv tp, %0" :: "r"(boot_hart)); }
/**
 * hal_hart_id() - 读取当前核的硬件线程号（hart ID）。
 *
 * 调用者必须已在启动阶段调用过 hal_cpu_init() 初始化 tp 寄存器。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 当前核启动时由 OpenSBI 传入的 hart ID。
 */
uint64_t hal_hart_id(void) {
    uint64_t hart;
    __asm__ volatile("mv %0, tp" : "=r"(hart));
    return hart;
}
/**
 * hal_irq_enable() - 开启当前核 S-mode 全局中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_enable(void) { __asm__ volatile("csrsi sstatus, 2" ::: "memory"); }
/**
 * hal_irq_disable() - 关闭当前核 S-mode 全局中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_disable(void) { __asm__ volatile("csrci sstatus, 2" ::: "memory"); }
/**
 * hal_irq_save() - 原子保存当前中断使能状态并关闭 S-mode 中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 供 hal_irq_restore() 恢复的不透明状态值。
 */
hal_irq_state hal_irq_save(void) {
    uint64_t old;
    __asm__ volatile("csrrc %0, sstatus, %1" : "=r"(old) : "r"(2UL) : "memory");
    return old & 2;
}
/**
 * hal_irq_restore() - 恢复由 hal_irq_save() 保存的中断使能状态。
 * @state: 输入只读；此前由当前核 hal_irq_save() 返回的不透明状态值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_restore(hal_irq_state state) {
    if (state) hal_irq_enable(); else hal_irq_disable();
}
/**
 * hal_wfi() - 令当前核进入低功耗等待中断状态（WFI）。
 *
 * Context: 进程/空闲或次核停驻上下文；不获取锁；可能阻塞至下一中断到达。
 */
void hal_wfi(void) { __asm__ volatile("wfi" ::: "memory"); }
/**
 * hal_mb() - 执行全向内存屏障（fence rw, rw）。
 *
 * 用于在 DMA/VirtIO 共享描述符与 MMIO 通知之间禁止读写越界重排。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mb(void) { __asm__ volatile("fence rw, rw" ::: "memory"); }
/**
 * hal_rmb() - 执行读内存屏障（fence r, rw）。
 *
 * 确保先前对设备完成环（used ring）的读取先于后续负载读取生效。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_rmb(void) { __asm__ volatile("fence r, rw" ::: "memory"); }
/**
 * hal_wmb() - 执行写内存屏障（fence w, rw）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_wmb(void) { __asm__ volatile("fence w, rw" ::: "memory"); }

/**
 * hal_mmio_read8() - 从 MMIO 寄存器读取 8 位无符号值。
 * @a: 输入只读；已映射的有效 MMIO 寄存器地址（单位 bytes）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 8 位值。
 */
uint8_t hal_mmio_read8(uintptr_t a) { return *(volatile uint8_t *)a; }
/**
 * hal_mmio_read16() - 从 MMIO 寄存器读取 16 位无符号值。
 * @a: 输入只读；2 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 16 位值。
 */
uint16_t hal_mmio_read16(uintptr_t a) { return *(volatile uint16_t *)a; }
/**
 * hal_mmio_read32() - 从 MMIO 寄存器读取 32 位无符号值。
 * @a: 输入只读；4 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 32 位值。
 */
uint32_t hal_mmio_read32(uintptr_t a) { return *(volatile uint32_t *)a; }
/**
 * hal_mmio_read64() - 从 MMIO 寄存器读取 64 位无符号值。
 * @a: 输入只读；8 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 64 位值。
 */
uint64_t hal_mmio_read64(uintptr_t a) { return *(volatile uint64_t *)a; }
/**
 * hal_mmio_write8() - 向 MMIO 寄存器写入 8 位无符号值。
 * @a: 输入只读；已映射的有效 MMIO 寄存器地址。
 * @v: 输入只读；待写入的 8 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write8(uintptr_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
/**
 * hal_mmio_write16() - 向 MMIO 寄存器写入 16 位无符号值。
 * @a: 输入只读；2 字节对齐的有效 MMIO 寄存器地址。
 * @v: 输入只读；待写入的 16 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write16(uintptr_t a, uint16_t v) { *(volatile uint16_t *)a = v; }
/**
 * hal_mmio_write32() - 向 MMIO 寄存器写入 32 位无符号值。
 * @a: 输入只读；4 字节对齐的有效 MMIO 寄存器地址。
 * @v: 输入只读；待写入的 32 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
/**
 * hal_mmio_write64() - 向 MMIO 寄存器写入 64 位无符号值。
 * @a: 输入只读；8 字节对齐的有效 MMIO 寄存器地址。
 * @v: 输入只读；待写入的 64 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write64(uintptr_t a, uint64_t v) { *(volatile uint64_t *)a = v; }

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int string_equal(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
/* 解析设备树（FDT）中的 /cpus/timebase-frequency 属性，初始化时钟频率 */
/**
 * hal_timer_init() - 从设备树（FDT）解析 /cpus/timebase-frequency 并缓存基准频率。
 * @fdt: 输入只读；OpenSBI 传入的设备树物理基址，可为 NULL（为 NULL 时频率保持 0）。
 *
 * 注意：写入全局静态变量 timebase，仅可在启动早期单核初始化阶段调用。
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_timer_init(const void *fdt) {
    const uint8_t *d = fdt;
    timebase = 0;
    if (!d || be32(d) != 0xd00dfeed) return;
    uint32_t total = be32(d + 4), so = be32(d + 8), str = be32(d + 12);
    if (total < 40 || so >= total || str >= total) return;
    const uint8_t *p = d + so, *end = d + total;
    int depth = 0, cpu_depth = -1;
    while (p + 4 <= end) {
        uint32_t token = be32(p); p += 4;
        if (token == 1) {
            const char *name = (const char *)p;
            while (p < end && *p) p++;
            if (p == end) return;
            p = (const uint8_t *)(((uintptr_t)(p + 1) + 3) & ~(uintptr_t)3);
            depth++;
            if (depth == 2 && string_equal(name, "cpus")) cpu_depth = depth;
        } else if (token == 2) {
            if (depth == cpu_depth) cpu_depth = -1;
            depth--;
        } else if (token == 3) {
            if (p + 8 > end) return;
            uint32_t len = be32(p), off = be32(p + 4); p += 8;
            if (off < total - str && len == 4 && p + len <= end && cpu_depth == depth &&
                string_equal((const char *)(d + str + off), "timebase-frequency")) {
                timebase = be32(p); return;
            }
            if (p + len > end) return;
            p = (const uint8_t *)(((uintptr_t)(p + len) + 3) & ~(uintptr_t)3);
        } else if (token == 4) {
            continue;
        } else if (token == 9) {
            return;
        } else return;
    }
}
/**
 * hal_timer_freq() - 返回已缓存的硬件计时器基准频率。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 计时器频率（单位 Hz）；未初始化或 FDT 缺失时为 0。
 */
uint64_t hal_timer_freq(void) { return timebase; }
/**
 * hal_timer_ticks() - 读取当前核单调递增的硬件计时器计数器（RV64 rdtime）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 当前硬件计时器 tick 值（单位 ticks，频率由 hal_timer_freq() 给出）。
 */
uint64_t hal_timer_ticks(void) {
    uint64_t ticks;
    __asm__ volatile("rdtime %0" : "=r"(ticks));
    return ticks;
}
/**
 * hal_timer_set_next() - 通过 SBI TIME 扩展设置下一次 S-mode 定时器中断到期时刻。
 * @deadline: 输入只读；绝对到期 tick 值（单位 ticks，UINT64_MAX 表示关闭定时中断）。
 *
 * 会同时置位 sie.STIE 允许定时器中断送达。
 * Context: 调度、睡眠或定时器中断处理上下文；不可休眠，中断安全；不获取锁。
 */
void hal_timer_set_next(uint64_t deadline) {
    register uint64_t a0 __asm__("a0") = deadline;
    register uint64_t a6 __asm__("a6") = 0;
    register uint64_t a7 __asm__("a7") = SBI_TIME;
    /* SBI returns a pair in a0/a1 even if TIME has no payload. */
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a6), "r"(a7) : "a1", "memory");
    __asm__ volatile("li t0, 32; csrs sie, t0" ::: "t0", "memory");
}
/**
 * hal_timer_wait_until() - 在内核态通过 WFI 低功耗等待直至硬件计时器达到 deadline。
 * @deadline: 输入只读；目标绝对 tick 值（单位 ticks）。
 *
 * 等待期间保持全局中断关闭，并由局部使能的 STIE 唤醒 WFI。
 * Context: schedule_next() 无可运行任务时的空闲等待上下文；不获取锁。
 */
void hal_timer_wait_until(uint64_t deadline) {
    hal_irq_state interrupts = hal_irq_save();
    hal_timer_set_next(deadline);
    while (hal_timer_ticks() < deadline) hal_wfi();
    hal_timer_set_next(UINT64_MAX);
    hal_irq_restore(interrupts);
}
/* 读取 Goldfish RTC 的 64 位 UTC 纳秒时间戳（使用高位 Sv39 别名避开低地址用户 ELF） */
/**
 * hal_rtc_nanoseconds() - 读取平台 Goldfish RTC 的 64 位 UTC 纳秒时间戳。
 *
 * 通过高位 Sv39 别名 0xffffffc000101000 访问，避免与低地址用户 ELF 映射冲突；
 * 先读低 32 位再读高 32 位以满足 Goldfish RTC 硬件锁存时序。
 * Context: 任意内核上下文（已激活含高位 RTC 映射的页表或处于直通模式）；不可休眠，中断安全；不获取锁。
 * Return: 自 Unix 纪元起的 UTC 时间（单位 ns）。
 */
uint64_t hal_rtc_nanoseconds(void) {
    /* High Sv39 alias avoids static user ELFs that legitimately cover 0x101000. */
    uint64_t satp;
    __asm__ volatile("csrr %0, satp" : "=r"(satp));
    uintptr_t rtc = satp ? 0xffffffc000101000UL : 0x00101000UL;
    uint64_t low = hal_mmio_read32(rtc);
    uint64_t high = hal_mmio_read32(rtc + 4);
    return high << 32 | low;
}
/* 返回 QEMU virt 平台 16550 UART 串口基址 */
/**
 * hal_uart_base() - 返回平台调试串口（16550 UART）MMIO 基址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: UART 寄存器物理基址（QEMU virt 为 0x10000000）。
 */
uintptr_t hal_uart_base(void) { return 0x10000000UL; }
/* 返回第 slot 个 VirtIO-MMIO 设备槽位的寄存器基址（最多 8 个槽位） */
/**
 * hal_virtio_mmio_base() - 返回第 slot 个 VirtIO-MMIO 设备槽位的寄存器基址。
 * @slot: 输入只读；槽位编号，有效范围 0..7。
 *
 * Context: 启动探测与块驱动上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应槽位 MMIO 基址；slot >= 8 时返回 0。
 */
uintptr_t hal_virtio_mmio_base(unsigned slot) {
    return slot < 8 ? 0x10001000UL + (uintptr_t)slot * 0x1000 : 0;
}
/* 通过 SBI SRST 扩展主动触发系统关机（poweroff） */
/**
 * hal_shutdown() - 通过 SBI SRST 扩展触发整机主动关机（poweroff）。
 * @failed: 输入只读；0 表示正常关机，非 0 表示失败关机状态码。
 *
 * 此函数永不返回；若 SBI 调用未立即停机则循环执行 hal_wfi()。
 * Context: 关机路径（调用方须先完成文件系统写回与串口排空）；不可休眠；不获取锁。
 */
void hal_shutdown(int failed) {
    register uint64_t a0 __asm__("a0") = 0;
    register uint64_t a1 __asm__("a1") = failed ? 1 : 0;
    register uint64_t a6 __asm__("a6") = 0;
    register uint64_t a7 __asm__("a7") = SBI_SRST;
    __asm__ volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
    for (;;) hal_wfi();
}

#define PLIC_BASE 0x0c000000UL
#define PLIC_SENABLE(hart)   (PLIC_BASE + 0x2080UL + (hart) * 0x100UL)
#define PLIC_STHRESH(hart)   (PLIC_BASE + 0x201000UL + (hart) * 0x2000UL)
#define PLIC_SCLAIM(hart)    (PLIC_BASE + 0x201004UL + (hart) * 0x2000UL)

static uint64_t plic_hart;

/**
 * hal_plic_init() - 配置当前 hart 的 PLIC 优先级与 S 态中断使能。
 *
 * 启用设备中断源 1 至 8，并将门限设为 0。
 * Context: 启动时的当前 hart；执行 MMIO，不休眠；
 * 调用者必须保证 PLIC 窗口已映射。
 */
void hal_plic_init(void) {
    plic_hart = hal_hart_id();
    for (uint32_t irq = 1; irq <= 8; irq++) {
        hal_mmio_write32(PLIC_BASE + (uintptr_t)irq * 4, 1);
    }
    hal_mmio_write32(PLIC_SENABLE(plic_hart), 0x1feU);
    hal_mmio_write32(PLIC_STHRESH(plic_hart), 0);
    uint64_t seie = 1UL << 9;
    __asm__ volatile("csrs sie, %0" :: "r"(seie) : "memory");
}

/**
 * hal_plic_claim() - 从 PLIC 取得当前待处理设备中断。
 * Context: S 态外部中断路径；执行 MMIO，不休眠。
 * Return: 中断源编号；0 表示无可领取中断。
 */
uint32_t hal_plic_claim(void) {
    return hal_mmio_read32(PLIC_SCLAIM(plic_hart));
}

/**
 * hal_plic_complete() - 向 PLIC 确认已处理的中断。
 * @irq: 输入参数，已领取的中断源编号；0 无操作。
 * Context: S 态外部中断路径；执行 MMIO，不休眠；
 * 调用者必须先完成对应设备的中断确认。
 */
void hal_plic_complete(uint32_t irq) {
    if (irq) hal_mmio_write32(PLIC_SCLAIM(plic_hart), irq);
}

#define SBI_RFNC 0x52464e43UL

/**
 * hal_sbi_rfence_sfence_vma_asid() - 请求其他 hart 失效指定 ASID 的页表项。
 * @hart_mask: 输入参数，目标 hart 位掩码；0 无操作。
 * @start: 输入参数，虚拟地址起点，单位为字节。
 * @size: 输入参数，失效范围长度，单位为字节。
 * @asid: 输入参数，目标地址空间 ASID。
 *
 * 页表更新后使用 SBI 远程 fence 防止目标 hart 保留旧翻译。
 * Context: 页表更新路径；同步 SBI ecall，不休眠；
 * 调用者必须保证目标掩码与页表活跃 hart 集一致。
 */
void hal_sbi_rfence_sfence_vma_asid(uint64_t hart_mask, uint64_t start,
                                    uint64_t size, uint64_t asid) {
    if (!hart_mask) return;
    register uint64_t a0 __asm__("a0") = hart_mask;
    register uint64_t a1 __asm__("a1") = 0;
    register uint64_t a2 __asm__("a2") = start;
    register uint64_t a3 __asm__("a3") = size;
    register uint64_t a4 __asm__("a4") = asid;
    register uint64_t a6 __asm__("a6") = 2;
    register uint64_t a7 __asm__("a7") = SBI_RFNC;
    __asm__ volatile("ecall"
                     : "+r"(a0), "+r"(a1)
                     : "r"(a2), "r"(a3), "r"(a4), "r"(a6), "r"(a7)
                     : "memory");
}
