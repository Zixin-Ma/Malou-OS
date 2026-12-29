/*
 * 页式小对象池分配器（slab.c）。
 * 所属子系统：kernel/mm。
 * 设计说明：每个 slab 页由 frame_alloc() 获取，页首存放 struct slab_page 元数据，
 * 剩余空间按对齐后的 obj_size 切分为单向空闲链表；当整页对象全部释放（inuse==0）时
 * 立即调用 frame_release() 将物理页归还页帧分配器，避免长期占用。
 */
#include "kernel.h"
#include "slab.h"

/**
 * struct slab_page - 一个物理页内的小对象分配状态。
 * @cache: 所属对象池；整页释放前保持有效。
 * @node: 对象池 partial 或 full 链表节点。
 * @freelist: 页内下一个可分配对象；NULL 表示该页已满。
 * @inuse: 当前页已分配对象数，范围为 0..cache->objs_per_page。
 * @_pad: 对齐保留字段，无独立语义。
 *
 * 本结构位于物理页开头，随页由 frame_alloc()/frame_release() 管理。
 * 调用者必须串行化同一 slab_cache 的分配与释放。
 */
struct slab_page {
    struct slab_cache *cache;
    struct list_head node;
    void *freelist;
    unsigned inuse;
    unsigned _pad;
};

static size_t align8(size_t n) {
    return (n + 7UL) & ~7UL;
}

/**
 * slab_init() - 设定对象粒度并初始化空对象池。
 * @cache: 输出；调用者持有的有效对象池，不可为 NULL。
 * @obj_size: 输入只读；对象原始大小，单位为字节；向上对齐至 8 字节。
 * Context: 对象池首次使用前；调用者必须避免并发分配；不休眠。
 */
void slab_init(struct slab_cache *cache, size_t obj_size) {
    size_t sz = align8(obj_size < sizeof(void *) ? sizeof(void *) : obj_size);
    size_t hdr = align8(sizeof(struct slab_page));
    cache->obj_size = sz;
    cache->objs_per_page = (HAL_PAGE_SIZE > hdr) ? (HAL_PAGE_SIZE - hdr) / sz : 0;
    list_init(&cache->partial);
    list_init(&cache->full);
    cache->active_objs = 0;
    cache->page_count = 0;
}

/**
 * slab_grow() - 分配一个新页并构造页内空闲对象链。
 * @cache: 输入输出；已初始化的对象池，不可为 NULL。
 * Context: 对象池分配路径；调用者必须串行化页链表；页帧分配不等待设备。
 * Return: 成功返回新页头；页内无法容纳对象或内存不足返回 NULL。
 */
static struct slab_page *slab_grow(struct slab_cache *cache) {
    if (!cache->objs_per_page) return NULL;
    void *page = frame_alloc();
    if (!page) return NULL;
    struct slab_page *sp = (struct slab_page *)page;
    sp->cache = cache;
    list_init(&sp->node);
    sp->inuse = 0;
    size_t hdr = align8(sizeof(struct slab_page));
    uint8_t *base = (uint8_t *)page + hdr;
    void *head = NULL;
    for (size_t i = cache->objs_per_page; i > 0; i--) {
        void *slot = base + (i - 1) * cache->obj_size;
        *(void **)slot = head;
        head = slot;
    }
    sp->freelist = head;
    list_add(&sp->node, &cache->partial);
    cache->page_count++;
    return sp;
}

/**
 * slab_alloc() - 从部分使用的页取出并清零一个对象。
 * @cache: 输入输出；已初始化的对象池，不可为 NULL。
 *
 * 首选已有 partial 页；页满时迁入 full 链表。返回对象由调用者持有，
 * 使用完必须以 slab_free() 归还。
 * Context: 调用者必须串行化同一对象池的链表；页帧分配不等待设备。
 * Return: 成功返回已清零对象；容量无效或无内存返回 NULL。
 */
void *slab_alloc(struct slab_cache *cache) {
    struct slab_page *sp;
    if (!list_empty(&cache->partial)) {
        sp = list_first_entry(&cache->partial, struct slab_page, node);
    } else {
        sp = slab_grow(cache);
        if (!sp) return NULL;
    }
    void *obj = sp->freelist;
    sp->freelist = *(void **)obj;
    sp->inuse++;
    cache->active_objs++;
    if (!sp->freelist) {
        list_del(&sp->node);
        list_add(&sp->node, &cache->full);
    }
    kmemset(obj, 0, cache->obj_size);
    return obj;
}

/**
 * slab_free() - 归还对象并在整页空闲时释放物理页。
 * @ptr: 输入输出；此前由 slab_alloc() 返回的对象；NULL 被忽略；调用后失效。
 *
 * 从 full 退回 partial 时恢复可分配状态；最后一个对象释放后归还整页。
 * Context: 调用者必须串行化所属对象池与对象生命周期；不等待设备。
 */
void slab_free(void *ptr) {
    if (!ptr) return;
    struct slab_page *sp = (struct slab_page *)((uintptr_t)ptr & ~(HAL_PAGE_SIZE - 1));
    struct slab_cache *cache = sp->cache;
    int was_full = (sp->freelist == NULL);
    *(void **)ptr = sp->freelist;
    sp->freelist = ptr;
    if (sp->inuse) sp->inuse--;
    if (cache->active_objs) cache->active_objs--;
    if (sp->inuse == 0) {
        list_del(&sp->node);
        if (cache->page_count) cache->page_count--;
        frame_release(sp);
    } else if (was_full) {
        list_del(&sp->node);
        list_add(&sp->node, &cache->partial);
    }
}

/**
 * slab_reset() - 释放对象池持有的全部物理页并清空统计。
 * @cache: 输入输出；有效对象池，不可为 NULL；调用后可再次分配。
 *
 * 此函数不检查活跃对象；调用者必须确认没有外部指针仍引用池内对象。
 * Context: 对象池销毁或重新初始化路径；调用者必须排除并发分配与释放。
 */
void slab_reset(struct slab_cache *cache) {
    struct slab_page *sp, *tmp;
    if (!cache->partial.next) {
        list_init(&cache->partial);
        list_init(&cache->full);
        cache->active_objs = 0;
        cache->page_count = 0;
        return;
    }
    list_for_each_entry_safe(sp, tmp, &cache->partial, node) {
        list_del(&sp->node);
        frame_release(sp);
    }
    list_for_each_entry_safe(sp, tmp, &cache->full, node) {
        list_del(&sp->node);
        frame_release(sp);
    }
    cache->active_objs = 0;
    cache->page_count = 0;
}
