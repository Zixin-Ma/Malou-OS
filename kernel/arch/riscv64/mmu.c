/*
 * RISC-V64 Sv39 页表、ASID 与跨核 TLB 失效实现。
 * HAL 的页表接口同时服务用户映射和内核恒等/MMIO 映射；页表页由调用者提供的
 * 分配器持有。修改共享页表时，调用者必须串行化 PTE、ASID 及映射生命周期。
 */
#include <hal/hal.h>

/* Sv39 页表项标志位定义 */
#define RV_PTE_V 1UL    /* 有效位 */
#define RV_PTE_R 2UL    /* 可读 */
#define RV_PTE_W 4UL    /* 可写 */
#define RV_PTE_X 8UL    /* 可执行 */
#define RV_PTE_U 16UL   /* 用户态可访问 */
#define RV_PTE_A 64UL   /* 已访问位 */
#define RV_PTE_D 128UL  /* 脏页位 */
#define RV_LEAF (RV_PTE_R | RV_PTE_W | RV_PTE_X)

/* 构造非叶子页目录项（指向下一级页表物理页） */
static uint64_t table_entry(void *page) {
    return ((uintptr_t)page >> HAL_PAGE_SHIFT) << 10 | RV_PTE_V;
}
/* 将 HAL 抽象权限掩码转换为 RISC-V 硬件 PTE 权限位 */
static uint64_t permission_bits(uint64_t permissions) {
    uint64_t bits = 0;
    if (permissions & HAL_PTE_R) bits |= RV_PTE_R;
    if (permissions & HAL_PTE_W) bits |= RV_PTE_W;
    if (permissions & HAL_PTE_X) bits |= RV_PTE_X;
    if (permissions & HAL_PTE_U) bits |= RV_PTE_U;
    return bits;
}
/* 从 PTE 中提取 4KiB 对齐的物理页基址 */
static void *physical(uint64_t pte) { return (void *)((pte >> 10) << HAL_PAGE_SHIFT); }

/*
 * 创建新的 Sv39 用户页表并挂载内核必需的恒等/高地址映射：
 * - 0x80000000 (1GiB 大页)：内核代码/数据与物理内存恒等映射
 * - 0x10000000 (2MiB 大页)：UART 与 VirtIO-MMIO 外设寄存器
 * - 0xffffffc000101000 (4KiB 页)：Goldfish RTC 高位别名，避免与低地址静态用户 ELF 冲突
 */
static uint32_t asid_gen_cur = 1;
static uint16_t asid_next = 1;
static uint16_t asid_mask;
static int asid_probed;
static uint64_t tlb_shootdown_ipis;

/**
 * hal_tlb_shootdown_count() - 读取已请求的远端 TLB 失效次数。
 * Context: 统计路径；不休眠；此处直接读取计数，不提供并发一致快照。
 * Return: 已记录的远端失效请求次数。
 */
uint64_t hal_tlb_shootdown_count(void) { return tlb_shootdown_ipis; }

static void probe_asid(uint64_t ppn) {
    uint64_t probe = (8UL << 60) | (0xffffUL << 44) | ppn;
    uint64_t actual;
    __asm__ volatile("csrw satp, %1; csrr %0, satp; sfence.vma" : "=r"(actual) : "r"(probe) : "memory");
    asid_mask = (uint16_t)((actual >> 44) & 0xffffUL);
    asid_probed = 1;
}

extern uint64_t boot_hart_id;

/**
 * flush_pt_page() - 按页表 ASID 失效本地与远端处理器的指定虚拟页。
 * @pt: 输入只读；被修改的页表，可为 NULL，此时仅执行本地失效；须保持活跃掩码稳定。
 * @va: 输入只读；需失效的虚拟页地址，单位为字节。
 *
 * 本地按当前 ASID 代数选择失效方式，远端按活跃 hart 掩码发送 rfence。
 * Context: 页表修改路径；不可休眠；调用者须先完成 PTE 写入及可见性顺序。
 */
