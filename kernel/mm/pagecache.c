/*
 * 统一页缓存（pagecache.c）。
 * 所属子系统：kernel/mm。
 * 不变量：
 *   - 同一 (mapping, index) 在全系统最多存在一份 struct page；
 *   - 页缓存本身持有 1 个 refcount；调用者通过 pagecache_get_or_read() 额外获得 1 个 refcount，
 *     使用完毕后须调用 page_put() 归还；
 *   - 仅 EXT4 页允许回收与写回；tmpfs 页无磁盘后端，绝不被 LRU 驱逐。
 */
#include "kernel.h"
#include "vfs.h"

#define PC_BUCKETS 65536U

static struct list_head pc_hash[PC_BUCKETS];
static struct list_head pc_lru;
static uint64_t pc_total_pages;
static uint64_t pc_dirty_pages;
static uint64_t pc_hits;
static uint64_t pc_misses;
static int pc_initialized;
static int pc_reclaiming;

/*
 * 所有页仍用 (inode, index) 哈希查找，且仅持有一份缓存引用。
 * tmpfs 没有可回写的后端，无需参加 EXT4 的 LRU 扫描。复用同一链表
 * 节点将它挂到所属 inode，避免销毁目录树时为每个文件扫描全局缓存。
 */
static inline struct list_head *pc_page_list(struct vfs_inode *inode) {
    return inode->fs_type == VFS_FS_TMPFS ? &inode->tmpfs_pages : &pc_lru;
}

/**
 * pc_bucket() - 计算文件页在哈希表中的槽位。
 * @inode: 输入只读；页所属的有效 inode，调用期间不得释放。
 * @index: 输入只读；文件内零基页号，单位为页。
 * Context: 调用者必须串行化页缓存哈希表访问；不休眠，不获取锁。
 * Return: 返回小于 PC_BUCKETS 的槽位编号。
 */
static inline unsigned pc_bucket(const struct vfs_inode *inode, uint64_t index) {
    uint64_t k = ((uintptr_t)inode >> 6) ^ (index * 2654435761UL);
    return (unsigned)(k & (PC_BUCKETS - 1));
}

/**
 * pagecache_init() - 初始化全局文件页缓存并注册物理页回收入口。
 *
 * 应在文件系统首次使用页缓存前执行一次；重复调用会丢失已建立的索引。
 * Context: 启动阶段，无并发访问；不休眠，不获取锁。
 */
void pagecache_init(void) {
    for (unsigned i = 0; i < PC_BUCKETS; i++) list_init(&pc_hash[i]);
    list_init(&pc_lru);
    pc_total_pages = 0;
    pc_dirty_pages = 0;
    pc_hits = 0;
    pc_misses = 0;
    pc_initialized = 1;
    pc_reclaiming = 0;
    vm_register_reclaim(pagecache_reclaim);
}

/**
 * pagecache_lookup() - 查找文件页并把命中项移至 LRU 前端。
 * @inode: 输入只读；目标 inode，NULL 表示无法查找；调用期间必须保持有效。
 * @index: 输入只读；文件内零基页号，单位为页。
 *
 * 命中时额外取得一个页引用；调用者使用完必须 page_put()。
 * Context: 调用者必须串行化页缓存链表与 inode 生命周期；不主动休眠，不获取锁。
 * Return: 命中返回持有引用的页；未初始化、参数无效或未命中返回 NULL。
 */
struct page *pagecache_lookup(struct vfs_inode *inode, uint64_t index) {
    if (!pc_initialized || !inode) return NULL;
    unsigned h = pc_bucket(inode, index);
    struct page *p;
    list_for_each_entry(p, &pc_hash[h], hash) {
        if (p->mapping == inode && p->index == index) {
            if (p->flags & PG_UNWRITTEN) {
                kmemset(page_to_phys(p), 0, HAL_PAGE_SIZE);
                p->flags = (p->flags & ~PG_UNWRITTEN) | PG_UPTODATE;
            }
            pc_hits++;
            if (inode->fs_type != VFS_FS_TMPFS && pc_lru.next != &p->lru) {
                list_del(&p->lru);
                list_add(&p->lru, &pc_lru);
            }
            page_get(p);
            return p;
        }
    }
    return NULL;
}

