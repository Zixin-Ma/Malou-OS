/*
 * 虚拟内存与物理页帧管理模块（MM）
 * 负责物理页帧分配/引用计数、FDT 内存探测、VMA 区间管理、懒分配缺页处理、
 * 写时复制（COW）fork、MAP_FIXED 重叠覆盖、以及共享文件映射写回。
 * 页帧空闲链表由 frame_lock 保护，引用与映射计数使用原子操作；
 * VMA 与同一地址空间的页表修改仍须由调用者串行化。
 */
#include "kernel.h"
#include "vfs.h"
#include "spinlock.h"
#include "percpu.h"

struct cpu_local cpus[MAX_CPUS];
uint64_t boot_hart_id;
static struct spinlock frame_lock = SPINLOCK_INIT(LOCK_RANK_FRAME);

extern char _kernel_end[];
/* 用户地址布局：mmap 区置于主线程 8MiB 栈（0x3f800000..0x40000000）之上，提供 251GiB 连续空间 */
#define MMAP_BASE  0x40000000UL
#define MMAP_LIMIT 0x3f00000000UL
static uintptr_t next_frame, frame_limit;
static void *free_frames;                  /* 已释放页帧的空闲链表 */
static size_t free_list_count;             /* 空闲链表中的页数（O(1) 统计） */
static uintptr_t frame_base;               /* 第一个可分配物理页的地址 */
static size_t frame_count;
static struct page *pages;
static size_t (*vm_reclaim_cb)(size_t target_pages);

/* 计算物理页对应的 struct page 下标 */
static size_t frame_index(const void *page) {
    uintptr_t address = (uintptr_t)page;
    if (address < frame_base || address >= frame_limit || (address & (HAL_PAGE_SIZE - 1)))
        return frame_count;
    return (address - frame_base) >> HAL_PAGE_SHIFT;
}

/**
 * phys_to_page() - 将受管理的物理页地址转换为元数据。
 * @addr: 输入参数，页对齐的直映地址；NULL 或区间外无效。
 * Context: 页帧管理路径；不休眠；页元数据表在 vm_init() 后有效。
 * Return: 有效时返回对应 struct page；否则返回 NULL。
 */
struct page *phys_to_page(const void *addr) {
    size_t idx = frame_index(addr);
    return idx < frame_count ? &pages[idx] : NULL;
}

/**
 * page_to_phys() - 将页元数据转换为直映页帧地址。
 * @p: 输入参数，页元数据表中的有效元素；NULL 无效。
 * Context: 页帧管理路径；不休眠；元数据表在 vm_init() 后有效。
 * Return: 有效时返回页帧地址；否则返回 NULL。
 */
void *page_to_phys(const struct page *p) {
    if (!p || p < pages || (size_t)(p - pages) >= frame_count) return NULL;
    return (void *)(frame_base + ((size_t)(p - pages) << HAL_PAGE_SHIFT));
}

/**
 * page_get() - 增加仍存活页帧的普通引用。
 * @p: 输入输出参数，页元数据；NULL 或引用数为 0 时无操作。
 * Context: 页引用路径；不休眠；refcount 使用原子操作。
 */
void page_get(struct page *p) {
    if (p && __atomic_load_n(&p->refcount, __ATOMIC_RELAXED))
        __atomic_fetch_add(&p->refcount, 1, __ATOMIC_RELAXED);
}

/**
 * page_put() - 释放页元数据对应的一次普通引用。
 * @p: 输入输出参数，页元数据；NULL 无操作。
 * Context: 页引用路径；可能归还空闲页；最终归还由 frame_lock
 * 或当前 CPU 空闲栈保护。
 */
void page_put(struct page *p) {
    if (!p) return;
    frame_release(page_to_phys(p));
}

/**
 * page_map_inc() - 记录一个新增页表映射。
 * @p: 输入输出参数，受管理页；NULL 无操作。
 * Context: PTE 安装路径；不休眠；mapcount 使用原子操作，
 * 调用者仍须串行化同一地址空间的页表修改。
 */
void page_map_inc(struct page *p) {
    if (p) __atomic_fetch_add(&p->mapcount, 1, __ATOMIC_RELAXED);
}

/**
 * page_map_dec() - 记录一个已撤销页表映射。
 * @p: 输入输出参数，受管理页；NULL 或计数为 0 时无操作。
 * Context: PTE 撤销路径；不休眠；mapcount 使用原子操作。
 */
void page_map_dec(struct page *p) {
    if (p && __atomic_load_n(&p->mapcount, __ATOMIC_RELAXED))
        __atomic_sub_fetch(&p->mapcount, 1, __ATOMIC_RELAXED);
}

/**
 * frame_retain() - 为受管理页帧增加一个普通引用。
 * @page: 输入参数，页帧直映地址；无效地址无操作。
 * Context: COW 或文件映射引用路径；不休眠；调用者必须已经
 * 持有有效引用，refcount 递增使用原子操作。
 */
void frame_retain(const void *page) {
    struct page *p = phys_to_page(page);
    if (p) page_get(p);
}

/**
 * frame_refcount() - 读取受管理页帧的当前引用数。
 * @page: 输入参数，页帧直映地址；无效地址返回 0。
 * Context: 页生命周期判定路径；不休眠；采用 acquire 原子读取。
 * Return: 瞬时普通引用数。
 */
uint32_t frame_refcount(const void *page) {
    struct page *p = phys_to_page(page);
    return p ? __atomic_load_n(&p->refcount, __ATOMIC_ACQUIRE) : 0;
}

/**
 * vm_total_pages() - 查询分配器管理的物理页总数。
 * Context: vm_init() 之后可调用；不休眠，不获取锁。
 * Return: 受管理页数，单位为页。
 */
size_t vm_total_pages(void) { return frame_count; }

/**
 * vm_free_pages() - 汇总未分配页、全局空闲链表与当前 CPU 缓存。
 *
 * 未加锁读取全局链表计数，结果是瞬时统计而非并发精确快照。
 * Context: 内存统计路径；不休眠；调用者不持有 frame_lock。
 * Return: 估计可分配页数，单位为页。
 */
size_t vm_free_pages(void) {
    return ((frame_limit - next_frame) >> HAL_PAGE_SHIFT) + free_list_count +
           my_cpu()->local_free_count;
}

/**
 * vm_register_reclaim() - 安装内存不足时的缓存回收回调。
 * @reclaim_fn: 输入参数，按目标页数回收的函数；NULL 禁用回收。
 * Context: 缓存初始化路径；不休眠；调用者须串行化回调安装与页分配。
 */
