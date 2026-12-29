/* userfaultfd 匿名私有映射的缺页处理。与现有任务表、页表修改同一临界区。
 * 打开对象持有一页上下文，mm 只链接仍存活的对象。阻塞任务自身保存事件。
 */
#include "syscall_internal.h"

#define UFFD_API         0xaaU
#define UFFDIO_API       0xc018aa3fU
#define UFFDIO_REGISTER  0xc020aa00U
#define UFFDIO_UNREGISTER 0x8010aa01U
#define UFFDIO_WAKE      0x8010aa02U
#define UFFDIO_COPY      0xc028aa03U
#define UFFDIO_ZEROPAGE  0xc020aa04U
#define RANGE_LIMIT 128U

struct uffd_range { uint64_t start, end; };
struct uffd_context {
    struct mm *mm;
    struct uffd_context *next;
    struct wait_queue_head readers;
    unsigned ready, count;
    struct uffd_range ranges[RANGE_LIMIT];
};
_Static_assert(sizeof(struct uffd_context) <= HAL_PAGE_SIZE, "uffd context");

static int valid_range(uint64_t start, uint64_t len) {
    return len && !((start | len) & (HAL_PAGE_SIZE - 1)) &&
           start < HAL_USER_TOP && len <= HAL_USER_TOP - start;
}

static const struct vma *anonymous_region(struct mm *mm, uint64_t address) {
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = &mm->vmas[i];
        if (v->start <= address && address < v->end)
            return v->kind == VMA_ANON && !v->shared ? v : NULL;
    }
    return NULL;
}

static struct uffd_context *lookup(struct mm *mm, uint64_t addr) {
    for (struct uffd_context *c = mm->uffds; c; c = c->next)
        for (unsigned i = 0; i < c->count; i++)
            if (c->ranges[i].start <= addr && addr < c->ranges[i].end) return c;
    return NULL;
}

int uffd_registered(struct mm *mm, uint64_t address) { return lookup(mm, address) != NULL; }

static int waiting(struct task *t, struct uffd_context *c) {
    return t->state == TASK_SLEEPING && t->wait_reason == WAIT_UFFD_FAULT &&
           t->wait.fault.context == c;
}

static void wake_range(struct uffd_context *c, uint64_t start, uint64_t end) {
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (waiting(t, c) && start <= t->wait.fault.address && t->wait.fault.address < end)
            task_wake(t);
    }
}

static int can_cut(struct uffd_context *c, uint64_t lo, uint64_t hi) {
    if (c->count < RANGE_LIMIT) return 1;
    for (unsigned i = 0; i < c->count; i++)
        if (c->ranges[i].start < lo && hi < c->ranges[i].end) return 0;
    return 1;
}

static void cut(struct uffd_context *c, uint64_t lo, uint64_t hi) {
    for (unsigned i = 0; i < c->count;) {
        struct uffd_range *p = &c->ranges[i];
        if (lo >= p->end || hi <= p->start) { i++; continue; }
        if (lo <= p->start && hi >= p->end) {
            *p = c->ranges[--c->count];
            continue;
        }
        if (lo <= p->start) p->start = hi;
        else {
            if (hi < p->end) c->ranges[c->count++] = (struct uffd_range){hi, p->end};
            p->end = lo;
        }
        i++;
    }
    wake_range(c, lo, hi);
}

int uffd_unmap(struct mm *mm, uint64_t start, uint64_t end) {
    for (struct uffd_context *c = mm->uffds; c; c = c->next)
        if (!can_cut(c, start, end)) return -ENOMEM;
    for (struct uffd_context *c = mm->uffds; c; c = c->next) cut(c, start, end);
    return 0;
}

void uffd_detach_mm(struct mm *mm) {
    while (mm->uffds) {
        struct uffd_context *c = mm->uffds;
        mm->uffds = c->next;
        c->mm = NULL;
        c->next = NULL;
        c->count = 0;
        wake_range(c, 0, HAL_USER_TOP);
        wq_wake_all(&c->readers);
    }
}

static void uffd_close(struct open_file *file, int last) {
    if (!last) return;
    struct uffd_context *c = file->priv;
    if (c->mm) {
        struct uffd_context **p = &c->mm->uffds;
        while (*p && *p != c) p = &(*p)->next;
        if (*p) *p = c->next;
    }
    wake_range(c, 0, HAL_USER_TOP);
    wq_wake_all(&c->readers);
    frame_release(c);
}

int64_t sys_userfaultfd(unsigned flags) {
    if (flags & ~(02000000U | 04000U | 1U)) return -EINVAL;
    struct uffd_context *c = frame_alloc();
    if (!c) return -ENOMEM;
    int fd = install_page_object(FILE_USERFAULT, (flags & ~1U) | 2U, c);
    if (fd < 0) return fd;
    wq_init(&c->readers);
    c->mm = current->mm;
    c->next = c->mm->uffds;
    c->mm->uffds = c;
    return fd;
}

int uffd_handle_fault(uint64_t address, uint64_t access) {
    struct mm *mm = current->mm;
    struct uffd_context *c = lookup(mm, address);
    if (!c || mm_lookup_user(mm, address)) return 0;
    const struct vma *v = anonymous_region(mm, address);
    if (!v || (v->prot & access) != access) return 0;
    current->wait.fault.context = c;
    current->wait.fault.address = address & ~(HAL_PAGE_SIZE - 1UL);
    current->wait.fault.write = (access == MM_WRITE);
    current->wait.fault.reported = 0;
    task_sleep(current, WAIT_UFFD_FAULT, 0);
    wq_wake_one(&c->readers);
    wake_pollers();
    return 1;
}

