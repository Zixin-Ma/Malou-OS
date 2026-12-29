/* File-owner signals for directory watches and asynchronous pipe I/O.
 * The VFS serializes fd-table changes, watch list access and event delivery. */
#include "syscall_internal.h"

enum { OWNER_TID, OWNER_PID, OWNER_PGRP };
struct owner_ex { int32_t type, pid; };
_Static_assert(sizeof(struct owner_ex) == 8, "struct f_owner_ex ABI");

struct dir_watch {
    struct list_head link;
    struct fd_table *table;
    struct open_file *file;
    int fd;
    unsigned mask;
};

static struct list_head watches = LIST_HEAD_INIT(watches);
static struct slab_cache watch_cache;
unsigned dnotify_count;

static int owner_exists(int32_t id) {
    if (id <= 0) return 0;
    if (proc_task((uint32_t)id) || (uint32_t)id == init_task.tgid) return 1;
    /* A process group can outlive the original group leader. */
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE) continue;
        if (t->tgid == (uint32_t)id || t->pgid == (uint32_t)id) return 1;
    }
    return 0;
}

static void set_owner(struct open_file *file, int type, int pid) {
    file->async.type = type;
    file->async.pid = pid;
    file->async.uid = current->uid;
    file->async.euid = current->euid;
}

static void drop_watch(struct dir_watch *watch) {
    list_del(&watch->link);
    dnotify_count--;
    slab_free(watch);
}

/* The watch borrows the file from its registering fd table. Closing any
 * duplicate in that table drops this watch. A fork owns a different table. */
void dnotify_flush(struct open_file *file) {
    struct dir_watch *w;
    list_for_each_entry(w, &watches, link) {
        if (w->file != file || w->table != current->fd_table) continue;
        drop_watch(w);
        return;
    }
}

static int watch_directory(struct open_file *file, int fd, unsigned mask) {
    if (!(mask & ~DN_MULTISHOT)) {
        dnotify_flush(file);
        return 0;
    }
    if (!file->vnode || (file->vnode->mode & 0170000U) != 0040000U) return -ENOTDIR;
    if (mask & ~(DN_ACCESS | DN_MODIFY | DN_CREATE | DN_DELETE |
                 DN_RENAME | DN_ATTRIB | DN_MULTISHOT)) return -EINVAL;
    struct dir_watch *w;
    list_for_each_entry(w, &watches, link) {
        if (w->file != file || w->table != current->fd_table) continue;
        w->mask |= mask;
        w->fd = fd;
        return 0;
    }
    if (!watch_cache.obj_size) slab_init(&watch_cache, sizeof(struct dir_watch));
    w = slab_alloc(&watch_cache);
    if (!w) return -ENOMEM;
    w->file = file;
    w->table = current->fd_table;
    w->fd = fd;
    w->mask = mask;
    set_owner(file, OWNER_PID, current->tgid);
    list_add_tail(&w->link, &watches);
    dnotify_count++;
    return 0;
}

int64_t fcntl_async(struct open_file *file, int fd, int command, uint64_t arg) {
    struct owner_ex owner;
    switch (command) {
    case 8: /* F_SETOWN */
        owner.pid = (int32_t)arg;
        if (owner.pid == INT32_MIN) return -EINVAL;
        owner.type = owner.pid < 0 ? OWNER_PGRP : OWNER_PID;
        if (owner.pid < 0) owner.pid = -owner.pid;
        break;
    case 15: /* F_SETOWN_EX */
        if (copy_user_in(&owner, arg, sizeof(owner))) return -EFAULT;
        if ((unsigned)owner.type > OWNER_PGRP) return -EINVAL;
        break;
    case 9: /* F_GETOWN */
    case 16: /* F_GETOWN_EX */
        owner.type = file->async.type;
        owner.pid = owner_exists(file->async.pid) ? file->async.pid : 0;
        if (command == 9) return owner.type == OWNER_PGRP ? -owner.pid : owner.pid;
        return copy_user_out(arg, &owner, sizeof(owner));
    case 10: /* F_SETSIG */
        if (arg > 64) return -EINVAL;
        file->async.signo = (unsigned)arg;
        return 0;
    case 11: /* F_GETSIG */
        return file->async.signo;
    case 1026: /* F_NOTIFY */
        return watch_directory(file, fd, (unsigned)arg);
    default:
        return -EINVAL;
    }
    if (owner.pid && !owner_exists(owner.pid)) return -ESRCH;
    set_owner(file, owner.type, owner.pid);
    return 0;
}

static int live(const struct task *t) {
    return t && t->state != TASK_UNUSED && t->state < TASK_ZOMBIE && t->fd_table;
}

/* Prefer an unblocked member for a process-directed signal. */
static struct task *recipient(uint32_t tgid, unsigned sig) {
    struct task *leader = proc_task(tgid);
    struct task *choice = live(leader) ? leader : NULL;
    uint64_t bit = 1UL << (sig - 1);
    if (choice && !(choice->signal_mask & bit)) return choice;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (!live(t) || t->tgid != tgid) continue;
        if (!(t->signal_mask & bit)) return t;
        if (!choice) choice = t;
    }
    return choice;
}

/* For faults, SIGCHLD and SIGSYS, positive si_code values would select
 * another siginfo union member. Linux uses SI_SIGIO in those cases. */
static int poll_code(unsigned sig, enum async_reason reason) {
    switch (sig) {
    case 4: case 5: case 7: case 8: case 11: case 17: case 31: return -5;
    default: return reason;
    }
}

static void send_to(const struct open_file *file, struct task *target,
                    int fd, enum async_reason reason) {
    if (!live(target)) return;
    uint32_t uid = file->async.uid, euid = file->async.euid;
    if (euid && uid != target->uid && uid != target->saved_uid &&
        euid != target->uid && euid != target->saved_uid) return;
    unsigned sig = file->async.signo;
    if (sig) {
        /* LP64 si_band and si_fd occupy offsets 16 and 24. */
        static const unsigned bands[] = { [ASYNC_IN] = 0x41, [ASYNC_OUT] = 0x304,
                                          [ASYNC_MSG] = 0x441 };
        struct pending_siginfo info = { .sigio = 1, .code = poll_code(sig, reason),
                                        .pid = bands[reason], .value = (uint32_t)fd };
        if (!deliver_signal_info(target, sig, info)) return;
    }
    /* Default notification, also used when the realtime queue is full. */
    (void)deliver_signal_info(target, 29, (struct pending_siginfo){ .sigio = 1, .code = 128 });
}

void fasync_send(const struct open_file *file, int fd, enum async_reason reason) {
    uint32_t id = file->async.pid;
    if (!id) return;
    unsigned sig = file->async.signo ? file->async.signo : 29;
    if (file->async.type != OWNER_PGRP) {
        struct task *t = file->async.type == OWNER_TID ? proc_task(id) : recipient(id, sig);
        send_to(file, t, fd, reason);
        return;
    }
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (!live(t) || t->pgid != id || t != recipient(t->tgid, sig)) continue;
        send_to(file, t, fd, reason);
    }
}

void dnotify_event(struct vfs_inode *dir, unsigned mask) {
    if (!dir || !mask) return;
    struct dir_watch *w, *next;
    list_for_each_entry_safe(w, next, &watches, link) {
        if (w->file->vnode != dir || !(w->mask & mask)) continue;
        fasync_send(w->file, w->fd, ASYNC_MSG);
        if (!(w->mask & DN_MULTISHOT)) drop_watch(w);
    }
}
