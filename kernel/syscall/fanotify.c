/* tmpfs 及以 tmpfs 对象承载的磁盘文件系统通知。
 * VFS 的全局临界区串行化标记、队列和 fd 表。文件描述符事件保留 inode
 * 引用，FID 只保存事件发生时的标识和名字，不能让通知本身推迟 DELETE_SELF。 */
#include "syscall_internal.h"

#define REPORT_PIDFD  0x0080U
#define REPORT_TID    0x0100U
#define REPORT_FID    0x0200U
#define REPORT_DIR    0x0400U
#define REPORT_NAME   0x0800U
#define REPORT_TARGET 0x1000U
#define FID_MODE      (REPORT_FID | REPORT_DIR)
#define UNLIMITED_QUEUE 0x10U
#define UNLIMITED_MARKS 0x20U
#define FAN_FD_EVENTS  0x103bU /* ACCESS, MODIFY, CLOSE_WRITE, CLOSE_NOWRITE, OPEN, OPEN_EXEC */
#define FAN_PERMS      (FAN_OPEN_PERM | FAN_ACCESS_PERM | FAN_OPEN_EXEC_PERM)
#define FAN_ALLOW      1U
#define FAN_DENY       2U
#define FAN_CHILD      0x08000000U
#define FAN_RENAME     0x10000000U
#define FAN_DIR        0x40000000U
#define FAN_OVERFLOW   0x4000U
#define FAN_DIRENT     (FS_CREATE | FS_DELETE | FS_MOVED_FROM | FS_MOVED_TO | FAN_RENAME)
#define FAN_INODE      (FAN_DIRENT | FS_ATTRIB | FS_DELETE_SELF | FS_MOVE_SELF)
#define MARK_MOUNT     0x10U
#define MARK_IGNORE    0x20U
#define MARK_SURVIVE   0x40U
#define MARK_FLUSH     0x80U
#define MARK_FS        0x100U
#define MARK_EVICTABLE 0x200U
#define MARK_IGNORE_NEW 0x400U

enum info_type {
    INFO_FID = 1, INFO_DFID_NAME = 2, INFO_DFID = 3, INFO_PIDFD = 4,
    INFO_OLD_DFID_NAME = 10, INFO_NEW_DFID_NAME = 12,
};

struct fan_mark {
    struct list_head link;
    uint64_t ino;
    uint32_t mount, scope, mask, ignore, flags;
};
struct fan_metadata {
    uint32_t len;
    uint8_t version, reserved;
    uint16_t header;
    uint64_t mask;
    int32_t fd, pid;
};
struct info_header {
    uint8_t type, pad;
    uint16_t len;
};
struct fid_header {
    struct info_header info;
    uint32_t fsid[2];
    uint32_t handle_bytes, handle_type;
};
struct pidfd_info {
    struct info_header info;
    int32_t fd;
};
#define FID_SIZE (sizeof(struct fid_header) + sizeof(struct vfs_file_handle_payload))
/* RENAME 至多两个目录及名称、一个目标标识。每条记录按 4 字节对齐。 */
#define RECORDS_SIZE (3U * FID_SIZE + 2U * VFS_NAME_MAX)
struct fan_event {
    struct list_head link;
    struct vfs_inode *node;
    uint32_t pid, mask, mount, len;
    union {
        char path[256];
        uint8_t records[RECORDS_SIZE];
    };
    /* 权限请求不可合并，读取后从 queue 移至 answers 等待用户决策。 */
    struct fan_group *owner;
    struct task *requester;
    uint64_t serial;
    uint32_t requested, priority, response, created;
    int answer_fd;
};
struct fan_group {
    struct list_head link, marks, queue, answers;
    uint64_t serial;
    unsigned event_flags, flags, count, num_marks, priority, uid, max_events, unprivileged;
    struct fan_event overflow;
};

_Static_assert(sizeof(struct fan_group) <= HAL_PAGE_SIZE, "fanotify state page");
_Static_assert(sizeof(struct fan_metadata) == 24, "fanotify metadata ABI");
_Static_assert(sizeof(struct fid_header) == 20, "fanotify fid header ABI");
_Static_assert(sizeof(struct pidfd_info) == 8, "fanotify pidfd ABI");
_Static_assert(VFS_NAME_MAX % 4 == 0, "name buffer alignment");

static struct list_head groups = LIST_HEAD_INIT(groups);
static struct slab_cache event_cache, mark_cache;
unsigned fan_max_groups = 128, fan_max_marks = 8192, fan_max_events = 128;

