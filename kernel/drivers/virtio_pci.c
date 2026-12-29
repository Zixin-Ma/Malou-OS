/*
 * LoongArch LS7A PCI ECAM 上的 VirtIO 块设备能力发现。
 * BAR 在固定 MMIO 窗口顺序分配，设备配置访问由 HAL MMIO 原语完成。
 * 调用者必须串行化 next_bar 与设备枚举；本文件不持有内部锁。
 */
#include "kernel.h"
#include "virtio_pci.h"

/* 在直接启动 ELF 的模式下，QEMU LS7A 根复合体在此映射 PCI 总线 0。 */
#define ECAM_BASE 0x20000000UL
#define MEM_BASE  0x40000000UL
#define MEM_END   0x80000000UL

static uintptr_t next_bar = MEM_BASE;
/**
 * assign_bars() - 探测 BAR 大小并从 MMIO 窗口分配地址。
 * @cfg: 输入只读；目标设备 ECAM 配置空间基址。
 * @bars: 输出；调用者持有的六元素 BAR 地址数组，不可为 NULL。
 *
 * 先关闭 I/O 与内存解码，再写全 1 探测 BAR 掩码，最后恢复设备可访存及
 * bus master 标志；64 位 BAR 占用相邻两个配置槽。窗口溢出时停止枚举。
 * Context: 单线程 PCI 设备发现路径；调用者必须串行化全局 next_bar；MMIO 访问不休眠。
 * Return: BAR 分配成功返回 0；不支持的末槽 64 位 BAR 或窗口耗尽返回 -1。
 */
static int assign_bars(uintptr_t cfg, uintptr_t bars[6]) {
    uint16_t command = hal_mmio_read16(cfg + 4);
    hal_mmio_write16(cfg + 4, command & ~3U);
    for (unsigned i = 0; i < 6; i++) {
        uintptr_t reg = cfg + 16 + 4*i;
        uint32_t low = hal_mmio_read32(reg);
        if (low & 1) continue;
        int wide = (low & 6) == 4;
        if (wide && i == 5) return -1;
        hal_mmio_write32(reg, UINT32_MAX);
        if (wide) hal_mmio_write32(reg + 4, UINT32_MAX);
        uint32_t mask = hal_mmio_read32(reg) & ~15U;
        if (!mask) {
            hal_mmio_write32(reg, low);
            if (wide) { hal_mmio_write32(reg + 4, 0); i++; }
            continue;
        }
        uintptr_t size = 0x100000000UL - mask;
        uintptr_t addr = (next_bar + size - 1) & ~(size - 1);
        if (addr >= MEM_END || size > MEM_END - addr) return -1;
        bars[i] = addr;
        next_bar = addr + size;
        hal_mmio_write32(reg, (uint32_t)addr | (low & 15));
        if (wide) { hal_mmio_write32(reg + 4, 0); i++; }
    }
    hal_mmio_write16(cfg + 4, command | 6); /* memory space, bus master */
    return 0;
}
/**
 * virtio_pci_block() - 在指定 PCI 槽发现块设备的 VirtIO 能力寄存器。
 * @slot: 输入只读；ECAM 总线 0 的设备槽编号。
 * @regs: 输出；调用者持有的寄存器地址结构，不可为 NULL。
 *
 * 只接受已知的 VirtIO 块设备 ID；能力链设 48 项上限，避免损坏设备表形成循环。
 * 必需的 common、notify 与 device 能力缺失时不发布成功结果。
 * Context: 启动设备发现路径；必须串行化 BAR 分配；MMIO 访问不休眠。
 * Return: 完整设备返回 1；ID 不匹配返回 0；BAR 或能力解析失败返回 -1。
 */
int virtio_pci_block(unsigned slot, struct virtio_pci_regs *regs) {
    uintptr_t cfg = ECAM_BASE + (slot << 15);
    uint32_t id = hal_mmio_read32(cfg);
    if (id != 0x10011af4 && id != 0x10421af4) return 0;
    uintptr_t bars[6] = {0};
    if (assign_bars(cfg, bars)) return -1;
    *regs = (struct virtio_pci_regs){0};
    unsigned cap = hal_mmio_read8(cfg + 0x34) & ~3U;
    for (unsigned n = 0; cap >= 0x40 && cap <= 0xfc && n < 48; n++) {
        uintptr_t p = cfg + cap;
        unsigned len = hal_mmio_read8(p + 2);
        if (hal_mmio_read8(p) == 9 && len >= 16 && cap + len <= 256) {
            unsigned bar = hal_mmio_read8(p + 4);
            if (bar < 6 && bars[bar]) {
                uintptr_t base = bars[bar] + hal_mmio_read32(p + 8);
                switch (hal_mmio_read8(p + 3)) {
                case 1: regs->common = base; break;
                case 2:
                    if (len >= 20) {
                        regs->notify = base;
                        regs->multiplier = hal_mmio_read32(p + 16);
                    }
                    break;
                case 3: regs->isr = base; break;
                case 4: regs->device = base; break;
                }
            }
        }
        cap = hal_mmio_read8(p + 1) & ~3U;
    }
    return regs->common && regs->notify && regs->device ? 1 : -1;
}
