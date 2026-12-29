/* 基于文件身份的 inotify。监视项持有稳定的 (volume, ino)，移除发生在 inode
 * 最后一次回收前。事件只保存 wd、掩码和名字，关闭 fd 后不延长 inode 寿命。
 * 由系统调用临界区统一串行化分配、投递与消费。 */
#include "syscall_internal.h"

#define IN_UNMOUNT      0x00002000U
#define IN_Q_OVERFLOW   0x00004000U
#define IN_IGNORED      0x00008000U
#define IN_ONLYDIR      0x01000000U
#define IN_DONT_FOLLOW  0x02000000U
#define IN_EXCL_UNLINK  0x04000000U
#define IN_MASK_CREATE  0x10000000U
#define IN_MASK_ADD     0x20000000U
#define IN_ISDIR        0x40000000U
#define IN_ONESHOT      0x80000000U
#define IN_ALL_EVENTS   0x00000fffU

struct watch {
    struct list_head link;
    int32_t wd;
    uint32_t mask, mount;
    uint64_t ino;
};

struct in_header {
    int32_t wd;
    uint32_t mask, cookie, len;
};
struct queued {
    struct list_head link;
    struct in_header hdr;
    char name[256];
};
struct inotify_group {
    struct list_head link, watches, queue;
    unsigned uid, next_wd, count, num_watches, max_events;
    uint64_t bytes;
    struct queued overflow;
};
_Static_assert(sizeof(struct in_header) == 16, "inotify ABI");
_Static_assert(sizeof(struct inotify_group) <= HAL_PAGE_SIZE, "inotify state page");

static struct list_head groups = LIST_HEAD_INIT(groups);
static struct slab_cache watch_cache, event_cache;
unsigned ino_max_groups = 128, ino_max_marks = 8192, ino_max_events = 16384;

int inotify_active(void) {
    return !list_empty(&groups);
}

static unsigned owner_usage(unsigned uid, int watches) {
    struct inotify_group *g;
    unsigned n = 0;
    list_for_each_entry(g, &groups, link)
        if (g->uid == uid) n += watches ? g->num_watches : 1;
    return n;
}

static struct watch *find_watch(struct inotify_group *g, const struct vfs_inode *node) {
    struct watch *w;
    list_for_each_entry(w, &g->watches, link)
        if (w->mount == node->mount_id && w->ino == node->ino) return w;
    return NULL;
}

int inotify_watched(const struct vfs_inode *node) {
    struct inotify_group *g;
    list_for_each_entry(g, &groups, link)
        if (find_watch(g, node)) return 1;
    return 0;
}

/* 仅合并紧邻的重复事件。溢出记录内嵌，不依赖内存不足时的临时分配。 */
static void enqueue(struct inotify_group *g, int wd, uint32_t mask, uint32_t cookie,
                    const char *name) {
    if (!name) name = "";
    if (g->count && mask != IN_IGNORED) {
        struct queued *prev = list_entry(g->queue.prev, struct queued, link);
        if (prev->hdr.wd == wd && prev->hdr.mask == mask && prev->hdr.cookie == cookie &&
            !kstrcmp(prev->name, name)) return;
    }
    size_t n = kstrlen(name);
    struct queued *e = g->count < g->max_events && n < sizeof(e->name) ?
                       slab_alloc(&event_cache) : NULL;
    if (!e) {
        if (list_linked(&g->overflow.link)) return;
        e = &g->overflow;
    } else {
        e->hdr = (struct in_header){wd, mask, cookie, n ? (n + 16) & ~(size_t)15 : 0};
        kmemcpy(e->name, name, n + 1);
    }
    g->bytes += sizeof(e->hdr) + e->hdr.len;
    list_add_tail(&e->link, &g->queue);
    if (!g->count++) notify_wake(g);
}

static void remove_watch(struct inotify_group *g, struct watch *w) {
    enqueue(g, w->wd, IN_IGNORED, 0, NULL);
    list_del(&w->link);
    g->num_watches--;
    slab_free(w);
}

