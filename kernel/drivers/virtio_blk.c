/*
 * VirtIO-MMIO 块设备驱动（同时兼容 Legacy v1 与 Modern v2 设备接口）
 * 探测 bus.0 (x0 测试盘) 与 bus.1 (x1 可选辅助盘)，提供 512B 扇区同步读写接口。
 */
#include "kernel.h"

/* VirtIO-MMIO 寄存器偏移量 */
#define MAGIC 0x000
#define VERSION 0x004
#define DEVICE_ID 0x008
#define DEVICE_FEATURES 0x010
#define DEVICE_FEATURES_SEL 0x014
#define DRIVER_FEATURES 0x020
#define DRIVER_FEATURES_SEL 0x024
#define GUEST_PAGE_SIZE 0x028
#define QUEUE_SEL 0x030
#define QUEUE_NUM_MAX 0x034
#define QUEUE_NUM 0x038
#define QUEUE_ALIGN 0x03c
#define QUEUE_PFN 0x040
#define QUEUE_READY 0x044
#define QUEUE_NOTIFY 0x050
#define INTERRUPT_STATUS 0x060
#define INTERRUPT_ACK 0x064
#define STATUS 0x070
#define VIRTIO_QSIZE 32
#define QUEUE_DESC_LOW 0x080
#define QUEUE_DESC_HIGH 0x084
#define QUEUE_AVAIL_LOW 0x090
#define QUEUE_AVAIL_HIGH 0x094
#define QUEUE_USED_LOW 0x0a0
#define QUEUE_USED_HIGH 0x0a4
#define CAPACITY_LOW 0x100
#define CAPACITY_HIGH 0x104

/**
 * struct desc - 单个 VirtIO 描述符的设备可见布局。
 * @addr: DMA 缓冲区物理地址，单位为字节；请求完成前必须保持有效。
 * @len: DMA 缓冲区长度，单位为字节。
 * @flags: VirtIO 描述符方向和链式标志位掩码。
 * @next: 后继描述符在队列中的索引，仅链式标志有效时使用。
 */
struct desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
/**
 * struct avail - 驱动向设备提交的可用环。
 * @flags: 可用环控制标志位掩码。
 * @idx: 驱动累计提交索引，按 16 位回绕。
 * @ring: 描述符头索引数组，由驱动写入、设备读取。
 * @used_event: 事件通知阈值；当前驱动未协商相应特性。
 */
struct avail { uint16_t flags; volatile uint16_t idx; uint16_t ring[VIRTIO_QSIZE], used_event; };
struct used_entry { uint32_t id, len; };
struct used { uint16_t flags; volatile uint16_t idx; struct used_entry ring[VIRTIO_QSIZE]; uint16_t avail_event; };
/**
 * struct request - VirtIO 块设备请求头。
 * @type: 请求方向，0 为读、1 为写。
 * @reserved: 协议保留字段，提交前清零。
 * @sector: 起始扇区号，单位为 512 字节扇区。
 */
struct request { uint32_t type, reserved; uint64_t sector; };

/**
 * struct block_device - 一个 MMIO 块设备的队列和同步请求缓冲区。
 * @mmio_base: 设备寄存器基址，0 表示槽位尚未初始化。
 * @capacity: 可访问容量，单位为 512 字节扇区。
 * @version: VirtIO-MMIO 接口版本，当前接受 1 或 2。
 * @modern_desc: v2 描述符表；设备就绪期间保持页对齐且有效。
 * @modern_avail: v2 可用环；设备就绪期间保持有效。
 * @modern_used: v2 完成环；设备就绪期间保持有效。
 * @legacy_ring: v1 描述符与环共享缓冲区，单位为字节。
 * @descriptors: 指向所选版本的描述符表；初始化后有效。
 * @available: 指向所选版本的可用环；初始化后有效。
 * @completed: 指向所选版本的完成环；初始化后有效。
 * @req: 当前同步请求头；请求完成前不得复用。
 * @data: 当前请求的数据缓冲区，单位为字节；请求完成前不得复用。
 * @req_status: 设备写回的完成状态；0 为成功。
 *
 * 本对象为静态存储。调用者必须串行化 active、队列及请求缓冲区的访问。
 */