/**
 * writeback_one_page() - 将脏 EXT4 页的有效文件范围写回后清除脏标志。
 * @p: 输入输出；缓存持有的有效页，调用期间不得回收。
 *
 * 写失败保留 PG_DIRTY，供后续重试；超出 EOF 的尾部不写到磁盘。
 * Context: 调用者必须串行化页缓存和块设备写入；同步 I/O 可等待设备完成。
 * Return: 成功或无需写回时返回 0；底层写页失败返回负错误码。
 */
static int writeback_one_page(struct page *p) {
    if (!(p->flags & PG_DIRTY)) return 0;
    struct vfs_inode *inode = p->mapping;
    if (!inode || inode->fs_type != VFS_FS_EXT4 || !inode->writepage) {
        p->flags &= ~PG_DIRTY;
        if (pc_dirty_pages) pc_dirty_pages--;
        return 0;
    }
    uint64_t start = p->index << HAL_PAGE_SHIFT;
    size_t valid = 0;
    if (start < inode->size) {
        uint64_t rem = inode->size - start;
        valid = rem > HAL_PAGE_SIZE ? HAL_PAGE_SIZE : (size_t)rem;
    }
    if (valid > 0) {
        p->flags |= PG_WRITEBACK;
        int r = inode->writepage(inode, p->index, page_to_phys(p), valid);
        p->flags &= ~PG_WRITEBACK;
        if (r < 0) return r;
    }
    p->flags &= ~PG_DIRTY;
    if (pc_dirty_pages) pc_dirty_pages--;
    return 0;
}

/**
 * evict_page_locked() - 从索引及 LRU 移除页并归还缓存自身的引用。
 * @p: 输入输出；已由页缓存持有的有效页，不可为 NULL。
 *
 * 此函数不回写脏数据；调用者必须先满足丢弃条件或完成写回。
 * Context: 调用者必须独占页缓存链表及页状态；不主动休眠，不获取锁。
 */
static void evict_page_locked(struct page *p) {
    if (p->mapping && p->mapping->fs_type == VFS_FS_TMPFS) {
        p->mapping->blocks -= HAL_PAGE_SIZE / 512;
        struct vfs_mount *m = p->mapping->mount_id ? vfs_mount_by_id(p->mapping->mount_id) : NULL;
        if (m && m->resident_pages) m->resident_pages--;
    }
    if (list_linked(&p->hash)) list_del(&p->hash);
    if (list_linked(&p->lru)) list_del(&p->lru);
    if (p->flags & PG_DIRTY) {
        p->flags &= ~PG_DIRTY;
        if (pc_dirty_pages) pc_dirty_pages--;
    }
    p->flags &= ~(PG_FILE | PG_UPTODATE | PG_UNWRITTEN);
    p->mapping = NULL;
    p->index = 0;
    if (pc_total_pages) pc_total_pages--;
    page_put(p); /* 归还页缓存自身持有的引用 */
}

/**
 * flush_oldest_dirty() - 从 LRU 尾部最多写回指定数量的脏 EXT4 页。
 * @max_pages: 输入只读；本次成功写回的页数上限，单位为页。
 * Context: 调用者必须串行化页缓存状态；同步写回可等待设备完成。
 */
static void flush_oldest_dirty(size_t max_pages) {
    size_t flushed = 0;
    struct list_head *pos = pc_lru.prev;
    while (pos != &pc_lru && flushed < max_pages) {
        struct list_head *prev = pos->prev;
        struct page *p = list_entry(pos, struct page, lru);
        if ((p->flags & PG_DIRTY) && p->mapping && p->mapping->fs_type == VFS_FS_EXT4) {
            if (writeback_one_page(p) == 0) flushed++;
        }
        pos = prev;
    }
}

/**
 * pagecache_get_or_read() - 获取唯一缓存页，必要时分配并读取后端内容。
 * @inode: 输入只读；有效 inode，须在返回页存在期间保持其生命周期。
 * @index: 输入只读；文件内零基页号，单位为页。
 * @no_read: 输入只读；非零表示调用者将完整覆盖新页，可省略后端读取。
 *
 * 读页失败时释放新帧，不将半初始化页发布到哈希表。缓存保留一份引用，
 * 调用者取得另一份引用并须 page_put()。
 * Context: 调用者必须串行化同一 inode/page 索引的创建和链表更新；后端读取可等待设备。
 * Return: 成功返回持有引用的页；未初始化、无内存或后端读取失败返回 NULL。
 */