static void deliver(struct inotify_group *g, struct vfs_inode *node, const char *name,
                    uint32_t mask, uint32_t cookie, int detached) {
    struct watch *w = find_watch(g, node);
    if (!w || !(w->mask & mask) || (detached && (w->mask & IN_EXCL_UNLINK))) return;
    enqueue(g, w->wd, mask, cookie, name);
    if (w->mask & IN_ONESHOT) remove_watch(g, w);
}

void inotify_event(struct vfs_inode *node, struct vfs_inode *parent, const char *name,
                   uint32_t mask, uint32_t cookie, int detached) {
    if (list_empty(&groups)) return;
    mask &= IN_ALL_EVENTS;
    if (!mask) return;
    if ((node->mode & 0170000U) == 0040000U && !(mask & (FS_MOVE_SELF | FS_DELETE_SELF)))
        mask |= IN_ISDIR;
    struct inotify_group *g;
    list_for_each_entry(g, &groups, link) {
        if (parent) deliver(g, parent, name, mask, cookie, detached);
        if (!(mask & (FS_CREATE | FS_DELETE | FS_MOVED_FROM | FS_MOVED_TO)))
            deliver(g, node, NULL, mask, 0, 0);
        if (mask & FS_DELETE_SELF) {
            struct watch *w = find_watch(g, node);
            if (w) remove_watch(g, w);
        }
    }
}

void inotify_unmount(uint32_t mount) {
    struct inotify_group *g;
    list_for_each_entry(g, &groups, link) {
        struct watch *w, *tmp;
        list_for_each_entry_safe(w, tmp, &g->watches, link) {
            if (w->mount != mount) continue;
            enqueue(g, w->wd, IN_UNMOUNT, 0, NULL);
            remove_watch(g, w);
        }
    }
}

int64_t sys_inotify_init1(unsigned flags) {
    if (flags & ~(04000U | 02000000U)) return -EINVAL;
    if (owner_usage(current->euid, 0) >= ino_max_groups) return -EMFILE;
    if (!watch_cache.obj_size) {
        slab_init(&watch_cache, sizeof(struct watch));
        slab_init(&event_cache, sizeof(struct queued));
    }
    struct inotify_group *g = frame_alloc();
    if (!g) return -ENOMEM;
    g->uid = current->euid;
    g->next_wd = 1;
    g->max_events = ino_max_events;
    g->overflow.hdr = (struct in_header){-1, IN_Q_OVERFLOW, 0, 0};
    list_init(&g->watches);
    list_init(&g->queue);
    list_init(&g->overflow.link);
    int fd = install_page_object(FILE_INOTIFY, flags, g);
    if (fd >= 0) list_add_tail(&g->link, &groups);
    return fd;
}

static int alloc_wd(struct inotify_group *g) {
    for (unsigned i = 0; i <= g->num_watches; i++) {
        int wd = (int)g->next_wd;
        g->next_wd = wd == INT32_MAX ? 1 : (unsigned)wd + 1;
        struct watch *w;
        int used = 0;
        list_for_each_entry(w, &g->watches, link) {
            if (w->wd == wd) { used = 1; break; }
        }
        if (!used) return wd;
    }
    return -ENOSPC;
}

