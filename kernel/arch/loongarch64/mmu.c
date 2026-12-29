/*
 * LoongArch64 用户页表与 TLB HAL 实现。
 * 三级目录保存物理地址，叶子使用 TLBELO 编码；调用者须串行化同一页表的修改。
 */
#include <hal/hal.h>
#include "private.h"

/* 目录项保存物理地址，叶子项采用 LoongArch 原生 TLBELO 格式。 */
#define VALID 1UL
#define DIRTY 2UL
#define USER (3UL << 2)
#define CACHED (1UL << 4)
#define NO_READ (1UL << 61)
#define NO_EXEC (1UL << 62)
#define PAGE_ADDRESS 0x0000fffffffff000UL

/**
 * page_pointer() - 将页表项物理地址转换为内核直映指针。
 * @pte: 输入只读；包含 PAGE_ADDRESS 位的目录或叶子表项。
 * Context: 页表遍历路径；不休眠，不获取锁。
 * Return: 对应直映地址，由页表或映射页的所有者维持生命周期。
 */
static void *page_pointer(uint64_t pte) {
    return (void *)(HAL_DIRECT_OFFSET | (pte & PAGE_ADDRESS));
}
/**
 * entry_flags() - 将 HAL 权限转换为 LoongArch TLBELO 位。
 * @prot: 输入只读；HAL_PTE_R/W/X/U 权限位掩码。
 * Context: 页表构造路径；不休眠，不获取锁。
 * Return: 硬件有效、用户、缓存及读写执行控制位掩码。
 */
static uint64_t entry_flags(uint64_t prot) {
    return VALID | USER | CACHED | ((prot & HAL_PTE_W) ? DIRTY : 0) |
        ((prot & HAL_PTE_R) ? 0 : NO_READ) | ((prot & HAL_PTE_X) ? 0 : NO_EXEC);
}
/**
 * hal_pt_create() - 分配 LoongArch 用户页表根。
 * @pt: 输出；待初始化页表句柄，不可为 NULL。
 * @alloc: 输入只读；物理页分配回调，不可为 NULL。
 * @release: 输入只读；物理页释放回调，不可为 NULL。
 * Context: 地址空间创建路径；调用者必须串行化页表生命周期。
 * Return: 成功返回 0；参数错误或无内存返回 -1。
 */
int hal_pt_create(struct hal_page_table *pt, void *(*alloc)(void), void (*release)(void *)) {
    if (!pt || !alloc || !release) return -1;
    pt->alloc = alloc;
    pt->release = release;
    pt->asid = 0;
    pt->asid_gen = 0;
    pt->cpu_mask = 0;
    pt->root = alloc();
    return pt->root ? 0 : -1;
}
/**
 * slot() - 查找用户虚拟地址对应的叶子表项。
 * @pt: 输入输出；有效页表句柄，不可为 NULL。
 * @va: 输入只读；用户虚拟地址，单位为字节。
 * @create: 输入只读；非零允许分配缺失的中间目录页。
 * Context: 调用者必须串行化页表创建、修改与销毁；可分配物理页。
 * Return: 成功返回叶子槽指针；越界、缺表或分配失败返回 NULL。
 */
static uint64_t *slot(const struct hal_page_table *pt, uint64_t va, int create) {
    if (!pt || !pt->root || va >= HAL_USER_TOP) return 0;
    uint64_t *table = pt->root;
    for (int shift = 30; shift >= 21; shift -= 9) {
        uint64_t *dir = &table[(va >> shift) & 511];
        if (!*dir) {
            if (!create) return 0;
            void *page = pt->alloc();
            if (!page) return 0;
            *dir = HAL_DMA_ADDRESS(page);
        }
        table = page_pointer(*dir);
    }
    return &table[(va >> 12) & 511];
}
/**
 * hal_pt_destroy() - 释放全部用户叶子页、目录页及根页。
 * @pt: 输入输出；已创建页表，NULL 或空根被忽略；调用后失效。
 * Context: 调用者必须先停止使用该地址空间并串行化页表生命周期。
 */