struct block_device {
    uintptr_t mmio_base;
#ifdef HAL_VIRTIO_PCI
    uintptr_t notify_addr, isr_addr;
#endif
    uint64_t capacity;
    uint32_t version;
    struct desc modern_desc[VIRTIO_QSIZE] __attribute__((aligned(HAL_PAGE_SIZE)));
    struct avail modern_avail __attribute__((aligned(HAL_PAGE_SIZE)));
    struct used modern_used __attribute__((aligned(HAL_PAGE_SIZE)));
    uint8_t legacy_ring[HAL_PAGE_SIZE * 2] __attribute__((aligned(HAL_PAGE_SIZE)));
    struct desc *descriptors;
    struct avail *available;
    struct used *completed;
    uint16_t last_used_idx;
    struct request req __attribute__((aligned(16)));
    uint8_t data[BLOCK_MAX_SECTORS * 512U] __attribute__((aligned(HAL_PAGE_SIZE)));
    volatile uint8_t req_status;
};
static struct block_device devices[2];
static struct block_device *active;
#define base (active->mmio_base)
#define capacity (active->capacity)
#define version (active->version)
#define modern_desc (active->modern_desc)
#define modern_avail (active->modern_avail)
#define modern_used (active->modern_used)
#define legacy_ring (active->legacy_ring)
#define descriptors (active->descriptors)
#define available (active->available)
#define completed (active->completed)
#define req (active->req)
#define data (active->data)
#define req_status (active->req_status)

#ifndef HAL_VIRTIO_PCI
static void set_addr(uint32_t low, uint32_t high, const void *p) {
    uint64_t a = (uintptr_t)p;
    hal_mmio_write32(base + low, (uint32_t)a);
    hal_mmio_write32(base + high, (uint32_t)(a >> 32));
}

/**
 * init_device() - 协商设备特性并初始化版本对应的队列布局。
 * @index: 输入只读；devices 中的索引，范围为 0 至 1。
 * @address: 输入只读；已探测到的 VirtIO-MMIO 寄存器基址。
 * @device_version: 输入只读；设备接口版本，值为 1 或 2。
 *
 * Context: 启动期单核上下文；不可休眠；不获取锁。
 * Return: 成功返回 0；特性、队列或容量无效时返回 -1。
 */
static int init_device(unsigned index, uintptr_t address, uint32_t device_version) {
    active = &devices[index];
    base = address;
    version = device_version;
    log_text("virtio-mmio base="); log_hex(base);
    log_text(" version="); log_dec(version); log_text("\n");
    hal_mmio_write32(base + STATUS, 0);
    hal_mmio_write32(base + STATUS, 1 | 2);
    hal_mmio_write32(base + DRIVER_FEATURES_SEL, 0);
    hal_mmio_write32(base + DRIVER_FEATURES, 0);
    if (version == 2) {
        hal_mmio_write32(base + DEVICE_FEATURES_SEL, 1);
        if (!(hal_mmio_read32(base + DEVICE_FEATURES) & 1)) {
            log_text("virtio VERSION_1 missing\n"); return -1;
        }
        hal_mmio_write32(base + DRIVER_FEATURES_SEL, 1);
        hal_mmio_write32(base + DRIVER_FEATURES, 1);
        hal_mmio_write32(base + STATUS, 1 | 2 | 8);
        if (!(hal_mmio_read32(base + STATUS) & 8)) { log_text("virtio FEATURES_OK rejected\n"); return -1; }
    }
    hal_mmio_write32(base + QUEUE_SEL, 0);
    if (hal_mmio_read32(base + QUEUE_NUM_MAX) < VIRTIO_QSIZE) { log_text("virtio queue too small\n"); return -1; }
    hal_mmio_write32(base + QUEUE_NUM, VIRTIO_QSIZE);
    if (version == 1) {
        kmemset(legacy_ring, 0, sizeof(legacy_ring));
        descriptors = (struct desc *)legacy_ring;
        available = (struct avail *)(legacy_ring + VIRTIO_QSIZE * sizeof(struct desc));
        completed = (struct used *)(legacy_ring + HAL_PAGE_SIZE);
        hal_mmio_write32(base + GUEST_PAGE_SIZE, HAL_PAGE_SIZE);
        hal_mmio_write32(base + QUEUE_ALIGN, HAL_PAGE_SIZE);
        hal_mmio_write32(base + QUEUE_PFN, (uint32_t)((uintptr_t)legacy_ring >> HAL_PAGE_SHIFT));
        hal_mmio_write32(base + STATUS, 1 | 2 | 4);
    } else {
        kmemset(modern_desc, 0, sizeof(modern_desc));
        kmemset(&modern_avail, 0, sizeof(modern_avail));
        kmemset(&modern_used, 0, sizeof(modern_used));
        descriptors = modern_desc;
        available = &modern_avail;
        completed = &modern_used;
        set_addr(QUEUE_DESC_LOW, QUEUE_DESC_HIGH, descriptors);
        set_addr(QUEUE_AVAIL_LOW, QUEUE_AVAIL_HIGH, available);
        set_addr(QUEUE_USED_LOW, QUEUE_USED_HIGH, completed);
        hal_mmio_write32(base + QUEUE_READY, 1);
        hal_mmio_write32(base + STATUS, 1 | 2 | 8 | 4);
    }
    active->last_used_idx = 0;
    capacity = (uint64_t)hal_mmio_read32(base + CAPACITY_LOW) | (uint64_t)hal_mmio_read32(base + CAPACITY_HIGH) << 32;
    if (!capacity) { log_text("x0 has zero capacity\n"); return -1; }
    log_text(index ? "x1 sectors=" : "x0 sectors="); log_dec(capacity); log_text("\n");
    return 0;
}