static struct page *get_page(struct vfs_inode *inode, uint64_t index, int no_read, int reserve) {
    if (!pc_initialized || !inode) return NULL;
    struct page *p = pagecache_lookup(inode, index);
    if (p) return p;
    pc_misses++;
    struct vfs_mount *m = inode->fs_type == VFS_FS_TMPFS && inode->mount_id ?
                          vfs_mount_by_id(inode->mount_id) : NULL;
    if (m && m->resident_pages >= m->page_limit)
        return NULL;
    /* Loop trees have a separate serializer which walks raw pages. Never
     * leave unwritten frames on such trees. tmpfs-backed loop images are
     * accessed through the regular cache lookup path. */
    if (reserve && (!m || !m->format)) {
        p = frame_reserve_tmpfs();
        if (!p) return NULL;
    } else {
        void *raw = frame_alloc();
        if (!raw) return NULL;
        p = phys_to_page(raw);
        if (!p) {
            frame_release(raw);
            return NULL;
        }
        p->flags = PG_FILE;
        if (!no_read && inode->readpage && inode->readpage(inode, index, raw) < 0) {
            p->flags = 0;
            frame_release(raw);
            return NULL;
        }
        p->flags |= PG_UPTODATE;
    }
    p->mapping = inode;
    p->index = index;
    unsigned h = pc_bucket(inode, index);
    list_add(&p->hash, &pc_hash[h]);
    list_add(&p->lru, pc_page_list(inode));
    /* tmpfs 没有磁盘副本，只有实际驻留的页占用 st_blocks。 */
    if (inode->fs_type == VFS_FS_TMPFS) inode->blocks += HAL_PAGE_SIZE / 512;
    if (m) m->resident_pages++;
    pc_total_pages++;
    page_get(p); /* 为调用者增加 1 个引用（缓存自身持有 1 个引用） */
    return p;
}

struct page *pagecache_get_or_read(struct vfs_inode *inode, uint64_t index, int no_read) {
    return get_page(inode, index, no_read, 0);
}

/* 调用者独占两个 tmpfs 的缓存索引。先完成所有可能失败的分配。
 * tmpfs 命中不移动链表，缺页只插在头部，失败时可准确撤销新增的空页。
 * 已映射页必须原地更新，不能把匿名暂存文件的页直接换入目标 inode。 */
int pagecache_commit_tmpfs(struct vfs_inode *image, struct vfs_inode *stage) {
    if (image == stage || image->fs_type != VFS_FS_TMPFS || stage->fs_type != VFS_FS_TMPFS)
        return -EINVAL;
    if (image->seals & VFS_WRITE_SEALS) return -EPERM;
    struct list_head *head = &image->tmpfs_pages, *first = head->next;
    struct page *p;
    list_for_each_entry(p, &stage->tmpfs_pages, lru) {
        struct page *dst = (p->index << HAL_PAGE_SHIFT) < image->size ?
            pagecache_get_or_read(image, p->index, 1) : NULL;
        if (!dst) {
            while (head->next != first)
                evict_page_locked(list_entry(head->next, struct page, lru));
            return -ENOSPC;
        }
        page_put(dst);
    }
    list_for_each_entry(p, &stage->tmpfs_pages, lru) {
        struct page *dst = pagecache_lookup(image, p->index);
        uint64_t left = image->size - (p->index << HAL_PAGE_SHIFT);
        kmemcpy(page_to_phys(dst), page_to_phys(p), left < HAL_PAGE_SIZE ? left : HAL_PAGE_SIZE);
        page_put(dst);
    }
    vfs_stamp(image, realtime_nanoseconds(), VFS_MTIME | VFS_CTIME);
    return 0;
}

