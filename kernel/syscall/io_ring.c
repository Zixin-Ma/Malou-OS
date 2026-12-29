/* RV64 io_uring 的同步提交子集。队列和 SQE 使用同一个匿名 inode 的三页，
 * 按普通共享文件映射维护页和 VMA 引用。系统调用临界区串行化内核端。
 */
#include "syscall_internal.h"

#define RING_DEPTH_MAX 64U
#define FIXED_PAGES 64U
#define FIXED_VECS 16U
#define IORING_OFF_CQ_RING 0x8000000UL
#define IORING_OFF_SQES 0x10000000UL

struct ring_params {
    uint32_t sq_entries, cq_entries, flags, cpu, idle, features, wq_fd, reserved[3];
    uint32_t sq_off[10], cq_off[10];
};
struct ring_sqe {
    uint8_t opcode, flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t offset, addr;
    uint32_t len, rw_flags;
    uint64_t user_data;
    uint16_t buf_index, personality;
    uint32_t extra;
    uint64_t pad[2];
};
struct ring_cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct ring_sq {
    uint32_t head, tail, mask, entries, flags, dropped;
    uint32_t array[RING_DEPTH_MAX];
};
struct ring_cq {
    uint32_t head, tail, mask, entries, overflow, flags;
    struct ring_cqe cqes[2 * RING_DEPTH_MAX];
};
struct ring_buffer { uint64_t addr, length; unsigned first; };
struct io_ring {
    struct vfs_inode *node;
    struct page *pages[3];
    unsigned depth, nbufs, npins;
    struct ring_buffer buffers[FIXED_VECS];
    struct page *pins[FIXED_PAGES];
    /* 用户可以写共享区，包括 mask 和两个游标。内核端独立保存可信尺寸和游标。 */
    uint32_t sq_head, cq_tail, dropped;
};
_Static_assert(sizeof(struct ring_params) == 120 && sizeof(struct ring_sqe) == 64 &&
               sizeof(struct ring_cqe) == 16, "RV64 io_uring ABI");
_Static_assert(sizeof(struct io_ring) <= HAL_PAGE_SIZE && sizeof(struct ring_cq) <= HAL_PAGE_SIZE &&
               RING_DEPTH_MAX * sizeof(struct ring_sqe) <= HAL_PAGE_SIZE, "ring page limit");

static void unregister_buffers(struct io_ring *r) {
    while (r->npins) {
        struct page *p = r->pins[--r->npins];
        __atomic_sub_fetch(&p->pin_count, 1, __ATOMIC_RELEASE);
        page_put(p);
    }
    r->nbufs = 0;
}

static void ring_destroy(struct io_ring *r) {
    unregister_buffers(r);
    for (unsigned i = 0; i < 3; i++) page_put(r->pages[i]);
    vfs_inode_put(r->node);
    frame_release(r);
}

static void ring_close(struct open_file *file, int last) {
    if (last) ring_destroy(file->priv);
}

static uint16_t ring_poll(struct open_file *file, uint16_t events) {
    struct io_ring *r = file->priv;
    struct ring_cq *cq = page_to_phys(r->pages[1]);
    return __atomic_load_n(&cq->head, __ATOMIC_ACQUIRE) != r->cq_tail ? events & 1U : 0;
}

const struct file_ops io_ring_ops = { .close = ring_close, .poll = ring_poll };