void vm_register_reclaim(size_t (*reclaim_fn)(size_t target_pages)) {
    vm_reclaim_cb = reclaim_fn;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
/* 解析设备树 memory@* 节点的 reg 属性，获取物理内存起止范围 */
/**
 * fdt_ram() - 从 FDT memory 节点选取可用于页帧分配的物理区间。
 * @d: 输入只读；固件提供的完整 FDT 映像，不可为 NULL。
 * @start: 输出；可用区间起始地址，单位为字节，不可为 NULL。
 * @end: 输出；区间排他末端地址，单位为字节，不可为 NULL。
 *
 * 验证 token 和属性边界；带直映偏移的架构避开内核映像及设备树所在页。
 * Context: 启动期单核初始化；不可休眠；尚未启用页帧分配器和共享锁。
 * Return: 找到非空可用区间返回 0；FDT 损坏或无可用区间返回 -1。
 */
static int fdt_ram(const uint8_t *d, uintptr_t *start, uintptr_t *end) {
    if (!d || be32(d) != 0xd00dfeed) return -1;
    uint32_t total = be32(d + 4), off = be32(d + 8), strings = be32(d + 12);
    if (total < 40 || off >= total || strings >= total) return -1;
    const uint8_t *p = d + off, *last = d + total;
    int depth = 0, memory_depth = -1;
#if HAL_DIRECT_OFFSET
    *start = *end = 0;
    uintptr_t kernel_end = ((uintptr_t)_kernel_end + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
#endif
    while (p + 4 <= last) {
        uint32_t token = be32(p); p += 4;
        if (token == 1) {
            const char *name = (const char *)p;
            while (p < last && *p) p++;
            if (p == last) return -1;
            p = (const uint8_t *)(((uintptr_t)(p + 1) + 3) & ~(uintptr_t)3);
            depth++;
            if (depth == 2 && name[0] == 'm' && name[1] == 'e' && name[2] == 'm' &&
                name[3] == 'o' && name[4] == 'r' && name[5] == 'y' && name[6] == '@')
                memory_depth = depth;
        } else if (token == 2) {
            if (depth == memory_depth) memory_depth = -1;
            depth--;
        } else if (token == 3) {
            if (p + 8 > last) return -1;
            uint32_t len = be32(p), nameoff = be32(p + 4); p += 8;
            if (p + len > last || nameoff >= total - strings) return -1;
            if (memory_depth == depth && kstrcmp((const char *)(d + strings + nameoff), "reg") == 0 && len >= 16) {
                uint64_t base = (uint64_t)be32(p) << 32 | be32(p + 4);
                uint64_t size = (uint64_t)be32(p + 8) << 32 | be32(p + 12);
                if (!size || base + size < base || base + size > UINTPTR_MAX) return -1;
#if HAL_DIRECT_OFFSET
                const uint64_t direct_end = HAL_RAM_DIRECT_END - HAL_DIRECT_OFFSET;
                if (base < direct_end) {
                    if (size > direct_end - base) size = direct_end - base;
                    uintptr_t lo = HAL_DIRECT_OFFSET + base, hi = lo + size;
                    if (lo < kernel_end) lo = kernel_end;
                    uintptr_t dtb = (uintptr_t)d & ~(HAL_PAGE_SIZE - 1);
                    if (dtb >= lo && dtb < hi) hi = dtb;
                    if (hi > lo && hi - lo > *end - *start) {
                        *start = lo;
                        *end = hi;
                    }
                }
#else
                *start = (uintptr_t)base; *end = (uintptr_t)(base + size);
                return 0;
#endif
            }
            p = (const uint8_t *)(((uintptr_t)(p + len) + 3) & ~(uintptr_t)3);
        } else if (token == 4) {
            continue;
        } else if (token == 9) {
            break;
        } else return -1;
    }
#if HAL_DIRECT_OFFSET
    return *end > *start ? 0 : -1;
#else
    return -1;
#endif
}

/**
 * vm_init() - 从 FDT 确定物理内存并初始化页帧分配器。
 * @fdt: 输入只读；启动固件传入的有效 FDT 地址，不可为 NULL。
 *
 * 在可直映的可用物理区间末端预留引用表，分配器只管理引用表之前的页。
 * Context: 启动 hart，开始分配页帧前。
 * Return: 成功返回 0；FDT 或可用区间无效返回 -1。
 */
int vm_init(const void *fdt) {
    uintptr_t ram_start, ram_end;
    if (fdt_ram(fdt, &ram_start, &ram_end)) return -1;
#if HAL_DIRECT_OFFSET
    uintptr_t begin = (ram_start + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    uintptr_t end = ram_end & ~(HAL_PAGE_SIZE - 1);
#else
    uintptr_t begin = ((uintptr_t)_kernel_end + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    uintptr_t dtb = (uintptr_t)fdt & ~(HAL_PAGE_SIZE - 1);
    if (begin < ram_start || begin < HAL_RAM_DIRECT_BASE || dtb <= begin || dtb >= ram_end)
        return -1;
    uintptr_t end = dtb < HAL_RAM_DIRECT_END ? dtb : HAL_RAM_DIRECT_END;
#endif
    if (end <= begin) return -1;
    size_t avail = end - begin;
    size_t est_pages = avail / (HAL_PAGE_SIZE + sizeof(struct page));
    if (!est_pages) return -1;
    size_t reserved = (est_pages * sizeof(struct page) + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (avail <= reserved) return -1;
    frame_base = begin;
    next_frame = begin;
    frame_limit = end - reserved;
    frame_count = (frame_limit - frame_base) >> HAL_PAGE_SHIFT;
    if (frame_count > est_pages) frame_count = est_pages;
    frame_limit = frame_base + (frame_count << HAL_PAGE_SHIFT);
    pages = (struct page *)frame_limit;
    kmemset(pages, 0, frame_count * sizeof(struct page));
    free_frames = 0;
    free_list_count = 0;
    boot_hart_id = hal_hart_id();
    kmemset(cpus, 0, sizeof(cpus));
    cpus[boot_hart_id & (MAX_CPUS - 1U)].hart_id = boot_hart_id;
    log_text("RAM end="); log_hex(ram_end);
    log_text(" allocator=["); log_hex(next_frame);
    log_text(","); log_hex(frame_limit); log_text(")\n");
    vfs_init();
    return 0;
}
/**
 * allocate_frame() - 分配页帧，初始化元数据。仅 tmpfs 独占预留页可延迟清零。
 *
 * 优先使用本地空闲栈，再取 frame_lock 保护的全局空闲链表或
 * 未使用区间；不足时调用已登记的缓存回收器并重试一次。
 * Context: 内存分配路径；可触发缓存回收和块 I/O；
 * 不得在持有 frame_lock 时递归分配。
 * Return: 成功返回 4 KiB 页帧直映地址，普通引用数为 1；
 * 资源不足返回 NULL。
 */
static void *allocate_frame(int clear) {
    void *page = NULL;
    struct cpu_local *cpu = my_cpu();
    if (cpu->local_free_count > 0) {
        page = cpu->local_free_pages[--cpu->local_free_count];
    } else {
        spin_lock(&frame_lock);
        if (free_frames) {
            page = free_frames;
            free_frames = *(void **)page;
            if (free_list_count) free_list_count--;
        } else if (next_frame && next_frame <= frame_limit && frame_limit - next_frame >= HAL_PAGE_SIZE) {
            page = (void *)next_frame;
            next_frame += HAL_PAGE_SIZE;
        }
        spin_unlock(&frame_lock);
        if (!page && vm_reclaim_cb && vm_reclaim_cb(32) > 0) {
            if (cpu->local_free_count > 0) {
                page = cpu->local_free_pages[--cpu->local_free_count];
            } else {
                spin_lock(&frame_lock);
                if (free_frames) {
                    page = free_frames;
                    free_frames = *(void **)page;
                    if (free_list_count) free_list_count--;
                }
                spin_unlock(&frame_lock);
            }
        }
        if (!page) return NULL;
    }
    if (clear) kmemset(page, 0, HAL_PAGE_SIZE);
    struct page *p = &pages[frame_index(page)];
    __atomic_store_n(&p->refcount, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&p->mapcount, 0, __ATOMIC_RELAXED);
    p->pin_count = 0;
    p->flags = PG_ANON;
    p->mapping = NULL;
    p->index = 0;
    list_init(&p->lru);
    list_init(&p->hash);
    return page;
}

void *frame_alloc(void) {
    return allocate_frame(1);
}

/* The caller holds a reference to the source. Initialize all bytes before
 * publishing the new anonymous page, including on a user-copy COW fault. */
static void *copy_frame(const void *source) {
    void *dest = allocate_frame(0);
    if (dest) kmemcpy(dest, source, HAL_PAGE_SIZE);
    return dest;
}

/* Only pagecache_reserve_tmpfs may consume these frames. No raw contents
 * are visible until pagecache_lookup has initialized the complete page. */
struct page *frame_reserve_tmpfs(void) {
    void *raw = allocate_frame(0);
    if (!raw) return NULL;
    struct page *p = &pages[frame_index(raw)];
    p->flags = PG_FILE | PG_UNWRITTEN;
    return p;
}
/**
 * frame_release() - 释放页帧的一个普通引用。
 * @page: 输入输出参数，受管理页帧直映地址；无效地址无操作。
 *
 * 最后一个引用消失后清理元数据，优先归还本地空闲栈，
 * 栈满再在 frame_lock 下加入全局链表。
 * Context: 页生命周期路径；可能取得 frame_lock；
 * 调用者必须保证没有并发用户仍访问已释放页。
 */
void frame_release(void *page) {
    size_t index = frame_index(page);
    if (index >= frame_count || !__atomic_load_n(&pages[index].refcount, __ATOMIC_RELAXED)) return;
    if (__atomic_sub_fetch(&pages[index].refcount, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&pages[index].mapcount, 0, __ATOMIC_RELAXED);
    pages[index].pin_count = 0;
    pages[index].flags = 0;
    pages[index].mapping = NULL;
    struct cpu_local *cpu = my_cpu();
    if (cpu->local_free_count < LOCAL_FREE_CAP) {
        cpu->local_free_pages[cpu->local_free_count++] = page;
        return;
    }
    spin_lock(&frame_lock);
    *(void **)page = free_frames;
    free_frames = page;
    free_list_count++;
    spin_unlock(&frame_lock);
}
/**
 * vm_memory_kib() - 读取分配器管理量与可用量。
 * @total: 输出参数，可选总量，单位为 KiB。
 * @free: 输出参数，可选可用量，单位为 KiB。
 * Context: 统计路径；不休眠；可用量是并发下的瞬时估计。
 */
void vm_memory_kib(uint64_t *total, uint64_t *free) {
    if (total) *total = (frame_limit - frame_base) / 1024;
    if (free) *free = vm_free_pages() * (HAL_PAGE_SIZE / 1024);
}

/**
 * mm_create() - 初始化新地址空间与页表。
 * @out: 输出；调用者持有的地址空间对象，不可为 NULL。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回 0；参数或分配失败返回 -1。
 */
int mm_create(struct mm *out) {
    if (!out) return -1;
    kmemset(out, 0, sizeof(*out));
    out->mmap_hint = MMAP_BASE;
    out->heap_vma = -1;
    out->last_vma = -1;
    return hal_pt_create(&out->pt, frame_alloc, frame_release);
}
static int vm_map_user_page(struct mm *mm, uint64_t va, void *page, uint64_t flags) {
    if (hal_pt_map(&mm->pt, va, page, flags | HAL_PTE_U)) return -1;
    /* Count successful PTE installations once, including shared/COW pages.
     * Reserved VMAs and page-table memory are not resident user pages. */
    ++mm->resident_pages;
    if (mm->resident_pages > mm->peak_resident_pages)
        mm->peak_resident_pages = mm->resident_pages;
    struct page *p = phys_to_page(page);
    if (p) {
        page_map_inc(p);
        if (p->flags & PG_SHM_HEAD) shm_mapping_changed(page, 1);
    }
    return 0;
}

/**
 * vm_unmap_user_page() - 从页表撤销映射并扣减页描述符 mapcount。
 * @mm: 输入输出；调用者独占的地址空间，不可为 NULL。
 * @va: 输入只读；待解除映射的用户页虚拟地址，单位为字节。
 * Context: munmap 或地址空间清理路径；不可休眠；调用者须串行化页表和帧引用。
 * Return: 原映射物理页指针；未映射时返回 NULL，调用者负责释放剩余引用。
 */
static void *vm_unmap_user_page(struct mm *mm, uint64_t va) {
    void *page = hal_pt_unmap(&mm->pt, va);
    if (page) {
        --mm->resident_pages;
        struct page *p = phys_to_page(page);
        if (p) {
            page_map_dec(p);
            if (p->flags & PG_SHM_HEAD) shm_mapping_changed(page, 0);
        }
    }
    return page;
}

/**
 * struct clone_walk_ctx - 逐页复制或共享页表遍历的上下文。
 * @source: 输入只读；父地址空间，遍历期间由调用者保持有效。
 * @destination: 输入输出；子地址空间，由调用者独占并负责失败清理。
 * @v: 输入只读；当前 VMA；只在该区间页表遍历期间有效。
 *
 * 此对象位于调用栈；回调只在同步遍历期间借用，不跨任务共享。
 */
struct clone_walk_ctx {
    const struct mm *source;
    struct mm *destination;
    const struct vma *v;
    int needs_flush;
};

/**
 * clone_page_cb() - 按 VMA 共享属性复制页表映射或建立 COW。
 * @va: 输入只读；父地址空间的用户页虚拟地址。
 * @old_page: 输入；父页物理指针，遍历期间有效，不可为 NULL。
 * @perm: 输入只读；父 PTE 权限位掩码。
 * @opaque: 输入输出；有效 clone_walk_ctx 指针，不可为 NULL。
 *
 * 共享匿名和带 vnode 的共享文件页增加引用；私有可写页在父子两侧清写权限；
 * 无 vnode 的旧共享文件映射复制内容以免别名丢失。
 * Context: fork 地址空间复制路径；不可休眠；调用者须独占父子页表修改。
 * Return: 映射成功返回 0；页帧分配或页表修改失败返回 -1。
 */
static int clone_page_cb(uint64_t va, void *old_page, uint64_t perm, void *opaque) {
    struct clone_walk_ctx *ctx = (struct clone_walk_ctx *)opaque;
    const struct vma *v = ctx->v;
    if ((v->kind == VMA_ANON && v->shared) ||
        (v->kind == VMA_FILE && v->shared && v->vnode)) {
        frame_retain(old_page);
        if (vm_map_user_page(ctx->destination, va, old_page, v->prot)) {
            frame_release(old_page);
            return -1;
        }
        return 0;
    }
    if (!(v->kind == VMA_FILE && v->shared)) {
        uint64_t permission = v->prot & ~MM_WRITE;
        frame_retain(old_page);
        if (vm_map_user_page(ctx->destination, va, old_page, permission)) {
            frame_release(old_page);
            return -1;
        }
        if ((v->prot & MM_WRITE) && (perm & HAL_PTE_W)) {
            if (hal_pt_protect_deferred((struct hal_page_table *)&ctx->source->pt,
                                        va, permission | HAL_PTE_U))
                return -1;
            ctx->needs_flush = 1;
        }
        return 0;
    }
    void *new_page = copy_frame(old_page);
    if (!new_page) return -1;
    if (vm_map_user_page(ctx->destination, va, new_page, v->prot)) {
        frame_release(new_page);
        return -1;
    }
    return 0;
}

/**
 * unmap_page_cb() - 在页表遍历中撤销映射并释放页帧引用。
 * @va: 输入只读；当前用户页虚拟地址。
 * @phys: 输入只读；遍历给出的物理页，此回调重新从页表取值。
 * @perm: 输入只读；原 PTE 权限，此回调不使用。
 * @opaque: 输入输出；有效 mm 指针，不可为 NULL。
 * Context: mm 清理路径；不可休眠；调用者须独占页表遍历。
 * Return: 始终返回 0。
 */
static int unmap_page_cb(uint64_t va, void *phys, uint64_t perm, void *opaque) {
    (void)phys;
    (void)perm;
    struct mm *mm = (struct mm *)opaque;
    void *page = vm_unmap_user_page(mm, va);
    if (page) frame_release(page);
    return 0;
}

/**
 * mm_clone_copy() - 复制 VMA 并为私有驻留页建立 COW 映射。
 * @source: 输入参数，存活的父地址空间；不得为 NULL。
 * @destination: 输出参数，尚未初始化的子地址空间；不得为 NULL。
 *
 * 可写私有源页与子页共享物理帧并降为只读；共享匿名映射先物化
 * 有限范围内的页，失败时销毁已构建的子地址空间。
 * Context: fork 路径；可分配页表和页帧；调用者必须串行化
 * 父 mm 的 VMA、PTE 修改及引用变化。
 * Return: 成功返回 0；参数或内存错误返回 -1。
 */
int mm_clone_copy(const struct mm *source, struct mm *destination) {
    if (!source || !destination || mm_create(destination)) return -1;
    destination->vma_count = 0;
    destination->mmap_hint = source->mmap_hint;
    destination->brk_base = source->brk_base;
    destination->brk_current = source->brk_current;
    destination->signal_trampoline = source->signal_trampoline;
    destination->heap_vma = -1;
    destination->last_vma = -1;
    if (source->executable) {
        destination->executable = source->executable;
        vfs_inode_get(destination->executable);
        destination->executable->exec_refs++;
    }
    for (unsigned i = 0; i < source->vma_count; i++) {
        const struct vma *v = &source->vmas[i];
        if (v->policy & VM_DONTFORK) continue;
        if (source->heap_vma == (int)i) destination->heap_vma = (int)destination->vma_count;
        struct vma *copy = &destination->vmas[destination->vma_count++];
        *copy = *v;
        copy->policy &= ~VM_LOCKED;
        vfs_inode_get(copy->vnode);
    }
    /* No writer may return to userspace until the parent write-protection
     * batch is visible, including a partial clone aborted by allocation. */
    struct clone_walk_ctx ctx = { source, destination, NULL, 0 };
    for (unsigned i = 0; i < source->vma_count; i++) {
        const struct vma *v = &source->vmas[i];
        if (v->policy & (VM_DONTFORK | VM_WIPEONFORK)) continue;
        /* Shared anonymous mappings use a common inode. System V segments
         * already have their resident frames, so neither needs eager fill. */
        ctx.v = v;
        if (hal_pt_walk_user((struct hal_page_table *)&source->pt,
                             ctx.v->start, ctx.v->end, clone_page_cb, &ctx))
            goto fail;
    }
    if (ctx.needs_flush) hal_pt_sync(&source->pt);
    return 0;
fail:
    if (ctx.needs_flush) hal_pt_sync(&source->pt);
    mm_destroy(destination);
    return -1;
}
/**
 * mm_find_vma() - 在有序 VMA 数组中定位包含目标地址的区间。
 * @mm: 输入输出；有效地址空间，不可为 NULL；最近命中下标可能更新。
 * @address: 输入只读；待查询的用户虚拟地址，单位为字节。
 *
 * 先检查最近命中的 VMA，再对按起点排序的数组作二分查找。
 * Context: 地址空间访问路径；调用者必须串行化 VMA 更新；不休眠，不获取锁。
 * Return: 命中返回借用的 VMA 指针；地址未授权时返回 NULL。
 */
static const struct vma *mm_find_vma(struct mm *mm, uint64_t address) {
    if (mm->last_vma >= 0 && (unsigned)mm->last_vma < mm->vma_count) {
        const struct vma *lv = &mm->vmas[mm->last_vma];
        if (address >= lv->start && address < lv->end) return lv;
    }
    unsigned lo = 0, hi = mm->vma_count;
    while (lo < hi) {
        unsigned mid = lo + ((hi - lo) >> 1);
        const struct vma *v = &mm->vmas[mid];
        if (address < v->start) hi = mid;
        else if (address >= v->end) lo = mid + 1;
        else {
            mm->last_vma = (int)mid;
            return v;
        }
    }
    return NULL;
}

/**
 * mm_add_vma_ex() - 插入不重叠的用户虚拟区间并维护排序不变量。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @start: 输入只读；页对齐起点，单位为字节。
 * @end: 输入只读；页对齐排他上界，单位为字节。
 * @prot: 输入只读；MM_READ/MM_WRITE/MM_EXEC 权限掩码。
 * @kind: 输入只读；VMA_ANON 或 VMA_FILE。
 * @file: 输入只读；无 vnode 的文件映射元数据；匿名映射可为 NULL。
 * @vnode: 输入只读；文件映射的缓存 inode；匿名映射可为 NULL。
 * @file_offset: 输入只读；文件映射偏移，单位为字节。
 * @out_idx: 输出；新 VMA 下标的存放位置，可为 NULL。
 *
 * 拒绝越界、容量耗尽及重叠区间；文件 VMA 保存对 inode 的引用。
 * Context: 调用者必须串行化同一 mm 的 VMA、页表及 vnode 生命周期；不获取内部锁。
 * Return: 插入成功返回 0；范围、重叠或容量错误返回 -1。
 */
static int mm_add_vma_ex(struct mm *mm, uint64_t start, uint64_t end, uint64_t prot,
                         unsigned kind, const struct ext4_file *file,
                         struct vfs_inode *vnode, uint64_t file_offset, int *out_idx) {
    if (!mm || !mm->pt.root || (start & (HAL_PAGE_SIZE - 1)) ||
        (end & (HAL_PAGE_SIZE - 1)) || start >= end || end > HAL_USER_TOP ||
        mm->vma_count == 128 || kind > VMA_FILE ||
        (kind == VMA_FILE && !file && !vnode)) return -1;
    unsigned lo = 0, hi = mm->vma_count;
    while (lo < hi) {
        unsigned mid = lo + ((hi - lo) >> 1);
        if (mm->vmas[mid].start < start) lo = mid + 1;
        else hi = mid;
    }
    unsigned pos = lo;
    if (pos > 0 && mm->vmas[pos - 1].end > start) return -1;
    if (pos < mm->vma_count && end > mm->vmas[pos].start) return -1;
    for (unsigned j = mm->vma_count; j > pos; j--) mm->vmas[j] = mm->vmas[j - 1];
    mm->vma_count++;
    if (mm->heap_vma >= (int)pos) mm->heap_vma++;
    struct vma *v = &mm->vmas[pos];
    v->start = start; v->end = end; v->prot = prot; v->kind = kind;
    v->is_stack = 0;
    v->policy = 0;
    v->user_prot = 0;
    v->shared_no_write = 0;
    v->file_offset = file_offset;
    v->shared = 0;
    if (vnode) {
        kmemset(&v->file, 0, sizeof(v->file));
        v->file.inode = (uint32_t)vnode->ino;
        v->file.mode = vnode->mode;
        v->file.size = vnode->size;
        v->vnode = vnode;
        if (vnode->fs_type == VFS_FS_TMPFS) tmpfs_changed(vnode, 1);
        vfs_inode_get(vnode);
    } else if (file) {
        v->file = *file;
        v->vnode = vfs_ext4_get_inode(file);
        vfs_inode_get(v->vnode);
    } else {
        kmemset(&v->file, 0, sizeof(v->file));
        v->vnode = NULL;
    }
    mm->last_vma = (int)pos;
    if (out_idx) *out_idx = (int)pos;
    return 0;
}

/**
 * mm_add_vma() - 登记不与现有区间重叠的 VMA。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @start: 输入参数，页对齐的起始用户虚拟地址。
 * @end: 输入参数，页对齐的排他上界，须大于 @start。
 * @prot: 输入参数，MM 权限位掩码。
 * @kind: 输入参数，VMA_ANON 或 VMA_FILE。
 * @file: 输入参数，文件映射元数据；匿名映射为 NULL。
 * @file_offset: 输入参数，文件偏移，单位为字节。
 * Context: VMA 建立路径；可能增加 inode 引用；
 * 调用者必须串行化同一 mm 的区间数组。
 * Return: 成功返回 0；区间、容量或重叠错误返回 -1。
 */
int mm_add_vma(struct mm *mm, uint64_t start, uint64_t end, uint64_t prot,
               unsigned kind, const struct ext4_file *file, uint64_t file_offset) {
    return mm_add_vma_ex(mm, start, end, prot, kind, file, NULL, file_offset, NULL);
}
/* 保留栈映射身份，供 /proc 按私有可写数据区统计虚拟内存。 */
int mm_add_stack(struct mm *mm, uint64_t start, uint64_t end) {
    int idx;
    if (mm_add_vma_ex(mm, start, end, MM_READ | MM_WRITE, VMA_ANON, NULL, NULL, 0, &idx))
        return -1;
    mm->vmas[idx].is_stack = 1;
    return 0;
}
/*
 * 把刚插入位置 idx 的匿名私有 VMA 与有序数组中相邻且权限相同的 VMA 合并。
 */
/**
 * merge_vma_at() - 合并新插入区间两侧兼容的匿名私有 VMA。
 * @mm: 输入输出；调用者独占的地址空间，不可为 NULL。
 * @idx: 输入只读；新 VMA 索引，越界时不处理。
 *
 * 堆 VMA 和共享区间不能合并；数组搬移后同步修正堆与最近命中索引。
 * Context: 地址空间修改路径；不可休眠；调用者必须串行化 VMA 访问。
 */
static void merge_vma_at(struct mm *mm, int idx) {
    if (idx < 0 || (unsigned)idx >= mm->vma_count) return;
    if (idx == mm->heap_vma || mm->vmas[idx].kind != VMA_ANON || mm->vmas[idx].shared) return;
    if ((unsigned)(idx + 1) < mm->vma_count && idx + 1 != mm->heap_vma) {
        struct vma *cur = &mm->vmas[idx];
        struct vma *nxt = &mm->vmas[idx + 1];
        if (nxt->kind == VMA_ANON && !nxt->shared && nxt->is_stack == cur->is_stack &&
            nxt->prot == cur->prot && nxt->policy == cur->policy && cur->end == nxt->start) {
            cur->end = nxt->end;
            for (unsigned j = (unsigned)idx + 2; j < mm->vma_count; j++) mm->vmas[j - 1] = mm->vmas[j];
            mm->vma_count--;
            if (mm->heap_vma > idx + 1) mm->heap_vma--;
            mm->last_vma = idx;
        }
    }
    if (idx > 0 && idx - 1 != mm->heap_vma) {
        struct vma *prv = &mm->vmas[idx - 1];
        struct vma *cur = &mm->vmas[idx];
        if (prv->kind == VMA_ANON && !prv->shared && prv->is_stack == cur->is_stack &&
            prv->prot == cur->prot && prv->policy == cur->policy && prv->end == cur->start) {
            prv->end = cur->end;
            for (unsigned j = (unsigned)idx + 1; j < mm->vma_count; j++) mm->vmas[j - 1] = mm->vmas[j];
            mm->vma_count--;
            if (mm->heap_vma > idx) mm->heap_vma--;
            mm->last_vma = idx - 1;
        }
    }
}
/**
 * reserve_region_ex() - 在有序 VMA 间寻找可容纳新映射的空洞。
 * @mm: 输入输出；有效且由调用者独占的地址空间，不可为 NULL。
 * @length: 输入只读；请求长度，单位为字节，须非零。
 * @prot: 输入只读；MM_READ/MM_WRITE/MM_EXEC 权限掩码。
 * @kind: 输入只读；VMA_ANON 或 VMA_FILE。
 * @file: 输入只读；文件映射的元数据快照，匿名映射可为 NULL。
 * @vnode: 输入；文件页缓存 inode 引用，匿名映射可为 NULL。
 * @offset: 输入只读；映射文件起点的字节偏移。
 * @shared: 输入只读；非零表示共享映射。
 * @address: 输出；预留的页对齐虚拟地址，不可为 NULL。
 * @out_idx: 输出；新 VMA 索引，可为 NULL，此时尝试合并相邻匿名区间。
 *
 * 只登记授权区间，物理页由缺页路径按需建立。
 * Context: 地址空间修改路径；不可休眠；调用者必须串行化 VMA 访问。
 * Return: 成功返回 0；参数、空间或 VMA 容量不足返回 -1。
 */
static int reserve_region_ex(struct mm *mm, uint64_t length, uint64_t prot,
                             unsigned kind, const struct ext4_file *file,
                             struct vfs_inode *vnode, uint64_t offset, int shared,
                             uint64_t *address, int *out_idx) {
    if (!mm || !address || !length || length > MMAP_LIMIT - MMAP_BASE ||
        length > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return -1;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    uint64_t start = MMAP_BASE;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        if (mm->vmas[i].end <= start) continue;
        if (start + size <= mm->vmas[i].start) break;
        start = mm->vmas[i].end;
        if (start > MMAP_LIMIT || size > MMAP_LIMIT - start) return -1;
    }
    if (start > MMAP_LIMIT || size > MMAP_LIMIT - start) return -1;
    int idx = -1;
    if (mm_add_vma_ex(mm, start, start + size, prot, kind, file, vnode, offset, &idx)) return -1;
    mm->vmas[idx].shared = !!shared;
    if (!out_idx) merge_vma_at(mm, idx);
    mm->mmap_hint = start + size;
    *address = start;
    if (out_idx) *out_idx = idx;
    return 0;
}
static int reserve_region(struct mm *mm, uint64_t length, uint64_t prot,
                          unsigned kind, const struct ext4_file *file,
                          uint64_t offset, int shared, uint64_t *address) {
    return reserve_region_ex(mm, length, prot, kind, file, NULL, offset, shared, address, NULL);
}
/* 映射 SysV 共享内存段：预留 shared=1 匿名 VMA 并将共享物理页帧以引用计数方式映射进页表 */
/**
 * mm_map_shm() - 将共享页帧映射到新匿名共享区间。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @pages: 输入只读；含 @npages 个有效页帧指针的数组，不可为 NULL。
 * @npages: 输入只读；数组中的页数，须大于零。
 * @prot: 输入只读；映射权限位掩码。
 * @address: 输入输出；0 表示自动选址，非零要求区间空闲；返回映射起始地址。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回 0；参数错误返回 -EINVAL，资源不足返回 -ENOMEM。
 */
int mm_map_shm(struct mm *mm, void **pages, unsigned npages, uint64_t prot, uint64_t *address) {
    if (!mm || !pages || !npages || !address) return -22;
    uint64_t length = (uint64_t)npages * HAL_PAGE_SIZE;
    if (*address) {
        if (*address >= HAL_USER_TOP || length > HAL_USER_TOP - *address) return -EINVAL;
        if (mm->vma_count >= 128) return -ENOMEM;
        int idx;
        if (mm_add_vma_ex(mm, *address, *address + length, prot, VMA_ANON,
                          NULL, NULL, 0, &idx)) return -EINVAL;
        mm->vmas[idx].shared = 1;
    } else if (reserve_region(mm, length, prot, VMA_ANON, 0, 0, 1, address)) return -ENOMEM;
    for (unsigned i = 0; i < npages; i++) {
        frame_retain(pages[i]);
        if (vm_map_user_page(mm, *address + (uint64_t)i * HAL_PAGE_SIZE, pages[i], prot)) {
            frame_release(pages[i]);
            (void)mm_unmap(mm, *address, length);
            return -12;
        }
    }
    return 0;
}

/**
 * mm_reserve_anon() - 为匿名映射预留懒分配区间。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @length: 输入只读；请求长度，单位为字节。
 * @prot: 输入只读；映射权限位掩码。
 * @address: 输出；页对齐起始地址，不可为 NULL。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回 0；无有效区间或参数错误返回 -1。
 */
int mm_reserve_anon(struct mm *mm, uint64_t length, uint64_t prot, uint64_t *address) {
    return reserve_region(mm, length, prot, VMA_ANON, 0, 0, 0, address);
}

/**
 * mm_reserve_file() - 为文件映射预留懒装载区间。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @length: 输入只读；映射长度，单位为字节。
 * @prot: 输入只读；映射权限位掩码。
 * @file: 输入只读；普通文件元数据，不可为 NULL。
 * @offset: 输入只读；页对齐文件偏移，单位为字节。
 * @shared: 输入只读；非零表示共享写回映射。
 * @address: 输出；页对齐起始地址，不可为 NULL。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回 0；文件、偏移或区间无效返回 -1。
 */
int mm_reserve_file(struct mm *mm, uint64_t length, uint64_t prot,
                    const struct ext4_file *file, uint64_t offset, int shared,
                    uint64_t *address) {
    if (!file || (file->mode & 0xf000) != 0x8000 || (offset & (HAL_PAGE_SIZE - 1)) ||
        offset > UINT64_MAX - length) return -1;
    return reserve_region(mm, length, prot, VMA_FILE, file, offset, shared, address);
}

/**
 * mm_reserve_vnode() - 为缓存 inode 预留按需装载的文件区间。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @length: 输入参数，映射字节数，必须非零。
 * @prot: 输入参数，MM 权限位掩码。
 * @vnode: 输入参数，普通文件 inode；映射期间由 VMA 持有引用。
 * @offset: 输入参数，页对齐文件偏移，单位为字节。
 * @shared: 输入参数，非零表示共享写回映射。
 * @address: 输出参数，页对齐起点；不得为 NULL。
 * Context: 文件映射路径；可能增加 inode 引用；调用者必须
 * 串行化 VMA 修改并保证 @vnode 在建立映射时有效。
 * Return: 成功返回 0；文件、偏移或空间错误返回 -1。
 */
int mm_reserve_vnode(struct mm *mm, uint64_t length, uint64_t prot,
                     struct vfs_inode *vnode, uint64_t offset, int shared,
                     uint64_t *address) {
    if (!vnode || (vnode->mode & 0xf000) != 0x8000 || (offset & (HAL_PAGE_SIZE - 1)) ||
        offset > UINT64_MAX - length) return -1;
    int idx = -1;
    return reserve_region_ex(mm, length, prot, VMA_FILE, NULL, vnode, offset, shared, address, &idx);
}

static int mm_reserve_fixed_ex(struct mm *mm, uint64_t address, uint64_t length,
                               uint64_t prot, const struct ext4_file *file,
                               struct vfs_inode *vnode, uint64_t offset,
                               int shared, int *out_idx);

/**
 * mm_reserve_fixed_vnode() - 在指定地址替换为缓存 inode 的文件映射。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @address: 输入参数，页对齐目标虚拟地址。
 * @length: 输入参数，映射字节数，必须非零。
 * @prot: 输入参数，MM 权限位掩码。
 * @vnode: 输入参数，普通文件 inode；VMA 建立后持有引用。
 * @offset: 输入参数，页对齐文件偏移，单位为字节。
 * @shared: 输入参数，非零表示共享映射。
 * Context: 固定映射路径；可能解除旧映射并写回；
 * 调用者必须串行化同一 mm 与 inode 生命周期。
 * Return: 成功返回 0；参数、空间或写回错误返回负 errno。
 */
int mm_reserve_fixed_vnode(struct mm *mm, uint64_t address, uint64_t length,
                           uint64_t prot, struct vfs_inode *vnode,
                           uint64_t offset, int shared) {
    if (!vnode || (vnode->mode & 0xf000) != 0x8000 || (offset & (HAL_PAGE_SIZE - 1)) ||
        offset > UINT64_MAX - length) return -22;
    int idx = -1;
    return mm_reserve_fixed_ex(mm, address, length, prot, NULL, vnode, offset, shared, &idx);
}
/* 处理 MAP_FIXED 映射：先校验 VMA 拆分后的容量上限，再解除旧映射并登记新 VMA */
/**
 * mm_reserve_fixed_ex() - 先校验容量，再替换指定区间内的旧映射。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @address: 输入参数，页对齐的用户虚拟起点。
 * @length: 输入参数，请求字节数，必须非零。
 * @prot: 输入参数，MM 访问权限位掩码。
 * @file: 输入参数，可选 EXT4 文件元数据；匿名映射为 NULL。
 * @vnode: 输入参数，可选缓存 inode；匿名映射为 NULL。
 * @offset: 输入参数，文件页对齐偏移，单位为字节。
 * @shared: 输入参数，非零表示共享映射。
 * @out_idx: 输出参数，可选新 VMA 索引位置。
 *
 * 先计算拆分后的 VMA 数量，避免超过固定数组容量。
 * Context: 映射系统调用路径；可能写回文件并释放页；
 * 调用者必须串行化同一 mm 的 VMA 和 PTE 修改。
 * Return: 成功返回 0；参数、容量或写回错误返回负 errno。
 */
static int mm_reserve_fixed_ex(struct mm *mm, uint64_t address, uint64_t length,
                               uint64_t prot, const struct ext4_file *file,
                               struct vfs_inode *vnode, uint64_t offset,
                               int shared, int *out_idx) {
    if (!mm || !length || length > HAL_USER_TOP ||
        length > UINT64_MAX - (HAL_PAGE_SIZE - 1) ||
        (address & (HAL_PAGE_SIZE - 1)) ||
        (file && ((file->mode & 0xf000) != 0x8000 ||
                  (offset & (HAL_PAGE_SIZE - 1)) || offset > UINT64_MAX - length)))
        return -22;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (address >= HAL_USER_TOP || size > HAL_USER_TOP - address) return -12;
    unsigned remaining = mm->vma_count;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= address + size) continue;
        uint64_t first = v->start > address ? v->start : address;
        uint64_t last = v->end < address + size ? v->end : address + size;
        if (first == v->start && last == v->end) remaining--;
        else if (first > v->start && last < v->end) remaining++;
    }
    if (remaining >= 128) return -12;
    int result = mm_unmap(mm, address, size);
    if (result) return result;
    int idx = -1;
    if (mm_add_vma_ex(mm, address, address + size, prot,
                      (file || vnode) ? VMA_FILE : VMA_ANON, file, vnode, offset, &idx)) return -12;
    mm->vmas[idx].shared = !!shared;
    if (out_idx) *out_idx = idx;
    return 0;
}

/**
 * mm_reserve_fixed() - 在固定地址替换为匿名或文件映射。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @address: 输入参数，页对齐目标虚拟地址。
 * @length: 输入参数，映射字节数，必须非零。
 * @prot: 输入参数，MM 权限位掩码。
 * @file: 输入参数，可选文件元数据；NULL 表示匿名映射。
 * @offset: 输入参数，页对齐文件偏移，单位为字节。
 * @shared: 输入参数，非零表示共享映射。
 * Context: 固定映射路径；可能解除旧映射并写回；
 * 调用者必须串行化同一 mm 的 VMA 和 PTE 修改。
 * Return: 成功返回 0；参数、空间或写回错误返回负 errno。
 */
int mm_reserve_fixed(struct mm *mm, uint64_t address, uint64_t length,
                     uint64_t prot, const struct ext4_file *file,
                     uint64_t offset, int shared) {
    return mm_reserve_fixed_ex(mm, address, length, prot, file, NULL, offset, shared, NULL);
}

/**
 * writeback_ext4_cb() - 将仍属于同一 vnode 的共享缓存页标脏。
 * @va: 输入只读；遍历虚拟地址，此回调不使用。
 * @page: 输入；当前映射物理页，不可为 NULL。
 * @perm: 输入只读；PTE 权限，此回调不使用。
 * @opaque: 输入只读；对应文件 VMA 指针，不可为 NULL。
 * Context: msync/munmap 页表遍历；不可休眠；调用者须保持页与 VMA 引用有效。
 * Return: 始终返回 0。
 */
static int writeback_ext4_cb(uint64_t va, void *page, uint64_t perm, void *opaque) {
    (void)va;
    (void)perm;
    const struct vma *v = (const struct vma *)opaque;
    struct page *p = phys_to_page(page);
    if (p && p->mapping == v->vnode) pagecache_mark_dirty(p);
    return 0;
}

/**
 * writeback_raw_cb() - 将无 vnode 的旧共享文件页写回原文件偏移。
 * @va: 输入只读；当前用户页虚拟地址。
 * @page: 输入只读；待写回的完整物理页，不可为 NULL。
 * @perm: 输入只读；PTE 权限，此回调不使用。
 * @opaque: 输入只读；对应文件 VMA 指针，不可为 NULL。
 *
 * 最后一页按文件长度截断，避免把页尾零填充写过 EOF。
 * Context: msync/munmap 页表遍历；可能同步写盘；调用者须保持文件快照稳定。
 * Return: 成功或超出 EOF 返回 0；短写或设备错误返回 -1。
 */
static int writeback_raw_cb(uint64_t va, void *page, uint64_t perm, void *opaque) {
    (void)perm;
    const struct vma *v = (const struct vma *)opaque;
    uint64_t offset = v->file_offset + va - v->start;
    if (offset >= v->file.size) return 0;
    size_t n = v->file.size - offset > HAL_PAGE_SIZE ? HAL_PAGE_SIZE : (size_t)(v->file.size - offset);
    struct ext4_file file = v->file;
    return ext4_write_file(&file, offset, page, n) == (int)n ? 0 : -1;
}

/**
 * writeback_range() - 处理共享可写文件映射解除前的数据持久化。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @v: 输入只读；待处理文件 VMA，不可为 NULL。
 * @start: 输入只读；区间起始虚拟地址，单位为字节。
 * @end: 输入只读；区间排他末端，单位为字节。
 *
 * EXT4 页缓存路径标脏；无 vnode 的旧映射直接写文件。匿名、私有和已 unlink 映射跳过。
 * Context: munmap/msync 路径；可能执行同步写回，不休眠；调用者须独占 @mm。
 * Return: 成功或无需写回时返回 0；遍历或后端写入失败返回负值。
 */
static int writeback_range(struct mm *mm, const struct vma *v, uint64_t start, uint64_t end) {
    if (!v->shared || v->kind != VMA_FILE || !(v->prot & MM_WRITE)) return 0;
    if (v->vnode && (v->vnode->fs_type == VFS_FS_TMPFS || v->vnode->nlink == 0)) return 0;
    if (v->vnode && v->vnode->fs_type == VFS_FS_EXT4) {
        return hal_pt_walk_user(&mm->pt, start, end, writeback_ext4_cb, (void *)v);
    }
    return hal_pt_walk_user(&mm->pt, start, end, writeback_raw_cb, (void *)v);
}
/* 解除 [address, address+length) 区间映射：先写回共享可写文件页，再拆分/裁剪 VMA 并释放页帧 */
/**
 * mm_unmap() - 写回并移除指定区间内的映射。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @address: 输入只读；页对齐起始地址，单位为字节。
 * @length: 输入只读；解除长度，单位为字节。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回 0；参数错误返回 -EINVAL，VMA 容量不足返回 -ENOMEM，写回失败返回 -EIO。
 */
int mm_unmap(struct mm *mm, uint64_t address, uint64_t length) {
    if (!mm || !length || (address & (HAL_PAGE_SIZE - 1)) ||
        length > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return -22;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (address >= HAL_USER_TOP || size > HAL_USER_TOP - address) return -22;
    uint64_t end = address + size;
    int final_count = (int)mm->vma_count;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) continue;
        uint64_t start = v->start > address ? v->start : address;
        uint64_t stop = v->end < end ? v->end : end;
        if (start == v->start && stop == v->end) final_count--;
        else if (start > v->start && stop < v->end) {
            if (mm->vma_count == 128) return -12;
            final_count++;
        }
    }
    if (final_count > 128) return -12;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) continue;
        uint64_t start = v->start > address ? v->start : address;
        uint64_t stop = v->end < end ? v->end : end;
        if (writeback_range(mm, v, start, stop)) return -5;
    }
    if (mm->uffds && uffd_unmap(mm, address, end)) return -ENOMEM;
    for (unsigned i = 0; i < mm->vma_count;) {
        struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) { i++; continue; }
        uint64_t start = v->start > address ? v->start : address;
        uint64_t stop = v->end < end ? v->end : end;
        (void)hal_pt_walk_user(&mm->pt, start, stop, unmap_page_cb, mm);
        if (v->policy & VM_LOCKED) mm->locked_bytes -= stop - start;
        if (start == v->start && stop == v->end) {
            vfs_inode_put(v->vnode);
            for (unsigned j = i + 1; j < mm->vma_count; j++) mm->vmas[j - 1] = mm->vmas[j];
            mm->vma_count--;
            if (mm->heap_vma == (int)i) mm->heap_vma = -1;
            else if (mm->heap_vma > (int)i) mm->heap_vma--;
        } else if (start == v->start) {
            v->start = stop;
            if (v->kind == VMA_FILE) v->file_offset += stop - start;
            i++;
        } else if (stop == v->end) {
            v->end = start;
            i++;
        } else {
            for (unsigned j = mm->vma_count; j > i + 1; j--) mm->vmas[j] = mm->vmas[j - 1];
            mm->vmas[i + 1] = *v;
            vfs_inode_get(mm->vmas[i + 1].vnode);
            mm->vmas[i + 1].start = stop;
            if (v->kind == VMA_FILE) mm->vmas[i + 1].file_offset += stop - v->start;
            v->end = start;
            mm->vma_count++;
            if (mm->heap_vma > (int)i) mm->heap_vma++;
            i += 2;
        }
        mm->last_vma = -1;
    }
    return 0;
}
/**
 * mm_msync() - 将共享可写文件映射的脏页安排写回。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @address: 输入参数，页对齐的用户虚拟起点。
 * @length: 输入参数，同步字节数；0 表示空操作。
 * @flags: 输入参数，MS_ASYNC、MS_INVALIDATE 或 MS_SYNC 位。
 * Context: 映射同步路径；可执行文件写回及块设备 I/O；
 * 调用者必须串行化 VMA 和页缓存状态。
 * Return: 成功返回 0；参数、映射或写回错误返回负 errno。
 */