/**
 * pagecache_mark_dirty() - 标记 EXT4 缓存页待写回并限制脏页积压。
 * @p: 输入输出；仍由页缓存索引持有的页；NULL 被忽略。
 *
 * 超过物理页总数四分之一时从 LRU 尾部尝试写回一批；tmpfs 页无磁盘后端。
 * Context: 调用者必须串行化页缓存计数与链表；阈值触发的写回可等待设备。
 */
void pagecache_mark_dirty(struct page *p) {
    if (!p || !p->mapping) return;
    if (p->mapping->fs_type != VFS_FS_EXT4) return;
    if (!(p->flags & PG_DIRTY)) {
        p->flags |= PG_DIRTY;
        pc_dirty_pages++;
    }
    /* 脏页超过总物理内存 25% 时主动回写最旧一批脏页 */
    size_t limit = vm_total_pages() / 4;
    if (limit && pc_dirty_pages > limit && !pc_reclaiming) {
        pc_reclaiming = 1;
        flush_oldest_dirty(64);
        pc_reclaiming = 0;
    }
}

/**
 * pagecache_writeback_inode() - 写回一个 EXT4 inode 的所有脏缓存页。
 * @inode: 输入输出；保持有效的目标 inode；NULL 或非 EXT4 对象无需写回。
 * Context: 调用者必须串行化 inode 与页缓存；同步写回可等待设备。
 * Return: 全部写入成功返回 0；任一页失败返回 -EIO。
 */
int pagecache_writeback_inode(struct vfs_inode *inode) {
    if (!pc_initialized || !inode || inode->fs_type != VFS_FS_EXT4) return 0;
    int err = 0;
    struct list_head *pos = pc_lru.prev;
    while (pos != &pc_lru) {
        struct list_head *prev = pos->prev;
        struct page *p = list_entry(pos, struct page, lru);
        if (p->mapping == inode && (p->flags & PG_DIRTY)) {
            if (writeback_one_page(p) < 0) err = -EIO;
        }
        pos = prev;
    }
    inode->dirty_meta = 0;
    return err;
}

/**
 * pagecache_writeback_all() - 写回全局缓存中的所有脏 EXT4 页。
 * Context: 调用者必须串行化页缓存；关机或同步路径可等待设备完成。
 * Return: 全部写入成功或尚未初始化返回 0；任一页失败返回 -EIO。
 */
int pagecache_writeback_all(void) {
    if (!pc_initialized) return 0;
    int err = 0;
    struct list_head *pos = pc_lru.prev;
    while (pos != &pc_lru) {
        struct list_head *prev = pos->prev;
        struct page *p = list_entry(pos, struct page, lru);
        if ((p->flags & PG_DIRTY) && p->mapping && p->mapping->fs_type == VFS_FS_EXT4) {
            if (writeback_one_page(p) < 0) err = -EIO;
        }
        pos = prev;
    }
    return err;
}

/**
 * pagecache_truncate_inode() - 丢弃新 EOF 后的缓存页并清零尾页剩余字节。
 * @inode: 输入输出；有效 inode，NULL 被忽略；调用期间不得释放。
 * @new_size: 输入只读；新文件长度，单位为字节。
 *
 * 清零部分尾页避免文件再次增长时泄露原内容；调用者负责持久化元数据。
 * Context: 调用者必须串行化 inode 长度、页缓存及映射操作；不主动休眠。
 */
void pagecache_truncate_inode(struct vfs_inode *inode, uint64_t new_size) {
    if (!pc_initialized || !inode) return;
    uint64_t first_evict = (new_size + HAL_PAGE_SIZE - 1) >> HAL_PAGE_SHIFT;
    uint64_t tail_idx = new_size >> HAL_PAGE_SHIFT;
    size_t tail_off = (size_t)(new_size & (HAL_PAGE_SIZE - 1));
    struct page *p, *tmp;
    list_for_each_entry_safe(p, tmp, pc_page_list(inode), lru) {
        if (p->mapping != inode) continue;
        if (p->index >= first_evict) {
            evict_page_locked(p);
        } else if (tail_off && p->index == tail_idx) {
            uint8_t *buf = page_to_phys(p);
            if (buf) kmemset(buf + tail_off, 0, HAL_PAGE_SIZE - tail_off);
        }
    }
}

/* tmpfs cache hits do not change list order. Until the reservation is
 * complete, only pages before 'first' are new and may be rolled back. */