static unsigned owner_usage(unsigned uid, int marks) {
    struct fan_group *g;
    unsigned n = 0;
    list_for_each_entry(g, &groups, link) {
        if (g->uid != uid) continue;
        if (!marks) n++;
        else if (!(g->flags & UNLIMITED_MARKS)) n += g->num_marks;
    }
    return n;
}

static int can_admin(void) {
    return !current->euid && (current->cap_eff & (1UL << 21)); /* CAP_SYS_ADMIN */
}

/* PRE_CONTENT、CONTENT、NOTIF 按优先级排列。同一级按建立次序依次询问。 */
int64_t sys_fanotify_init(unsigned flags, unsigned event_flags) {
    static uint64_t serial;
    unsigned priority = flags & 0xcU;
    if (!can_admin() && (!(flags & FID_MODE) ||
        (flags & (0xcU | UNLIMITED_QUEUE | UNLIMITED_MARKS | REPORT_TID)))) return -EPERM;
    if ((flags & ~0x1fbfU) || priority == 0xcU || (priority && (flags & FID_MODE))) return -EINVAL;
    if ((flags & REPORT_PIDFD) && (flags & REPORT_TID)) return -EINVAL;
    if ((flags & REPORT_NAME) && !(flags & REPORT_DIR)) return -EINVAL;
    if ((flags & REPORT_TARGET) &&
        (flags & (FID_MODE | REPORT_NAME)) != (FID_MODE | REPORT_NAME)) return -EINVAL;
    if ((event_flags & ~03214003U) || (event_flags & 3U) == 3) return -EINVAL;
    if (owner_usage(current->euid, 0) >= fan_max_groups) return -EMFILE;
    if (!event_cache.obj_size) {
        slab_init(&event_cache, sizeof(struct fan_event));
        slab_init(&mark_cache, sizeof(struct fan_mark));
    }
    struct fan_group *g = frame_alloc();
    if (!g) return -ENOMEM;
    g->event_flags = event_flags;
    g->serial = ++serial;
    g->priority = priority;
    g->flags = flags;
    g->uid = current->euid;
    g->unprivileged = !can_admin();
    g->max_events = fan_max_events;
    g->overflow.mask = FAN_OVERFLOW;
    list_init(&g->marks);
    list_init(&g->queue);
    list_init(&g->answers);
    list_init(&g->overflow.link);
    unsigned mode = 2U | (flags & 1 ? 02000000U : 0) | (flags & 2 ? 04000U : 0);
    int fd = install_page_object(FILE_FANOTIFY, mode, g);
    if (fd >= 0) {
        struct fan_group *at;
        list_for_each_entry(at, &groups, link) {
            if (at->priority < priority) {
                list_add_before(&g->link, &at->link);
                return fd;
            }
        }
        list_add_tail(&g->link, &groups);
    }
    return fd;
}

static void remove_mark(struct fan_group *g, struct fan_mark *m) {
    list_del(&m->link);
    g->num_marks--;
    slab_free(m);
}