static inline void flush_pt_page(const struct hal_page_table *pt, uint64_t va) {
    if (!asid_mask) hal_tlb_flush_page(va);
    else if (pt && pt->asid && pt->asid_gen == asid_gen_cur)
        hal_tlb_flush_page_asid(va, pt->asid);
    if (pt) {
        uint64_t remote = pt->cpu_mask & ~(1UL << (boot_hart_id & 63U));
        if (remote) {
            hal_sbi_rfence_sfence_vma_asid(remote, va, HAL_PAGE_SIZE, pt->asid);
            __atomic_fetch_add(&tlb_shootdown_ipis, 1, __ATOMIC_RELAXED);
        }
    }
}

/**
 * hal_pt_create() - 创建新地址空间页表并预挂载内核恒等/MMIO/RTC 映射。
 * @pt: 输出；待初始化的页表句柄，不可为 NULL。
 * @alloc: 输入只读；页帧分配回调，不可为 NULL。
 * @release: 输入只读；页帧释放回调，不可为 NULL。
 *
 * 任一初始页分配失败时回滚已分配页；页表成功后由调用者负责销毁。
 * Context: 地址空间创建路径；调用者必须串行化页表生命周期；不获取内部锁。
 * Return: 创建成功返回 0；参数非法或页帧分配失败返回 -1。
 */
int hal_pt_create(struct hal_page_table *pt, void *(*alloc)(void), void (*release)(void *)) {
    if (!pt || !alloc || !release) return -1;
    pt->root = 0; pt->alloc = alloc; pt->release = release;
    pt->asid = 0; pt->asid_gen = 0; pt->cpu_mask = 0;
    uint64_t *root = alloc(), *low = alloc(), *rtc_mid = alloc(), *rtc_leaf = alloc();
    if (!root || !low || !rtc_mid || !rtc_leaf) {
        release(root); release(low); release(rtc_mid); release(rtc_leaf); return -1;
    }
    root[0] = table_entry(low);
    root[256] = table_entry(rtc_mid);
    rtc_mid[0] = table_entry(rtc_leaf);
    rtc_leaf[0x101000UL >> HAL_PAGE_SHIFT] = ((0x101000UL >> HAL_PAGE_SHIFT) << 10) |
        RV_PTE_V | RV_PTE_R | RV_PTE_W | RV_PTE_A | RV_PTE_D;
    low[0x0c000000UL >> 21] = ((0x0c000000UL >> HAL_PAGE_SHIFT) << 10) |
        RV_PTE_V | RV_PTE_R | RV_PTE_W | RV_PTE_A | RV_PTE_D;
    low[0x0c200000UL >> 21] = ((0x0c200000UL >> HAL_PAGE_SHIFT) << 10) |
        RV_PTE_V | RV_PTE_R | RV_PTE_W | RV_PTE_A | RV_PTE_D;
    low[0x10000000UL >> 21] = ((0x10000000UL >> HAL_PAGE_SHIFT) << 10) |
        RV_PTE_V | RV_PTE_R | RV_PTE_W | RV_PTE_A | RV_PTE_D;
    root[HAL_RAM_DIRECT_BASE >> 30] = ((HAL_RAM_DIRECT_BASE >> HAL_PAGE_SHIFT) << 10) |
        RV_PTE_V | RV_PTE_R | RV_PTE_W | RV_PTE_X | RV_PTE_A | RV_PTE_D;
    pt->root = root;
    return 0;
}

void hal_pt_sync(const struct hal_page_table *pt) {
    if (!asid_mask) hal_tlb_flush_all();
    else if (pt->asid && pt->asid_gen == asid_gen_cur)
        __asm__ volatile("sfence.vma zero, %0" :: "r"((uint64_t)pt->asid) : "memory");
    uint64_t remote = pt->cpu_mask & ~(1UL << (boot_hart_id & 63U));
    if (remote) {
        hal_sbi_rfence_sfence_vma_asid(remote, 0, UINT64_MAX, pt->asid);
        __atomic_fetch_add(&tlb_shootdown_ipis, 1, __ATOMIC_RELAXED);
    }
}

