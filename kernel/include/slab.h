/*
 * 页式小对象池分配器接口（slab.h）。
 * 所属子系统：kernel/mm。
 */
#ifndef KERNEL_SLAB_H
#define KERNEL_SLAB_H

#include <stddef.h>
#include "list.h"

/**
 * struct slab_cache - 按固定对象大小管理物理页的池。
 * @obj_size: 对齐后的对象字节数，至少为一个指针宽度。
 * @objs_per_page: 扣除页头后每页可容纳的对象数；零表示无法分配。
 * @partial: 尚有空闲对象的页链表头。
 * @full: 无空闲对象的页链表头。
 * @active_objs: 池内已分配对象数，单位为对象。
 * @page_count: 池当前持有物理页数，单位为页。
 *
 * 池本身由调用者分配并保持有效；分配与释放须由调用者串行化。
 */
struct slab_cache {
    size_t obj_size;
    size_t objs_per_page;
    struct list_head partial;
    struct list_head full;
    unsigned active_objs;
    unsigned page_count;
};

void slab_init(struct slab_cache *cache, size_t obj_size);
void *slab_alloc(struct slab_cache *cache);
void slab_free(void *ptr);
void slab_reset(struct slab_cache *cache);

#endif