int64_t sys_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dirfd, uint64_t path) {
    unsigned scope = flags & (MARK_MOUNT | MARK_FS);
    unsigned op = flags & (MARK_FLUSH | 3U);
    unsigned ignore = flags & (MARK_IGNORE | MARK_IGNORE_NEW);
    if ((flags & ~0x7ffU) || scope == (MARK_MOUNT | MARK_FS)) return -EINVAL;
    if (ignore == (MARK_IGNORE | MARK_IGNORE_NEW)) return -EINVAL;
    if (op != 1 && op != 2 && op != MARK_FLUSH) return -EINVAL;
    if (mask & ~(uint64_t)(FAN_FD_EVENTS | FAN_INODE | FAN_PERMS | FAN_CHILD | FAN_DIR))
        return -EINVAL;
    if (!mask && op != MARK_FLUSH) return -EINVAL;
    if (op == MARK_FLUSH && flags != (op | scope)) return -EINVAL;
    if ((flags & MARK_SURVIVE) && !ignore) return -EINVAL;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_FANOTIFY) return -EINVAL;
    struct fan_group *g = file->priv;
    if (scope && (!can_admin() || g->unprivileged)) return -EPERM;
    if ((mask & FAN_PERMS) && !g->priority) return -EINVAL;
    if (scope && (flags & MARK_EVICTABLE)) return -EINVAL;
    if ((mask & FAN_INODE) && (!(g->flags & FID_MODE) || scope == MARK_MOUNT)) return -EINVAL;
    if ((mask & FAN_RENAME) && !(g->flags & REPORT_NAME)) return -EINVAL;
    struct fan_mark *m, *tmp;
    if (op == MARK_FLUSH) {
        list_for_each_entry_safe(m, tmp, &g->marks, link)
            if (m->scope == scope) remove_mark(g, m);
        return 0;
    }
    struct vfs_inode *node = NULL;
    uint32_t mount;
    int err = lookup_fh_target(dirfd, path, flags & 4 ? 0 : FH_FOLLOW, &node, &mount);
    if (err) return err;
    int dir = (node->mode & 0170000U) == 0040000U;
    if ((flags & 8) && !dir) return -ENOTDIR;
    err = check_inode_access(node->mode, node->uid, node->gid, 4, 1);
    if (err) return err;
    if (ignore == MARK_IGNORE) mask &= ~(FAN_CHILD | FAN_DIR);
    if (op == 1 && !scope && !dir && (mask & (FAN_DIRENT | FAN_CHILD | FAN_DIR)) &&
        ((g->flags & REPORT_TARGET) || (mask & FAN_RENAME) || ignore == MARK_IGNORE_NEW))
        return -ENOTDIR;
    if (ignore == MARK_IGNORE_NEW && op == 1 && !(flags & MARK_SURVIVE) && (scope || dir))
        return scope ? -EINVAL : -EISDIR;
    if (scope || !dir) mask &= ~FAN_CHILD;
    if (scope != MARK_MOUNT) mount = node->mount_id;
    uint64_t ino = scope ? 0 : node->ino;
    struct fan_mark *found = NULL;
    list_for_each_entry(m, &g->marks, link) {
        if (m->mount == mount && m->scope == scope && m->ino == ino) {
            found = m;
            break;
        }
    }
    if (!found) {
        if (op == 2) return -ENOENT;
        if (!(g->flags & UNLIMITED_MARKS) && owner_usage(g->uid, 1) >= fan_max_marks)
            return -ENOSPC;
        found = slab_alloc(&mark_cache);
        if (!found) return -ENOMEM;
        found->mount = mount;
        found->scope = scope;
        found->ino = ino;
        found->flags = flags & MARK_EVICTABLE;
        list_add_tail(&found->link, &g->marks);
        g->num_marks++;
    }
    uint32_t *bits = ignore ? &found->ignore : &found->mask;
    if (op == 1) {
        if ((flags & MARK_EVICTABLE) && !(found->flags & MARK_EVICTABLE)) return -EEXIST;
        if (ignore == MARK_IGNORE && (found->flags & MARK_IGNORE_NEW)) return -EEXIST;
        if (ignore == MARK_IGNORE_NEW && !(flags & MARK_SURVIVE) &&
            (found->flags & MARK_SURVIVE)) return -EEXIST;
        if (!(flags & MARK_EVICTABLE)) found->flags &= ~MARK_EVICTABLE;
        found->flags |= flags & (MARK_SURVIVE | MARK_IGNORE_NEW);
        *bits |= mask;
    } else {
        *bits &= ~mask;
    }
    if (!(found->mask | found->ignore)) remove_mark(g, found);
    return 0;
}

/* 标记表是 fdinfo 的唯一来源。 */
int fanotify_fdinfo(const struct open_file *file, char *dst, size_t capacity) {
    const struct fan_group *g = file->priv;
    char *p = dst;
    const struct fan_mark *m;
    list_for_each_entry(m, &g->marks, link) {
        if (capacity - (size_t)(p - dst) < 128) return -EOVERFLOW;
        p = append_text(p, "fanotify ");
        if (m->scope == MARK_MOUNT) p = append_text(p, "mnt_id:");
        else {
            if (!m->scope) {
                p = append_text(p, "ino:");
                p = append_hex(p, m->ino);
                *p++ = ' ';
            }
            p = append_text(p, "sdev:");
        }
        p = append_hex(p, m->mount);
        p = append_text(p, " mflags:");
        p = append_hex(p, m->flags);
        p = append_text(p, " mask:");
        p = append_hex(p, m->mask);
        p = append_text(p, " ignored_mask:");
        p = append_hex(p, m->ignore);
        *p++ = '\n';
    }
    return (int)(p - dst);
}

/* 两类通知都在检查队列后登记等待，唤醒后重新执行 read 并检查原 fd。 */
int64_t notify_wait(struct open_file *file, int fd) {
    if (file->flags & 04000U) return -EAGAIN;
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    current->wait.signalfd = fd;
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    task_sleep(current, WAIT_FANOTIFY, 0);
    return (int64_t)hal_tf_syscall_arg(current->frame, 0);
}

void notify_wake(void *queue) {
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state != TASK_SLEEPING || t->wait_reason != WAIT_FANOTIFY || t->fan_wait) continue;
        struct open_file *reader = fd_file_get(t->fd_table, t->wait.signalfd);
        if (reader && (reader->kind == FILE_FANOTIFY || reader->kind == FILE_INOTIFY) &&
            reader->priv == queue) task_wake(t);
    }
    wake_pollers();
}