/* 销毁 Sv39 页表，仅回收带 U 标志的用户叶子页以及所有各级页表页 */
/**
 * hal_pt_destroy() - 销毁页表并释放所有用户叶子页及各级页表页。
 * @pt: 输入输出；待销毁的页表句柄，允许为 NULL 或 root 为 NULL（此时为空操作）。
 *
 * 调用者必须确保该页表当前未被硬件 satp 激活（先调用 hal_pt_deactivate() 或切换至其他页表）。
 * Context: 进程退出或 exec 失败回滚上下文；不可休眠；不获取内部锁。
 */
void hal_pt_destroy(struct hal_page_table *pt, void (*release_user)(void *)) {
    if (!pt || !pt->root) return;
    /* The last user has switched away. Retire all translations before
     * returning any leaf or page-table frame to the allocator. A generation
     * rollover or an ASID-less switch already included a full local fence. */
    if (asid_mask) hal_pt_sync(pt);
    uint64_t *root = pt->root;
    for (unsigned i = 0; i < 512; i++) {
        uint64_t top = root[i];
        if (!(top & RV_PTE_V) || (top & RV_LEAF)) continue;
        uint64_t *middle = physical(top);
        for (unsigned j = 0; j < 512; j++) {
            uint64_t mid = middle[j];
            if (!(mid & RV_PTE_V) || (mid & RV_LEAF)) continue;
            uint64_t *last = physical(mid);
            for (unsigned k = 0; k < 512; k++) {
                uint64_t leaf = last[k];
                if ((leaf & (RV_PTE_V | RV_PTE_U)) == (RV_PTE_V | RV_PTE_U))
                    release_user(physical(leaf));
            }
            pt->release(last);
        }
        pt->release(middle);
    }
    pt->release(root);
    pt->root = 0;
    pt->asid = 0;
    pt->asid_gen = 0;
    pt->cpu_mask = 0;
}

/* 遍历三级页表定位 va 对应的叶子 PTE 槽位；create 为真时按需分配中间页表 */
/**
 * leaf_slot() - 查找用户页的末级 PTE 槽，必要时分配中间页表。
 * @pt: 输入只读；已创建的页表，不可为 NULL；调用者保持其生命周期。
 * @va: 输入只读；低于 HAL_USER_TOP 的用户虚拟地址，单位为字节。
 * @create: 输入只读；非零时允许通过 @pt 的分配器创建缺失的中间页表。
 *
 * 若遇到大页叶子项，则不将其误认作下一级页表。
 * Context: 调用者必须串行化该页表的修改；分配路径依赖 @pt 的分配器上下文。
 * Return: 末级 PTE 槽地址；地址无效、路径缺失或分配失败时返回 NULL。
 */
static uint64_t *leaf_slot(const struct hal_page_table *pt, uint64_t va, int create) {
    if (!pt || !pt->root || va >= HAL_USER_TOP) return 0;
    uint64_t *table = pt->root;
    for (int level = 2; level > 0; level--) {
        unsigned idx = (unsigned)((va >> (HAL_PAGE_SHIFT + 9 * level)) & 511);
        uint64_t pte = table[idx];
        if (!(pte & RV_PTE_V)) {
            if (!create) return 0;
            void *child = pt->alloc();
            if (!child) return 0;
            table[idx] = table_entry(child);
            pte = table[idx];
        }
        if (pte & RV_LEAF) return 0;
        table = physical(pte);
    }
    return &table[(va >> HAL_PAGE_SHIFT) & 511];
}

/* 建立 va -> page 的 4KiB 用户页映射，要求已对齐且不覆盖已有有效映射 */
/**
 * hal_pt_map() - 建立单页用户虚拟地址到物理页的映射。
 * @pt: 输入输出；有效页表句柄，不可为 NULL。
 * @va: 输入只读；HAL_PAGE_SIZE 对齐且小于 HAL_USER_TOP 的虚拟地址。
 * @page: 输入只读；HAL_PAGE_SIZE 对齐的物理页指针，不可为 NULL；所有权随映射计入页表。
 * @permissions: 输入只读；HAL_PTE_* 组合，必须含 R 或 X，且 W 不可脱离 R。
 *
 * 若目标槽位已存在有效映射则失败返回，不覆盖原映射。
 * Context: 缺页、ELF 装载或 mmap/COW 上下文；不可休眠；不获取内部锁。
 * Return: 0 表示映射成功；-1 表示参数非法、已映射或中间页表分配失败。
 */