/**
 * block_init() - 扫描 MMIO 槽位并初始化最多两个块设备。
 *
 * Context: 启动期单核上下文；不可休眠；不获取锁。
 * Return: 找到并初始化 x0 返回 0；探测或初始化失败返回 -1。
 */
int block_init(void) {
    unsigned found = 0;
    for (unsigned i = 0; i < 8; i++) {
        uintptr_t probe = hal_virtio_mmio_base(i);
        uint32_t found_version = hal_mmio_read32(probe + VERSION);
        if (hal_mmio_read32(probe + MAGIC) != 0x74726976 ||
            (found_version != 1 && found_version != 2) ||
            hal_mmio_read32(probe + DEVICE_ID) != 2) continue;
        if (found < 2 && init_device(found, probe, found_version)) return -1;
        found++;
    }
    active = &devices[0];
    if (!found) { log_text("x0 virtio-blk not found\n"); return -1; }
    hal_plic_init();
    return 0;
}

#else
#include "virtio_pci.h"

/**
 * block_init() - 在 PCI 总线上查找并初始化块设备。
 *
 * 最多登记两个设备，x0 是首个发现的测试盘。
 * Context: 启动期设备探测；执行 MMIO，不休眠；
 * 调用者必须保证 PCI 配置窗口已经可访问。
 * Return: 初始化首个设备成功返回 0；失败返回 -1。
 */
int block_init(void) {
    unsigned found = 0;
    for (unsigned slot = 0; slot < 32 && found < 2; slot++) {
        struct virtio_pci_regs regs;
        int result = virtio_pci_block(slot, &regs);
        if (result < 0) return -1;
        if (!result) continue;
        active = &devices[found];
        base = regs.common;
        hal_mmio_write8(base + 20, 0);
        hal_mmio_write8(base + 20, 3);
        hal_mmio_write32(base, 1);
        if (!(hal_mmio_read32(base + 4) & 1)) return -1;
        hal_mmio_write32(base + 8, 0);
        hal_mmio_write32(base + 12, 0);
        hal_mmio_write32(base + 8, 1);
        hal_mmio_write32(base + 12, 1);
        hal_mmio_write8(base + 20, 11);
        if (!(hal_mmio_read8(base + 20) & 8)) return -1;
        hal_mmio_write16(base + 22, 0);
        if (hal_mmio_read16(base + 24) < VIRTIO_QSIZE) return -1;
        hal_mmio_write16(base + 24, VIRTIO_QSIZE);
        active->isr_addr = regs.isr;
        descriptors = modern_desc;
        available = &modern_avail;
        completed = &modern_used;
        active->last_used_idx = 0;
        hal_mmio_write64(base + 32, HAL_DMA_ADDRESS(descriptors));
        hal_mmio_write64(base + 40, HAL_DMA_ADDRESS(available));
        hal_mmio_write64(base + 48, HAL_DMA_ADDRESS(completed));
        active->notify_addr = regs.notify + (uintptr_t)hal_mmio_read16(base + 30) * regs.multiplier;
        hal_mmio_write16(base + 28, 1);
        hal_mmio_write8(base + 20, 15);
        capacity = hal_mmio_read64(regs.device);
        if (!capacity) return -1;
        log_text(found ? "x1 sectors=" : "x0 sectors="); log_dec(capacity); log_text("\n");
        found++;
    }
    active = &devices[0];
    return found ? 0 : -1;
}
#endif