int mm_msync(struct mm *mm, uint64_t address, uint64_t length, unsigned flags) {
    if (!mm || (address & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    if ((flags & ~7U) || ((flags & 1U) && (flags & 4U))) return -EINVAL;
    if (!length) return 0;
    if (length > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return -ENOMEM;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (address >= HAL_USER_TOP || size > HAL_USER_TOP - address) return -ENOMEM;
    uint64_t end = address + size;
    int any_vma = 0;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) continue;
        any_vma = 1;
        uint64_t s = v->start > address ? v->start : address;
        uint64_t e = v->end < end ? v->end : end;
        if (writeback_range(mm, v, s, e)) return -EIO;
        if ((flags & 4U) && v->vnode && v->vnode->fs_type == VFS_FS_EXT4) {
            if (pagecache_writeback_inode(v->vnode)) return -EIO;
        }
    }
    if (!any_vma) return -ENOMEM;
    if (flags & 4U) (void)ext4_flush(); /* MS_SYNC */
    return 0;
}

/* Splitting changes the vnode reference count but never the page mappings.
 * Count all splits first, so a failed operation leaves the VMA layout intact.
 * The heap index tracks the top fragment where brk may grow. */
static void split_vma(struct mm *mm, unsigned i, uint64_t at) {
    struct vma *v = &mm->vmas[i];
    for (unsigned j = mm->vma_count; j > i + 1; j--) mm->vmas[j] = mm->vmas[j - 1];
    v[1] = *v;
    vfs_inode_get(v[1].vnode);
    v[1].start = at;
    if (v->kind == VMA_FILE) v[1].file_offset += at - v->start;
    v->end = at;
    if (mm->heap_vma >= (int)i) mm->heap_vma++;
    mm->vma_count++;
    mm->last_vma = -1;
}

static int change_policy(struct mm *mm, uint64_t start, uint64_t end,
                         unsigned flag, int enable) {
    unsigned splits = 0;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= start || v->start >= end || !!(v->policy & flag) == enable) continue;
        splits += (start > v->start) + (end < v->end);
    }
    if (mm->vma_count + splits > sizeof(mm->vmas) / sizeof(mm->vmas[0])) return -ENOMEM;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        struct vma *v = &mm->vmas[i];
        if (v->end <= start || v->start >= end || !!(v->policy & flag) == enable) continue;
        if (v->start < start) {
            split_vma(mm, i, start);
            v = &mm->vmas[++i];
        }
        if (v->end > end) split_vma(mm, i, end);
        if (enable) v->policy |= flag;
        else v->policy &= ~flag;
        if (flag == VM_LOCKED) {
            if (enable) mm->locked_bytes += v->end - v->start;
            else mm->locked_bytes -= v->end - v->start;
        }
    }
    return 0;
}