int hal_pt_map(struct hal_page_table *pt, uint64_t va, void *page, uint64_t permissions) {
    if (!page || (va & (HAL_PAGE_SIZE - 1)) ||
        ((uintptr_t)page & (HAL_PAGE_SIZE - 1)) || va >= HAL_USER_TOP ||
        !(permissions & (HAL_PTE_R | HAL_PTE_X | HAL_PTE_U)) ||
        ((permissions & HAL_PTE_W) && !(permissions & HAL_PTE_R))) return -1;
    uint64_t *slot = leaf_slot(pt, va, 1);
    if (!slot || (*slot & RV_PTE_V)) return -1;
    *slot = ((uintptr_t)page >> HAL_PAGE_SHIFT) << 10 | RV_PTE_V | RV_PTE_A | RV_PTE_D |
        permission_bits(permissions);
    return 0;
}
/* 解除用户页 va 映射并刷新单页 TLB，返回原物理页指针 */
/**
 * hal_pt_unmap() - 解除单页用户映射并刷新对应单页 TLB。
 * @pt: 输入输出；有效页表句柄，允许为 NULL。
 * @va: 输入只读；待解映射的用户虚拟地址（须位于 HAL_USER_TOP 之下）。
 *
 * 仅解除带 U 标志的用户叶子页，不释放物理页本身，由调用方按引用计数回收。
 * Context: munmap/brk/COW/madvise 上下文；不可休眠；不获取内部锁。
 * Return: 被解除映射的物理页基址；未映射或非用户页时返回 NULL。
 */
void *hal_pt_unmap(struct hal_page_table *pt, uint64_t va) {
    uint64_t *slot = leaf_slot(pt, va, 0);
    if (!slot || (*slot & (RV_PTE_V | RV_PTE_U)) != (RV_PTE_V | RV_PTE_U)) return 0;
    void *page = physical(*slot);
    *slot = 0;
    flush_pt_page(pt, va);
    return page;
}
/* 更新用户页 va 的读写执行权限（用于 COW 写保护与 mprotect）并刷新单页 TLB */
/**
 * hal_pt_protect() - 修改已映射用户页的读写执行权限并刷新单页 TLB。
 * @pt: 输入输出；有效页表句柄，不可为 NULL。
 * @va: 输入只读；待改权限的用户虚拟地址。
 * @permissions: 输入只读；新的 HAL_PTE_* 权限组合（W 须伴随 R）。
 *
 * Context: mprotect 或 COW 写保护/复用上下文；不可休眠；不获取内部锁。
 * Return: 0 表示更新成功；-1 表示目标未映射、非用户页或权限非法。
 */
int hal_pt_protect(struct hal_page_table *pt, uint64_t va, uint64_t permissions) {
    if (hal_pt_protect_deferred(pt, va, permissions)) return -1;
    flush_pt_page(pt, va);
    return 0;
}

int hal_pt_protect_deferred(struct hal_page_table *pt, uint64_t va, uint64_t permissions) {
    uint64_t *slot = leaf_slot(pt, va, 0);
    if (!slot || !(*slot & RV_PTE_V) || !(*slot & RV_PTE_U) ||
        ((permissions & HAL_PTE_W) && !(permissions & HAL_PTE_R))) return -1;
    *slot = (*slot & ~RV_LEAF) | permission_bits(permissions) | RV_PTE_U;
    return 0;
}
/* 查询用户虚拟地址 va 是否满足 required 权限，成功返回对应物理地址（含页内偏移） */
/**
 * hal_pt_lookup() - 查询用户虚拟地址在指定权限下的对应物理地址。
 * @pt: 输入只读；有效页表句柄，允许为 NULL。
 * @va: 输入只读；用户虚拟地址（允许非页对齐，返回值保留页内偏移）。
 * @required: 输入只读；要求同时满足的 HAL_PTE_* 权限位掩码。
 *
 * Context: 任意内核上下文（copy_user/缺页/COW）；不可休眠，中断安全；不获取内部锁。
 * Return: 含页内偏移的物理地址；未映射或权限不足时返回 NULL。
 */