int64_t sys_inotify_add_watch(int fd, uint64_t path_addr, uint32_t mask) {
    unsigned valid = IN_ALL_EVENTS | IN_UNMOUNT | IN_Q_OVERFLOW | IN_IGNORED | IN_ONLYDIR |
                     IN_DONT_FOLLOW | IN_EXCL_UNLINK | IN_MASK_CREATE | IN_MASK_ADD |
                     IN_ISDIR | IN_ONESHOT;
    if (!(mask & IN_ALL_EVENTS) || (mask & ~valid)) return -EINVAL;
    if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -EINVAL;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_INOTIFY) return -EINVAL;
    if (!path_addr) return -EFAULT;
    struct vfs_inode *node;
    uint32_t mount;
    unsigned options = FH_EXT4 | (mask & IN_DONT_FOLLOW ? 0 : FH_FOLLOW);
    int err = lookup_fh_target(-100, path_addr, options, &node, &mount);
    if (err) return err;
    if ((mask & IN_ONLYDIR) && (node->mode & 0170000U) != 0040000U) return -ENOTDIR;
    err = check_inode_access(node->mode, node->uid, node->gid, 4, 1);
    if (err) return err;
    struct inotify_group *g = file->priv;
    unsigned events = mask & (IN_ALL_EVENTS | IN_EXCL_UNLINK | IN_ONESHOT);
    struct watch *w = find_watch(g, node);
    if (w) {
        if (mask & IN_MASK_CREATE) return -EEXIST;
        w->mask = mask & IN_MASK_ADD ? w->mask | events : events;
        return w->wd;
    }
    if (owner_usage(g->uid, 1) >= ino_max_marks) return -ENOSPC;
    int wd = alloc_wd(g);
    if (wd < 0) return wd;
    w = slab_alloc(&watch_cache);
    if (!w) return -ENOMEM;
    w->wd = wd;
    w->mask = events;
    w->mount = node->mount_id;
    w->ino = node->ino;
    list_add_tail(&w->link, &g->watches);
    g->num_watches++;
    return wd;
}

int64_t sys_inotify_rm_watch(int fd, int wd) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_INOTIFY) return -EINVAL;
    struct inotify_group *g = file->priv;
    struct watch *w;
    list_for_each_entry(w, &g->watches, link) {
        if (w->wd != wd) continue;
        remove_watch(g, w);
        return 0;
    }
    return -EINVAL;
}

int inotify_fdinfo(const struct open_file *file, char *dst, size_t capacity) {
    const struct inotify_group *g = file->priv;
    char *p = dst;
    const struct watch *w;
    list_for_each_entry(w, &g->watches, link) {
        if (capacity - (size_t)(p - dst) < 128) return -EOVERFLOW;
        p = append_text(p, "inotify wd:");
        p = append_hex(p, (unsigned)w->wd);
        p = append_text(p, " ino:");
        p = append_hex(p, w->ino);
        p = append_text(p, " sdev:");
        p = append_hex(p, w->mount);
        p = append_text(p, " mask:");
        p = append_hex(p, w->mask);
        *p++ = '\n';
    }
    return (int)(p - dst);
}

int32_t inotify_available(const struct open_file *file) {
    const struct inotify_group *g = file->priv;
    return g->bytes > INT32_MAX ? INT32_MAX : (int32_t)g->bytes;
}

static void release_event(struct inotify_group *g, struct queued *e) {
    g->bytes -= sizeof(e->hdr) + e->hdr.len;
    g->count--;
    list_del(&e->link);
    if (e != &g->overflow) slab_free(e);
}

static int64_t inotify_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    struct inotify_group *g = file->priv;
    if (!g->count) return notify_wait(file, fd);
    int64_t done = 0;
    while (g->count) {
        struct queued *e = list_first_entry(&g->queue, struct queued, link);
        size_t len = sizeof(e->hdr) + e->hdr.len;
        if (len > count) return done ? done : -EINVAL;
        if (copy_user_out(address + done, &e->hdr, sizeof(e->hdr)) ||
            (e->hdr.len && copy_user_out(address + done + sizeof(e->hdr), e->name, e->hdr.len)))
            return done ? done : -EFAULT;
        release_event(g, e);
        done += len;
        count -= len;
    }
    return done;
}

static uint16_t inotify_poll(struct open_file *file, uint16_t events) {
    const struct inotify_group *g = file->priv;
    return g->count ? events & 0x41U : 0;
}

static void inotify_close(struct open_file *file, int last_ref) {
    if (!last_ref) return;
    struct inotify_group *g = file->priv;
    list_del(&g->link);
    while (g->count) release_event(g, list_first_entry(&g->queue, struct queued, link));
    struct watch *w, *tmp;
    list_for_each_entry_safe(w, tmp, &g->watches, link) {
        list_del(&w->link);
        slab_free(w);
    }
    frame_release(g);
}

const struct file_ops inotify_file_ops = {
    .read = inotify_read, .poll = inotify_poll, .close = inotify_close,
};