int64_t sys_io_uring_setup(unsigned entries, uint64_t params) {
    struct ring_params p;
    if (copy_user_in(&p, params, sizeof(p))) return -EFAULT;
    if (!entries || entries > RING_DEPTH_MAX || p.flags ||
        p.reserved[0] || p.reserved[1] || p.reserved[2]) return -EINVAL;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct io_ring *r = frame_alloc();
    if (!r) return -ENOMEM;
    r->node = tmpfs_create_anon();
    if (!r->node) { frame_release(r); return -ENOMEM; }
    r->node->size = 3UL * HAL_PAGE_SIZE;
    for (unsigned i = 0; i < 3; i++) {
        r->pages[i] = pagecache_get_or_read(r->node, i, 1);
        if (!r->pages[i]) { ring_destroy(r); return -ENOMEM; }
    }
    unsigned depth = 1;
    while (depth < entries) depth <<= 1;
    r->depth = depth;
    struct ring_sq *sq = page_to_phys(r->pages[0]);
    struct ring_cq *cq = page_to_phys(r->pages[1]);
    sq->entries = depth; sq->mask = depth - 1;
    cq->entries = 2 * depth; cq->mask = 2 * depth - 1;
    p = (struct ring_params){
        .sq_entries = depth, .cq_entries = 2 * depth,
        .sq_off = {0, 4, 8, 12, 16, 20, offsetof(struct ring_sq, array)},
        .cq_off = {0, 4, 8, 12, 16, offsetof(struct ring_cq, cqes), 20},
    };
    struct open_file *file = file_alloc();
    if (!file) { ring_destroy(r); return -ENFILE; }
    if (copy_user_out(params, &p, sizeof(p))) {
        file_free(file);
        ring_destroy(r);
        return -EFAULT;
    }
    file_set_kind(file, FILE_IO_RING);
    file->refs = 1;
    file->priv = r;
    file->flags = 2U;
    struct fd_entry *e = fd_entry_get(current->fd_table, fd);
    e->file = file;
    e->flags = 1;
    return fd;
}

int64_t io_ring_mmap(struct open_file *file, uint64_t addr, uint64_t length,
                     uint64_t prot, uint64_t flags, uint64_t offset) {
    struct io_ring *r = file->priv;
    if ((flags & 3U) != 1 || length > HAL_PAGE_SIZE || (prot & MM_EXEC)) return -EINVAL;
    if (offset == IORING_OFF_CQ_RING) offset = HAL_PAGE_SIZE;
    else if (offset == IORING_OFF_SQES) offset = 2UL * HAL_PAGE_SIZE;
    else if (offset) return -EINVAL;
    int ret = (flags & 0x10U)
        ? mm_reserve_fixed_vnode(current->mm, addr, length, prot, r->node, offset, 1)
        : mm_reserve_vnode(current->mm, length, prot, r->node, offset, 1, &addr);
    return ret ? ret : (int64_t)addr;
}

/* 仅接受当前地址空间中可写的匿名缓冲。注册失败撤销已经取得的全部 pin。 */
static int register_buffer(struct io_ring *r, uint64_t ptr) {
    uint64_t iov[2];
    if (copy_user_in(iov, ptr, sizeof(iov))) return -EFAULT;
    if (!iov[1] || iov[0] >= HAL_USER_TOP || iov[1] > HAL_USER_TOP - iov[0]) return -EFAULT;
    r->buffers[r->nbufs++] = (struct ring_buffer){iov[0], iov[1], r->npins};
    for (uint64_t va = iov[0] & ~(HAL_PAGE_SIZE - 1UL); va < iov[0] + iov[1]; va += HAL_PAGE_SIZE) {
        if (r->npins == FIXED_PAGES) return -ENOMEM;
        void *address = mm_user_access(current->mm, va, MM_WRITE);
        if (!address) return -EFAULT;
        struct page *p = phys_to_page(address);
        if (!p || p->mapping) return -EOPNOTSUPP;
        page_get(p);
        __atomic_add_fetch(&p->pin_count, 1, __ATOMIC_RELAXED);
        r->pins[r->npins++] = p;
    }
    return 0;
}

int64_t sys_io_uring_register(int fd, unsigned opcode, uint64_t arg, unsigned count) {
    struct open_file *f = fd_io_file(current->fd_table, fd);
    if (!f) return -EBADF;
    if (f->kind != FILE_IO_RING) return -EINVAL;
    struct io_ring *r = f->priv;
    if (opcode == 1) {
        if (arg || count) return -EINVAL;
        if (!r->nbufs) return -ENXIO;
        unregister_buffers(r);
        return 0;
    }
    if (opcode || !count || count > FIXED_VECS) return -EINVAL;
    if (arg >= HAL_USER_TOP || count * 16UL > HAL_USER_TOP - arg) return -EFAULT;
    if (r->nbufs) return -EBUSY;
    for (unsigned i = 0; i < count; i++) {
        int ret = register_buffer(r, arg + i * 16UL);
        if (ret) { unregister_buffers(r); return ret; }
    }
    return 0;
}