/**
 * block_handle_irq() - 确认已登记块设备的中断状态。
 * Context: 设备中断或轮询路径；执行 MMIO，不休眠；
 * 调用者必须串行化设备队列访问。
 */
void block_handle_irq(void) {
    for (unsigned i = 0; i < 2; i++) {
        if (!devices[i].mmio_base) continue;
#ifdef HAL_VIRTIO_PCI
        if (devices[i].isr_addr) (void)hal_mmio_read8(devices[i].isr_addr);
#else
        uint32_t st = hal_mmio_read32(devices[i].mmio_base + INTERRUPT_STATUS);
        if (st) hal_mmio_write32(devices[i].mmio_base + INTERRUPT_ACK, st);
#endif
    }
}

/**
 * block_flush() - 处理未确认的设备中断。
 *
 * 注意：当前仅调用 block_handle_irq()，不发 VirtIO flush 请求，
 * 不保证设备持久化写入。
 * Context: 文件系统同步或关机路径；执行 MMIO，不休眠。
 * Return: 当前始终返回 0。
 */
int block_flush(void) {
    block_handle_irq();
    return 0;
}

/* 单个描述符仅接收连续物理区间，非直接映射地址经设备私有缓冲区传输。 */
/**
 * block_request() - 在当前设备上同步传输连续扇区。
 * @sector: 输入只读；起始扇区号，单位为 512 字节扇区。
 * @buf: 读时为输出、写时为输入；至少容纳 @sectors 乘 512 字节，不可为 NULL。
 * @write: 输入只读；非零表示写入设备，零表示从设备读取。
 * @sectors: 输入只读；传输扇区数，范围为 1 至 BLOCK_MAX_SECTORS。
 *
 * 提交描述符前发布环写入；设备完成后再读取状态和数据。
 * 注意：超时返回后静态 DMA 缓冲区仍可能被设备访问。
 * Context: 同步轮询，不可休眠；调用者必须独占 active 及其请求队列。
 * Return: 成功返回 0；参数、超时或设备错误返回 -1。
 */
static int block_request(uint64_t sector, void *buf, int write, unsigned sectors) {
    size_t bytes = (size_t)sectors * 512;
    if (!sectors || sectors > BLOCK_MAX_SECTORS || sector >= capacity ||
        sectors > capacity - sector) return -1;
    uintptr_t buf_addr = (uintptr_t)buf;
    int direct_dma = (buf_addr >= HAL_RAM_DIRECT_BASE && buf_addr <= HAL_RAM_DIRECT_END - bytes);
    void *dma_buf = direct_dma ? buf : data;
    if (write && !direct_dma) kmemcpy(data, buf, bytes);
    req.type = write ? 1 : 0;
    req.reserved = 0;
    req.sector = sector;
    req_status = 0xff;
    descriptors[0] = (struct desc){ HAL_DMA_ADDRESS(&req), sizeof(req), 1, 1 };
    descriptors[1] = (struct desc){ HAL_DMA_ADDRESS(dma_buf), (uint32_t)bytes, (uint16_t)(write ? 1 : 1 | 2), 2 };
    descriptors[2] = (struct desc){ HAL_DMA_ADDRESS(&req_status), 1, 2, 0 };
    uint16_t old = active->last_used_idx;
    uint16_t avail_cur = available->idx;
    available->ring[avail_cur % VIRTIO_QSIZE] = 0;
    hal_mb();
    available->idx = (uint16_t)(avail_cur + 1);
    hal_mb();
#ifdef HAL_VIRTIO_PCI
    hal_mmio_write16(active->notify_addr, 0);
#else
    hal_mmio_write32(base + QUEUE_NOTIFY, 0);
#endif
    /* 云端容器 overlayfs 首次写 4GiB 镜像时可能触发长达 ~45s 的 copy-up，
     * 使用 90s 超时并保持 volatile + rmb 轮询，防止提前超时导致 virtqueue 错位。 */
    uint64_t begin = hal_timer_ticks();
    uint64_t timeout_ticks = hal_timer_freq() * 90ULL;
    while (completed->idx == old) {
        hal_rmb();
        if (hal_timer_ticks() - begin > timeout_ticks) {
            log_text("virtio I/O timeout sector="); log_dec(sector); log_text("\n");
            return -1;
        }
    }
    hal_rmb();
    active->last_used_idx = (uint16_t)(old + 1);
#ifdef HAL_VIRTIO_PCI
    if (active->isr_addr) (void)hal_mmio_read8(active->isr_addr);
#else
    uint32_t irq_st = hal_mmio_read32(base + INTERRUPT_STATUS);
    if (irq_st) hal_mmio_write32(base + INTERRUPT_ACK, irq_st);
#endif
    if (req_status != 0 || completed->ring[old % VIRTIO_QSIZE].id != 0) {
        log_text("virtio I/O error sector="); log_dec(sector); log_text("\n");
        return -1;
    }
    if (!write && !direct_dma) kmemcpy(buf, data, bytes);
    return 0;
}