/* The VM has no swap. PTE references keep resident pages alive. A lock
 * also prevents explicit discard. A DMA pin is a separate kind of owner. */
static int prefault_readable(struct mm *mm, uint64_t start, uint64_t end) {
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= start || v->start >= end || !(v->prot & MM_READ)) continue;
        uint64_t stop = v->end < end ? v->end : end;
        for (uint64_t va = v->start > start ? v->start : start; va < stop; va += HAL_PAGE_SIZE) {
            if (!hal_pt_lookup(&mm->pt, va, HAL_PTE_U) && mm_fault(mm, va, MM_READ))
                return -ENOMEM;
        }
    }
    return 0;
}

int mm_mlock(struct mm *mm, uint64_t address, uint64_t length, int prefault, uint64_t limit) {
    if (!mm) return -EINVAL;
    if (prefault && !limit) return -EPERM;
    if (!length) return 0;
    if (address >= HAL_USER_TOP || length > HAL_USER_TOP - address) return -ENOMEM;
    uint64_t start = address & ~(uint64_t)(HAL_PAGE_SIZE - 1);
    uint64_t end = (address + length + HAL_PAGE_SIZE - 1) & ~(uint64_t)(HAL_PAGE_SIZE - 1);
    uint64_t cursor = start, extra = 0;
    for (unsigned i = 0; i < mm->vma_count && cursor < end; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= cursor) continue;
        if (v->start > cursor) return -ENOMEM;
        uint64_t stop = v->end < end ? v->end : end;
        if (!(v->policy & VM_LOCKED)) extra += stop - cursor;
        cursor = stop;
    }
    if (cursor < end || (prefault && mm->locked_bytes + extra > limit)) return -ENOMEM;
    if (prefault == 1 && prefault_readable(mm, start, end)) return -ENOMEM;
    return change_policy(mm, start, end, VM_LOCKED, !!prefault);
}