int pagecache_reserve_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end, int zero) {
    if (!pc_initialized || !inode || inode->fs_type != VFS_FS_TMPFS || start >= end)
        return -EINVAL;
    struct list_head *head = &inode->tmpfs_pages, *first = head->next;
    uint64_t lo = start >> HAL_PAGE_SHIFT, hi = (end - 1) >> HAL_PAGE_SHIFT;
    struct vfs_mount *m = inode->mount_id ? vfs_mount_by_id(inode->mount_id) : NULL;
    if (hi - lo + 1 > vm_total_pages() || (m && hi - lo + 1 > m->page_limit))
        return -ENOSPC;
    for (uint64_t i = lo; i <= hi; i++) {
        struct page *p = get_page(inode, i, 1, !zero);
        if (!p) {
            while (head->next != first)
                evict_page_locked(list_entry(head->next, struct page, lru));
            return -ENOSPC;
        }
        page_put(p);
    }
    if (zero) {
        for (uint64_t i = lo; i <= hi; i++) {
            struct page *p = pagecache_lookup(inode, i);
            uint64_t base = i << HAL_PAGE_SHIFT;
            unsigned from = i == lo ? start - base : 0;
            unsigned to = i == hi ? end - base : HAL_PAGE_SIZE;
            kmemset((uint8_t *)page_to_phys(p) + from, 0, to - from);
            page_put(p);
        }
    }
    return 0;
}

/* Change logical offsets only. Reject mapped, pinned or borrowed pages
 * before touching any index. The VFS serializes the detach/rehash phase. */