static void enqueue(struct fan_group *g, struct fan_event *ev) {
    ev->pid = g->flags & REPORT_TID ? current->tid : current->tgid;
    struct fan_event *e;
    list_for_each_entry(e, &g->queue, link) {
        if (e->requested) continue;
        if (e->pid != ev->pid || e->node != ev->node || e->mount != ev->mount ||
            e->len != ev->len || ((ev->mask ^ e->mask) & FAN_DIR)) continue;
        if (ev->node ? kstrcmp(e->path, ev->path) : kmemcmp(e->records, ev->records, e->len))
            continue;
        e->mask |= ev->mask;
        return;
    }
    e = (g->count >= g->max_events && !(g->flags & UNLIMITED_QUEUE))
        ? NULL : slab_alloc(&event_cache);
    if (!e) {
        if (list_linked(&g->overflow.link)) return;
        e = &g->overflow;
    } else {
        *e = *ev;
        if (e->node) vfs_inode_get(e->node);
    }
    list_add_tail(&e->link, &g->queue);
    if (!g->count++) notify_wake(g);
}

/* 名称最多 VFS_NAME_MAX-1 字节，记录和末尾对齐填充由清零的事件对象承载。
 * 通过 memcpy 写未对齐字段，避免在 RV64 上解引用未对齐的 64 位指针。 */
static void add_fid(struct fan_event *ev, unsigned type, struct vfs_inode *node, const char *name) {
    size_t namesz = name ? kstrlen(name) + 1 : 0;
    struct vfs_file_handle_payload fh = vfs_handle(node);
    struct fid_header hdr = {
        .info = {type, 0, (FID_SIZE + namesz + 3) & ~3U},
        .fsid = {node->mount_id, node->fs_type},
        .handle_bytes = sizeof(fh), .handle_type = 1,
    };
    uint8_t *dst = ev->records + ev->len;
    kmemset(dst, 0, hdr.info.len);
    kmemcpy(dst, &hdr, sizeof(hdr));
    kmemcpy(dst + sizeof(hdr), &fh, sizeof(fh));
    if (namesz) kmemcpy(dst + FID_SIZE, name, namesz);
    ev->len += hdr.info.len;
}

/* inode 标记只观察自身，设置 EVENT_ON_CHILD 的目录才接收直接子项事件。
 * 目录项事件发往父目录本身，FAN_ONDIR 指被创建、删除或移动的对象。 */
struct interest { unsigned wanted, ignored; };
static struct interest interest(struct fan_group *g, struct vfs_inode *node, uint32_t mount,
                                struct vfs_inode *parent, unsigned mask, int dir) {
    struct interest result = {0};
    struct fan_mark *m, *tmp;
    list_for_each_entry_safe(m, tmp, &g->marks, link) {
        if (m->mount != (m->scope == MARK_MOUNT ? mount : node->mount_id)) continue;
        int child = !m->scope && m->ino != node->ino;
        if (child && (!parent || m->ino != parent->ino ||
            !((m->mask | m->ignore) & FAN_CHILD))) continue;
        if ((mask & FS_MODIFY) && !(m->flags & MARK_SURVIVE)) {
            m->ignore = 0;
            if (!m->mask) { remove_mark(g, m); continue; }
        }
        if ((!child || (m->mask & FAN_CHILD)) && (!dir || (m->mask & FAN_DIR)))
            result.wanted |= m->mask;
        if (m->flags & MARK_IGNORE_NEW) {
            if ((!child || (m->ignore & FAN_CHILD)) && (!dir || (m->ignore & FAN_DIR)))
                result.ignored |= m->ignore;
        } else if (!child || (m->mask & FAN_CHILD)) result.ignored |= m->ignore;
    }
    return result;
}

static int is_dir(const struct vfs_inode *node) {
    return (node->mode & 0170000U) == 0040000U;
}

static struct vfs_inode *parent_of(struct vfs_mount *mnt, char *rel, const char **name) {
    struct vfs_inode *parent;
    size_t len = kstrlen(rel);
    while (len && rel[len - 1] != '/') len--;
    if (len) rel[len - 1] = 0;
    if (name) *name = rel + len;
    if (kstrlen(rel + len) >= VFS_NAME_MAX || tmpfs_lookup(mnt, len ? rel : "", &parent))
        return NULL;
    return parent;
}

/* 权限请求由发起线程拥有，组借用处于排队、等待应答阶段的请求。
 * 请求已交给监听者时，取消线程把所有权转给组，由应答或组释放路径回收。 */