static int submit_request(struct io_ring *r, const struct ring_sqe *s) {
    if (s->flags || s->rw_flags || s->personality || s->ioprio) return -EOPNOTSUPP;
    if (!s->opcode) return 0; /* IORING_OP_NOP */
    if (s->len > INT32_MAX || s->offset > INT64_MAX) return -EINVAL;
    if (s->opcode == 4 || s->opcode == 5) { /* READ_FIXED / WRITE_FIXED */
        if (s->buf_index >= r->nbufs) return -EFAULT;
        const struct ring_buffer *b = &r->buffers[s->buf_index];
        if (s->addr < b->addr || s->len > b->length || s->addr - b->addr > b->length - s->len)
            return -EFAULT;
        /* 重新验证映射，避免 fork 或解除映射后向替换页传输数据。 */
        for (uint64_t va = s->addr & ~(HAL_PAGE_SIZE - 1UL); va < s->addr + s->len; va += HAL_PAGE_SIZE) {
            unsigned i = b->first + (va >> HAL_PAGE_SHIFT) - (b->addr >> HAL_PAGE_SHIFT);
            void *ptr = mm_user_access(current->mm, va, s->opcode == 4 ? MM_WRITE : MM_READ);
            if (!ptr || i >= r->npins || phys_to_page(ptr) != r->pins[i]) return -EFAULT;
        }
    }
    if (s->opcode == 4 || s->opcode == 22) return sys_pread(s->fd, s->addr, s->len, s->offset);
    if (s->opcode == 5 || s->opcode == 23) return sys_pwrite(s->fd, s->addr, s->len, s->offset);
    return -EOPNOTSUPP;
}

int64_t sys_io_uring_enter(int fd, unsigned submit, unsigned minimum, unsigned flags,
                           uint64_t sig, uint64_t sigsize) {
    struct open_file *f = fd_io_file(current->fd_table, fd);
    if (!f) return -EBADF;
    if (f->kind != FILE_IO_RING || (flags & ~1U)) return -EINVAL;
    if (sig && (flags & 1U)) {
        uint64_t mask;
        if (sigsize != sizeof(mask)) return -EINVAL;
        if (copy_user_in(&mask, sig, sizeof(mask))) return -EFAULT;
    }
    struct io_ring *r = f->priv;
    struct ring_sq *sq = page_to_phys(r->pages[0]);
    struct ring_cq *cq = page_to_phys(r->pages[1]);
    struct ring_sqe *entries = page_to_phys(r->pages[2]);
    unsigned available = __atomic_load_n(&sq->tail, __ATOMIC_ACQUIRE) - r->sq_head;
    unsigned ready = r->cq_tail - __atomic_load_n(&cq->head, __ATOMIC_ACQUIRE);
    if (available > r->depth || ready > 2 * r->depth) return -EINVAL;
    if (submit > available) submit = available;
    unsigned done = 0;
    while (done < submit && ready < 2 * r->depth) {
        unsigned index = sq->array[r->sq_head & (r->depth - 1)];
        r->sq_head++;
        if (index >= r->depth) { sq->dropped = ++r->dropped; break; }
        struct ring_sqe s = entries[index];
        int result = submit_request(r, &s);
        cq->cqes[r->cq_tail & (2 * r->depth - 1)] = (struct ring_cqe){s.user_data, result, 0};
        r->cq_tail++;
        ready++;
        done++;
    }
    __atomic_store_n(&sq->head, r->sq_head, __ATOMIC_RELEASE);
    __atomic_store_n(&cq->tail, r->cq_tail, __ATOMIC_RELEASE);
    if (done) wake_pollers();
    if (!done && submit && ready == 2 * r->depth) return -EBUSY;
    if (!done && (flags & 1U) && ready < minimum) return -EAGAIN;
    return done;
}