int mm_lock_all(struct mm *mm, unsigned flags, uint64_t limit) {
    if (flags && !limit) return -EPERM;
    uint64_t total = 0;
    if (flags & 1U) {
        for (unsigned i = 0; i < mm->vma_count; i++)
            total += mm->vmas[i].end - mm->vmas[i].start;
        if (total > limit) return -ENOMEM;
        if (!(flags & 4U) && prefault_readable(mm, 0, HAL_USER_TOP)) return -ENOMEM;
    }
    mm->lock_future = (flags & 2U) ? (flags & 4U ? 2U : 1U) : 0;
    if (!flags || (flags & 1U)) {
        for (unsigned i = 0; i < mm->vma_count; i++) {
            if (!flags) mm->vmas[i].policy &= ~VM_LOCKED;
            else mm->vmas[i].policy |= VM_LOCKED;
        }
        mm->locked_bytes = total;
    }
    return 0;
}

/**
 * mm_has_vma() - 检查用户地址是否被 VMA 覆盖。
 * @mm: 输入输出参数，待查询地址空间；NULL 返回 0。
 * @va: 输入参数，用户虚拟地址，单位为字节。
 * Context: VMA 查询路径；不休眠；调用者必须稳定 VMA 数组。
 * Return: 已授权返回 1，否则返回 0；不代表该页已驻留。
 */