static void detach_request(struct fan_event *ev) {
    if (!ev->owner) return;
    if (ev->answer_fd < 0) ev->owner->count--;
    list_del(&ev->link);
    ev->owner = NULL;
}

void fanotify_cancel(struct task *task) {
    struct fan_event *ev = task->fan_wait;
    if (!ev) return;
    task->fan_wait = NULL;
    if (ev->owner && ev->answer_fd >= 0) {
        ev->requester = NULL;
        return;
    }
    detach_request(ev);
    vfs_inode_put(ev->node);
    slab_free(ev);
}

static void answer_request(struct fan_event *ev, unsigned reply) {
    detach_request(ev);
    ev->response = reply;
    struct task *t = ev->requester;
    if (!t) {
        vfs_inode_put(ev->node);
        slab_free(ev);
        return;
    }
    if (t->state == TASK_SLEEPING && t->wait_reason == WAIT_FANOTIFY) task_wake(t);
}

static int same_request(const struct fan_event *ev, struct vfs_inode *node, uint32_t mount,
                        const char *path, unsigned requested) {
    return ev && ev->node == node && ev->mount == mount &&
           ev->requested == requested && !kstrcmp(ev->path, path);
}

int fanotify_created(struct vfs_inode *node, uint32_t mount, const char *path) {
    return same_request(current->fan_wait, node, mount, path, FAN_OPEN_PERM) &&
           current->fan_wait->created;
}

/* 按优先级逐组询问。只有同一事件、同一 inode 和挂载路径的原操作可复用应答。
 * 等待前退回 ecall，保留原参数。拒绝发生在截断、读写偏移更新及替换映像之前。 */
int fanotify_permission(struct vfs_inode *node, uint32_t mount, const char *path,
                        unsigned requested, int created) {
    struct fan_event *ev = current->fan_wait;
    if (ev && !same_request(ev, node, mount, path, requested)) {
        fanotify_cancel(current);
        ev = NULL;
    }
    if (ev && ev->response != FAN_ALLOW) return -EPERM;
    if (!node || !*path || list_empty(&groups) ||
        !list_first_entry(&groups, struct fan_group, link)->priority) return 0;
    char rel[256];
    struct vfs_mount *mnt = vfs_find_mount(path, rel, sizeof(rel));
    struct vfs_inode *parent = mnt && mnt->id == mount && *rel ? parent_of(mnt, rel, NULL) : NULL;
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        if (!g->priority) break;
        if (ev && (ev->priority < g->priority ||
            (ev->priority == g->priority && ev->serial >= g->serial))) continue;
        struct interest bits = interest(g, node, mount, parent, requested, is_dir(node));
        unsigned mask = requested & bits.wanted & ~bits.ignored;
        if (!mask) continue;
        if (g->count >= g->max_events && !(g->flags & UNLIMITED_QUEUE)) {
            if (!list_linked(&g->overflow.link)) {
                list_add_tail(&g->overflow.link, &g->queue);
                if (!g->count++) notify_wake(g);
            }
            continue;
        }
        if (!ev) {
            ev = slab_alloc(&event_cache);
            if (!ev) return -ENOMEM;
            current->fan_wait = ev;
            ev->node = node;
            vfs_inode_get(node);
            ev->mount = mount;
            kmemcpy(ev->path, path, kstrlen(path) + 1);
            ev->requester = current;
            ev->requested = requested;
            ev->created = created;
        }
        ev->owner = g;
        ev->priority = g->priority;
        ev->serial = g->serial;
        ev->pid = g->flags & REPORT_TID ? current->tid : current->tgid;
        ev->mask = mask;
        ev->response = 0;
        ev->answer_fd = -1;
        list_add_tail(&ev->link, &g->queue);
        if (!g->count++) notify_wake(g);
        current->wait.signalfd = -1;
        hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
        task_sleep(current, WAIT_FANOTIFY, 0);
        return -EINTR; /* 阻塞时分发层保留原 a0，负返回值仅用于终止嵌套的向量 I/O。 */
    }
    return 0;
}

