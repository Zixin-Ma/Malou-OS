/*
 * 物理页帧描述符（struct page）与生命周期操作接口（page.h）。
 * 所属子系统：kernel/mm。
 * 不变量：
 *   - 每个受管理 4KiB 物理页对应全局 pages[] 中的唯一一项；
 *   - refcount == 0 时页位于空闲链表，且 mapcount == 0 && pin_count == 0；
 *   - 页缓存中的页至少持有 1 个缓存 refcount，mapcount 仅统计用户态 PTE 映射数。
 */
#ifndef KERNEL_PAGE_H
#define KERNEL_PAGE_H

#include <stdint.h>
#include <stddef.h>
#include "list.h"

#define PG_ANON      (1U << 0)
#define PG_FILE      (1U << 1)
#define PG_DIRTY     (1U << 2)
#define PG_WRITEBACK (1U << 3)
#define PG_LOCKED    (1U << 4)
#define PG_UPTODATE  (1U << 5)
#define PG_SHM_HEAD  (1U << 6) /* first resident page of a System V segment */
#define PG_UNWRITTEN (1U << 7) /* private tmpfs reservation, zero before first access */

struct vfs_inode;

/**
 * struct page - 唯一物理页帧的引用、映射与缓存状态。
 * @refcount: 原子总引用数；零表示物理页可回收。
 * @mapcount: 原子用户 PTE 映射数；不能单独用于判断页是否独占。
 * @pin_count: DMA 或内核钉页数；非零禁止迁移和回收。
 * @flags: PG_ANON/PG_FILE/PG_DIRTY/PG_WRITEBACK/PG_LOCKED/PG_UPTODATE 位掩码。
 * @mapping: 文件页所属 inode 的借用指针；匿名页为 NULL。
 * @index: 文件内零基页号，单位为 4 KiB 页；匿名页不使用。
 * @lru: 文件页缓存 LRU 节点；未入链时为空链表。
 * @hash: 文件页缓存哈希节点；未入链时为空链表。
 *
 * 页帧数组由 MM 分配并覆盖受管理物理内存；引用数使用原子操作，
 * 页缓存链表与文件映射关系仍须由调用者串行化。
 */
struct page {
    uint32_t refcount;          /* 总引用计数（内核持有 + 页表映射 + 缓存引用） */
    uint32_t mapcount;          /* 用户态 PTE 映射数 */
    uint32_t pin_count;         /* DMA / 内核钉页计数，>0 禁止迁移/回收/steal */
    uint32_t flags;             /* PG_ANON | PG_FILE | PG_DIRTY | PG_WRITEBACK | PG_LOCKED */
    struct vfs_inode *mapping;  /* 文件页所属 inode；匿名页为 NULL */
    uint64_t index;             /* 文件页号 (offset >> 12) */
    struct list_head lru;       /* EXT4 回收 LRU 或所属 tmpfs inode 的驻留页链表 */
    struct list_head hash;      /* (mapping, index) 哈希桶节点 */
};

struct page *phys_to_page(const void *addr);
struct page *frame_reserve_tmpfs(void);
void *page_to_phys(const struct page *p);
void page_get(struct page *p);
void page_put(struct page *p);
void page_map_inc(struct page *p);
void page_map_dec(struct page *p);
void frame_retain(const void *page);
uint32_t frame_refcount(const void *page);
size_t vm_total_pages(void);
size_t vm_free_pages(void);
void vm_register_reclaim(size_t (*reclaim_fn)(size_t target_pages));

#endif