int pagecache_shift_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end, int insert) {
    if (!pc_initialized || !inode || inode->fs_type != VFS_FS_TMPFS || start >= end ||
        ((start | end) & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    uint64_t lo = start >> HAL_PAGE_SHIFT, hi = end >> HAL_PAGE_SHIFT;
    struct page *p, *next;
    list_for_each_entry(p, &inode->tmpfs_pages, lru) {
        if (p->index < lo) continue;
        if (p->refcount != 1 || p->pin_count || p->mapcount || (p->flags & PG_WRITEBACK))
            return -EBUSY;
        if (insert && p->index > ((uint64_t)INT64_MAX >> HAL_PAGE_SHIFT) - (hi - lo))
            return -EFBIG;
    }
    list_for_each_entry(p, &inode->tmpfs_pages, lru)
        if (p->index >= lo) list_del(&p->hash);
    list_for_each_entry_safe(p, next, &inode->tmpfs_pages, lru) {
        if (p->index < lo) continue;
        if (!insert && p->index < hi) {
            evict_page_locked(p);
            continue;
        }
        if (insert) p->index += hi - lo;
        else p->index -= hi - lo;
        list_add(&p->hash, &pc_hash[pc_bucket(inode, p->index)]);
    }
    return 0;
}

/* tmpfs 打洞不改变 EOF。仅摘除缓存独占的整页，映射中或部分覆盖的页原地清零。 */
void pagecache_punch_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end) {
    if (!pc_initialized || !inode || inode->fs_type != VFS_FS_TMPFS || start >= end) return;
    struct page *p, *next;
    list_for_each_entry_safe(p, next, &inode->tmpfs_pages, lru) {
        uint64_t base = p->index << HAL_PAGE_SHIFT;
        if (base >= end || base + HAL_PAGE_SIZE <= start) continue;
        size_t lo = start > base ? start - base : 0;
        size_t hi = end - base < HAL_PAGE_SIZE ? end - base : HAL_PAGE_SIZE;
        if (!lo && hi == HAL_PAGE_SIZE && p->mapcount == 0 && p->refcount == 1)
            evict_page_locked(p);
        else
            kmemset((uint8_t *)page_to_phys(p) + lo, 0, hi - lo);
    }
}

/**
 * pagecache_evict_inode() - 移除指定 inode 的全部缓存索引。
 * @inode: 输入只读；待失效且在调用期间仍有效的 inode；NULL 被忽略。
 *
 * 此路径直接丢弃脏状态；调用者必须先决定是否写回并保证映射引用已处理。
 * Context: 调用者必须串行化 inode 生命周期、映射与页缓存链表；不主动休眠。
 */
void pagecache_evict_inode(struct vfs_inode *inode) {
    if (!pc_initialized || !inode) return;
    struct page *p, *tmp;
    list_for_each_entry_safe(p, tmp, pc_page_list(inode), lru) {
        if (p->mapping == inode) evict_page_locked(p);
    }
}

/**
 * reclaim_pages() - 从 LRU 尾部回收可独占的 EXT4 缓存页。
 * @target_pages: 输入只读；希望回收的页数，单位为页。
 *
 * 先回收干净页，再尝试写回脏页；映射、pin 或外部引用存在时不得驱逐。
 * tmpfs 页始终留在内存，避免丢失唯一数据副本。
 * Context: 内存回收路径；调用者必须串行化页缓存状态；写回阶段可等待设备。
 * Return: 实际回收的页数，可能少于 @target_pages。
 */
static size_t reclaim_pages(size_t target_pages, int may_write) {
    if (!pc_initialized || pc_reclaiming) return 0;
    pc_reclaiming = 1;
    size_t reclaimed = 0;
    /* 第一遍：从 LRU 尾部回收干净、未映射、未钉住且无外部引用的 EXT4 页 */
    struct list_head *pos = pc_lru.prev;
    while (pos != &pc_lru && reclaimed < target_pages) {
        struct list_head *prev = pos->prev;
        struct page *p = list_entry(pos, struct page, lru);
        if (p->mapping && p->mapping->fs_type == VFS_FS_EXT4 &&
            !(p->flags & PG_DIRTY) && p->pin_count == 0 &&
            p->mapcount == 0 && p->refcount == 1) {
            evict_page_locked(p);
            reclaimed++;
        }
        pos = prev;
    }
    /* 第二遍：若干净页不足，回写最旧脏 EXT4 页后回收 */
    if (may_write && reclaimed < target_pages) {
        pos = pc_lru.prev;
        while (pos != &pc_lru && reclaimed < target_pages) {
            struct list_head *prev = pos->prev;
            struct page *p = list_entry(pos, struct page, lru);
            if (p->mapping && p->mapping->fs_type == VFS_FS_EXT4 &&
                (p->flags & PG_DIRTY) && p->pin_count == 0 &&
                p->mapcount == 0 && p->refcount == 1) {
                if (writeback_one_page(p) == 0) {
                    evict_page_locked(p);
                    reclaimed++;
                }
            }
            pos = prev;
        }
    }
    pc_reclaiming = 0;
    return reclaimed;
}

size_t pagecache_reclaim(size_t target_pages) {
    return reclaim_pages(target_pages, 1);
}

/* drop_caches 不主动写回脏页。 */
void pagecache_drop_clean(void) {
    (void)reclaim_pages(SIZE_MAX, 0);
}

/* Only clean, unreferenced file pages may leave the cache. Cold pages
 * retain their inode identity and become the next reclaim candidates. */
void pagecache_deactivate(struct vfs_inode *inode, uint64_t first, uint64_t end, int pageout) {
    if (!pc_initialized || !inode || inode->fs_type != VFS_FS_EXT4) return;
    struct list_head *pos = pc_lru.prev;
    while (pos != &pc_lru) {
        struct list_head *prev = pos->prev;
        struct page *p = list_entry(pos, struct page, lru);
        if (p->mapping == inode && p->index >= first && p->index < end) {
            if (pageout && !(p->flags & (PG_DIRTY | PG_WRITEBACK)) &&
                !p->pin_count && !p->mapcount && p->refcount == 1) {
                evict_page_locked(p);
            } else {
                list_del(&p->lru);
                list_add_tail(&p->lru, &pc_lru);
            }
        }
        pos = prev;
    }
}

/**
 * pagecache_stats() - 读取缓存命中、缺失、驻留及脏页计数。
 * @out: 输出；调用者拥有的四元素数组，不可为 NULL；后两项单位为页。
 * Context: 统计读取路径；不休眠，不获取锁；调用者需接受并发下非原子快照。
 */
void pagecache_stats(uint64_t out[4]) {
    out[0] = pc_hits;
    out[1] = pc_misses;
    out[2] = pc_total_pages;
    out[3] = pc_dirty_pages;
}