/**
 * block_device_present() - 查询指定块设备是否已初始化。
 * @device: 输入只读；设备索引，0 为 x0、1 为 x1。
 *
 * Context: 初始化完成后任意内核上下文；不可休眠；不获取锁。
 * Return: 已初始化返回非零，否则返回 0。
 */
int block_device_present(unsigned device) { return device < 2 && devices[device].mmio_base != 0; }
/**
 * block_read_device() - 从指定设备同步读取一个扇区。
 * @device: 输入只读；设备索引，0 为 x0、1 为 x1。
 * @sector: 输入只读；起始扇区号，单位为 512 字节扇区。
 * @buf: 输出；至少容纳 512 字节，不可为 NULL。
 *
 * Context: 同步轮询，不可休眠；调用者必须串行化块设备请求。
 * Return: 成功返回 0；设备不存在或请求失败返回 -1。
 */
int block_read_device(unsigned device, uint64_t sector, void *buf) {
    if (!block_device_present(device)) return -1;
    active = &devices[device];
    return block_request(sector, buf, 0, 1);
}
/**
 * block_read() - 从 x0 同步读取一个扇区。
 * @sector: 输入只读；扇区号，单位为 512 字节扇区。
 * @buf: 输出；至少容纳 512 字节，不可为 NULL。
 *
 * Context: 同步轮询，不可休眠；调用者必须串行化块设备请求。
 * Return: 成功返回 0；设备或请求错误返回 -1。
 */
int block_read(uint64_t sector, void *buf) { return block_read_device(0, sector, buf); }
/**
 * block_write() - 向 x0 同步写入一个扇区。
 * @sector: 输入只读；扇区号，单位为 512 字节扇区。
 * @buf: 输入只读；至少包含 512 字节，不可为 NULL。
 *
 * Context: 同步轮询，不可休眠；调用者必须串行化块设备请求。
 * Return: 成功返回 0；设备或请求错误返回 -1。
 */
int block_write(uint64_t sector, const void *buf) {
    active = &devices[0];
    return block_request(sector, (void *)buf, 1, 1);
}
/* x0 多扇区同步传输：供 EXT4 块缓存以 4KiB 为单位读写 */
/**
 * block_read_n() - 从 x0 同步读取连续扇区。
 * @sector: 输入只读；起始扇区号，单位为 512 字节扇区。
 * @buf: 输出；容量至少为 @sectors 乘 512 字节，不可为 NULL。
 * @sectors: 输入只读；范围为 1 至 BLOCK_MAX_SECTORS。
 *
 * Context: 同步轮询，不可休眠；调用者必须串行化块设备请求。
 * Return: 成功返回 0；范围或设备错误返回 -1。
 */
int block_read_n(uint64_t sector, void *buf, unsigned sectors) {
    active = &devices[0];
    return block_request(sector, buf, 0, sectors);
}
/**
 * block_write_n() - 向 x0 同步写入连续扇区。
 * @sector: 输入只读；起始扇区号，单位为 512 字节扇区。
 * @buf: 输入只读；至少包含 @sectors 乘 512 字节，不可为 NULL。
 * @sectors: 输入只读；范围为 1 至 BLOCK_MAX_SECTORS。
 *
 * Context: 同步轮询，不可休眠；调用者必须串行化块设备请求。
 * Return: 成功返回 0；范围或设备错误返回 -1。
 */
int block_write_n(uint64_t sector, const void *buf, unsigned sectors) {
    active = &devices[0];
    return block_request(sector, (void *)buf, 1, sectors);
}