int mm_has_vma(struct mm *mm, uint64_t va) {
    return mm && mm_find_vma(mm, va) != NULL;
}

struct remap_walk {
    struct mm *mm;
    uint64_t source, dest;
};

static int remap_leaf(uint64_t va, void *page, uint64_t perm, void *opaque) {
    struct remap_walk *walk = opaque;
    uint64_t dest = walk->dest + (va - walk->source);
    frame_retain(page);
    if (vm_map_user_page(walk->mm, dest, page, perm)) {
        frame_release(page);
        return -ENOMEM;
    }
    hal_tlb_flush_page_asid(dest, walk->mm->pt.asid);
    return 0;
}

/**
 * mm_mremap() - 缩放或移动现有 VMA。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @old_addr: 输入参数，旧映射页对齐起点。
 * @old_size: 输入参数，旧映射字节数。
 * @new_size: 输入参数，非零的新映射字节数。
 * @flags: 输入参数，MAYMOVE 与 FIXED 位掩码。
 * @new_addr: 输入参数，FIXED 目标页对齐地址；其他情况忽略。
 * @lock_limit: 调用方可锁定的总字节数。
 * @out_addr: 输出参数，新映射起点；不得为 NULL。
 *
 * 优先在原地缩放；移动时逐页转交已驻留页并刷新旧地址 TLB。
 * Context: mremap 路径；可分配 VMA、写回旧映射并释放页；
 * 调用者必须串行化同一 mm 的 VMA 和页表修改。
 * Return: 成功返回 0；参数、映射或内存错误返回负 errno。
 */