void hal_pt_destroy(struct hal_page_table *pt, void (*release_user)(void *)) {
    if (!pt || !pt->root) return;
    uint64_t *root = pt->root;
    for (unsigned i = 0; i < 512; i++) if (root[i]) {
        uint64_t *mid = page_pointer(root[i]);
        for (unsigned j = 0; j < 512; j++) if (mid[j]) {
            uint64_t *leaf = page_pointer(mid[j]);
            for (unsigned k = 0; k < 512; k++)
                if (leaf[k] & VALID) release_user(page_pointer(leaf[k]));
            pt->release(leaf);
        }
        pt->release(mid);
    }
    pt->release(root);
    pt->root = 0;
}
/**
 * hal_pt_map() - 建立一个页对齐用户映射并失效本核 TLB。
 * @pt: 输入输出；有效页表。
 * @va: 输入只读；页对齐用户虚拟地址，单位为字节。
 * @page: 输入只读；调用者持有的页对齐直映物理页，不可为 NULL。
 * @prot: 输入只读；包含 HAL_PTE_U 的权限位掩码。
 * Context: 调用者必须串行化页表修改和页引用；不主动休眠。
 * Return: 成功返回 0；未对齐、重映射或分配失败返回 -1。
 */
int hal_pt_map(struct hal_page_table *pt, uint64_t va, void *page, uint64_t prot) {
    if (!page || ((va | (uintptr_t)page) & 4095) || !(prot & HAL_PTE_U)) return -1;
    uint64_t *pte = slot(pt, va, 1);
    if (!pte || *pte) return -1;
    *pte = HAL_DMA_ADDRESS(page) | entry_flags(prot);
    hal_tlb_flush_page(va);
    return 0;
}
/**
 * hal_pt_protect() - 修改现有用户页权限并失效本核转换。
 * @pt: 输入输出；有效页表。
 * @va: 输入只读；目标用户虚拟地址。
 * @prot: 输入只读；包含 HAL_PTE_U 的新权限位掩码。
 * Context: 调用者必须串行化 PTE 与映射生命周期；不休眠。
 * Return: 成功返回 0；未映射或权限无效返回 -1。
 */
int hal_pt_protect(struct hal_page_table *pt, uint64_t va, uint64_t prot) {
    if (hal_pt_protect_deferred(pt, va, prot)) return -1;
    hal_tlb_flush_page(va);
    return 0;
}

void hal_pt_sync(const struct hal_page_table *pt) {
    (void)pt;
    hal_tlb_flush_all();
}

int hal_pt_protect_deferred(struct hal_page_table *pt, uint64_t va, uint64_t prot) {
    uint64_t *pte = slot(pt, va, 0);
    if (!pte || !(*pte & VALID) || !(prot & HAL_PTE_U)) return -1;
    *pte = (*pte & PAGE_ADDRESS) | entry_flags(prot);
    return 0;
}
/**
 * hal_pt_lookup() - 在要求的权限下解析用户虚拟地址。
 * @pt: 输入只读；有效页表。
 * @va: 输入只读；可含页内偏移的用户虚拟地址。
 * @prot: 输入只读；HAL_PTE_R/W/X 要求位掩码。
 * Context: 调用者必须保证页表与映射页在查询期间稳定；不休眠。
 * Return: 成功返回保留页内偏移的直映地址，否则返回 NULL。
 */
void *hal_pt_lookup(const struct hal_page_table *pt, uint64_t va, uint64_t prot) {
    uint64_t *pte = slot(pt, va, 0);
    if (!pte || !(*pte & VALID) || ((prot & HAL_PTE_W) && !(*pte & DIRTY)) ||
        ((prot & HAL_PTE_R) && (*pte & NO_READ)) || ((prot & HAL_PTE_X) && (*pte & NO_EXEC))) return 0;
    return (uint8_t *)page_pointer(*pte) + (va & 4095);
}
/**
 * hal_pt_walk_user() - 稀疏遍历区间内已驻留的用户页。
 * @pt: 输入输出；有效页表，NULL 被视为空区间。
 * @start: 输入只读；起始用户地址，单位为字节。
 * @end: 输入只读；排他终点，单位为字节。
 * @cb: 输入只读；每页回调，不可为 NULL，可修改当前映射。
 * @ctx: 输入输出；透传给回调的上下文，可为 NULL。
 *
 * 空顶层和中层目录分别跳过 1 GiB 和 2 MiB，不逐页扫描空地址空间。
 * Context: 调用者必须串行化页表修改与释放；不获取内部锁。
 * Return: 扫描结束返回 0；回调提前停止时透传其非零值。
 */