static struct task *pending(struct uffd_context *c) {
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (waiting(t, c) && !t->wait.fault.reported) return t;
    }
    return NULL;
}

static uint16_t uffd_poll(struct open_file *file, uint16_t events) {
    struct uffd_context *c = file->priv;
    if (!c->mm) return 0x10U;
    if (!c->ready || !(file->flags & 04000U)) return 8;
    return pending(c) ? events & 0x41U : 0;
}

static int64_t uffd_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    struct uffd_context *c = file->priv;
    if (!c->ready || count < 32) return -EINVAL;
    if (!c->mm) return 0;
    struct task *t = pending(c);
    if (!t) {
        if (file->flags & 04000U) return -EAGAIN;
        if (current->signal_pending & ~current->signal_mask) return -EINTR;
        wq_add(&c->readers, &current->wq_entry, current);
        hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
        task_sleep(current, WAIT_UFFD_READ, 0);
        return (int64_t)hal_tf_syscall_arg(current->frame, 0);
    }
    uint64_t msg[4] = {0x12, t->wait.fault.write, t->wait.fault.address, 0};
    if (copy_user_out(address, msg, sizeof(msg))) return -EFAULT;
    t->wait.fault.reported = 1;
    return sizeof(msg);
}

const struct file_ops uffd_ops = { .read = uffd_read, .poll = uffd_poll, .close = uffd_close };

static int fill_page(struct uffd_context *c, uint64_t dst, uint64_t src, int zero) {
    const struct vma *v = anonymous_region(c->mm, dst);
    if (!v || !v->prot || lookup(c->mm, dst) != c) return -ENOENT;
    if (mm_lookup_user(c->mm, dst)) return -EEXIST;
    void *page = frame_alloc();
    if (!page) return -ENOMEM;
    if (!zero && copy_user_in(page, src, HAL_PAGE_SIZE)) {
        frame_release(page);
        return -EFAULT;
    }
    if (mm_map_user(c->mm, dst, page, v->prot)) {
        frame_release(page);
        return -ENOMEM;
    }
    hal_tlb_flush_page_asid(dst, c->mm->pt.asid);
    return 0;
}

int64_t uffd_ioctl(struct open_file *file, uint32_t cmd, uint64_t arg) {
    struct uffd_context *c = file->priv;
    uint64_t a[5] = {0};
    if (!c->mm) return -ESRCH;
    if (cmd == UFFDIO_API) {
        if (copy_user_in(a, arg, 16)) return -EFAULT;
        if (c->ready || a[0] != UFFD_API || a[1]) return -EINVAL;
        a[2] = (1UL << 63) | 3UL;
        if (copy_user_out(arg, a, 24)) return -EFAULT;
        c->ready = 1;
        return 0;
    }
    if (!c->ready) return -EINVAL;
    if (cmd == UFFDIO_REGISTER || cmd == UFFDIO_UNREGISTER || cmd == UFFDIO_WAKE) {
        if (copy_user_in(a, arg, cmd == UFFDIO_REGISTER ? 24 : 16)) return -EFAULT;
        if (!valid_range(a[0], a[1])) return -EINVAL;
        uint64_t end = a[0] + a[1];
        if (cmd == UFFDIO_WAKE) { wake_range(c, a[0], end); return 0; }
        if (cmd == UFFDIO_UNREGISTER) {
            if (!can_cut(c, a[0], end)) return -ENOMEM;
            cut(c, a[0], end);
            return 0;
        }
        if (a[2] != 1) return -EINVAL;
        for (uint64_t pos = a[0]; pos < end;) {
            const struct vma *v = anonymous_region(c->mm, pos);
            if (!v) return -EINVAL;
            pos = v->end;
        }
        for (struct uffd_context *it = c->mm->uffds; it; it = it->next)
            for (unsigned i = 0; i < it->count; i++)
                if (it->ranges[i].start < end && it->ranges[i].end > a[0]) return -EBUSY;
        if (c->count == RANGE_LIMIT) return -ENOMEM;
        a[3] = (1UL << 2) | (1UL << 3) | (1UL << 4);
        if (copy_user_out(arg + 24, &a[3], 8)) return -EFAULT;
        c->ranges[c->count++] = (struct uffd_range){a[0], end};
        return 0;
    }
    if (cmd != UFFDIO_COPY && cmd != UFFDIO_ZEROPAGE) return -ENOTTY;
    int zero = cmd == UFFDIO_ZEROPAGE;
    unsigned bytes = zero ? 24 : 32;
    if (copy_user_in(a, arg, bytes)) return -EFAULT;
    uint64_t len = a[zero ? 1 : 2], mode = a[zero ? 2 : 3];
    if (!valid_range(a[0], len) || mode > 1) return -EINVAL;
    if (!zero && (a[1] >= HAL_USER_TOP || len > HAL_USER_TOP - a[1])) return -EFAULT;
    uint64_t done = 0;
    int err = 0;
    while (done < len) {
        err = fill_page(c, a[0] + done, a[1] + done, zero);
        if (err) break;
        done += HAL_PAGE_SIZE;
    }
    if (done && !mode) wake_range(c, a[0], a[0] + done);
    int64_t result = done ? (int64_t)done : err;
    if (copy_user_out(arg + bytes, &result, 8)) return -EFAULT;
    return !done ? err : done < len ? -EAGAIN : 0;
}