int mm_mremap(struct mm *mm, uint64_t old_addr, uint64_t old_size,
              uint64_t new_size, unsigned flags, uint64_t new_addr,
              uint64_t lock_limit, uint64_t *out_addr) {
    if (!mm || !out_addr || (old_addr & (HAL_PAGE_SIZE - 1)) || !new_size) return -EINVAL;
    if (flags & ~3U) return -EINVAL; /* MREMAP_MAYMOVE=1, MREMAP_FIXED=2 */
    if ((flags & 2U) && !(flags & 1U)) return -EINVAL;
    if (old_size > UINT64_MAX - (HAL_PAGE_SIZE - 1) || new_size > UINT64_MAX - (HAL_PAGE_SIZE - 1))
        return -ENOMEM;
    uint64_t osize = (old_size + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    uint64_t nsize = (new_size + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (old_addr >= HAL_USER_TOP || osize > HAL_USER_TOP - old_addr) return -EFAULT;
    if (nsize > HAL_USER_TOP) return -ENOMEM;
    int idx = -1;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        if (mm->vmas[i].start <= old_addr && mm->vmas[i].end > old_addr &&
            mm->vmas[i].end >= old_addr + osize) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0) return -EFAULT;
    const struct vma *source = &mm->vmas[idx];
    if (!osize && (!source->shared || !source->vnode)) return -EINVAL;
    if (!osize && !(flags & 1U)) return -ENOMEM;
    if ((source->policy & VM_LOCKED) && nsize > osize &&
        mm->locked_bytes + nsize - osize > lock_limit) return -EAGAIN;
    if (osize && !(flags & 2U)) {
        if (nsize == osize) { *out_addr = old_addr; return 0; }
        if (nsize < osize) {
            int r = mm_unmap(mm, old_addr + nsize, osize - nsize);
            if (r) return r;
            *out_addr = old_addr;
            return 0;
        }
        /* 尝试原地扩展 */
        struct vma *v = &mm->vmas[idx];
        if (old_addr + osize == v->end && old_addr + nsize <= HAL_USER_TOP) {
            int overlap = 0;
            for (unsigned i = 0; i < mm->vma_count; i++) {
                if ((int)i == idx) continue;
                if (mm->vmas[i].start < old_addr + nsize && mm->vmas[i].end > v->end) {
                    overlap = 1;
                    break;
                }
            }
            if (!overlap) {
                v->end = old_addr + nsize;
                mm->last_vma = -1;
                if (v->policy & VM_LOCKED) {
                    mm->locked_bytes += nsize - osize;
                    if (prefault_readable(mm, old_addr + osize, v->end)) {
                        (void)mm_unmap(mm, old_addr + osize, nsize - osize);
                        return -ENOMEM;
                    }
                }
                *out_addr = old_addr;
                return 0;
            }
        }
        if (!(flags & 1U)) return -ENOMEM;
    }
    /* Reserve a separate, unmerged destination. On failure the source
     * remains mapped, including its original COW and page-cache protections. */
    struct vma orig = mm->vmas[idx];
    uint64_t dst = new_addr;
    uint64_t offset = orig.kind == VMA_FILE ? orig.file_offset + old_addr - orig.start : 0;
    if (offset < orig.file_offset || offset > UINT64_MAX - nsize) return -EOVERFLOW;
    const struct ext4_file *file = orig.kind == VMA_FILE && !orig.vnode ? &orig.file : NULL;
    int dst_idx;
    if (flags & 2U) {
        if ((dst & (HAL_PAGE_SIZE - 1)) || dst >= HAL_USER_TOP || nsize > HAL_USER_TOP - dst)
            return -EINVAL;
        if (dst < old_addr + (osize ? osize : HAL_PAGE_SIZE) && dst + nsize > old_addr)
            return -EINVAL;
        int r = mm_reserve_fixed_ex(mm, dst, nsize, orig.prot, file, orig.vnode, offset,
                                    (int)orig.shared, &dst_idx);
        if (r) return r;
    } else if (reserve_region_ex(mm, nsize, orig.prot, orig.kind, file, orig.vnode,
                                 offset, (int)orig.shared, &dst, &dst_idx)) return -ENOMEM;
    struct vma *dest = &mm->vmas[dst_idx];
    dest->policy = orig.policy;
    if (orig.policy & VM_LOCKED) mm->locked_bytes += nsize;
    dest->shared_no_write = orig.shared_no_write;
    dest->user_prot = orig.user_prot;
    dest->is_stack = orig.is_stack;
    uint64_t peak = mm->peak_resident_pages;
    uint64_t bytes = osize < nsize ? osize : nsize;
    struct remap_walk walk = { mm, old_addr, dst };
    int err = bytes ? hal_pt_walk_user(&mm->pt, old_addr, old_addr + bytes,
                                        remap_leaf, &walk) : 0;
    if (!err && (orig.policy & VM_LOCKED) && nsize > bytes)
        err = prefault_readable(mm, dst + bytes, dst + nsize);
    if (!err && osize) err = mm_unmap(mm, old_addr, osize);
    if (err) (void)mm_unmap(mm, dst, nsize);
    /* Moving existing mappings must not count them twice in ru_maxrss. */
    mm->peak_resident_pages = mm->resident_pages > peak ? mm->resident_pages : peak;
    if (err) return err;
    *out_addr = dst;
    return 0;
}

struct protect_walk {
    struct mm *mm;
    const struct vma *v;
    int changed;
};

static int protect_leaf(uint64_t va, void *page, uint64_t perm, void *opaque) {
    struct protect_walk *walk = opaque;
    const struct vma *v = walk->v;
    uint64_t flags = v->prot | HAL_PTE_U;
    if (flags & MM_WRITE) {
        struct page *p = phys_to_page(page);
        if (!v->shared) {
            if (!p || !(p->flags & PG_ANON) || p->mapping || p->pin_count ||
                p->refcount != 1 || p->mapcount != 1)
                flags &= ~MM_WRITE;
        } else if (!(perm & MM_WRITE) && v->vnode &&
                   v->vnode->fs_type == VFS_FS_EXT4 && p && p->mapping == v->vnode) {
            pagecache_mark_dirty(p);
        }
    }
    if (flags == perm) return 0;
    if (hal_pt_protect_deferred(&walk->mm->pt, va, flags)) return -EIO;
    walk->changed = 1;
    return 0;
}

/**
 * mm_protect() - 修改区间 VMA 与驻留页权限。
 * @mm: 输入输出参数，有效地址空间；不得为 NULL。
 * @address: 输入参数，页对齐的用户虚拟起点。
 * @length: 输入参数，保护字节数，必须非零。
 * @prot: 输入参数，MM_READ、MM_WRITE、MM_EXEC 位掩码。
 *
 * 必要时拆分 VMA；共享引用的私有页继续保持只读，以保留 COW。
 * Context: mprotect 路径；可能拆分 VMA 并修改 PTE；
 * 调用者必须串行化同一 mm 与 TLB 状态。
 * Return: 成功返回 0；参数、容量或页表错误返回负 errno。
 */
int mm_protect(struct mm *mm, uint64_t address, uint64_t length, uint64_t prot) {
    if (prot & MM_WRITE) prot |= MM_READ;
    if (!mm || (address & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    if (!length) return 0;
    if ((prot & ~(MM_READ | MM_WRITE | MM_EXEC)) ||
        length > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return -22;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (address >= HAL_USER_TOP || size > HAL_USER_TOP - address) return -12;
    uint64_t end = address + size;
    unsigned splits = 0;
    uint64_t cursor = address;
    for (unsigned i = 0; i < mm->vma_count && cursor < end; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= cursor || v->start >= end) continue;
        if (v->start > cursor) return -12;
        if ((prot & MM_WRITE) && v->shared_no_write) return -EACCES;
        if (cursor > v->start) splits++;
        if (end < v->end) splits++;
        cursor = v->end < end ? v->end : end;
    }
    if (cursor != end) return -12;
    if (mm->vma_count + splits > 128) return -12;
    struct protect_walk walk = { mm, NULL, 0 };
    int err = 0;
    for (unsigned i = 0; i < mm->vma_count;) {
        struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) { i++; continue; }
        if (v->start < address) {
            split_vma(mm, i, address);
            v = &mm->vmas[++i];
        }
        if (v->end > end) split_vma(mm, i, end);
        v->user_prot = 0x80U | (uint8_t)prot;
        v->prot = prot;
        walk.v = v;
        err = hal_pt_walk_user(&mm->pt, v->start, v->end, protect_leaf, &walk);
        if (err) break;
        i++;
    }
    if (walk.changed) {
        hal_pt_sync(&mm->pt);
        if (prot & MM_EXEC) hal_icache_sync();
    }
    mm->last_vma = -1;
    return err;
}
/*
 * 统一缺页与 COW 处理入口（用户态陷入与内核 copy_user 均经过此处）：
 * - 已映射但缺写权限：若引用计数 == 1 则直接恢复可写（唯一页复用），否则复制新页完成 COW
 * - 未映射：按 VMA 类型懒分配零页或从 EXT4 读取文件页并建立映射
 */
/**
 * mm_fault() - 处理合法 VMA 的懒装载与 COW 写故障。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @address: 输入只读；故障用户虚拟地址，单位为字节。
 * @access: 输入只读；所需 MM_READ/MM_WRITE/MM_EXEC 权限位。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 处理成功返回 0；非法访问、分配或 I/O 失败返回 -1。
 */
int mm_fault(struct mm *mm, uint64_t address, uint64_t access) {
    if (!mm || address >= HAL_USER_TOP) return -1;
    const struct vma *v = mm_find_vma(mm, address);
    if (!v || (v->prot & access) != access) return -1;
    void *old_page = hal_pt_lookup(&mm->pt, address & ~(HAL_PAGE_SIZE - 1), HAL_PTE_U);
    if (old_page) {
        if (access != MM_WRITE || hal_pt_lookup(&mm->pt, address, HAL_PTE_W | HAL_PTE_U)) return 0;
        struct page *old_desc = phys_to_page(old_page);
        if (old_desc && (old_desc->flags & PG_ANON) &&
            old_desc->refcount == 1 && old_desc->mapcount == 1 && old_desc->pin_count == 0) {
            if (hal_pt_protect(&mm->pt, address & ~(HAL_PAGE_SIZE - 1), v->prot | HAL_PTE_U)) return -1;
            return 0;
        }
        void *copy = copy_frame(old_page);
        if (!copy) return -1;
        uint64_t page_va = address & ~(HAL_PAGE_SIZE - 1);
        (void)vm_unmap_user_page(mm, page_va);
        if (vm_map_user_page(mm, page_va, copy, v->prot)) {
            (void)vm_map_user_page(mm, page_va, old_page, v->prot & ~MM_WRITE);
            frame_release(copy);
            return -1;
        }
        frame_release(old_page);
        hal_tlb_flush_page_asid(page_va, mm->pt.asid);
        return 0;
    }
    uint64_t page_va = address & ~(HAL_PAGE_SIZE - 1);
    /* 已注册的未驻留匿名页由用户态补入。内核拷贝不可偷偷分配零页。 */
    if (mm->uffds && uffd_registered(mm, page_va)) return -1;
    if (v->kind == VMA_FILE && v->vnode) {
        uint64_t offset = v->file_offset + (page_va - v->start);
        if (offset < v->file_offset || offset >= v->vnode->size) return -1;
        struct page *pc = pagecache_get_or_read(v->vnode, offset >> HAL_PAGE_SHIFT,
                                                v->vnode->fs_type == VFS_FS_TMPFS);
        if (!pc) return -1;
        void *pc_phys = page_to_phys(pc);
        if (v->shared) {
            if (vm_map_user_page(mm, page_va, pc_phys, v->prot)) {
                page_put(pc);
                return -1;
            }
            if ((v->prot & MM_WRITE) && v->vnode->fs_type == VFS_FS_EXT4)
                pagecache_mark_dirty(pc);
            hal_tlb_flush_page_asid(page_va, mm->pt.asid);
            return 0;
        }
        if (access == MM_WRITE) {
            void *priv = copy_frame(pc_phys);
            page_put(pc);
            if (!priv) return -1;
            if (vm_map_user_page(mm, page_va, priv, v->prot)) {
                frame_release(priv);
                return -1;
            }
            hal_tlb_flush_page_asid(page_va, mm->pt.asid);
            return 0;
        }
        /* 私有只读/执行映射直接共享页缓存页（去除写权限，写时由 COW 分离为 PG_ANON 副本） */
        if (vm_map_user_page(mm, page_va, pc_phys, v->prot & ~MM_WRITE)) {
            page_put(pc);
            return -1;
        }
        if (v->prot & MM_EXEC) hal_icache_sync();
        hal_tlb_flush_page_asid(page_va, mm->pt.asid);
        return 0;
    }
    void *page = frame_alloc();
    if (!page) return -1;
    if (v->kind == VMA_FILE) {
        uint64_t offset = v->file_offset + (page_va - v->start);
        if (offset < v->file_offset || offset >= v->file.size ||
            ext4_read_file(&v->file, offset, page, HAL_PAGE_SIZE) < 0) {
            frame_release(page); return -1;
        }
    }
    if (vm_map_user_page(mm, page_va, page, v->prot)) {
        frame_release(page); return -1;
    }
    hal_tlb_flush_page_asid(page_va, mm->pt.asid);
    return 0;
}
/* 调整进程堆顶（brk）：失败时按 Linux ABI 返回旧 break 值 */
/**
 * mm_brk() - 查询或调整进程堆的字节边界。
 * @mm: 输入输出；有效地址空间，不可为 NULL。
 * @requested: 输入只读；新 break，单位为字节；0 表示查询。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 成功返回新 break；失败返回旧 break。
 */
uint64_t mm_brk(struct mm *mm, uint64_t requested, uint64_t limit) {
    uint64_t old = mm->brk_current;
    if (!requested) return old;
    if (requested < mm->brk_base || requested >= HAL_BRK_LIMIT ||
        requested > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return old;
    uint64_t end = (requested + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    uint64_t old_end = (old + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (end > old_end) {
        for (unsigned i = 0; i < mm->vma_count; i++) {
            if ((int)i == mm->heap_vma) continue;
            if (old_end < mm->vmas[i].end && end > mm->vmas[i].start) return old;
        }
        if (mm->lock_future && mm->locked_bytes + end - old_end > limit) return old;
        if (mm->heap_vma < 0 || mm->vmas[mm->heap_vma].end != old_end ||
            mm->vmas[mm->heap_vma].policy != (mm->lock_future ? VM_LOCKED : 0)) {
            int hidx = -1;
            if (mm_add_vma_ex(mm, old_end, end, MM_READ | MM_WRITE, VMA_ANON, 0, NULL, 0, &hidx))
                return old;
            mm->heap_vma = hidx;
        } else mm->vmas[mm->heap_vma].end = end;
        if (mm->lock_future) {
            mm->vmas[mm->heap_vma].policy |= VM_LOCKED;
            mm->locked_bytes += end - old_end;
            if (mm->lock_future == 1 && prefault_readable(mm, old_end, end)) {
                (void)mm_unmap(mm, old_end, end - old_end);
                return old;
            }
        }
    } else if (end < old_end) {
        if (mm_unmap(mm, end, old_end - end)) return old;
        mm->heap_vma = -1;
        for (unsigned i = 0; i < mm->vma_count; i++) {
            const struct vma *v = &mm->vmas[i];
            if (v->start >= mm->brk_base && v->end == end &&
                v->kind == VMA_ANON && !v->shared) mm->heap_vma = (int)i;
        }
    }
    mm->brk_current = requested;
    return requested;
}
/* MADV_DONTNEED：解除匿名私有页映射并释放物理页帧，后续访问按懒分配重新补零页 */
/* Without swap, reclamation must leave modified private data resident.
 * A private anonymous all-zero page can always fault back as zeros. A
 * private copied file page may differ from the inode, so keep it. */
struct cool_walk {
    struct mm *mm;
    const struct vma *v;
};
static int cool_page_cb(uint64_t va, void *phys, uint64_t perm, void *opaque) {
    struct cool_walk *walk = opaque;
    const struct vma *v = walk->v;
    struct page *p = phys_to_page(phys);
    if (!p || p->pin_count) return 0;
    if (v->kind == VMA_ANON) {
        if (v->shared) return 0;
        const uint64_t *words = phys;
        for (unsigned i = 0; i < HAL_PAGE_SIZE / sizeof(*words); ++i)
            if (words[i]) return 0;
    } else if (!v->vnode || p->mapping != v->vnode) return 0;
    return unmap_page_cb(va, phys, perm, walk->mm);
}

/* Apply a Linux range hint only after validating each overlapping mapping.
 * A hole after an incompatible VMA must not mask that VMA's error. */
int mm_advise(struct mm *mm, uint64_t address, uint64_t length, int advice) {
    enum { WILLNEED = 3, DONTNEED = 4, FREE = 8, DONTFORK = 10, DOFORK = 11,
           DONTDUMP = 16, DODUMP = 17, WIPEONFORK = 18, KEEPONFORK = 19,
           COLD = 20, PAGEOUT = 21, POPULATE_READ = 22, POPULATE_WRITE = 23 };
    if (!mm || (address & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    if (advice < 0 || (advice > DONTNEED && advice != FREE && advice != DONTFORK &&
        advice != DOFORK && advice != DONTDUMP && advice != DODUMP &&
        advice != WIPEONFORK && advice != KEEPONFORK && advice != COLD && advice != PAGEOUT &&
        advice != POPULATE_READ && advice != POPULATE_WRITE)) return -EINVAL;
    if (!length) return 0;
    if (address >= HAL_USER_TOP || length > HAL_USER_TOP - address) return -ENOMEM;
    uint64_t end = (address + length + HAL_PAGE_SIZE - 1) & ~(uint64_t)(HAL_PAGE_SIZE - 1);
    uint64_t cursor = address;
    for (unsigned i = 0; i < mm->vma_count && cursor < end; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= cursor) continue;
        if (v->start > cursor) return -ENOMEM;
        if ((advice == WIPEONFORK || advice == FREE) && (v->kind != VMA_ANON || v->shared))
            return -EINVAL;
        if ((advice == DONTNEED || advice == FREE || advice == COLD || advice == PAGEOUT) &&
            (v->policy & VM_LOCKED))
            return -EINVAL;
        if ((advice == POPULATE_READ && !(v->prot & MM_READ)) ||
            (advice == POPULATE_WRITE && !(v->prot & MM_WRITE))) return -EINVAL;
        cursor = v->end < end ? v->end : end;
    }
    if (cursor < end) return -ENOMEM;
    if (advice == DONTDUMP || advice == DODUMP)
        return change_policy(mm, address, end, VM_NODUMP, advice == DONTDUMP);
    if (advice == DONTFORK || advice == DOFORK)
        return change_policy(mm, address, end, VM_DONTFORK, advice == DONTFORK);
    if (advice == WIPEONFORK || advice == KEEPONFORK)
        return change_policy(mm, address, end, VM_WIPEONFORK, advice == WIPEONFORK);
    if (advice == POPULATE_READ || advice == POPULATE_WRITE) {
        uint64_t access = advice == POPULATE_READ ? MM_READ : MM_WRITE;
        for (uint64_t va = address; va < end; va += HAL_PAGE_SIZE)
            if (!mm_user_access(mm, va, access)) return -EFAULT;
        return 0;
    }
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->end <= address || v->start >= end) continue;
        uint64_t start = v->start > address ? v->start : address;
        uint64_t stop = v->end < end ? v->end : end;
        if (advice == WILLNEED) {
            /* No swap to prefetch for anonymous pages. Issue bounded file
             * read-ahead via the same fault path as an ordinary access. */
            if (v->kind == VMA_FILE && (v->prot & MM_READ)) {
                uint64_t window = 32 * HAL_PAGE_SIZE;
                (void)prefault_readable(mm, start, stop - start > window ? start + window : stop);
            }
            continue;
        }
        if (advice == COLD || advice == PAGEOUT) {
            if (advice == PAGEOUT) {
                if (writeback_range(mm, v, start, stop)) return -EIO;
                struct cool_walk walk = {mm, v};
                if (hal_pt_walk_user(&mm->pt, start, stop, cool_page_cb, &walk)) return -EIO;
            }
            if (v->kind == VMA_FILE && v->vnode)
                pagecache_deactivate(v->vnode, (v->file_offset + start - v->start) / HAL_PAGE_SIZE,
                                     (v->file_offset + stop - v->start) / HAL_PAGE_SIZE,
                                     advice == PAGEOUT);
            continue;
        }
        if (advice != FREE && advice != DONTNEED) continue;
        /* Shared anonymous data lives in its mapped pages. Anonymous FREE
         * is reclaimed immediately on this swapless system. */
        if (v->kind == VMA_ANON && v->shared) continue;
        if (writeback_range(mm, v, start, stop)) return -EIO;
        if (hal_pt_walk_user(&mm->pt, start, stop, unmap_page_cb, mm)) return -EIO;
    }
    return 0;
}

static void release_user_leaf(void *page) {
    struct page *p = phys_to_page(page);
    if (p) {
        page_map_dec(p);
        if (p->flags & PG_SHM_HEAD) shm_mapping_changed(page, 0);
    }
    frame_release(page);
}

/**
 * mm_destroy() - 写回共享文件页并销毁地址空间。
 * @mm: 输入输出；待销毁地址空间，可为 NULL。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 */
void mm_destroy(struct mm *mm) {
    if (!mm) return;
    if (mm->uffds) uffd_detach_mm(mm);
    if (mm->executable) {
        mm->executable->exec_refs--;
        vfs_inode_put(mm->executable);
        mm->executable = NULL;
    }
    for (unsigned i = 0; i < mm->vma_count; i++) {
        struct vma *v = &mm->vmas[i];
        if (writeback_range(mm, v, v->start, v->end))
            log_text("M1 file mapping writeback failed\n");
    }
    /* Keep inodes alive through writeback and unmapping. With no active
     * user of this mm the HAL can invalidate once and retire leaves during
     * the final page-table walk, including leaves of a partial exec. */
    hal_pt_destroy(&mm->pt, release_user_leaf);
    mm->resident_pages = 0;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        vfs_inode_put(mm->vmas[i].vnode);
        mm->vmas[i].vnode = NULL;
    }
}

/**
 * mm_map_user() - 安装用户 PTE 并增加页映射计数。
 * @mm: 输入输出参数，有效地址空间；NULL 返回 -1。
 * @va: 输入参数，页对齐用户虚拟地址。
 * @page: 输入参数，页帧直映地址；调用者负责其普通引用。
 * @flags: 输入参数，MM 权限位掩码。
 * Context: 映射建立路径；可分配页表；调用者必须串行化 PTE 修改。
 * Return: 成功返回 0；页表安装失败返回 -1。
 */
int mm_map_user(struct mm *mm, uint64_t va, void *page, uint64_t flags) {
    return mm ? vm_map_user_page(mm, va, page, flags) : -1;
}
/**
 * mm_lookup_user() - 查询用户虚拟地址对应的物理地址。
 * @mm: 输入只读；有效地址空间，可为 NULL。
 * @va: 输入只读；用户虚拟地址，单位为字节。
 *
 * Context: 内核进程或缺页上下文；不可休眠；本模块不持有内部锁，调用者必须串行化共享页帧与地址空间访问。
 * Return: 映射存在返回物理地址；否则返回 NULL。
 */
void *mm_lookup_user(const struct mm *mm, uint64_t va) {
    return mm ? hal_pt_lookup(&mm->pt, va, HAL_PTE_U) : 0;
}
/**
 * mm_user_access() - 按 VMA 权限处理缺页并取得用户页地址。
 * @mm: 输入只读；有效地址空间，可为 NULL。
 * @va: 输入只读；用户虚拟地址，单位为字节。
 * @flags: 输入只读；要求的权限位掩码。
 *
 * Context: 用户拷贝或缺页路径；可能分配页或执行文件 I/O；
 * 调用者必须串行化同一 mm 的 VMA 与 PTE 修改。
 * Return: 授权且缺页处理成功时返回页内直映地址；否则返回 NULL。
 */
void *mm_user_access(const struct mm *mm, uint64_t va, uint64_t flags) {
    if (!mm || va >= HAL_USER_TOP) return NULL;
    /* Resident pages still require both VMA permission and a matching
     * user PTE. COW destinations and lazy pages take the full fault path. */
    const struct vma *v = mm_find_vma((struct mm *)mm, va);
    if (!v || (v->prot & flags) != flags) return NULL;
    void *mapped = hal_pt_lookup(&mm->pt, va, flags | HAL_PTE_U);
    if (mapped) return mapped;
    if (mm_fault((struct mm *)mm, va, flags)) return NULL;
    return hal_pt_lookup(&mm->pt, va, flags | HAL_PTE_U);
}
static struct vm_steal_stats steal_stats;

/**
 * vm_steal_page() - 在可证明独占时转移匿名页的映射所有权。
 * @src_mm: 输入输出参数，来源地址空间；不得为 NULL。
 * @src_va: 输入参数，页对齐来源用户虚拟地址。
 * @dst_mm: 输入输出参数，目标地址空间；不得为 NULL，须不同于 @src_mm。
 * @dst_va: 输入参数，页对齐目标用户虚拟地址。
 *
 * 仅接受独占、未 pin 的匿名私有页；失败时尝试恢复原映射。
 * 注意：CONFIG_PAGE_STEAL 默认关闭；启用前必须核对跨 hart 的
 * 页表失效及映射回滚完整性。
 * Context: 受控的页所有权转移路径；可能修改两套页表；
 * 调用者必须排除并发映射、pin 和访问。
 * Return: 转移成功返回 0；条件不满足或安装失败返回 -1。
 */
int vm_steal_page(struct mm *src_mm, uint64_t src_va, struct mm *dst_mm, uint64_t dst_va) {
    __atomic_fetch_add(&steal_stats.attempt, 1, __ATOMIC_RELAXED);
#if !CONFIG_PAGE_STEAL
    (void)src_mm; (void)src_va; (void)dst_mm; (void)dst_va;
    __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
    return -1;
#else
    if (!src_mm || !dst_mm || src_mm == dst_mm ||
        (src_va & (HAL_PAGE_SIZE - 1)) || (dst_va & (HAL_PAGE_SIZE - 1))) {
        __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
        return -1;
    }
    const struct vma *sv = mm_find_vma(src_mm, src_va);
    const struct vma *dv = mm_find_vma(dst_mm, dst_va);
    if (!sv || !dv || sv->kind != VMA_ANON || sv->shared || !(sv->prot & MM_READ) ||
        dv->kind != VMA_ANON || dv->shared || !(dv->prot & MM_WRITE)) {
        __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
        return -1;
    }
    void *page = hal_pt_lookup(&src_mm->pt, src_va, HAL_PTE_U);
    struct page *p = page ? phys_to_page(page) : NULL;
    if (!p || !(p->flags & PG_ANON) ||
        __atomic_load_n(&p->refcount, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&p->mapcount, __ATOMIC_ACQUIRE) != 1 ||
        p->pin_count != 0) {
        __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
        return -1;
    }
    void *unmapped = vm_unmap_user_page(src_mm, src_va);
    if (unmapped != page) {
        __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
        return -1;
    }
    void *old_dst = vm_unmap_user_page(dst_mm, dst_va);
    if (vm_map_user_page(dst_mm, dst_va, page, dv->prot)) {
        (void)vm_map_user_page(src_mm, src_va, page, sv->prot);
        if (old_dst) (void)vm_map_user_page(dst_mm, dst_va, old_dst, dv->prot);
        __atomic_fetch_add(&steal_stats.fallback, 1, __ATOMIC_RELAXED);
        return -1;
    }
    if (old_dst) frame_release(old_dst);
    __atomic_fetch_add(&steal_stats.success, 1, __ATOMIC_RELAXED);
    return 0;
#endif
}

/**
 * vm_steal_get_stats() - 读取物理页转移尝试统计。
 * @out: 输出参数，调用者持有的统计结构；不得为 NULL。
 * Context: 统计路径；不休眠；计数源以原子方式递增，
 * 此函数直接读取各字段，不保证并发一致快照。
 */
void vm_steal_get_stats(struct vm_steal_stats *out) {
    if (!out) return;
    out->attempt = steal_stats.attempt;
    out->success = steal_stats.success;
    out->fallback = steal_stats.fallback;
    out->shootdown_ipi = hal_tlb_shootdown_count();
}

/**
 * mm_activate() - 将有效地址空间的页表设为当前页表。
 * @mm: 输入参数，待激活地址空间；NULL 无操作。
 * Context: 调度器切换路径；不休眠；调用者必须串行化当前 hart 的页表切换。
 */
void mm_activate(const struct mm *mm) { if (mm) hal_pt_activate(&mm->pt); }