void *hal_pt_lookup(const struct hal_page_table *pt, uint64_t va, uint64_t required) {
    uint64_t *slot = leaf_slot(pt, va, 0);
    if (!slot || !(*slot & RV_PTE_V) || (*slot & permission_bits(required)) != permission_bits(required)) return 0;
    return (uint8_t *)physical(*slot) + (va & (HAL_PAGE_SIZE - 1));
}

/**
 * hal_pt_walk_user() - 遍历区间内已经驻留的用户叶子页。
 * @pt: 输入只读；有效 Sv39 页表，NULL 被视为空区间。
 * @start: 输入只读；扫描起点虚拟地址，单位为字节。
 * @end: 输入只读；排他终点，超过 HAL_USER_TOP 时截断。
 * @cb: 输入只读；每个有效用户叶子的回调，不可为 NULL。
 * @ctx: 输入输出；原样传给 @cb 的调用者上下文，可为 NULL。
 *
 * 空 L2/L1 表项分别跳过整个 1 GiB/2 MiB 区间；回调可提前停止遍历。
 * Context: 调用者必须阻止遍历期间的页表并发修改或释放；不获取内部锁。
 * Return: 扫描完或无有效区间返回 0；回调提前终止时返回回调结果。
 */
int hal_pt_walk_user(struct hal_page_table *pt, uint64_t start, uint64_t end,
                     hal_pt_walk_cb cb, void *ctx) {
    if (!pt || !pt->root || !cb || start >= end) return 0;
    if (end > HAL_USER_TOP) end = HAL_USER_TOP;
    uint64_t *root = pt->root;
    uint64_t va = start & ~(HAL_PAGE_SIZE - 1);
    while (va < end) {
        unsigned i2 = (unsigned)((va >> 30) & 511);
        uint64_t e2 = root[i2];
        if (!(e2 & RV_PTE_V) || (e2 & RV_LEAF)) {
            /* 空的顶层目录覆盖整整 1 GiB，跳过后不再读取不存在的下级表。 */
            va = (va & ~((1UL << 30) - 1)) + (1UL << 30);
            continue;
        }
        uint64_t *l1 = physical(e2);
        unsigned i1 = (unsigned)((va >> 21) & 511);
        uint64_t e1 = l1[i1];
        if (!(e1 & RV_PTE_V) || (e1 & RV_LEAF)) {
            /* 中间层无用户叶子时，按 2 MiB 边界继续扫描稀疏地址空间。 */
            va = (va & ~((1UL << 21) - 1)) + (1UL << 21);
            continue;
        }
        uint64_t *l0 = physical(e1);
        unsigned i0 = (unsigned)((va >> 12) & 511);
        uint64_t l1_end = (va & ~((1UL << 21) - 1)) + (1UL << 21);
        uint64_t stop = end < l1_end ? end : l1_end;
        for (; va < stop; va += HAL_PAGE_SIZE, i0++) {
            uint64_t leaf = l0[i0];
            if ((leaf & (RV_PTE_V | RV_PTE_U)) != (RV_PTE_V | RV_PTE_U)) continue;
            uint64_t perm = 0;
            if (leaf & RV_PTE_R) perm |= HAL_PTE_R;
            if (leaf & RV_PTE_W) perm |= HAL_PTE_W;
            if (leaf & RV_PTE_X) perm |= HAL_PTE_X;
            perm |= HAL_PTE_U;
            int r = cb(va, physical(leaf), perm, ctx);
            if (r) return r;
        }
    }
    return 0;
}
/**
 * hal_pt_activate() - 将目标 Sv39 页表及其 ASID 写入 satp。
 * @pt: 输入只读；已创建的有效页表句柄，不可为 NULL。
 *
 * 硬件无 ASID 时每次刷新本核 TLB；有 ASID 时同代切换保留已有转换，
 * 代际回绕后刷新全量 TLB，避免旧 ASID 的转换被新地址空间误用。
 * Context: 进程切换或进入用户态前；调用者必须串行化 ASID 分配与页表销毁；不休眠。
 */