static void fan_event(struct vfs_inode *node, struct vfs_inode *parent, const char *name,
                      uint32_t mount, const char *path, unsigned mask) {
    int dir = is_dir(node);
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct interest bits = interest(g, node, mount, parent, mask, dir);
        unsigned deliver = mask & bits.wanted & ~bits.ignored;
        if (!deliver) continue;
        struct fan_event ev = {.mask = deliver};
        if (!(g->flags & FID_MODE)) {
            if (!path) continue;
            ev.node = node;
            ev.mount = mount;
            kmemcpy(ev.path, path, kstrlen(path) + 1);
        } else {
            if (dir) ev.mask |= FAN_DIR;
            if ((g->flags & REPORT_DIR) && (dir || parent)) {
                unsigned type = (g->flags & REPORT_NAME) ? INFO_DFID_NAME : INFO_DFID;
                add_fid(&ev, type, dir ? node : parent, type == INFO_DFID ? NULL : dir ? "." : name);
                if (!dir && (g->flags & REPORT_FID)) add_fid(&ev, INFO_FID, node, NULL);
            } else if (g->flags & REPORT_FID) {
                add_fid(&ev, INFO_FID, node, NULL);
            } else continue;
        }
        enqueue(g, &ev);
    }
}

/* Directory watches observe the directory itself and its immediate children.
 * Changes to individual dentries and renames use the committed parent(s). */
static void dnotify_inode(struct vfs_inode *node, struct vfs_inode *parent, unsigned mask) {
    unsigned dn = mask & (DN_ACCESS | DN_MODIFY);
    if (mask & FS_ATTRIB) dn |= DN_ATTRIB;
    if (!dn) return;
    if (is_dir(node)) dnotify_event(node, dn);
    if (parent && parent != node) dnotify_event(parent, dn);
}

void notify_path_event(struct vfs_inode *node, uint32_t mount, const char *path, unsigned mask) {
    if (!node || !path || !*path ||
        (list_empty(&groups) && !inotify_active() && !dnotify_count)) return;
    struct vfs_inode *parent = NULL;
    char rel[256];
    struct vfs_mount *mnt = vfs_find_mount(path, rel, sizeof(rel));
    const char *name = NULL;
    int detached = !node->nlink;
    if (mnt && mnt->id == mount && rel[0]) {
        struct vfs_inode *now;
        if ((inotify_active() || dnotify_count) && (tmpfs_lookup(mnt, rel, &now) || now != node))
            detached = 1;
        parent = parent_of(mnt, rel, &name);
    } else if (!mnt && node->fs_type == VFS_FS_EXT4 && (inotify_active() || dnotify_count)) {
        size_t len = kstrlen(path);
        while (len && path[len - 1] != '/') len--;
        name = path + len;
        char physical[288];
        size_t n = kstrlen(current->root_prefix);
        if (len && *name && n + len < sizeof(physical)) {
            kmemcpy(physical, current->root_prefix, n);
            kmemcpy(physical + n, path, len);
            physical[n + len] = 0;
            if (vfs_ext4_lookup_path(physical, &parent)) parent = NULL;
        }
    }
    if (dnotify_count) dnotify_inode(node, detached ? NULL : parent, mask);
    inotify_event(node, parent, name, mask, 0, detached);
    if (node->fs_type == VFS_FS_TMPFS && !list_empty(&groups))
        fan_event(node, parent, name, mount, path, mask);
}

void notify_file_event(struct open_file *file, unsigned mask) {
    if (file->nonotify) return;
    if (file->kind == FILE_EXT4 && file->vnode && !file->path[0]) {
        /* 从句柄打开时可能不具有唯一目录项，仍可准确报告 inode 上的事件。 */
        inotify_event(file->vnode, NULL, NULL, mask, 0, !file->vnode->nlink);
        return;
    }
    notify_path_event(file->vnode, file->path_mount, file->path, mask);
}

void fsnotify_dirent(struct vfs_inode *parent, struct vfs_inode *node, const char *name,
                     unsigned mask, uint32_t cookie) {
    if (dnotify_count) {
        if (mask & (FS_CREATE | FS_MOVED_TO)) dnotify_event(parent, DN_CREATE);
        if (mask & (FS_DELETE | FS_MOVED_FROM)) dnotify_event(parent, DN_DELETE);
    }
    inotify_event(node, parent, name, mask, cookie, 0);
    if (list_empty(&groups)) return;
    int dir = is_dir(node);
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct interest bits = interest(g, parent, 0, NULL, mask, dir);
        if (!(mask & bits.wanted & ~bits.ignored)) continue;
        struct fan_event ev = {.mask = mask | (dir ? FAN_DIR : 0)};
        if (g->flags & REPORT_NAME)
            add_fid(&ev, INFO_DFID_NAME, parent, name);
        else
            add_fid(&ev, (g->flags & REPORT_DIR) ? INFO_DFID : INFO_FID, parent, NULL);
        if (g->flags & REPORT_TARGET) add_fid(&ev, INFO_FID, node, NULL);
        enqueue(g, &ev);
    }
}