int hal_pt_walk_user(struct hal_page_table *pt, uint64_t start, uint64_t end,
                     hal_pt_walk_cb cb, void *ctx) {
    if (!pt || !pt->root || !cb || start >= end) return 0;
    if (end > HAL_USER_TOP) end = HAL_USER_TOP;

    const uint64_t top_span = 1UL << 30;
    const uint64_t middle_span = 1UL << 21;
    uint64_t *root = pt->root;
    uint64_t va = start & ~(HAL_PAGE_SIZE - 1);
    while (va < end) {
        uint64_t top = root[(va >> 30) & 511];
        if (!top) {
            va = (va & ~(top_span - 1)) + top_span;
            continue;
        }
        uint64_t *middle = page_pointer(top);
        uint64_t dir = middle[(va >> 21) & 511];
        uint64_t stop = (va & ~(middle_span - 1)) + middle_span;
        if (!dir) {
            va = stop;
            continue;
        }
        if (stop > end) stop = end;

        uint64_t *leaves = page_pointer(dir);
        for (; va < stop; va += HAL_PAGE_SIZE) {
            uint64_t leaf = leaves[(va >> HAL_PAGE_SHIFT) & 511];
            if ((leaf & (VALID | USER)) != (VALID | USER)) continue;
            uint64_t perm = HAL_PTE_U;
            if (!(leaf & NO_READ)) perm |= HAL_PTE_R;
            if (leaf & DIRTY) perm |= HAL_PTE_W;
            if (!(leaf & NO_EXEC)) perm |= HAL_PTE_X;
            int result = cb(va, page_pointer(leaf), perm, ctx);
            if (result) return result;
        }
    }
    return 0;
}
/**
 * hal_pt_unmap() - 删除用户映射并返回原映射物理页。
 * @pt: 输入输出；有效页表。
 * @va: 输入只读；目标用户虚拟地址。
 * Context: 调用者必须串行化映射修改与物理页引用；不休眠。
 * Return: 原页直映地址；未映射返回 NULL，调用者负责页生命周期。
 */
void *hal_pt_unmap(struct hal_page_table *pt, uint64_t va) {
    uint64_t *pte = slot(pt, va, 0);
    if (!pte || !(*pte & VALID)) return 0;
    void *page = page_pointer(*pte);
    *pte = 0;
    hal_tlb_flush_page(va);
    return page;
}
/**
 * hal_tlb_flush_all() - 使本核全部 TLB 转换失效。
 * Context: 页表切换路径；不休眠；调用者负责跨核同步。
 */
void hal_tlb_flush_all(void) { __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory"); }
/**
 * hal_tlb_flush_page() - 使本核指定虚拟页的转换失效。
 * @va: 输入只读；目标虚拟地址，单位为字节。
 * Context: 页表更新后；不休眠；调用者负责跨核同步。
 */
void hal_tlb_flush_page(uint64_t va) {
    __asm__ volatile("invtlb 0x5, $zero, %0" :: "r"(va) : "memory");
}
/**
 * hal_tlb_flush_page_asid() - 按当前单一 ASID 策略失效本核虚拟页。
 * @va: 输入只读；目标虚拟地址，单位为字节。
 * @asid: 输入只读；接口传入的 ASID；当前实现不区分该值。
 * Context: 页表更新后；不休眠；调用者负责跨核同步。
 */
void hal_tlb_flush_page_asid(uint64_t va, uint16_t asid) {
    /* LoongArch 当前使用单一 ASID，切换地址空间时刷新 TLB。 */
    (void)asid;
    hal_tlb_flush_page(va);
}
/**
 * hal_icache_sync() - 排序数据写入并使后续取指看到新指令。
 * Context: 可执行映射或代码装载后；不休眠。
 */
void hal_icache_sync(void) { __asm__ volatile("dbar 0; ibar 0" ::: "memory"); }
/**
 * hal_pt_activate() - 安装页表根并刷新本核全部旧转换。
 * @pt: 输入只读；已创建页表，不可为 NULL。
 * Context: 地址空间切换路径；调用者必须串行化页表生命周期；不休眠。
 */
void hal_pt_activate(const struct hal_page_table *pt) {
    csr_write(0x19, HAL_DMA_ADDRESS(pt->root));
    hal_tlb_flush_all();
}
/**
 * hal_pt_deactivate() - 清空用户页表根并失效本核转换。
 * Context: 离开用户会话路径；不休眠。
 */
void hal_pt_deactivate(void) {
    csr_write(0x19, 0);
    hal_tlb_flush_all();
}

/**
 * hal_tlb_shootdown_count() - 查询本实现的跨核 TLB 失效计数。
 * Context: 统计读取路径；不休眠。
 * Return: 当前单核运行模型下始终返回 0。
 */
uint64_t hal_tlb_shootdown_count(void) { return 0; }