void hal_pt_activate(const struct hal_page_table *pt) {
    uint64_t ppn = (uintptr_t)pt->root >> HAL_PAGE_SHIFT;
    if (!asid_probed) probe_asid(ppn);
    if (!asid_mask) {
        uint64_t satp = (8UL << 60) | ppn;
        __asm__ volatile("csrw satp, %0; sfence.vma" :: "r"(satp) : "memory");
        return;
    }
    struct hal_page_table *mpt = (struct hal_page_table *)pt;
    __atomic_fetch_or(&mpt->cpu_mask, 1UL << (boot_hart_id & 63U), __ATOMIC_RELAXED);
    int need_flush = 0;
    if (mpt->asid_gen != asid_gen_cur || !mpt->asid) {
        if (!asid_next || asid_next > asid_mask) {
            /* ASID 回绕后旧转换可能与新地址空间同号，必须全量失效。 */
            asid_gen_cur++;
            if (!asid_gen_cur) asid_gen_cur = 1;
            asid_next = 1;
            need_flush = 1;
        }
        mpt->asid = asid_next++;
        mpt->asid_gen = asid_gen_cur;
    }
    uint64_t satp = (8UL << 60) | ((uint64_t)mpt->asid << 44) | ppn;
    if (need_flush)
        __asm__ volatile("csrw satp, %0; sfence.vma" :: "r"(satp) : "memory");
    else {
        /* Threads sharing a current, valid ASID need no CSR write.
         * ASID rollover and the no-ASID path always flush above. */
        uint64_t active;
        __asm__ volatile("csrr %0, satp" : "=r"(active) :: "memory");
        if (active != satp)
            __asm__ volatile("csrw satp, %0" :: "r"(satp) : "memory");
    }
}
/**
 * hal_pt_deactivate() - 关闭硬件分页（satp 置 0）回到物理地址直通模式并刷新 TLB。
 *
 * Context: 退出用户态会话返回内核驱动时；不可休眠；不获取内部锁。
 */
void hal_pt_deactivate(void) {
    __asm__ volatile("csrw satp, zero; sfence.vma" ::: "memory");
}
/**
 * hal_tlb_flush_all() - 使当前核的全部地址转换缓存失效。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。调用者负责其他核的同步。
 */
void hal_tlb_flush_all(void) { __asm__ volatile("sfence.vma" ::: "memory"); }
/**
 * hal_tlb_flush_page() - 刷新当前核指定虚拟地址的单页 TLB 项。
 * @va: 输入只读；待失效的虚拟地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tlb_flush_page(uint64_t va) {
    __asm__ volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
}
/**
 * hal_tlb_flush_page_asid() - 失效当前 hart 的一个虚拟页翻译。
 * @va: 输入参数，目标虚拟地址，单位为字节。
 * @asid: 输入参数，非零为目标 ASID；0 使用全局地址匹配形式。
 *
 * sfence.vma 防止页表修改后继续使用旧 TLB 项。
 * Context: 页表修改路径；不休眠；跨 hart 失效须由调用者另行处理。
 */
void hal_tlb_flush_page_asid(uint64_t va, uint16_t asid) {
    if (asid) __asm__ volatile("sfence.vma %0, %1" :: "r"(va), "r"((uint64_t)asid) : "memory");
    else __asm__ volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
}
/**
 * hal_icache_sync() - 同步当前核取指与先前的数据写入。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。调用者负责其他核的同步。
 */
void hal_icache_sync(void) { __asm__ volatile("fence.i" ::: "memory"); }