void fsnotify_self(struct vfs_inode *node, unsigned mask) {
    if (dnotify_count) dnotify_inode(node, NULL, mask);
    inotify_event(node, NULL, NULL, mask, 0, 0);
    if (!list_empty(&groups)) fan_event(node, NULL, NULL, 0, NULL, mask);
}

/* FAN_RENAME 按旧、新父目录各自的订阅决定携带哪个名称。
 * 任一端显式忽略 RENAME 时，两个独立的 MOVED_* 仍按各自的订阅报告。 */
void fsnotify_move(struct vfs_inode *node, struct vfs_inode *src, const char *old_name,
                   struct vfs_inode *dst, const char *new_name) {
    static uint32_t cookie;
    int dir = is_dir(node);
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        if (!(g->flags & REPORT_NAME)) continue;
        struct interest from = interest(g, src, 0, NULL, FAN_RENAME, dir);
        struct interest to = interest(g, dst, 0, NULL, FAN_RENAME, dir);
        if (!((from.wanted | to.wanted) & FAN_RENAME) ||
            ((from.ignored | to.ignored) & FAN_RENAME)) continue;
        struct fan_event ev = {.mask = FAN_RENAME | (dir ? FAN_DIR : 0)};
        if (from.wanted & FAN_RENAME) add_fid(&ev, INFO_OLD_DFID_NAME, src, old_name);
        if (to.wanted & FAN_RENAME) add_fid(&ev, INFO_NEW_DFID_NAME, dst, new_name);
        if (g->flags & REPORT_TARGET) add_fid(&ev, INFO_FID, node, NULL);
        enqueue(g, &ev);
    }
    if (dnotify_count && src == dst) dnotify_event(src, DN_RENAME);
    if (!++cookie) cookie++;
    fsnotify_dirent(src, node, old_name, FS_MOVED_FROM, cookie);
    fsnotify_dirent(dst, node, new_name, FS_MOVED_TO, cookie);
    fsnotify_self(node, FS_MOVE_SELF);
}

void fsnotify_deleted(struct vfs_inode *node) {
    if (list_empty(&groups) && !inotify_active()) return;
    fsnotify_self(node, FS_DELETE_SELF);
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct fan_mark *m, *tmp;
        list_for_each_entry_safe(m, tmp, &g->marks, link)
            if (!m->scope && m->mount == node->mount_id && m->ino == node->ino) remove_mark(g, m);
    }
}

void fsnotify_unmount(uint32_t id) {
    inotify_unmount(id);
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct fan_mark *m, *tmp;
        list_for_each_entry_safe(m, tmp, &g->marks, link)
            if (m->mount == id) remove_mark(g, m);
    }
}

/* 可驱逐标记以卷号和 inode 号作弱关联。未打开、未映射的磁盘卷 inode
 * 的通知缓存可以独立回收，保留整棵树和数据页，避免丢失内存文件。
 * 任一组持有普通标记或 inotify 监视时，此 inode 的关联仍须保留。 */
static int pinned_mark(const struct vfs_inode *node) {
    if (__atomic_load_n(&node->refs, __ATOMIC_ACQUIRE) || inotify_watched(node)) return 1;
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct fan_mark *m;
        list_for_each_entry(m, &g->marks, link) {
            if (!m->scope && m->ino == node->ino && m->mount == node->mount_id &&
                !(m->flags & MARK_EVICTABLE)) return 1;
        }
    }
    return 0;
}

void fanotify_reclaim(void) {
    struct fan_group *g;
    list_for_each_entry(g, &groups, link) {
        struct fan_mark *m, *tmp;
        list_for_each_entry_safe(m, tmp, &g->marks, link) {
            if (!(m->flags & MARK_EVICTABLE)) continue;
            struct vfs_mount *mnt = vfs_mount_by_id(m->mount);
            if (!mnt || !mnt->loop_image) continue;
            struct vfs_inode *node = vfs_icache_get(m->mount, m->ino);
            if (!node || (node != mnt->root_inode && !pinned_mark(node))) remove_mark(g, m);
        }
    }
}

/* 事件 fd 拥有独立偏移和对真实 inode 的引用，不递归通知。 */
static int event_fd(struct fan_group *g, const struct fan_event *event) {
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    struct vfs_inode *node = event->node;
    file_set_kind(file, FILE_TMPFS);
    file->refs = 1;
    file->flags = g->event_flags & ~02000000U;
    file->nonotify = 1;
    file->path_mount = event->mount;
    kmemcpy(file->path, event->path, kstrlen(event->path) + 1);
    file->vnode = node;
    vfs_inode_get(node);
    file->inode.inode = (uint32_t)node->ino;
    file->inode.mode = node->mode;
    file->inode.size = node->size;
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    entry->flags = !!(g->event_flags & 02000000U);
    entry->file = file;
    return fd;
}

static void release_event(struct fan_group *g, struct fan_event *ev) {
    if (ev->requested) {
        answer_request(ev, FAN_ALLOW);
        return;
    }
    list_del(&ev->link);
    g->count--;
    if (ev == &g->overflow) return;
    if (ev->node) vfs_inode_put(ev->node);
    slab_free(ev);
}

static int64_t fan_read(struct open_file *file, int fd, uint64_t address, uint64_t size) {
    struct fan_group *g = file->priv;
    if (size < sizeof(struct fan_metadata)) return -EINVAL;
    if (!g->count) return notify_wait(file, fd);
    int64_t bytes = 0;
    while (g->count) {
        struct fan_event *ev = list_first_entry(&g->queue, struct fan_event, link);
        int want_pidfd = !!(g->flags & REPORT_PIDFD) && ev != &g->overflow;
        unsigned len = sizeof(struct fan_metadata) + ev->len + want_pidfd * sizeof(struct pidfd_info);
        if (len > size) return bytes ? bytes : -EINVAL;
        int32_t pid = g->unprivileged && ev->pid != current->tgid ? 0 : (int32_t)ev->pid;
        struct fan_metadata meta = {len, 3, 0, sizeof(meta), ev->mask, -1, pid};
        if (ev->node) {
            meta.fd = event_fd(g, ev);
            if (meta.fd < 0) {
                if (ev->requested) answer_request(ev, FAN_DENY);
                return bytes ? bytes : meta.fd;
            }
        }
        struct pidfd_info info = {{INFO_PIDFD, 0, sizeof(info)}, -1};
        if (want_pidfd && pid > 0) {
            int pfd = sys_pidfd_open(pid, 0);
            info.fd = pfd >= 0 ? pfd : pfd == -ESRCH ? -1 : -2;
        }
        uint64_t dest = address + bytes;
        if (copy_user_out(dest, &meta, sizeof(meta)) ||
            (ev->len && copy_user_out(dest + sizeof(meta), ev->records, ev->len)) ||
            (want_pidfd && copy_user_out(dest + sizeof(meta) + ev->len, &info, sizeof(info)))) {
            if (meta.fd >= 0) sys_close(meta.fd);
            if (info.fd >= 0) sys_close(info.fd);
            if (ev->requested) answer_request(ev, FAN_DENY);
            return bytes ? bytes : -EFAULT;
        }
        if (ev->requested) {
            list_del(&ev->link);
            g->count--;
            ev->answer_fd = meta.fd;
            list_add_tail(&ev->link, &g->answers);
        } else release_event(g, ev);
        bytes += len;
        size -= len;
    }
    return bytes;
}

static int64_t fan_write(struct open_file *file, int fd, uint64_t address, uint64_t size) {
    (void)fd;
    struct { int32_t fd; uint32_t response; } reply;
    if (size < sizeof(reply)) return -EINVAL;
    if (copy_user_in(&reply, address, sizeof(reply))) return -EFAULT;
    if (reply.fd < 0 || (reply.response != FAN_ALLOW && reply.response != FAN_DENY)) return -EINVAL;
    struct fan_group *g = file->priv;
    struct fan_event *ev;
    list_for_each_entry(ev, &g->answers, link) {
        if (ev->answer_fd != reply.fd) continue;
        answer_request(ev, reply.response);
        return sizeof(reply);
    }
    return -ENOENT;
}

/* Linux fanotify 的 FIONREAD 按元数据头计数，不计变长信息记录。 */
int32_t fanotify_available(const struct open_file *file) {
    const struct fan_group *g = file->priv;
    return (int32_t)(g->count * sizeof(struct fan_metadata));
}

static uint16_t fan_poll(struct open_file *file, uint16_t events) {
    struct fan_group *g = file->priv;
    return g->count ? events & 0x41U : 0;
}

static void fan_close(struct open_file *file, int last) {
    if (!last) return;
    struct fan_group *g = file->priv;
    list_del(&g->link);
    while (!list_empty(&g->answers))
        answer_request(list_first_entry(&g->answers, struct fan_event, link), FAN_ALLOW);
    while (g->count) release_event(g, list_first_entry(&g->queue, struct fan_event, link));
    struct fan_mark *m, *tmp;
    list_for_each_entry_safe(m, tmp, &g->marks, link) remove_mark(g, m);
    frame_release(g);
}

const struct file_ops fanotify_ops = {
    .read = fan_read, .write = fan_write, .poll = fan_poll, .close = fan_close,
};
