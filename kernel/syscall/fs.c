/*
 * 文件描述符、路径解析、管道、伪文件与 I/O 多路复用系统调用。
 * fd 表中的 CLOEXEC 与共享 open_file 的偏移/状态分离；打开、关闭、读写
 * 必须经 fd 表解析。目录修改后须失效相应路径缓存。
 */
#include "syscall_internal.h"

static const char passwd_text[] =
    "root:x:0:0:root:/root:/bin/sh\n"
    "daemon:x:1:1:daemon:/usr/sbin:/bin/false\n"
    "bin:x:2:2:bin:/bin:/bin/false\n"
    "nobody:x:65534:65534:nobody:/nonexistent:/bin/false\n";
static const char group_text[] =
    "root:x:0:\n"
    "daemon:x:1:\n"
    "bin:x:2:\n"
    "sys:x:3:\n"
    "adm:x:4:\n"
    "tty:x:5:\n"
    "users:x:100:\n"
    "nobody:x:65534:\n"
    "nogroup:x:65534:\n";
static const char hosts_text[] =
    "127.0.0.1 localhost\n"
    "::1 localhost ip6-localhost ip6-loopback\n";
/* 本地静态名称数据库，仅列常用 IANA 协议号与服务端口。 */
static const char protocols_text[] =
    "ip 0 IP\nicmp 1 ICMP\nigmp 2 IGMP\ntcp 6 TCP\nudp 17 UDP\nipv6 41 IPv6\n"
    "ipv6-icmp 58 IPv6-ICMP icmpv6\nsctp 132 SCTP\nudplite 136 UDPLite\n";
static const char services_text[] =
    "echo 7/tcp\necho 7/udp\ndiscard 9/tcp\ndiscard 9/udp\n"
    "daytime 13/tcp\ndaytime 13/udp\nftp-data 20/tcp\nftp 21/tcp\n"
    "ssh 22/tcp\ntelnet 23/tcp\nsmtp 25/tcp mail\ntime 37/tcp\ntime 37/udp\n"
    "domain 53/tcp dns\ndomain 53/udp dns\nbootps 67/udp\nbootpc 68/udp\n"
    "tftp 69/udp\nhttp 80/tcp www\npop3 110/tcp\nsunrpc 111/tcp\nsunrpc 111/udp\n"
    "ntp 123/udp\nimap 143/tcp\nhttps 443/tcp\nhttps 443/udp\nsyslog 514/udp\n";

/* 独立用户会话只有在自身 EXT4 根没有 etc 入口时才使用默认配置。
 * 在私有 tmpfs 中填好普通文件后一次挂入，不写入磁盘或覆盖已有配置。
 * 挂载按 ID 追踪，用户后来挂入或替换的文件系统不属于此处。 */
uint32_t fs_prepare_etc(const char *root) {
    static const struct { const char *name, *text; } files[] = {
        {"passwd", passwd_text}, {"group", group_text}, {"hosts", hosts_text},
        {"protocols", protocols_text}, {"services", services_text}
    };
    struct vfs_inode *dir = NULL;
    struct ext4_file entry;
    if (vfs_find_mount("/etc", NULL, 0) ||
        vfs_ext4_lookup_path(*root ? root : "/", &dir) ||
        !ext4_lookup_child((uint32_t)dir->ino, "etc", 3, &entry)) return 0;
    struct vfs_mount detached = {0};
    if (vfs_prepare_tmpfs(&detached, 0755)) return 0;
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        struct vfs_inode *inode;
        size_t size = kstrlen(files[i].text);
        if (tmpfs_create(&detached, files[i].name, 0644, &inode) ||
            tmpfs_write(inode, 0, files[i].text, size) != (int)size) goto fail;
    }
    if (vfs_attach_tmpfs(&detached, "/etc")) goto fail;
    return detached.id;
fail:
    tmpfs_destroy_mount(&detached);
    return 0;
}

/* Publish the linked driver inventory as a regular file. Never replace a
 * supplied module tree or claim that loadable objects exist on disk. */
uint32_t fs_prepare_modules(const char *root) {
    static const char builtins[] =
#include "modules.builtin.inc"
        "";
    char path[288];
    size_t len = kstrlen(root);
    if (len + sizeof("/lib") > sizeof(path) ||
        vfs_find_mount("/lib/modules", NULL, 0)) return 0;
    kmemcpy(path, root, len);
    kmemcpy(path + len, "/lib", sizeof("/lib"));
    struct vfs_inode *dir;
    struct ext4_file entry;
    if (vfs_ext4_lookup_path(path, &dir) || (dir->mode & 0170000U) != 0040000U ||
        !ext4_lookup_child((uint32_t)dir->ino, "modules", 7, &entry)) return 0;

    struct vfs_mount tree = {0};
    if (vfs_prepare_tmpfs(&tree, 0755)) return 0;
    struct vfs_inode *manifest;
    if (tmpfs_mkdir(&tree, HAL_LINUX_RELEASE, 0755, NULL) ||
        tmpfs_create(&tree, HAL_LINUX_RELEASE "/modules.builtin", 0444, &manifest) ||
        tmpfs_write(manifest, 0, builtins, sizeof(builtins)-1) != (int)sizeof(builtins)-1)
        goto fail;
    tree.readonly = 1;
    if (vfs_attach_tmpfs(&tree, "/lib/modules")) goto fail;
    return tree.id;
fail:
    tmpfs_destroy_mount(&tree);
    return 0;
}

/**
 * file_get_ops() - 选择打开对象的显式操作表或种类默认操作表。
 * @file: 输入只读；仍有效的打开对象，不可为 NULL。
 * Context: fd 操作路径；调用者必须维持打开对象引用；不休眠。
 * Return: 借用的操作表指针，后端无操作表时可为 NULL。
 */
static inline const struct file_ops *file_get_ops(struct open_file *file) {
    return file->ops ? file->ops : file_ops_for_kind(file->kind);
}

static uint16_t watched_file_events(struct task *task, struct open_file *file, uint16_t events) {
    if (file->kind == FILE_SIGNALFD)
        return (task->signal_pending & file->signalfd_mask) ? events & 0x41U : 0;
    const struct file_ops *ops = file_get_ops(file);
    return ops && ops->poll ? ops->poll(file, events) : 0;
}

/**
 * fd_poll_events() - 查询任务 fd 对请求事件的当前就绪状态。
 * @task: 输入只读；仍有效任务，不可为 NULL。
 * @fd: 输入只读；目标描述符，负值被忽略。
 * @events: 输入只读；POLL* 请求位掩码。
 * Context: poll/epoll 扫描路径；调用者必须维持 fd 表稳定；后端 poll 不阻塞。
 * Return: 就绪事件位掩码；无效非负 fd 返回 POLLNVAL。
 */
static uint16_t fd_poll_events(struct task *task, int fd, uint16_t events) {
    if (fd < 0) return 0;
    struct open_file *file = fd_io_file(task->fd_table, fd);
    if (!file) return 0x20; /* POLLNVAL */
    return watched_file_events(task, file, events);
}

/**
 * poll_task() - 扫描用户 pollfd 数组并写回各项 revents。
 * @task: 输入输出；持有目标 mm 与 fd 表的有效任务。
 * @address: 输入输出；用户 pollfd 数组虚拟地址。
 * @count: 输入只读；数组项数，单项按 8 字节解释。
 * Context: 当前任务或唤醒扫描路径；调用者必须保证 task->mm 有效；用户拷贝可缺页。
 * Return: 就绪项数；用户地址错误返回 -EFAULT。
 */
static int64_t poll_task(struct task *task, uint64_t address, uint64_t count) {
    int64_t ready = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t at = address + i * 8;
        uint8_t record[8];
        if (copy_mm_in(task->mm, record, at, sizeof(record))) return -14;
        int fd = *(int32_t *)record;
        uint16_t events = *(uint16_t *)(record + 4);
        uint16_t revents = fd_poll_events(task, fd, events);
        if (copy_mm_out(task->mm, at + 6, &revents, sizeof(revents))) return -14;
        if (revents) ready++;
    }
    return ready;
}

/**
 * select_task() - 扫描三个 fd_set 并在有就绪项时写回结果。
 * @task: 输入输出；持有目标 mm 与 fd 表的有效任务。
 * @nfds: 输入只读；扫描 fd 上界，范围为 0..1024。
 * @r_addr: 输入输出；读集合用户地址，零表示不参与。
 * @w_addr: 输入输出；写集合用户地址，零表示不参与。
 * @e_addr: 输入输出；异常集合用户地址，零表示不参与。
 * Context: select 或唤醒路径；调用者必须保证 mm/fd 表有效；用户拷贝可缺页。
 * Return: 就绪位数；无效上界、fd 或用户地址返回负 errno。
 */
static int64_t select_task(struct task *task, int nfds, uint64_t r_addr,
                           uint64_t w_addr, uint64_t e_addr) {
    if (nfds < 0 || nfds > 1024) return -22;
    size_t bytes = (size_t)((nfds + 63) / 64) * 8;
    uint8_t r_in[128], w_in[128], e_in[128], r_out[128], w_out[128], e_out[128];
    kmemset(r_in, 0, sizeof(r_in)); kmemset(w_in, 0, sizeof(w_in)); kmemset(e_in, 0, sizeof(e_in));
    kmemset(r_out, 0, sizeof(r_out)); kmemset(w_out, 0, sizeof(w_out)); kmemset(e_out, 0, sizeof(e_out));
    if (bytes) {
        if (r_addr && copy_mm_in(task->mm, r_in, r_addr, bytes)) return -14;
        if (w_addr && copy_mm_in(task->mm, w_in, w_addr, bytes)) return -14;
        if (e_addr && copy_mm_in(task->mm, e_in, e_addr, bytes)) return -14;
    }
    int64_t ready = 0;
    for (int fd = 0; fd < nfds; fd++) {
        uint8_t bit = (uint8_t)(1U << (fd & 7));
        int want_r = r_addr && (r_in[fd >> 3] & bit);
        int want_w = w_addr && (w_in[fd >> 3] & bit);
        int want_e = e_addr && (e_in[fd >> 3] & bit);
        if (!want_r && !want_w && !want_e) continue;
        if (!fd_io_file(task->fd_table, fd)) return -9; /* EBADF */
        uint16_t ev = (uint16_t)((want_r ? 1 : 0) | (want_w ? 4 : 0));
        uint16_t rev = fd_poll_events(task, fd, ev);
        if (want_r && (rev & (1 | 0x10 | 8))) { r_out[fd >> 3] |= bit; ready++; }
        if (want_w && (rev & (4 | 8))) { w_out[fd >> 3] |= bit; ready++; }
        if (want_e && (rev & 2)) { e_out[fd >> 3] |= bit; ready++; }
    }
    if (ready && bytes) {
        if (r_addr && copy_mm_out(task->mm, r_addr, r_out, bytes)) return -14;
        if (w_addr && copy_mm_out(task->mm, w_addr, w_out, bytes)) return -14;
        if (e_addr && copy_mm_out(task->mm, e_addr, e_out, bytes)) return -14;
    }
    return ready;
}

#define EPOLL_MAX_ENTRIES 64U
/**
 * struct epoll_entry - epoll 监视表中的一个 fd 注册。
 * @used: 非零表示该槽有效。
 * @fd: 被监视的描述符编号。
 * @file: 注册时的打开对象借用指针，用于识别 fd 复用。
 * @events: 关注的 EPOLL* 位掩码。
 * @data: 原样回传给用户的 64 位标签。
 *
 * 实例对象持有表项；扫描及修改须由调用者串行化。
 */
struct epoll_entry {
    struct list_head watcher;
    struct open_file *file;
    uint64_t data;
    int fd;
    uint32_t events, read_seq, write_seq;
    uint16_t delivered;
    uint8_t used, disabled;
};
/**
 * struct epoll_instance - 一个 epoll 打开对象的固定容量监视表。
 * @entries: 最多 EPOLL_MAX_ENTRIES 个注册槽，未用槽的 used 为零。
 *
 * 实例由打开对象的私有状态持有，关闭最后引用时释放。
 */
struct epoll_instance {
    struct epoll_entry entries[EPOLL_MAX_ENTRIES];
    unsigned cursor;
};
_Static_assert(sizeof(struct epoll_instance) <= HAL_PAGE_SIZE, "epoll table fits one page");

static void epoll_detach(struct epoll_entry *entry) {
    list_del(&entry->watcher);
    entry->used = 0;
    entry->file = NULL;
}

/* Registrations belong to (open description, fd). A dup or a fork can
 * keep the description alive after the registering fd has been closed. */
static void epoll_forget(struct open_file *file) {
    while (list_linked(&file->epoll_watchers))
        epoll_detach(list_first_entry(&file->epoll_watchers, struct epoll_entry, watcher));
}
/**
 * struct eventfd_state - eventfd 打开对象的共享计数器。
 * @count: 待消费的 64 位计数值。
 * @semaphore: 非零时每次读取只消费一个单位。
 *
 * 状态随打开对象共享，读写与唤醒须由调用者串行化。
 */
struct eventfd_state {
    uint64_t count;
    int semaphore;
    uint32_t read_seq, write_seq;
    struct wait_queue_head readers, writers;
};
/**
 * struct timerfd_state - timerfd 的时钟与下次到期状态。
 * @clockid: 创建时选择的受支持时钟编号。
 * @expire_ticks: 下次绝对到期值，单位为硬件 tick；零表示未设置。
 * @interval_ticks: 周期长度，单位为硬件 tick；零表示一次性定时器。
 *
 * 状态随打开对象共享，修改须与定时器扫描串行化。
 */
struct timerfd_state {
    int clockid;
    uint64_t expire_ticks;
    uint64_t interval_ticks;
    struct wait_queue_head readers;
    struct list_head timer_node;
};

/* 打开对象持有计时器，dup/fork 共用同一节点。调度器与 fd 操作串行化。
 * 到期只通知一次，保留原始期限供 read 计算累计次数，读取周期计时器后再入队。 */
static struct list_head timerfd_timers = LIST_HEAD_INIT(timerfd_timers);

static void timerfd_schedule(struct timerfd_state *st) {
    list_del(&st->timer_node);
    if (!st->expire_ticks) return;
    advance_scheduler_timer(st->expire_ticks);
    struct timerfd_state *other;
    list_for_each_entry(other, &timerfd_timers, timer_node) {
        if (other->expire_ticks > st->expire_ticks) {
            list_add_before(&st->timer_node, &other->timer_node);
            return;
        }
    }
    list_add_tail(&st->timer_node, &timerfd_timers);
}

/**
 * epoll_task() - 扫描注册项并序列化当前就绪事件。
 * @task: 输入输出；目标任务，须持有有效 mm 与 fd 表。
 * @epfd: 输入只读；epoll 实例描述符。
 * @events_addr: 输出；用户态 epoll_event 数组地址。
 * @maxevents: 输入只读；调用者允许写出的最大事件数。
 *
 * 注册项随最后一个打开对象引用关闭而删除；ERR/HUP 不受请求掩码屏蔽。
 * Context: 当前任务或唤醒路径；调用者必须串行化注册表与 fd 状态；用户拷贝可缺页。
 * Return: 已写事件数；无效 epfd 返回 -EBADF，首项写出失败返回 -EFAULT。
 */
static int64_t epoll_task(struct task *task, int epfd, uint64_t events_addr, int maxevents) {
    struct open_file *epfile = fd_file_get(task->fd_table, epfd);
    if (!epfile || epfile->kind != FILE_EPOLL || !epfile->priv) return -EBADF;
    struct epoll_instance *inst = (struct epoll_instance *)epfile->priv;
    int ready = 0;
    unsigned first = inst->cursor;
    for (unsigned step = 0; step < EPOLL_MAX_ENTRIES && ready < maxevents; step++) {
        unsigned i = (first + step) % EPOLL_MAX_ENTRIES;
        struct epoll_entry *en = &inst->entries[i];
        if (!en->used || en->disabled) continue;
        struct open_file *tf = en->file;
        uint16_t rev = watched_file_events(task, tf, (uint16_t)(en->events & 0x3fffU));
        uint32_t mask = (uint32_t)rev & (en->events | 0x18U);
        uint32_t rseq = 0, wseq = 0;
        if (en->events & (1U << 31)) { /* EPOLLET */
            if (tf->kind == FILE_PIPE_READ) rseq = tf->pipe->read_seq;
            if (tf->kind == FILE_PIPE_WRITE) wseq = tf->pipe->write_seq;
            if (tf->kind == FILE_EVENTFD) {
                struct eventfd_state *st = tf->priv;
                rseq = st->read_seq;
                wseq = st->write_seq;
            }
            en->delivered &= mask;
            if (en->read_seq != rseq) en->delivered &= ~0x41U;
            if (en->write_seq != wseq) en->delivered &= ~0x104U;
            if (!(mask & ~en->delivered)) continue;
        }
        if (!mask) continue;
        /* Linux epoll_event 在 RV64/LA64 上为 16 字节（uint32 events + pad4 + uint64 data） */
        struct { uint32_t events; uint32_t pad; uint64_t data; } ev;
        ev.events = mask;
        ev.pad = 0;
        ev.data = en->data;
        if (copy_mm_out(task->mm, events_addr + (uint64_t)ready * sizeof(ev), &ev, sizeof(ev)))
            return ready ? ready : -EFAULT;
        en->delivered = (uint16_t)mask;
        en->read_seq = rseq;
        en->write_seq = wseq;
        if (en->events & (1U << 30)) en->disabled = 1; /* EPOLLONESHOT */
        inst->cursor = (i + 1U) % EPOLL_MAX_ENTRIES;
        ready++;
    }
    return ready;
}

static struct wait_queue_head poll_wq = { LIST_HEAD_INIT(poll_wq.head) };

/**
 * poll_wq_reset() - 清空全局 poll 等待队列头。
 * Context: 等待系统初始化或会话重置路径；调用者必须先移除所有等待项。
 */
void poll_wq_reset(void) {
    wq_init(&poll_wq);
    while (!list_empty(&timerfd_timers)) list_del(timerfd_timers.next);
}

/* 没有普通 I/O 时也必须让无限期的 poll/select/epoll 被 timerfd 唤醒。 */
uint64_t timerfd_tick(uint64_t now) {
    int expired = 0;
    uint64_t next = UINT64_MAX;
    while (!list_empty(&timerfd_timers)) {
        struct timerfd_state *st = list_first_entry(&timerfd_timers, struct timerfd_state, timer_node);
        if (st->expire_ticks > now) {
            next = st->expire_ticks;
            break;
        }
        list_del(&st->timer_node);
        wq_wake_all(&st->readers);
        expired = 1;
    }
    if (expired) wake_pollers();
    return next;
}

/**
 * wake_pollers() - 重新扫描已登记的 poll/select/epoll 等待者。
 *
 * 仅对条件已满足的任务写入系统调用结果并唤醒；无效或不再睡眠的项摘除。
 * Context: I/O 状态改变后的调度路径；调用者必须串行化等待队列和任务 mm 生命周期。
 */
void wake_pollers(void) {
    if (wq_empty(&poll_wq)) return;
    struct wait_queue_entry *e, *tmp;
    list_for_each_entry_safe(e, tmp, &poll_wq.head, node) {
        struct task *task = e->task;
        if (!task || task->state != TASK_SLEEPING) {
            list_del(&e->node);
            continue;
        }
        if (task->wait_reason == WAIT_POLL) {
            int64_t ready = poll_task(task, task->wait.poll.address, task->wait.poll.count);
            if (!ready) continue;
            hal_tf_set_ret(task->frame, (uint64_t)ready);
            task_wake(task);
        } else if (task->wait_reason == WAIT_SELECT) {
            int64_t ready = select_task(task, task->wait.select.nfds, task->wait.select.r,
                                        task->wait.select.w, task->wait.select.e);
            if (!ready) continue;
            hal_tf_set_ret(task->frame, (uint64_t)ready);
            task_wake(task);
        } else if (task->wait_reason == WAIT_EPOLL) {
            int64_t ready = epoll_task(task, task->wait.epoll.epfd,
                                       task->wait.epoll.events_addr,
                                       task->wait.epoll.maxevents);
            if (!ready) continue;
            hal_tf_set_ret(task->frame, (uint64_t)ready);
            task_wake(task);
        }
    }
}


/**
 * sys_pselect6() - 按读、写、异常集合等待 fd 就绪。
 * @nfds: 输入只读；扫描 fd 上界，范围为 0..1024。
 * @r_addr: 输入输出；读集合用户地址，零表示不用。
 * @w_addr: 输入输出；写集合用户地址，零表示不用。
 * @e_addr: 输入输出；异常集合用户地址，零表示不用。
 * @timeout: 输入只读；用户 timespec 地址，零表示无限等待。
 * @sigmask: 输入只读；等待期间使用的临时信号掩码地址，零表示保持不变。
 * Context: 可阻塞的系统调用路径；无就绪项时登记 poll_wq 并使当前任务睡眠。
 * Return: 立即就绪时返回就绪位数，超时返回 0；参数或地址错误返回负 errno。
 */
int64_t sys_pselect6(int nfds, uint64_t r_addr, uint64_t w_addr,
                            uint64_t e_addr, uint64_t timeout, uint64_t sigmask) {
    (void)sigmask;
    if (nfds < 0 || nfds > 1024) return -EINVAL;
    int64_t spec[2];
    if (timeout) {
        if (copy_user_in(spec, timeout, sizeof(spec))) return -EFAULT;
        if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L) return -EINVAL;
    }
    int64_t ready = select_task(current, nfds, r_addr, w_addr, e_addr);
    if (ready != 0) return ready;
    uint64_t deadline = 0;
    if (timeout) {
        if (!spec[0] && !spec[1]) {
            /* 零超时：清空用户态 fd_set 后返回 0 */
            size_t bytes = (size_t)((nfds + 63) / 64) * 8;
            uint8_t zero[128];
            kmemset(zero, 0, sizeof(zero));
            if (bytes) {
                if (r_addr && copy_user_out(r_addr, zero, bytes)) return -EFAULT;
                if (w_addr && copy_user_out(w_addr, zero, bytes)) return -EFAULT;
                if (e_addr && copy_user_out(e_addr, zero, bytes)) return -EFAULT;
            }
            return 0;
        }
        uint64_t freq = hal_timer_freq();
        if (!freq) return -EINVAL;
        uint64_t ticks = (uint64_t)spec[0] * freq +
                         ((uint64_t)spec[1] * freq + 999999999UL) / 1000000000UL;
        deadline = read_time_ticks() + (ticks ? ticks : 1);
    }
    current->wait.select.nfds = nfds ? nfds : 1;
    current->wait.select.r = nfds ? r_addr : 0;
    current->wait.select.w = nfds ? w_addr : 0;
    current->wait.select.e = nfds ? e_addr : 0;
    wq_add(&poll_wq, &current->wq_entry, current);
    task_sleep(current, WAIT_SELECT, deadline);
    return 0;
}

/**
 * sys_ppoll() - 扫描 pollfd 数组并等待请求事件。
 * @address: 输入输出；用户 pollfd 数组地址。
 * @count: 输入只读；数组项数，最多 128。
 * @timeout: 输入只读；用户 timespec 地址，零表示无限等待。
 * @sigmask: 输入只读；用户信号掩码地址，当前实现未使用。
 * @sigsetsize: 输入只读；有 @sigmask 时必须为 8 字节。
 *
 * 零描述符且无期限也会睡眠，以覆盖 libc 的 pause 用法。
 * Context: 可阻塞的系统调用路径；调用者须维持当前任务 mm 与 fd 表。
 * Return: 就绪项数或超时零值；参数和用户地址错误返回负 errno。
 */
int64_t sys_ppoll(uint64_t address, uint64_t count, uint64_t timeout,
                         uint64_t sigmask, uint64_t sigsetsize) {
    uint64_t mask = 0;
    if ((sigmask && sigsetsize != sizeof(mask)) || count > 128) return -EINVAL;
    if (sigmask && copy_user_in(&mask, sigmask, sizeof(mask))) return -EFAULT;
    if (count > (UINT64_MAX - address) / 8) return -EFAULT;
    int64_t spec[2];
    uint64_t deadline = 0;
    if (timeout) {
        if (copy_user_in(spec, timeout, sizeof(spec))) return -EFAULT;
        if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L) return -EINVAL;
    }
    int64_t ready = poll_task(current, address, count);
    if (ready) return ready;
    if (timeout) {
        if (!spec[0] && !spec[1]) return 0;
        uint64_t freq = hal_timer_freq();
        if (freq) {
            uint64_t ticks = (uint64_t)spec[0] * freq +
                             ((uint64_t)spec[1] * freq + 999999999UL) / 1000000000UL;
            deadline = read_time_ticks() + (ticks ? ticks : 1);
        }
    }
    if (sigmask) install_wait_sigmask(mask);
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    /* 无描述符和期限时也等待信号，musl pause() 使用这一入口。 */
    current->wait.poll.address = address;
    current->wait.poll.count = count;
    wq_add(&poll_wq, &current->wq_entry, current);
    task_sleep(current, WAIT_POLL, deadline);
    return 0;
}

enum {
    RESOLVE_NO_XDEV = 1, RESOLVE_NO_MAGICLINKS = 2, RESOLVE_NO_SYMLINKS = 4,
    RESOLVE_BENEATH = 8, RESOLVE_IN_ROOT = 16, RESOLVE_CACHED = 32
};

/* proc、sys 和 dev 路由不一定有显式挂载项。逐组件检查，避免先规约
 * ".." 再检查终点时漏掉一次跨挂载。 */
static int virtual_tree(const char *path) {
    size_t len = kstrlen(path);
    if (len >= 5 && !kmemcmp(path, "/proc", 5) && (!path[5] || path[5] == '/')) return 1;
    if (len >= 4 && (!path[4] || path[4] == '/')) {
        if (!kmemcmp(path, "/sys", 4)) return 2;
        if (!kmemcmp(path, "/dev", 4)) return 3;
    }
    return 0;
}

static int check_open_component(const char *base, const char *logical, unsigned resolve,
                                int keep_link) {
    char rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, rel, sizeof(rel));
    if (resolve & RESOLVE_NO_XDEV) {
        char start_rel[256];
        if (virtual_tree(base) != virtual_tree(logical) ||
            vfs_find_mount(base, start_rel, sizeof(start_rel)) != mnt) return -EXDEV;
    }
    if (keep_link) return 0;
    if (!kstrcmp(logical, "/proc/self/exe") ||
        (kstrlen(logical) > 14 && !kmemcmp(logical, "/proc/self/fd/", 14))) {
        if (resolve & (RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS |
                       RESOLVE_BENEATH | RESOLVE_IN_ROOT)) return -ELOOP;
        if (resolve & RESOLVE_NO_XDEV) return -EXDEV;
    }
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        struct vfs_inode *node;
        if (!tmpfs_lookup(mnt, rel, &node) && (node->mode & 0170000) == 0120000) {
            if (resolve & RESOLVE_NO_SYMLINKS) return -ELOOP;
            /* 暂不对重定向后的目标作受限遍历，不允许经未检查的链接逃逸。 */
            return -EAGAIN;
        }
    } else if (!mnt && !virtual_tree(logical) && logical[1]) {
        /* 只查看本分量，不能用已经跟随过末级链接的 open_path 判定。 */
        size_t n = kstrlen(logical), prefix = kstrlen(current->root_prefix);
        size_t split = n;
        while (split && logical[split - 1] != '/') split--;
        char parent[288];
        if (prefix + split >= sizeof(parent)) return -ENAMETOOLONG;
        kmemcpy(parent, current->root_prefix, prefix);
        kmemcpy(parent + prefix, logical, split);
        parent[prefix + split] = 0;
        struct ext4_file dir, entry;
        if (!ext4_open_path(parent, &dir) &&
            !ext4_lookup_child(dir.inode, logical + split, n - split, &entry) &&
            (entry.mode & 0170000) == 0120000)
            return resolve & RESOLVE_NO_SYMLINKS ? -ELOOP : -EAGAIN;
    }
    return 0;
}

enum { WALK_UNMOUNT = 2 };
static int directory_access(const struct vfs_inode *dir, unsigned want);

/**
 * walk_path() - 规范化任务路径并加上根目录前缀。
 * @dirfd: 输入参数，相对路径基准描述符；-100 表示当前工作目录。
 * @path: 输入参数，NUL 结尾路径；不得为 NULL 或空串。
 * @logical: 输出参数，至少 256 字节的逻辑路径缓冲区。
 * @physical: 输出参数，至少 288 字节的物理路径缓冲区。
 *
 * 逐段折叠重复斜杠、点与双点；不在本函数中跟随符号链接。
 * Context: 当前任务的路径解析上下文；不休眠；
 * 调用者必须稳定 fs_context、dirfd 及相关打开文件。
 * Return: 成功返回 0；空路径、描述符、目录或长度错误返回负 errno。
 */
static int walk_path(int dirfd, const char *path, char *logical, char *physical,
                     unsigned resolve, unsigned flags, int follow, char **expanded) {
    unsigned links = 0;
    if (!path[0]) return -2;
    if ((resolve & RESOLVE_BENEATH) && path[0] == '/') return -EXDEV;
    int relative = path[0] != '/' || (resolve & RESOLVE_IN_ROOT);
    const char *base = current->cwd;
    if (relative && dirfd != -100) {
        struct open_file *dir = fd_file_get(current->fd_table, dirfd);
        if (!dir) return -9;
        if ((dir->kind != FILE_EXT4 && dir->kind != FILE_TMPFS && dir->kind != FILE_FAT_DIR &&
             dir->kind != FILE_SYS_LOOP) ||
            (dir->inode.mode & 0xf000) != 0x4000) return -20;
        base = dir->path;
    }
    const char *jail = current->fs->jail;
    size_t jail_len = kstrlen(jail);
    if (!relative) base = jail_len ? jail : "/";
    size_t n = kstrlen(base);
    if (n >= 256) return -ENAMETOOLONG;
    kmemcpy(logical, base, n);
    size_t floor = n;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        const char *begin = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - begin);
        if (!len || (len == 1 && begin[0] == '.')) continue;
        if (len == 2 && begin[0] == '.' && begin[1] == '.') {
            if (n <= floor && (resolve & RESOLVE_BENEATH)) return -EXDEV;
            if (n <= floor && (resolve & RESOLVE_IN_ROOT)) continue;
            if (jail_len && n == jail_len && !kmemcmp(logical, jail, n)) continue;
            while (n > 1 && logical[n - 1] != '/') n--;
            if (n > 1) n--;
            if (resolve & RESOLVE_NO_XDEV) {
                logical[n] = 0;
                int err = check_open_component(base, n ? logical : "/", resolve, 0);
                if (err) return err;
            }
            continue;
        }
        size_t parent_len = n;
        if (n == 0) logical[n++] = '/';
        else if (n > 1) {
            if (n >= 255) return -36;
            logical[n++] = '/';
        }
        if (len > 255 - n) return -36;
        kmemcpy(logical + n, begin, len);
        n += len;
        if (resolve) {
            logical[n] = 0;
            int keep_link = !*p && (flags & O_PATH) && (flags & 0400000U);
            int err = check_open_component(base, logical, resolve, keep_link);
            if (err) return err;
        } else if (*p || follow) {
            logical[n] = 0;
            char rel[256];
            struct vfs_mount *mnt = follow == WALK_UNMOUNT && !*p ?
                vfs_umount_target(logical, rel, sizeof(rel)) :
                vfs_find_mount(logical, rel, sizeof(rel));
            if (!mnt || mnt->fs_type != VFS_FS_TMPFS) continue;
            struct vfs_inode *node;
            int err = tmpfs_lookup(mnt, rel, &node);
            if (err) {
                if (*p && err != -ENOENT) return err;
                continue;
            }
            if ((node->mode & 0170000U) != 0120000U) {
                if (*p && (node->mode & 0170000U) != 0040000U) return -ENOTDIR;
                if (*p && p[1] && (err = directory_access(node, 1))) return err;
                continue;
            }
            if ((mnt->attrs & VFS_NOSYMFOLLOW) || ++links > 40) return -ELOOP;
            /* Splice the link text BEFORE interpreting any .. in the suffix.
             * Keep the old buffer alive until the new suffix has been copied. */
            size_t remain = kstrlen(p);
            if (node->size >= HAL_PAGE_SIZE || remain >= HAL_PAGE_SIZE - node->size)
                return -ENAMETOOLONG;
            char *buf = frame_alloc();
            if (!buf) return -ENOMEM;
            int got = tmpfs_read(node, 0, buf, node->size);
            if (got <= 0) {
                frame_release(buf);
                return got ? got : -ENOENT;
            }
            kmemcpy(buf + got, p, remain + 1);
            if (*expanded) frame_release(*expanded);
            p = *expanded = buf;
            if (p[0] == '/') {
                n = jail_len ? jail_len : 1;
                kmemcpy(logical, jail_len ? jail : "/", n);
            } else {
                n = parent_len;
            }
        }
    }
    if (!n) logical[n++] = '/';
    logical[n] = 0;
    size_t root = kstrlen(current->root_prefix);
    if (root + n >= 288) return -36;
    kmemcpy(physical, current->root_prefix, root);
    kmemcpy(physical + root, logical, n + 1);
    return 0;
}

static int resolve_path_how(int dirfd, const char *path, char *logical, char *physical,
                            unsigned resolve, unsigned flags, int follow) {
    char *expanded = NULL;
    int err = walk_path(dirfd, path, logical, physical, resolve, flags, follow, &expanded);
    if (expanded) frame_release(expanded);
    return err;
}

int resolve_path(int dirfd, const char *path, char *logical, char *physical) {
    return resolve_path_how(dirfd, path, logical, physical, 0, 0, 0);
}

/* User names may span PATH_MAX bytes even when the resolved VFS name fits
 * its smaller cache slot. Never resolve a constrained openat2 in two passes. */
static int copy_path_at(int dirfd, uint64_t address, char path[256]) {
    int err = copy_user_string(address, path, 256);
    if (err != -ENAMETOOLONG) return err;
    char *raw = frame_alloc();
    if (!raw) return -ENOMEM;
    err = copy_user_string(address, raw, HAL_PAGE_SIZE);
    char logical[256], physical[288];
    if (!err) err = resolve_path(dirfd, raw, logical, physical);
    frame_release(raw);
    if (err) return err;
    const char *jail = current->fs->jail;
    size_t prefix = kstrlen(jail);
    if (prefix && (kstrlen(logical) < prefix || kmemcmp(jail, logical, prefix) ||
        (logical[prefix] && logical[prefix] != '/'))) return -ENAMETOOLONG;
    const char *relative = logical[prefix] ? logical + prefix : "/";
    kmemcpy(path, relative, kstrlen(relative) + 1);
    return 0;
}

#define LOOP_DEV_MAX 8
#define LOOP_PART_MAX 4U
#define LOOP_PART_MAJOR 259U /* Linux BLOCK_EXT_MAJOR */
static uint32_t loop_slots = (1U << LOOP_DEV_MAX) - 1;
#define O_DIRECT 040000U
/* This software block device transfers bytes directly to the backing inode,
 * without a DMA engine or a second data cache. Buffers may be byte-aligned. */
#define LOOP_DMA_MASK 0U
static unsigned loop_logical_size(unsigned idx);
static int loop_sysfs(const char *path, struct ext4_file *stat, char *text);
static int64_t loop_transfer(struct open_file *file, uint64_t addr, uint64_t count,
                             uint64_t offset, int write);

/* 打开对象的设备键保留前八项给整盘。分区仅从显式开启扫描的 loop
 * 后备文件产生；此编号和解析都不涉及启动时探测的 VirtIO 设备。 */
static unsigned loop_disk(unsigned id) { return id % LOOP_DEV_MAX; }
static unsigned loop_part(unsigned id) { return id / LOOP_DEV_MAX; }
static uint64_t loop_rdev(unsigned id) {
    return loop_part(id) ? (LOOP_PART_MAJOR << 8) | (id - LOOP_DEV_MAX) : (7U << 8) | id;
}
static uint64_t loop_size(unsigned id);
static int loop_dirent(const struct open_file *file, uint64_t *cookie, struct ext4_dirent *entry);

static int parse_loop_dev(const char *logical) {
    if (!logical) return -1;
    size_t n = kstrlen(logical);
    const char *suffix;
    if (n >= 10 && !kmemcmp(logical, "/dev/loop", 9)) suffix = logical + 9;
    else if (n >= 16 && !kmemcmp(logical, "/dev/block/loop", 15)) suffix = logical + 15;
    else return -1;
    unsigned idx = *suffix++ - '0';
    if (idx >= LOOP_DEV_MAX || !(loop_slots & (1U << idx))) return -1;
    if (!*suffix) return (int)idx;
    if (*suffix != 'p' || !suffix[1] || suffix[2]) return -1;
    unsigned part = suffix[1] - '0';
    if (!part || part > LOOP_PART_MAX) return -1;
    unsigned id = idx + part * LOOP_DEV_MAX;
    return loop_size(id) ? (int)id : -1;
}

static int is_ipc_sysctl(const char *path) {
    return !kstrcmp(path, "/proc/sys/fs/pipe-max-size") ||
           !kstrcmp(path, "/proc/sys/kernel/domainname") || ipc_proc_writable(path);
}

/**
 * open_pseudo() - 为已识别的 proc、sysctl 或设备路径创建描述符。
 * @kind: 输入只读；路径解析得到的伪文件类别。
 * @logical: 输入只读；NUL 结尾逻辑路径，不可为 NULL。
 * @flags: 输入只读；打开标志位掩码，写入权限受类别和有效 UID 限制。
 *
 * 描述符分配失败时不发布未完成的打开对象；权限在分配前检查。
 * Context: 当前任务的 open 路径；不可休眠；调用者须串行化 fd 表与伪文件状态。
 * Return: 成功返回非负 fd；权限、容量或资源失败返回负 errno。
 */
static int64_t open_pseudo(enum file_kind kind, const char *logical, unsigned flags) {
    if ((kind == FILE_DEV_LOOP || kind == FILE_DEV_LOOP_CTL) && !(flags & O_PATH)) {
        int mode = (flags & 3U) == 0 ? 4 : (flags & 3U) == 1 ? 2 : 6;
        int err = check_inode_access(0060660, 0, 0, mode, 1);
        if (err) return err;
    }
    int writable_dev = (kind == FILE_DEV_NULL || kind == FILE_DEV_ZERO ||
                        kind == FILE_DEV_LOOP_CTL || kind == FILE_DEV_LOOP);
    int writable_sysctl = (current->euid == 0 &&
        (kind == FILE_PROC_VFS_PRESSURE || kind == FILE_PROC_DROP_CACHES ||
         kind == FILE_PROC_SYSCTL || kind == FILE_PROC_PID_MAX || kind == FILE_PROC_OVERCOMMIT ||
         kind == FILE_PROC_INOTIFY_MAX || kind == FILE_PROC_PIPE_SOFT));
    if ((flags & (0100U | 0200U)) == (0100U | 0200U)) return -EEXIST;
    if ((!writable_dev && !writable_sysctl && (flags & 01000U)) ||
        ((!writable_dev && !writable_sysctl && kind != FILE_DEV_URANDOM) && (flags & 3U))) return -13;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -23;
    file_set_kind(file, kind);
    file->refs = 1;
    file->flags = flags;
    file->inode.mode = kind == FILE_PROC_DIR || kind == FILE_PROC_PID_DIR ||
                       kind == FILE_PROC_PID_FD_DIR || kind == FILE_PROC_PID_TASK_DIR ? 0040555 :
                       kind == FILE_PROC_DROP_CACHES ? 0100200 :
                       kind == FILE_PROC_VFS_PRESSURE || kind == FILE_PROC_INOTIFY_MAX ||
                       kind == FILE_PROC_SYSCTL ? 0100644 :
                       kind == FILE_DEV_LOOP ? 0060660 :
                       kind == FILE_DEV_LOOP_CTL ? 0020660 :
                       kind == FILE_DEV_NULL || kind == FILE_DEV_ZERO || kind == FILE_DEV_RTC ||
                       kind == FILE_DEV_URANDOM ? 0020666 : 0100444;
    file->inode.nlink = 1;
    file->inode.inode = kind == FILE_DEV_NULL ? 3 :
                        kind == FILE_DEV_ZERO ? 5 :
                        kind == FILE_DEV_URANDOM ? 9 :
                        kind == FILE_DEV_RTC ? 135 : 0;
    file->inode.size = kind == FILE_PROC_MOUNTS ? proc_mounts_len : 0;
    kmemcpy(file->path, logical, kstrlen(logical) + 1);
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    return fd;
}

/* 同一份配额供访问检查、proc 读写和实际分配使用。 */
static unsigned *notify_limit(const char *path) {
    static const struct { const char *path; unsigned *value; } entries[] = {
        {"/proc/sys/fs/inotify/max_user_instances", &ino_max_groups},
        {"/proc/sys/fs/inotify/max_user_watches", &ino_max_marks},
        {"/proc/sys/fs/inotify/max_queued_events", &ino_max_events},
        {"/proc/sys/fs/fanotify/max_user_groups", &fan_max_groups},
        {"/proc/sys/fs/fanotify/max_user_marks", &fan_max_marks},
        {"/proc/sys/fs/fanotify/max_queued_events", &fan_max_events},
    };
    if (kmemcmp(path, "/proc/", 6)) return NULL;
    for (unsigned i = 0; i < sizeof(entries) / sizeof(entries[0]); i++)
        if (!kstrcmp(path, entries[i].path)) return entries[i].value;
    return NULL;
}

static char *append_decimal(char *out, uint64_t number) {
    char digits[21]; unsigned n = 0;
    do { digits[n++] = (char)('0' + number % 10); number /= 10; } while (number);
    while (n) *out++ = digits[--n];
    return out;
}
char *append_hex(char *out, uint64_t value) {
    static const char hex[] = "0123456789abcdef";
    char digits[16]; unsigned n = 0;
    do { digits[n++] = hex[value & 15U]; value >>= 4; } while (value);
    while (n) *out++ = digits[--n];
    return out;
}
char *append_text(char *out, const char *value) {
    size_t n = kstrlen(value);
    kmemcpy(out, value, n);
    return out + n;
}

static int make_fdinfo(const struct task *task, const char *path);

static int fdinfo_number(const char *path) {
    const char *p = path + kstrlen(path);
    while (p != path && p[-1] != '/') p--;
    if (!*p) return -1;
    unsigned fd = 0;
    while (*p) {
        if (*p < '0' || *p > '9') return -1;
        fd = fd * 10 + (unsigned)(*p++ - '0');
        if (fd >= FD_MAX) return -1;
    }
    return (int)fd;
}

/**
 * proc_path_kind() - 解析 /proc 路径并识别任务相关伪文件。
 * @path: 输入只读；NUL 结尾绝对路径，不可为 NULL。
 * @pid: 输出；命中任务路径时的目标任务 ID，不可为 NULL。
 *
 * /proc/self 在解析时取当前任务 ID；未知路径仍交给普通文件系统查找。
 * Context: 当前任务路径解析；不可休眠；调用者须保证任务表在读取期间稳定。
 * Return: 已识别路径的 file_kind；不属于本模块时返回 FILE_EXT4。
 */
static enum file_kind proc_path_kind(const char *path, uint32_t *pid) {
    if (kstrlen(path) < 7 || path[0] != '/' || kstrcmp(path, "/proc") == 0 ||
        path[1] != 'p' || path[2] != 'r' || path[3] != 'o' ||
        path[4] != 'c' || path[5] != '/') return FILE_EXT4;
    const char *p = path + 6;
    uint32_t value = 0;
    if (kmemcmp(p, "self", 4) == 0 && (p[4] == 0 || p[4] == '/')) {
        value = current ? current->tid : 1;
        p += 4;
    } else {
        if (*p < '0' || *p > '9') return FILE_EXT4;
        while (*p >= '0' && *p <= '9') {
            if (value > UINT32_MAX / 10) return FILE_EXT4;
            value = value * 10 + (uint32_t)(*p++ - '0');
        }
        if (!proc_task(value) && value != 1) return FILE_EXT4;
    }
    *pid = value;
    if (!*p) return FILE_PROC_PID_DIR;
    if (kstrcmp(p, "/stat") == 0) return FILE_PROC_PID_STAT;
    if (kstrcmp(p, "/ns/mnt") == 0) return FILE_MOUNT_NS;
    if (kstrcmp(p, "/comm") == 0) {
        if (!kstrcmp(path, "/proc/self/comm")) *pid = current->tgid;
        return FILE_PROC_PID_TASK_COMM;
    }
    if (kstrcmp(p, "/status") == 0) return FILE_PROC_PID_STATUS;
    if (kstrcmp(p, "/timerslack_ns") == 0) return FILE_PROC_PID_TIMERSLACK;
    if (kstrcmp(p, "/cmdline") == 0) return FILE_PROC_PID_CMDLINE;
    if (kstrcmp(p, "/statm") == 0) return FILE_PROC_PID_STATM;
    if (kstrcmp(p, "/maps") == 0) return FILE_PROC_PID_MAPS;
    if (kstrcmp(p, "/smaps") == 0) return FILE_PROC_PID_SMAPS;
    if (kstrcmp(p, "/fd") == 0) return FILE_PROC_PID_FD_DIR;
    if (kstrcmp(p, "/task") == 0) return FILE_PROC_PID_TASK_DIR;
    if (kmemcmp(p, "/task/", 6) == 0) {
        const char *q = p + 6;
        uint32_t tid = 0;
        if (*q < '0' || *q > '9') return FILE_EXT4;
        while (*q >= '0' && *q <= '9') {
            if (tid > (UINT32_MAX - (uint32_t)(*q - '0')) / 10) return FILE_EXT4;
            tid = tid * 10 + (uint32_t)(*q++ - '0');
        }
        struct task *group = proc_task(value), *thread = proc_task(tid);
        if (!group || !thread || thread->tgid != group->tgid) return FILE_EXT4;
        *pid = tid;
        if (!*q) return FILE_PROC_PID_DIR;
        if (kstrcmp(q, "/stat") == 0) return FILE_PROC_PID_STAT;
        if (kstrcmp(q, "/status") == 0) return FILE_PROC_PID_STATUS;
        if (kstrcmp(q, "/comm") == 0) return FILE_PROC_PID_TASK_COMM;
        return FILE_EXT4;
    }
    if (kstrlen(p) > 8 && kmemcmp(p, "/fdinfo/", 8) == 0) {
        struct task *target = proc_task(value);
        if (target && fd_file_get(target->fd_table, fdinfo_number(p)))
            return FILE_PROC_PID_FDINFO;
    }
    if (kstrcmp(p, "/mounts") == 0) return FILE_PROC_MOUNTS;
    return FILE_EXT4;
}

static int count_rss(uint64_t va, void *phys, uint64_t flags, void *opaque) {
    (void)va;
    (void)phys;
    (void)flags;
    (*(uint64_t *)opaque)++;
    return 0;
}

/**
 * make_proc_text() - 按伪文件类别生成当前读取所需的 /proc 文本。
 * @kind: 输入只读；任务相关 proc 伪文件类别。
 * @task: 输入只读；目标任务，只有全局项可为 NULL。
 *
 * 结果写入共享 proc_buffer；调用者须在复制到用户空间前阻止并发覆盖。
 * Context: proc 读取路径；不可休眠；调用者须串行化共享缓冲和任务状态。
 * Return: 生成内容长度，单位为字节，不含额外 NUL。
 */
static size_t make_proc_text(enum file_kind kind, const struct task *task) {
    char *p = proc_buffer;
    const char *state = task->state == TASK_ZOMBIE ? "Z (zombie)" :
                        task->state == TASK_DEAD ? "X (dead)" :
                        task->stopped ? "T (stopped)" :
                        task->state == TASK_SLEEPING ? "S (sleeping)" : "R (running)";
    if (kind == FILE_PROC_PID_CMDLINE) {
        p = append_text(p, task->comm); *p++ = 0;
    } else if (kind == FILE_PROC_PID_TASK_COMM) {
        p = append_text(p, task->comm); *p++ = '\n';
    } else if (kind == FILE_PROC_PID_MAPS || kind == FILE_PROC_PID_SMAPS ||
               kind == FILE_PROC_PID_STATM) {
        uint64_t total = 0, shared = 0, text_pages = 0, data_pages = 0;
        struct mm *mm = task->mm;
        for (unsigned i = 0; mm && i < mm->vma_count; ++i) {
            const struct vma *v = &mm->vmas[i];
            uint64_t size = v->end - v->start, rss = 0;
            if (kind != FILE_PROC_PID_MAPS && (v->kind == VMA_FILE || kind == FILE_PROC_PID_SMAPS))
                (void)hal_pt_walk_user(&mm->pt, v->start, v->end, count_rss, &rss);
            if (kind == FILE_PROC_PID_STATM) {
                total += size / HAL_PAGE_SIZE;
                shared += rss;
                if (v->prot & MM_EXEC) text_pages += size / HAL_PAGE_SIZE;
                if (!v->shared && (v->prot & MM_WRITE)) data_pages += size / HAL_PAGE_SIZE;
                continue;
            }
            if ((size_t)(p - proc_buffer) > sizeof(proc_buffer) - 256) break;
            p = append_hex(p, v->start);
            *p++ = '-';
            p = append_hex(p, v->end);
            *p++ = ' ';
            unsigned rwx = (v->user_prot & 0x80U) ? v->user_prot : v->prot;
            *p++ = rwx & 1U ? 'r' : '-';
            *p++ = rwx & 2U ? 'w' : '-';
            *p++ = rwx & 4U ? 'x' : '-';
            *p++ = v->shared ? 's' : 'p';
            *p++ = ' ';
            for (unsigned shift = 28; shift && (v->file_offset >> shift) == 0; shift -= 4) *p++ = '0';
            p = append_hex(p, v->file_offset);
            p = append_text(p, " 00:00 ");
            p = append_decimal(p, v->vnode ? v->vnode->ino : v->kind == VMA_FILE ? v->file.inode : 0);
            *p++ = '\n';
            if (kind != FILE_PROC_PID_SMAPS) continue;
            p = append_text(p, "Size:\t");
            p = append_decimal(p, size >> 10);
            p = append_text(p, " kB\nRss:\t");
            p = append_decimal(p, rss * (HAL_PAGE_SIZE >> 10));
            p = append_text(p, " kB\nLocked:\t");
            p = append_decimal(p, v->policy & VM_LOCKED ? rss * (HAL_PAGE_SIZE >> 10) : 0);
            p = append_text(p, " kB\nVmFlags:");
            if (rwx & 1U) p = append_text(p, " rd");
            if (rwx & 2U) p = append_text(p, " wr");
            if (rwx & 4U) p = append_text(p, " ex");
            if (v->shared) p = append_text(p, " sh");
            if (v->policy & VM_LOCKED) p = append_text(p, " lo");
            if (v->policy & VM_NODUMP) p = append_text(p, " dd");
            if (v->policy & VM_DONTFORK) p = append_text(p, " dc");
            if (v->policy & VM_WIPEONFORK) p = append_text(p, " wf");
            *p++ = '\n';
        }
        if (kind == FILE_PROC_PID_STATM) {
            p = append_decimal(p, total); *p++ = ' ';
            p = append_decimal(p, mm ? mm->resident_pages : 0); *p++ = ' ';
            p = append_decimal(p, shared); *p++ = ' ';
            p = append_decimal(p, text_pages); p = append_text(p, " 0 ");
            p = append_decimal(p, data_pages); p = append_text(p, " 0\n");
        }
    }
    else if (kind == FILE_PROC_PID_TIMERSLACK) {
        p = append_decimal(p, task->timer_slack_ns);
        *p++ = '\n';
    } else if (kind == FILE_PROC_PID_STATUS) {
        uint64_t vm_lck_kb = task->mm ? (task->mm->locked_bytes >> 10) : 0;
        p = append_text(p, "Name:\t"); p = append_text(p, task->comm);
        p = append_text(p, "\nState:\t");
        p = append_text(p, state);
        p = append_text(p, "\nTgid:\t");
        p = append_decimal(p, task->tgid);
        p = append_text(p, "\nPid:\t");
        p = append_decimal(p, task->tid);
        p = append_text(p, "\nPPid:\t"); p = append_decimal(p, task->parent_tgid);
        p = append_text(p, "\nUid:\t"); p = append_decimal(p, task->uid);
        *p++ = '\t'; p = append_decimal(p, task->euid);
        *p++ = '\t'; p = append_decimal(p, task->saved_uid);
        *p++ = '\t'; p = append_decimal(p, task->fsuid);
        p = append_text(p, "\nGid:\t"); p = append_decimal(p, task->gid);
        *p++ = '\t'; p = append_decimal(p, task->egid);
        *p++ = '\t'; p = append_decimal(p, task->saved_gid);
        *p++ = '\t'; p = append_decimal(p, task->fsgid);
        uint64_t vm_bytes = 0, data_bytes = 0;
        if (task->mm) {
            for (unsigned i = 0; i < task->mm->vma_count; ++i) {
                const struct vma *v = &task->mm->vmas[i];
                uint64_t bytes = v->end - v->start;
                vm_bytes += bytes;
                if ((v->prot & MM_WRITE) && !v->shared && !v->is_stack)
                    data_bytes += bytes;
            }
        }
        p = append_text(p, "\nVmSize:\t");
        p = append_decimal(p, vm_bytes >> 10);
        p = append_text(p, " kB\nVmLck:\t");
        p = append_decimal(p, vm_lck_kb);
        p = append_text(p, " kB\nVmHWM:\t");
        p = append_decimal(p, task->mm ? task->mm->peak_resident_pages * (HAL_PAGE_SIZE >> 10) : 0);
        p = append_text(p, " kB\nVmRSS:\t");
        p = append_decimal(p, task->mm ? task->mm->resident_pages * (HAL_PAGE_SIZE >> 10) : 0);
        p = append_text(p, " kB\nVmData:\t");
        p = append_decimal(p, data_bytes >> 10);
        /* No swap backend is present, so all nonresident anonymous
         * pages are unpopulated or discarded, never swapped out. */
        p = append_text(p, " kB\nVmSwap:\t0 kB\nThreads:\t");
        unsigned threads = 0;
        for (unsigned i = 0; i < task_high_water; ++i) {
            struct task *member = task_at(i);
            if (member->tgid == task->tgid && member->state != TASK_UNUSED &&
                member->state != TASK_DEAD) ++threads;
        }
        p = append_decimal(p, threads);
        *p++ = '\n';
        p = append_text(p, "NoNewPrivs:\t");
        p = append_decimal(p, task->no_new_privs);
        *p++ = '\n';
        uint64_t ignored = 0, caught = 0;
        if (task->signal_ctx) {
            for (unsigned i = 0; i < 64; ++i) {
                if (task->signal_actions[i][0] == 1) ignored |= 1UL << i;
                else if (task->signal_actions[i][0]) caught |= 1UL << i;
            }
        }
        const uint64_t masks[] = {
            task->signal_pending, task->signal_mask, ignored, caught,
            task->cap_inh, task->cap_prm, task->cap_eff, task->cap_bounding, task->cap_ambient
        };
        static const char *const names[] = {
            "SigPnd:\t", "SigBlk:\t", "SigIgn:\t", "SigCgt:\t",
            "CapInh:\t", "CapPrm:\t", "CapEff:\t", "CapBnd:\t", "CapAmb:\t"
        };
        for (unsigned i = 0; i < sizeof(masks) / sizeof(*masks); ++i) {
            p = append_text(p, names[i]);
            for (int bit = 60; bit >= 0; bit -= 4)
                *p++ = "0123456789abcdef"[(masks[i] >> bit) & 15];
            *p++ = '\n';
        }
    } else {
        p = append_decimal(p, task->tid);
        p = append_text(p, " ("); p = append_text(p, task->comm);
        p = append_text(p, ") "); *p++ = state[0]; *p++ = ' ';
        p = append_decimal(p, task->parent_tgid);
        *p++ = ' '; p = append_decimal(p, task->pgid);
        *p++ = ' '; p = append_decimal(p, task->sid);
        /* Fields 7..13 are tty_nr through cmajflt. utime and stime
         * follow at 14 and 15 in the same USER_HZ units as times(2). */
        p = append_text(p, " 0 0 0 0 0 0 0 ");
        p = append_decimal(p, to_clock_ticks(task->user_ticks));
        *p++ = ' ';
        p = append_decimal(p, to_clock_ticks(task->kernel_ticks));
        p = append_text(p, " 0 0 20 0 1 0 0 4096 1 0\n");
    }
    return (size_t)(p - proc_buffer);
}

/**
 * make_meminfo() - 用当前页帧统计构造 /proc/meminfo 文本。
 *
 * 结果写入共享 meminfo_buffer；返回长度仅在下一次生成前有效。
 * Context: proc 读取路径；不可休眠；调用者须串行化共享缓冲访问。
 * Return: 生成文本长度，单位为字节。
 */
static size_t make_meminfo(void) {
    uint64_t total, free;
    vm_memory_kib(&total, &free);
    char *p = meminfo_buffer;
    static const char *const names[] = {
        "MemTotal:       ", "MemFree:        ", "MemAvailable:   ",
        "Buffers:        ", "Cached:         ", "SwapTotal:      ", "SwapFree:       "
    };
    uint64_t values[] = {total, free, free, 0, 0, 0, 0};
    for (unsigned i = 0; i < 7; i++) {
        size_t n = kstrlen(names[i]);
        kmemcpy(p, names[i], n); p += n;
        p = append_decimal(p, values[i]);
        *p++ = ' '; *p++ = 'k'; *p++ = 'B'; *p++ = '\n';
    }
    return (size_t)(p - meminfo_buffer);
}

static int in_effective_group(uint32_t gid) {
    return current->fsgid == gid || supplementary_member(gid);
}

static int can_set_file_gid(uint32_t gid) {
    return in_effective_group(gid) ||
           (current->fsuid == 0 && (current->cap_eff & (1UL << 4))); /* CAP_FSETID */
}

static int directory_access(const struct vfs_inode *dir, unsigned want) {
    if ((dir->mode & 0170000U) != 0040000U) return -ENOTDIR;
    if ((want & 2) && (dir->inode_flags & VFS_IMMUTABLE)) return -EPERM;
    unsigned shift = current->fsuid == dir->uid ? 6 : in_effective_group(dir->gid) ? 3 : 0;
    if (((dir->mode >> shift) & want) == want) return 0;
    if (current->fsuid) return -EACCES;
    if (current->cap_eff & (1UL << 1)) return 0; /* CAP_DAC_OVERRIDE */
    if (!(want & 2) && (current->cap_eff & (1UL << 2))) return 0; /* CAP_DAC_READ_SEARCH */
    return -EACCES;
}

int vfs_may_modify_dir(const struct vfs_inode *dir, const struct vfs_inode *victim) {
    int err = directory_access(dir, 3);
    if (err) return err;
    /* Append-only directories allow a new name, never removal/replacement. */
    if (victim && ((dir->inode_flags & VFS_APPEND) || (victim->inode_flags & VFS_PROTECTED)))
        return -EPERM;
    if (victim && (dir->mode & 01000) && current->fsuid != dir->uid &&
        current->fsuid != victim->uid && (current->fsuid || !(current->cap_eff & (1UL << 3))))
        return -EPERM;
    return 0;
}

/**
 * vfs_init_owner() - 在发布目录项前确定新 inode 的所有者和权限。
 * @inode: 新分配的 inode，调用者独占。
 * @parent: 已完成路径查找的父目录。
 * @mode: 带文件类型的原始权限位，组执行权限须在应用 umask 前检查。
 * Context: 创建节点时读取当前任务的凭据，不休眠。
 */
void vfs_init_owner(struct vfs_inode *inode, const struct vfs_inode *parent, uint16_t mode) {
    unsigned type = mode & 0170000U;
    inode->uid = current->fsuid;
    inode->gid = current->fsgid;
    if (parent->mode & 02000U) {
        inode->gid = parent->gid;
        if (type == 0040000U) mode |= 02000U;
        else if ((mode & 02010U) == 02010U && !can_set_file_gid(inode->gid))
            mode &= ~02000U;
    }
    if (type != 0120000U) mode &= ~(current->fs->umask & 0777U);
    inode->mode = mode;
}

static struct vfs_mount *file_mount(const struct open_file *file) {
    return vfs_mount_by_id(file->path_mount ? file->path_mount : file->vnode->mount_id);
}

static int supports_inode_flags(const struct vfs_inode *node, const struct vfs_mount *mnt) {
    unsigned type = node->mode & 0170000U;
    return node->fs_type == VFS_FS_TMPFS && (type == 0100000U || type == 0040000U) &&
           (mnt ? !mnt->format || mnt->format == &ext2_fs : !!(node->seals & VFS_MEMFD));
}

static int inode_owner_or_capable(const struct vfs_inode *node) {
    return current->fsuid == node->uid ||
           (!current->fsuid && (current->cap_eff & (1UL << 3))); /* CAP_FOWNER */
}

static int check_write_flags(const struct vfs_inode *node, unsigned flags) {
    if (node->inode_flags & VFS_IMMUTABLE) return -EPERM;
    if ((node->inode_flags & VFS_APPEND) && !(flags & 02000U)) return -EPERM;
    return 0;
}

/* A waiting zombie may still own an mm but no longer executes its text.
 * Compare the inode rather than a name so hard links cannot bypass this. */
static int executing_file(const struct vfs_inode *node) {
    if (!node || !node->exec_refs) return 0;
    for (unsigned i = 0; i < task_high_water; i++) {
        const struct task *t = task_at(i);
        if (t->state != TASK_UNUSED && t->state < TASK_ZOMBIE && t->mm &&
            t->mm->executable == node) return 1;
    }
    return 0;
}

static int check_open_access(const struct vfs_inode *node, unsigned flags) {
    if (flags & O_PATH) return 0;
    unsigned access = flags & 3U;
    unsigned want = (access == 1U ? 0U : 4U) | (access || (flags & 01000U) ? 2U : 0U);
    unsigned shift = current->fsuid == node->uid ? 6 : in_effective_group(node->gid) ? 3 : 0;
    if (((node->mode >> shift) & want) == want) return 0;
    if (current->cap_eff & (1UL << 1)) return 0;
    if (!(want & 2U) && (current->cap_eff & (1UL << 2))) return 0;
    return -EACCES;
}

static int check_open_flags(const struct vfs_inode *node, unsigned flags) {
    if (!(flags & O_PATH) && (flags & 01003U) && executing_file(node)) return -ETXTBSY;
    if ((flags & 01000000U) && !inode_owner_or_capable(node)) return -EPERM;
    if ((flags & 01000U) && (node->inode_flags & VFS_PROTECTED)) return -EPERM;
    return (flags & 3U) ? check_write_flags(node, flags) : 0;
}


/* /proc/self/fd/N 重新打开匿名文件应取得新的打开对象，保留原 inode 和封印。 */
static int reopen_memfd(const char *number, unsigned flags) {
    unsigned oldfd = 0;
    if (!*number || (*number == '0' && number[1])) return -ENOENT;
    for (; *number; number++) {
        if (*number < '0' || *number > '9') return -ENOENT;
        oldfd = oldfd * 10 + (unsigned)(*number - '0');
        if (oldfd >= FD_MAX) return -ENOENT;
    }
    struct open_file *old = fd_file_get(current->fd_table, (int)oldfd);
    if (!old || old->kind != FILE_TMPFS || !old->vnode ||
        !(old->vnode->seals & VFS_MEMFD)) return -ENOENT;
    if ((flags & 0300U) == 0300U) return -EEXIST;
    if (flags & 0400000U) return -ELOOP;
    if (flags & 0200000U) return -ENOTDIR;
    struct vfs_inode *node = old->vnode;
    int err = check_open_access(node, flags);
    if (!err) err = check_open_flags(node, flags);
    if (err) return err;
    int access = (flags & 3U) == 0 ? 4 : (flags & 3U) == 1 ? 2 : 6;
    if (flags & 01000U) access |= 2;
    if (!(flags & O_PATH) && check_inode_access(node->mode, node->uid, node->gid, access, 1))
        return -EACCES;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    if (flags & 01000U) {
        int err = tmpfs_truncate(node, 0);
        if (err) { file_free(file); return err; }
    }
    file_set_kind(file, FILE_TMPFS);
    file->refs = 1;
    file->flags = flags & ~(0300U | 01000U | 02000000U);
    file->vnode = node;
    vfs_inode_get(node);
    file->inode = old->inode;
    file->inode.size = node->size;
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    entry->flags = !!(flags & 02000000U);
    entry->file = file;
    return fd;
}

/**
 * openat_how() - 解析用户路径并为支持的文件系统或伪文件安装新描述符。
 * @dirfd: 输入只读；相对路径的目录 fd，或 AT_FDCWD；绝对路径忽略它。
 * @path_addr: 输入只读；用户态 NUL 结尾路径地址，不可为 NULL。
 * @flags: 输入只读；O_* 打开与状态标志位掩码。
 * @mode: 输入只读；创建文件时采用的权限位掩码。
 *
 * 路径先解析到逻辑与物理命名空间，再按文件种类分配共享打开对象和 fd。
 * 创建或截断造成名字、内容变化时须按对应路径失效缓存。
 * Context: 系统调用上下文；路径查找与 EXT4 I/O 可等待设备；调用者必须串行化 fd 表和目录修改。
 * Return: 成功返回非负 fd；失败返回具体负 errno，包括 -EFAULT、-ENOENT、-ENOMEM 等。
 */
static int64_t openat_how(int dirfd, uint64_t path_addr, unsigned flags, unsigned mode,
                          unsigned resolve) {
    char path[256], logical[256], physical[288];
    if (flags & O_PATH) flags &= O_PATH | 0200000U | 0400000U | 02000000U;
    int error = resolve ? copy_user_string(path_addr, path, sizeof(path)) :
                        copy_path_at(dirfd, path_addr, path);
    if (error) return error;
    int follow = !(flags & 0400000U) && (flags & 0300U) != 0300U;
    error = resolve_path_how(dirfd, path, logical, physical, resolve, flags, follow);
    if (error) return error;
    if (kstrlen(logical) >= 14 && !kmemcmp(logical, "/proc/self/fd/", 14))
        return reopen_memfd(logical + 14, flags);
    if (kstrcmp(logical, "/proc/self/exe") == 0 && current->exe_path[0]) {
        error = resolve_path(-100, current->exe_path, logical, physical);
        if (error) return error;
    }
    if (busybox_applet_alias(logical)) {
        if (flags & (0100U | 0200U | 01000U)) return -22;
        char alias_logical[256];
        error = resolve_path(-100, "/busybox", alias_logical, physical);
        if (error) return error;
    }
    if (kstrcmp(logical, "/proc/mounts") == 0) return open_pseudo(FILE_PROC_MOUNTS, logical, flags);
    if (kstrcmp(logical, "/proc/filesystems") == 0) return open_pseudo(FILE_PROC_FILESYSTEMS, logical, flags);
    if (kstrcmp(logical, "/proc/config") == 0) return open_pseudo(FILE_PROC_CONFIG, logical, flags);
    if (!kstrcmp(logical, "/proc/sys/vm/vfs_cache_pressure"))
        return open_pseudo(FILE_PROC_VFS_PRESSURE, logical, flags);
    if (!kstrcmp(logical, "/proc/sys/vm/drop_caches")) {
        if (current->euid && !(flags & O_PATH)) return -EACCES;
        return open_pseudo(FILE_PROC_DROP_CACHES, logical, flags);
    }
    if (kstrcmp(logical, "/proc/version") == 0) return open_pseudo(FILE_PROC_VERSION, logical, flags);
    if (kstrcmp(logical, "/proc/meminfo") == 0) return open_pseudo(FILE_PROC_MEMINFO, logical, flags);
    if (kstrcmp(logical, "/proc/cpuinfo") == 0) return open_pseudo(FILE_PROC_CPUINFO, logical, flags);
    if (kstrcmp(logical, "/proc/uptime") == 0) return open_pseudo(FILE_PROC_UPTIME, logical, flags);
    if (kstrcmp(logical, "/proc/sys/kernel/pid_max") == 0) return open_pseudo(FILE_PROC_PID_MAX, logical, flags);
    if (kstrcmp(logical, "/proc/sys/kernel/tainted") == 0) return open_pseudo(FILE_PROC_TAINTED, logical, flags);
    if (is_ipc_sysctl(logical)) return open_pseudo(FILE_PROC_SYSCTL, logical, flags);
    if (kstrcmp(logical, "/proc/sys/fs/pipe-user-pages-soft") == 0) return open_pseudo(FILE_PROC_PIPE_SOFT, logical, flags);
    if (ipc_proc_entry(logical) >= 0) return open_pseudo(FILE_PROC_SYSVIPC, logical, flags);
    if (kstrcmp(logical, "/proc/cmdline") == 0) return open_pseudo(FILE_PROC_CMDLINE, logical, flags);
    if (kstrcmp(logical, "/proc/sys/vm/overcommit_memory") == 0) return open_pseudo(FILE_PROC_OVERCOMMIT, logical, flags);
    if (kstrcmp(logical, "/proc/sys/fs/lease-break-time") == 0) return open_pseudo(FILE_PROC_LEASE, logical, flags);
    if (kstrcmp(logical, "/proc/sys/kernel/core_pattern") == 0) return open_pseudo(FILE_PROC_CORE_PAT, logical, flags);
    if (notify_limit(logical))
        return open_pseudo(FILE_PROC_INOTIFY_MAX, logical, flags);
    struct ext4_file sys_attr;
    if (loop_sysfs(logical, &sys_attr, NULL) >= 0) {
        if ((sys_attr.mode & 0170000U) == 0040000U) {
            if (!(flags & O_PATH) && (flags & 3U)) return -EISDIR;
        } else if (flags & 0200000U) return -ENOTDIR;
        int64_t fd = open_pseudo(FILE_SYS_LOOP, logical, flags);
        if (fd >= 0) fd_file_get(current->fd_table, (int)fd)->inode = sys_attr;
        return fd;
    }
    if (kstrcmp(logical, "/sys/devices/system/cpu/online") == 0 ||
        kstrcmp(logical, "/sys/devices/system/cpu/possible") == 0)
        return open_pseudo(FILE_SYS_CPU_ONLINE, logical, flags);
    if (kstrcmp(logical, "/sys/devices/system/node/has_normal_memory") == 0 ||
        kstrcmp(logical, "/sys/devices/system/node/online") == 0)
        return open_pseudo(FILE_SYS_NODE_MEM, logical, flags);
    if (kstrcmp(logical, "/proc") == 0) return open_pseudo(FILE_PROC_DIR, logical, flags);
    if (kstrcmp(logical, "/dev/null") == 0) return open_pseudo(FILE_DEV_NULL, logical, flags);
    if (kstrcmp(logical, "/dev/zero") == 0) return open_pseudo(FILE_DEV_ZERO, logical, flags);
    if (kstrcmp(logical, "/dev/urandom") == 0 || kstrcmp(logical, "/dev/random") == 0)
        return open_pseudo(FILE_DEV_URANDOM, logical, flags);
    if (kstrcmp(logical, "/dev/misc/rtc") == 0 ||
        kstrcmp(logical, "/dev/rtc0") == 0 || kstrcmp(logical, "/dev/rtc") == 0)
        return open_pseudo(FILE_DEV_RTC, logical, flags);
    if (kstrcmp(logical, "/dev/loop-control") == 0)
        return open_pseudo(FILE_DEV_LOOP_CTL, logical, flags);
    int loop_idx = parse_loop_dev(logical);
    if (loop_idx >= 0) {
        if (flags & 0200000U) return -ENOTDIR;
        int64_t lfd = open_pseudo(FILE_DEV_LOOP, logical, flags);
        if (lfd >= 0) fd_file_get(current->fd_table, (int)lfd)->inode.inode = (uint32_t)loop_idx;
        return lfd;
    }
    uint32_t proc_pid;
    enum file_kind proc_kind = proc_path_kind(logical, &proc_pid);
    if (proc_kind == FILE_MOUNT_NS) {
        struct task *task = proc_task(proc_pid);
        if (!task || task->state >= TASK_ZOMBIE) return -ENOENT;
        if (current->euid && (task->uid != current->euid || !task->dumpable)) return -EACCES;
        int64_t fd = open_pseudo(proc_kind, logical, flags);
        if (fd < 0) return fd;
        mount_ns_get(task->mount_ns);
        fd_file_get(current->fd_table, (int)fd)->inode.inode = task->mount_ns;
        return fd;
    }
    if (proc_kind != FILE_EXT4) {
        int64_t fd = open_pseudo(proc_kind, logical, flags);
        if (fd >= 0) fd_file_get(current->fd_table, (int)fd)->inode.inode = proc_pid;
        return fd;
    }
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        unsigned access = flags & 3U;
        if (access == 3 || (flags & ~(3U | 0100U | 0200U | 01000U | 02000U | 04000U | 010000U | 0100000U | 0200000U | 0400000U | 01000000U | 02000000U | 04000000U | 010000000U))) return -22;
        struct vfs_inode *vnode = NULL;
        int exists = (tmpfs_lookup(mnt, tmp_rel, &vnode) == 0);
        if (!exists) {
            if (!(flags & 0100U)) return -ENOENT;
            if (flags & 0200000U) return -EINVAL;
            if (mnt->readonly) return -EROFS;
            int r = tmpfs_create(mnt, tmp_rel, (uint16_t)mode, &vnode);
            if (r) return r;
        } else if ((flags & (0100U | 0200U)) == (0100U | 0200U) &&
                   !fanotify_created(vnode, mnt->id, logical)) {
            return -EEXIST;
        }
        if ((vnode->mode & 0170000U) == 0120000U && !(flags & O_PATH))
            return -ELOOP;
        if ((flags & 0200000U) && (vnode->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        if (!(flags & O_PATH) && (mnt->attrs & 4) &&
            ((vnode->mode & 0170000U) == 0020000U || (vnode->mode & 0170000U) == 0060000U))
            return -EACCES;
        if ((vnode->mode & 0xf000U) == 0x4000U && (access != 0 || (flags & 01100U))) return -EISDIR;
        if ((vnode->mode & 0xf000U) == 0x1000U && access == 1 && (flags & 04000U)) return -ENXIO;
        if ((access || (flags & 01000U)) && mnt->readonly) return -EROFS;
        if (exists && (error = check_open_access(vnode, flags))) return error;
        error = check_open_flags(vnode, flags);
        if (error) return error;
        if (!(flags & O_PATH)) {
            int perm = fanotify_permission(vnode, mnt->id, logical, FAN_OPEN_PERM, !exists);
            if (perm) return perm;
        }
        if ((flags & 01000U) && (vnode->mode & 0170000U) == 0100000U) {
            int r = tmpfs_truncate(vnode, 0);
            if (r) return r;
        }
        int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
        if (fd < 0) return fd;
        struct open_file *file = file_alloc();
        if (!file) return -ENFILE;
        file_set_kind(file, FILE_TMPFS);
        file->refs = 1;
        file->flags = flags;
        file->path_mount = mnt->id;
        file->vnode = vnode;
        vfs_inode_get(vnode);
        file->inode.inode = (uint32_t)vnode->ino;
        file->inode.mode = vnode->mode;
        file->inode.size = vnode->size;
        file->inode.nlink = vnode->nlink;
        kmemcpy(file->path, logical, kstrlen(logical) + 1);
        struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
        e->file = file;
        e->flags = !!(flags & 02000000U);
        if (!(flags & O_PATH)) {
            notify_file_event(file, 0x20U);
        }
        return fd;
    }
    int fat_path = fat_path_kind(physical);
    if (fat_path == -2) return -2;
    if (fat_path == 1) {
        if ((flags & 3U) || (flags & (0100U | 01000U))) return -21;
        int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
        if (fd < 0) return fd;
        struct open_file *mounted_dir = file_alloc();
        if (!mounted_dir) return -23;
        file_set_kind(mounted_dir, FILE_FAT_DIR);
        mounted_dir->refs = 1;
        mounted_dir->flags = flags;
        mounted_dir->inode.mode = 0040755;
        mounted_dir->inode.inode = 1;
        kmemcpy(mounted_dir->path, logical, kstrlen(logical) + 1);
        struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
        e->file = mounted_dir;
        e->flags = !!(flags & 02000000U);
        fat_root_opened();
        return fd;
    }
    unsigned access = flags & 3U;
    if (access == 3 || (flags & ~(3U | 0100U | 0200U | 01000U | 02000U | 04000U | 010000U | 0100000U | 0200000U | 0400000U | 01000000U | 02000000U | 04000000U | 010000000U))) return -22;
    if ((flags & 01000000U) && current->euid != 0) return -EPERM; /* O_NOATIME */
    struct vfs_inode *vnode = NULL;
    struct ext4_file inode;
    int nofollow = (flags & 0400000U) || (flags & 0300U) == 0300U;
    int exists = !(nofollow ? vfs_ext4_lookup_nofollow(physical, &vnode) :
                             vfs_ext4_lookup_path(physical, &vnode)) && vnode;
    if (!exists) {
        if (!(flags & 0100U)) {
            if (kstrcmp(logical, "/etc/passwd") == 0) return open_pseudo(FILE_ETC_PASSWD, logical, flags);
            if (kstrcmp(logical, "/etc/group") == 0) return open_pseudo(FILE_ETC_GROUP, logical, flags);
            if (kstrcmp(logical, "/etc/hosts") == 0) return open_pseudo(FILE_ETC_HOSTS, logical, flags);
            return -2;
        }
        if (flags & 0200000U) return -22;
        int result = ext4_create_path(physical, mode & ~current->fs->umask, &inode);
        if (result) return result;
        dcache_invalidate_path(physical);
        vnode = vfs_ext4_get_inode(&inode);
        if (!vnode) return -ENOMEM;
    } else {
        if ((flags & (0100U | 0200U)) == (0100U | 0200U)) return -17;
        inode = vnode->ext4;
        inode.size = vnode->size;
    }
    if ((flags & 0400000U) && !(flags & O_PATH) && (inode.mode & 0xf000) == 0xa000) return -ELOOP;
    if ((flags & 0200000U) && (inode.mode & 0xf000) != 0x4000) return -20;
    if ((inode.mode & 0xf000) == 0x4000 && (access != 0 || (flags & 0100U))) return -21;
    if (exists && (error = check_open_access(vnode, flags))) return error;
    if (!(flags & O_PATH) && (flags & 01003U) && executing_file(vnode)) return -ETXTBSY;
    if ((flags & 01000U) && access != 0) {
        if (vfs_ext4_truncate(vnode, 0)) return -5;
        inode = vnode->ext4;
        inode.size = vnode->size;
    }
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -23;
    file_set_kind(file, FILE_EXT4);
    file->refs = 1;
    file->flags = flags;
    file->inode = inode;
    file->vnode = vnode;
    vfs_inode_get(vnode);
    kmemcpy(file->path, logical, kstrlen(logical) + 1);
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    if (!(flags & O_PATH)) notify_file_event(file, 0x20U);
    return fd;
}

/**
 * file_ref() - 增加打开文件及其后端对象的持有引用。
 * @file: 输入输出参数，生命周期有效的打开文件；不得为 NULL。
 *
 * 文件引用原子递增；管道端点数和 vnode 引用随对象类别同步增加。
 * Context: 描述符复制或继承路径；不休眠；调用者必须保证后端计数
 * 的并发修改受其调用路径串行化保护。
 */
void file_ref(struct open_file *file) {
    __atomic_fetch_add(&file->refs, 1, __ATOMIC_RELAXED);
    vfs_inode_get(file->vnode);
    if (file->kind == FILE_PIPE_READ) file->pipe->readers++;
    if (file->kind == FILE_PIPE_WRITE) file->pipe->writers++;
    if (file->kind == FILE_UNIX_SOCK) {
        file->pipe->readers++;
        file->peer_pipe->writers++;
    }
}

unsigned pipe_max_size = 1024U * 1024U;

static int pipe_privileged(void) {
    return !current->euid && (current->cap_eff & (1UL << 24)); /* CAP_SYS_RESOURCE */
}

/* A partially read first page still occupies its slot. Its prefix cannot
 * be reused while unread data on that page remains in the pipe. */
static unsigned pipe_occupied(const struct pipe_buffer *p) {
    return p->count + (p->head & (HAL_PAGE_SIZE - 1U));
}

static unsigned pipe_space(const struct pipe_buffer *p) {
    return p->pipe_sz - pipe_occupied(p);
}

static void pipe_consume(struct pipe_buffer *p, unsigned n) {
    unsigned old = pipe_occupied(p);
    p->count -= n;
    p->head = p->count ? (p->head + n) & (p->pipe_sz - 1U) : 0;
    if (old > p->pipe_sz - HAL_PAGE_SIZE && pipe_space(p) >= HAL_PAGE_SIZE)
        p->write_seq++;
}

static unsigned round_pipe_size(unsigned requested) {
    unsigned size = HAL_PAGE_SIZE;
    if (requested > (1U << 31)) return 0;
    while (size < requested) size <<= 1;
    return size;
}

/* Allocate any replacement page vector before changing the live ring.
 * Rotate its pointers into read order. Never copy, share or drop live data. */
static int64_t pipe_resize(struct pipe_buffer *p, unsigned requested) {
    unsigned size = round_pipe_size(requested);
    if (!size) return -EINVAL;
    if (size == p->pipe_sz) return size;
    if (size > p->pipe_sz && size > pipe_max_size && !pipe_privileged()) return -EPERM;
    if (size > PIPE_MAX_SIZE) return -ENOMEM;
    if (size < pipe_occupied(p)) return -EBUSY;
    uint8_t *small[PIPE_PAGES] = {0};
    uint8_t **next = size > PIPE_DEFAULT_SIZE ? frame_alloc() : small;
    if (!next) return -ENOMEM;
    unsigned used = (pipe_occupied(p) + HAL_PAGE_SIZE - 1) >> HAL_PAGE_SHIFT;
    unsigned slots = p->pipe_sz >> HAL_PAGE_SHIFT;
    for (unsigned i = 0; i < slots; i++) {
        unsigned pg = ((p->head >> HAL_PAGE_SHIFT) + i) & (slots - 1U);
        if (i < used) next[i] = p->pages[pg];
        else if (p->pages[pg]) frame_release(p->pages[pg]);
    }
    if (p->pages != p->inline_pages) frame_release(p->pages);
    if (next == small) {
        kmemcpy(p->inline_pages, small, sizeof(small));
        next = p->inline_pages;
    }
    p->pages = next;
    p->head &= HAL_PAGE_SIZE - 1U;
    if (p->pipe_sz < size) p->write_seq++;
    p->pipe_sz = size;
    /* Resizing may unblock a writer but is not a pipe I/O notification. */
    (void)wq_wake_all(&p->write_wq);
    wake_pollers();
    return size;
}

/* Register and rewind only when this call has made no progress. */
static int64_t wait_for_io(struct wait_queue_head *queue, enum wait_reason reason, int nonblock) {
    if (nonblock) return -EAGAIN;
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    uint64_t orig = hal_tf_syscall_arg(current->frame, 0);
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    wq_add(queue, &current->wq_entry, current);
    task_sleep(current, reason, 0);
    return (int64_t)orig;
}

/* 按环形缓冲页边界批量拷贝管道数据到用户态 */
/**
 * pipe_read_to_mm() - 从管道页环向用户地址空间复制可用字节。
 * @pipe: 输入输出；有效管道缓冲区，不可为 NULL。
 * @mm: 输入输出；目标地址空间，不可为 NULL，须由当前任务持有。
 * @address: 输出；用户缓冲起始虚拟地址，单位为字节。
 * @count: 输入只读；最多读取字节数。
 *
 * 按页边界和环形缓冲末端分段；用户复制失败时保留已完成的短读取。
 * Context: 当前任务管道读取路径；不可休眠；调用者须串行化管道指针与计数。
 * Return: 成功返回实际读取字节数；未传输任何字节且用户地址无效时返回 -EFAULT。
 */
static int64_t pipe_read_to_mm(struct pipe_buffer *pipe, struct mm *mm,
                               uint64_t address, uint64_t count) {
    (void)mm;
    uint64_t done = 0;
    while (done < count && pipe->count) {
        unsigned pg = pipe->head >> HAL_PAGE_SHIFT;
        size_t off = pipe->head & (HAL_PAGE_SIZE - 1);
        size_t contig = HAL_PAGE_SIZE - off;
        size_t take = pipe->count < contig ? pipe->count : contig;
        size_t page_rem = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (take > page_rem) take = page_rem;
        if (take > count - done) take = (size_t)(count - done);
        if (copy_user_out(address + done, pipe->pages[pg] + off, take))
            return done ? (int64_t)done : -EFAULT;
        pipe_consume(pipe, (unsigned)take);
        done += take;
    }
    return (int64_t)done;
}

/* 按环形缓冲页边界批量从用户态写入管道（按需分配物理页帧） */
/**
 * pipe_write_from_mm() - 从用户地址空间向管道页环填充数据。
 * @pipe: 输入输出；有效管道缓冲区，不可为 NULL。
 * @mm: 输入只读；来源地址空间，不可为 NULL，须由当前任务持有。
 * @address: 输入只读；用户数据起始虚拟地址，单位为字节。
 * @count: 输入只读；最多写入字节数。
 *
 * 在用户页、管道页与剩余容量边界处分段；失败时返回已传输短写入。
 * Context: 当前任务管道写入路径；不可休眠；调用者须串行化管道容量和页引用。
 * Return: 成功返回实际写入字节数；未传输任何字节且用户地址无效时返回 -EFAULT。
 */
static int64_t pipe_write_from_mm(struct pipe_buffer *pipe, struct mm *mm,
                                  uint64_t address, uint64_t count) {
    (void)mm;
    uint64_t done = 0;
    while (done < count && pipe_space(pipe)) {
        unsigned tail = (pipe->head + pipe->count) & (pipe->pipe_sz - 1U);
        unsigned pg = tail >> HAL_PAGE_SHIFT;
        size_t off = tail & (HAL_PAGE_SIZE - 1);
        size_t space = pipe_space(pipe);
        size_t contig = HAL_PAGE_SIZE - off;
        size_t take = space < contig ? space : contig;
        size_t page_rem = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (take > page_rem) take = page_rem;
        if (take > count - done) take = (size_t)(count - done);
        if (!pipe->pages[pg]) {
            pipe->pages[pg] = frame_alloc();
            if (!pipe->pages[pg]) return done ? (int64_t)done : -ENOMEM;
        }
        if (copy_user_in(pipe->pages[pg] + off, address + done, take))
            return done ? (int64_t)done : -EFAULT;
        pipe->count += (unsigned)take;
        done += take;
    }
    return (int64_t)done;
}

static void wake_pipe_readers(struct pipe_buffer *pipe) {
    (void)wq_wake_all(&pipe->read_wq);
    wake_pollers();
    if (pipe->async_reader)
        fasync_send(pipe->async_reader, pipe->async_reader->async.fd, ASYNC_IN);
}

static void wake_pipe_writers(struct pipe_buffer *pipe) {
    (void)wq_wake_all(&pipe->write_wq);
    wake_pollers();
    if (pipe->async_writer)
        fasync_send(pipe->async_writer, pipe->async_writer->async.fd, ASYNC_OUT);
}

/**
 * sys_pipe2() - 创建共享缓冲区的单向管道。
 * @address: 输出参数，指向可写的两个 int；不得为 NULL。
 * @flags: 输入参数，允许 NONBLOCK、CLOEXEC 及 DIRECT 对应位；其余位无效。
 *
 * 两个文件描述符共用管道状态，失败时撤销已经取得的描述符及缓冲区。
 * Context: 在当前进程的系统调用上下文执行；分配对象并复制到用户空间，
 * 可以休眠；调用者不持有管道锁，函数内部按需操作描述符表。
 * Return: 成功返回 0 并写出读写端描述符；标志无效返回 -EINVAL，
 * 描述符或对象不足返回描述符分配错误或 -ENFILE，用户地址无效返回 -EFAULT。
 */
int64_t sys_pipe2(uint64_t address, unsigned flags) {
    if (flags & ~(02000000U | 04000U | 040000U)) return -22;
    int fds[2] = {-1, -1};
    fds[0] = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fds[0] < 0) return fds[0];
    fds[1] = fd_alloc_slot(current->fd_table, fds[0] + 1, fd_limit());
    if (fds[1] < 0) return fds[1];
    struct pipe_buffer *pipe = pipe_alloc();
    if (!pipe) return -23;
    struct open_file *ends[2] = { file_alloc(), file_alloc() };
    if (!ends[0] || !ends[1]) {
        file_free(ends[0]); file_free(ends[1]);
        pipe_free(pipe);
        return -23;
    }
    if (copy_user_out(address, fds, sizeof(fds))) {
        file_free(ends[0]); file_free(ends[1]);
        pipe_free(pipe);
        return -14;
    }
    if (!pipe_privileged() && pipe->pipe_sz > pipe_max_size)
        pipe->pipe_sz = pipe_max_size;
    pipe->readers = pipe->writers = 1;
    for (unsigned i = 0; i < 2; i++) {
        file_set_kind(ends[i], i ? FILE_PIPE_WRITE : FILE_PIPE_READ);
        ends[i]->pipe = pipe;
        ends[i]->refs = 1;
        ends[i]->flags = (flags & 04000U) | (i ? 1U | (flags & 040000U) : 0U);
        struct fd_entry *e = fd_entry_ensure(current->fd_table, fds[i]);
        e->file = ends[i];
        e->flags = !!(flags & 02000000U);
    }
    return 0;
}


/* POSIX 记录锁与 BSD flock 内存锁表（按 inode 标识，close 时释放当前进程记录锁） */
#define FILE_LOCK_MAX 256U
/**
 * struct file_lock_entry - 内存中的 POSIX 记录锁或 BSD flock 条目。
 * @used: 非零表示槽位已占用；由文件锁表操作串行化。
 * @fs_type: 文件系统类型编号，与 inode 标识共同定位文件。
 * @mount_id: 挂载实例编号；零用于直接 EXT4 打开对象。
 * @ino: 被锁文件的 inode 编号。
 * @owner_tgid: POSIX 记录锁所属进程组 ID；close 时据此清理。
 * @owner_file: flock 所属打开对象；NULL 表示 POSIX 记录锁，指针由文件引用维持。
 * @type: 0 为读锁，1 为写锁。
 * @start: 被锁区间起始字节偏移。
 * @end: 被锁区间末端字节偏移；UINT64_MAX 表示至 EOF。
 *
 * 表项由全局静态数组持有；调用者必须串行化查询、增删与关闭清理。
 */
struct file_lock_entry {
    int used;
    uint32_t fs_type;
    uint32_t mount_id;
    uint64_t ino;
    uint32_t owner_tgid;
    struct open_file *owner_file; /* POSIX 为 NULL。OFD 用 owner_tgid=0 与 flock 区分。 */
    int16_t type;                 /* 0=F_RDLCK, 1=F_WRLCK */
    uint64_t start;
    uint64_t end;                 /* UINT64_MAX 表示至 EOF */
};
static struct file_lock_entry file_locks[FILE_LOCK_MAX];
/* 等待队列随表槽存在，区间拆分不能复制等待者。 */
static struct wait_queue_head record_waiters[FILE_LOCK_MAX];

void record_locks_reset(void) {
    kmemset(file_locks, 0, sizeof(file_locks));
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) wq_init(&record_waiters[i]);
}

/* 沿 POSIX 锁的阻塞进程链检查环。OFD 不按 tgid 判断死锁。 */
static int lock_would_deadlock(uint32_t owner) {
    for (unsigned n = 0; owner && n < task_high_water; n++) {
        if (owner == current->tgid) return 1;
        uint32_t next = 0;
        for (unsigned i = 0; i < task_high_water; i++) {
            struct task *t = task_at(i);
            if (t->tgid == owner && t->state == TASK_SLEEPING &&
                t->wait_reason == WAIT_RECORD_LOCK && t->wait.lock_blocker_tgid) {
                next = t->wait.lock_blocker_tgid;
                break;
            }
        }
        owner = next;
    }
    return 0;
}

static int same_record_owner(const struct file_lock_entry *a, const struct file_lock_entry *b) {
    return a->owner_file == b->owner_file && a->owner_tgid == b->owner_tgid;
}

static int same_record_file(const struct file_lock_entry *l, const struct file_lock_entry *r) {
    /* flock entries use both owner fields and belong to a different lock class. */
    return l->used && !(l->owner_file && l->owner_tgid) &&
           l->fs_type == r->fs_type && l->mount_id == r->mount_id && l->ino == r->ino;
}

/* The slot number is allocation history. F_GETLK must see the first conflicting
 * region in file order for a given owner, even after conversions and splits. */
static int record_blocker(const struct file_lock_entry *r) {
    int first = -1;
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        struct file_lock_entry *l = &file_locks[i];
        if (!same_record_file(l, r) || same_record_owner(l, r)) continue;
        if (l->end < r->start || l->start > r->end || (!l->type && !r->type)) continue;
        if (first < 0 || l->start < file_locks[first].start) first = (int)i;
    }
    return first;
}

/* One owner's extents never overlap. Coalesce touching equal types and reserve
 * space for a possible right-hand split before changing any lock or waiter. */
static int replace_record_lock(struct file_lock_entry r) {
    if (r.type != 2) {
        for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
            struct file_lock_entry *l = &file_locks[i];
            if (!same_record_file(l, &r) || !same_record_owner(l, &r) || l->type != r.type)
                continue;
            if (l->end < r.start && l->end + 1 != r.start) continue;
            if (r.end < l->start && r.end + 1 != l->start) continue;
            if (l->start <= r.start && l->end >= r.end) return 0;
            if (l->start < r.start) r.start = l->start;
            if (l->end > r.end) r.end = l->end;
        }
    }
    int need = r.type != 2;
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        struct file_lock_entry *l = &file_locks[i];
        if (!l->used) { need--; continue; }
        if (!same_record_file(l, &r) || !same_record_owner(l, &r)) continue;
        if (l->start >= r.start && l->end <= r.end) need--;
        else if (l->start < r.start && l->end > r.end) need++;
    }
    if (need > 0) return -ENOLCK;

    struct file_lock_entry right = {0};
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        struct file_lock_entry *l = &file_locks[i];
        if (!same_record_file(l, &r) || !same_record_owner(l, &r) ||
            l->end < r.start || l->start > r.end) continue;
        wq_wake_all(&record_waiters[i]);
        if (l->start < r.start) {
            if (l->end > r.end) {
                right = *l;
                right.start = r.end + 1;
            }
            l->end = r.start - 1;
        } else if (l->end > r.end) {
            l->start = r.end + 1;
        } else {
            l->used = 0;
        }
    }
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        if (file_locks[i].used) continue;
        if (right.used) {
            file_locks[i] = right;
            right.used = 0;
        } else {
            if (r.type != 2) file_locks[i] = r;
            break;
        }
    }
    return 0;
}

static int64_t wait_record_lock(unsigned index, uint32_t owner) {
    if (lock_would_deadlock(owner)) return -EDEADLK;
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    current->wait.lock_blocker_tgid = owner;
    wq_add(&record_waiters[index], &current->wq_entry, current);
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    task_sleep(current, WAIT_RECORD_LOCK, 0);
    return (int64_t)hal_tf_syscall_arg(current->frame, 0);
}

/**
 * file_lock_id() - 从打开对象提取文件锁使用的稳定 inode 键。
 * @file: 输入只读；有效打开对象，不可为 NULL。
 * @fs_type: 输出；文件系统类型编号，不可为 NULL。
 * @mount_id: 输出；挂载实例编号，不可为 NULL。
 * @ino: 输出；文件 inode 编号，不可为 NULL。
 * Context: fcntl/flock 或关闭路径；不可休眠；调用者须保持 @file 引用有效。
 * Return: 可定位常规 inode 时返回 0；其他打开对象返回 -1。
 */
static int file_lock_id(const struct open_file *file, uint32_t *fs_type,
                        uint32_t *mount_id, uint64_t *ino) {
    if (!file) return -1;
    if (file->vnode) {
        *fs_type = file->vnode->fs_type;
        *mount_id = file->vnode->mount_id;
        *ino = file->vnode->ino;
        return 0;
    }
    if (file->kind == FILE_EXT4) {
        *fs_type = VFS_FS_EXT4;
        *mount_id = 0;
        *ino = file->inode.inode;
        return 0;
    }
    return -1;
}

/**
 * file_locks_release_on_close() - 按关闭语义撤销记录锁或最后引用的 flock。
 * @file: 输入输出；正在关闭的打开对象，不可为 NULL。
 * @last_ref: 输入只读；非零表示该打开对象最后一个引用已关闭。
 *
 * POSIX 锁按进程和 inode 清理；flock 按共享打开对象的最终引用清理。
 * Context: fd 关闭路径；不可休眠；调用者须串行化全局锁表。
 */
static void file_locks_release_on_close(struct open_file *file, int last_ref) {
    uint32_t fs_type, mount_id;
    uint64_t ino;
    if (file_lock_id(file, &fs_type, &mount_id, &ino)) return;
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        struct file_lock_entry *l = &file_locks[i];
        if (!l->used) continue;
        if (!l->owner_file && current && l->owner_tgid == current->tgid &&
            l->fs_type == fs_type && l->mount_id == mount_id && l->ino == ino) {
            l->used = 0;
        } else if (last_ref && l->owner_file == file) {
            l->used = 0;
        }
        if (!l->used) wq_wake_all(&record_waiters[i]);
    }
}

/* Kernel-held open-file references use the same final-close path as fds. */
void file_put(struct open_file *file) {
    int last_ref = 0;
    if (__atomic_load_n(&file->refs, __ATOMIC_RELAXED))
        last_ref = (__atomic_sub_fetch(&file->refs, 1, __ATOMIC_ACQ_REL) == 0);
    if (last_ref) epoll_forget(file);
    file_locks_release_on_close(file, last_ref);
    const struct file_ops *ops = file_get_ops(file);
    if (ops && ops->close) ops->close(file, last_ref);
    if (last_ref) file_free(file);
}

/**
 * sys_close() - 解除一个 fd 引用并按打开对象最后引用执行后端收尾。
 * @fd: 输入只读；当前任务的有效描述符编号。
 *
 * 先从 fd 表移除入口，再释放记录锁和后端资源；dup/fork 共享的打开对象
 * 仅在最后引用消失时释放。
 * Context: 系统调用或任务清理上下文；调用者必须串行化 fd 表；后端 close 可等待 I/O。
 * Return: 成功返回 0；无效 fd 返回 -EBADF。
 */
int64_t sys_close(int fd) {
    struct fd_entry *e = fd_entry_get(current->fd_table, fd);
    if (!e || !e->file) return -EBADF;
    struct open_file *file = e->file;
    e->file = 0;
    e->flags = 0;
    if (dnotify_count) dnotify_flush(file);
    file_put(file);
    return 0;
}

/**
 * release_task_handles() - 释放任务的 fd、路径及信号上下文引用。
 * @task: 输入输出；正在退出的有效任务，不可为 NULL；调用后共享对象引用被撤销。
 * Context: 任务退出清理路径；调用者必须串行化共享表引用；关闭后端可等待 I/O。
 */
void release_task_handles(struct task *task) {
    if (task->fan_wait) fanotify_cancel(task);
    if (task->fd_table && --task->fd_table->refs == 0) {
        struct task *saved = current;
        current = task;
        for (unsigned c = 0; c < FD_CHUNKS; c++) {
            struct fd_entry *chunk = task->fd_table->chunks[c];
            if (!chunk) continue;
            for (unsigned k = 0; k < FD_CHUNK_ENTRIES; k++)
                if (chunk[k].file) (void)sys_close((int)((c << FD_CHUNK_SHIFT) + k));
        }
        current = saved;
        fd_table_free(task->fd_table);
    }
    /* Closing one end of a pipe may have queued SIGIO on the other. */
    release_queued_signals(task);
    group_set_put(task->groups);
    task->groups = NULL;
    mount_ns_put(task->mount_ns);
    task->mount_ns = 0;
    if (task->fs && !--task->fs->refs && task->fs->dynamic) frame_release(task->fs);
    if (task->signal_ctx) task->signal_ctx->refs--;
    task->fd_table = 0;
    task->fs = 0;
    task->signal_ctx = 0;
}



/* 在 VFS 串行区内按实际分配的页查找稀疏区间。查找下段数据时遍历
 * inode 链表，避免按超大空洞的长度逐页探测。EOF 是最后一个隐式空洞。 */
static int64_t tmpfs_seek_region(struct vfs_inode *node, uint64_t pos, int hole) {
    if (pos >= node->size) return -ENXIO;
    uint64_t index = pos >> HAL_PAGE_SHIFT;
    struct page *page;
    if (!hole) {
        uint64_t next = node->size;
        list_for_each_entry(page, &node->tmpfs_pages, lru) {
            if (page->index == index) return (int64_t)pos;
            uint64_t start = page->index << HAL_PAGE_SHIFT;
            if (start > pos && start < next) next = start;
        }
        return next == node->size ? -ENXIO : (int64_t)next;
    }
    while (pos < node->size) {
        page = pagecache_lookup(node, index);
        if (!page) return (int64_t)pos;
        page_put(page);
        pos = ++index << HAL_PAGE_SHIFT;
    }
    return (int64_t)node->size;
}

/**
 * sys_lseek() - 根据基准和有符号位移更新共享打开对象的文件偏移。
 * @fd: 输入只读；可定位的有效文件描述符。
 * @displacement: 输入只读；相对 @whence 的位移，单位为字节，可为负。
 * @whence: 输入只读；SEEK_SET、SEEK_CUR 或 SEEK_END 等受支持基准。
 *
 * FIFO 和不可定位设备返回 -ESPIPE；计算时检查负值及 64 位溢出。
 * Context: 系统调用上下文；调用者必须串行化共享 open_file 偏移；不主动等待设备。
 * Return: 成功返回新偏移，单位为字节；失败返回负 errno。
 */
int64_t sys_lseek(int fd, int64_t displacement, int whence) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (file->kind != FILE_EXT4 && file->kind != FILE_TMPFS && file->kind != FILE_FAT_DIR &&
        file->kind != FILE_DEV_LOOP &&
        (file->kind < FILE_PROC_MOUNTS || file->kind > FILE_PROC_PID_MAPS) &&
        file->kind < FILE_PROC_PID_FD_DIR) return -29;
    if (file->vnode && (file->vnode->mode & 0xf000U) == 0x1000U) return -29; /* FIFO -> ESPIPE */
    if ((whence == 3 || whence == 4) && file->kind == FILE_TMPFS &&
        file->vnode && (file->vnode->mode & 0170000U) == 0100000U) {
        int64_t pos = tmpfs_seek_region(file->vnode, (uint64_t)displacement, whence == 4);
        if (pos >= 0) file->offset = (uint64_t)pos;
        return pos;
    }
    uint64_t base;
    if (whence == 0) base = 0;
    else if (whence == 1) base = file->offset;
    else if (whence == 2 && file->kind == FILE_TMPFS && file->vnode &&
             (file->vnode->mode & 0xf000U) == 0x8000U) {
        base = file->vnode->size;
    } else if (whence == 2 && file->kind == FILE_EXT4 &&
             (file->inode.mode & 0xf000) == 0x8000) {
        if (file->vnode) base = file->vnode->size;
        else {
            if (ext4_stat_inode(file->inode.inode, &file->inode)) return -5;
            base = file->inode.size;
        }
    } else if (whence == 2 && file->kind == FILE_DEV_LOOP) {
        base = loop_size(file->inode.inode);
    } else if (whence == 2 && file->kind == FILE_PROC_MOUNTS) base = proc_mounts_len;
    else return -22;
    if (base > INT64_MAX) return -22;
    uint64_t next;
    if (displacement >= 0) {
        if ((uint64_t)displacement > INT64_MAX - base) return -22;
        next = base + (uint64_t)displacement;
    } else {
        uint64_t magnitude = (uint64_t)(-(displacement + 1)) + 1;
        if (magnitude > base) return -22;
        next = base - magnitude;
    }
    if (next > INT64_MAX) return -22;
    file->offset = next;
    return (int64_t)next;
}

/**
 * sys_read() - 从描述符后端读取并写入当前任务用户缓冲区。
 * @fd: 输入只读；当前任务的有效文件描述符。
 * @address: 输出；用户缓冲区地址，单位为字节。
 * @count: 输入只读；请求读取字节数。
 *
 * 后端包含文件、管道、伪文件、设备和套接字；部分传输按后端语义返回。
 * Context: 系统调用上下文；管道或套接字可阻塞；调用者必须串行化 fd 状态。
 * Return: 成功返回实际读取字节数，文件尾返回 0；失败返回负 errno。
 */
int64_t sys_read(int fd, uint64_t address, uint64_t count) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    const struct file_ops *ops = file_get_ops(file);
    return ops && ops->read ? ops->read(file, fd, address, count) : -EBADF;
}

static int check_read_event(struct open_file *file) {
    if (file->nonotify || file->kind != FILE_TMPFS) return 0;
    return fanotify_permission(file->vnode, file->path_mount, file->path, FAN_ACCESS_PERM, 0);
}

static void file_accessed(struct open_file *file) {
    if (file->kind == FILE_TMPFS && file->vnode && !(file->flags & 01000000U))
        tmpfs_touch_atime(file->vnode, file->path_mount);
}

/**
 * sys_pwrite() - 从指定文件位置写入用户数据而不改变打开对象偏移。
 * @fd: 输入只读；可写普通文件的有效描述符。
 * @address: 输入只读；用户数据缓冲区地址，零长度时可为空。
 * @count: 输入只读；请求写入字节数。
 * @position: 输入只读；文件字节偏移，必须非负；O_APPEND 时采用文件尾。
 *
 * 分块复制用户数据并写入后端；发生部分写入时返回实际字节数。
 * Context: 系统调用上下文；用户拷贝可触发缺页，EXT4 写入可等待设备；调用者必须串行化共享文件状态。
 * Return: 成功返回实际写入字节数；失败返回负 errno，包括 -EBADF、-EISDIR、-EINVAL、-EFAULT。
 */
int64_t sys_pwrite(int fd, uint64_t address, uint64_t count, int64_t position) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (file->kind == FILE_DEV_LOOP)
        return position < 0 ? -EINVAL : loop_transfer(file, address, count, position, 1);
    if (file->kind != FILE_EXT4 && file->kind != FILE_TMPFS) return -29;
    if ((file->flags & 3U) == 0) return -9;
    uint16_t mode = file->vnode ? file->vnode->mode : file->inode.mode;
    if ((mode & 0xf000) == 0x4000) return -EISDIR;
    if ((mode & 0xf000) != 0x8000 || position < 0 || count > INT64_MAX) return -22;
    if (count && (address >= HAL_USER_TOP || count > HAL_USER_TOP - address)) return -14;
    if (count && file->vnode && check_write_flags(file->vnode, file->flags)) return -EPERM;
    if (file->flags & 02000U) {
        /* Linux pwrite 语义：O_APPEND 打开时忽略 position，始终追加到文件尾 */
        if (file->vnode) position = (int64_t)file->vnode->size;
        else {
            if (ext4_stat_inode(file->inode.inode, &file->inode)) return -5;
            position = (int64_t)file->inode.size;
        }
    }
    uint64_t done = 0;
    while (done < count) {
        uint8_t *src = mm_user_access(current->mm, address + done, MM_READ);
        if (!src) return done ? (int64_t)done : -14;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int written;
        if (file->kind == FILE_TMPFS && file->vnode) {
            written = tmpfs_write(file->vnode, (uint64_t)position + done, src, n);
        } else if (file->vnode) {
            written = vfs_ext4_write(file->vnode, (uint64_t)position + done, src, n);
            if (written > 0) file->inode.size = file->vnode->size;
        } else {
            written = ext4_write_file(&file->inode, (uint64_t)position + done, src, n);
        }
        if (written < 0) return done ? (int64_t)done : written;
        if (!written) break;
        done += (unsigned)written;
        if ((unsigned)written < n) break;
    }
    if (done) notify_file_event(file, FS_MODIFY);
    return (int64_t)done;
}

/**
 * sys_preadv_pwritev() - 按指定文件偏移顺序执行向量读写。
 * @fd: 输入只读；可定位普通文件的有效描述符。
 * @iov_addr: 输入只读；用户态 iovec 数组地址。
 * @iovcnt: 输入只读；向量项数，范围为 0..1024。
 * @pos: 输入只读；非负起始文件偏移，单位为字节。
 * @is_write: 输入只读；非零选择写，零选择读。
 *
 * 某项短传输或出错后停止；已有前缀传输时优先返回前缀字节数。
 * Context: 系统调用上下文；用户拷贝可缺页，文件后端可等待 I/O；调用者须串行化共享文件状态。
 * Return: 实际传输字节数；无前缀时返回负 errno。
 */
int64_t sys_preadv_pwritev(int fd, uint64_t iov_addr, int iovcnt, int64_t pos, int is_write) {
    if (iovcnt < 0 || iovcnt > 1024 || pos < 0) return -22;
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        uint64_t vec[2];
        if (copy_user_in(vec, iov_addr + (uint64_t)i * sizeof(vec), sizeof(vec)))
            return total ? total : -14;
        if (!vec[1]) continue;
        int64_t r = is_write ? sys_pwrite(fd, vec[0], vec[1], pos + total)
                             : sys_pread(fd, vec[0], vec[1], pos + total);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < vec[1]) break;
    }
    return total;
}

/**
 * sys_preadv2_pwritev2() - 处理带 flags 的定位或当前偏移向量 I/O。
 * @fd: 输入只读；有效文件描述符。
 * @iov_addr: 输入只读；用户 iovec 数组地址。
 * @iovcnt: 输入只读；向量项数，范围为 0..1024。
 * @pos: 输入只读；非负定位偏移；-1 使用共享打开对象当前偏移。
 * @flags: 输入只读；受支持 RWF_* 标志位掩码。
 * @is_write: 输入只读；非零选择写，零选择读。
 * Context: 系统调用上下文；文件后端可阻塞；调用者须串行化 fd 表与偏移。
 * Return: 实际传输字节数；不支持标志返回 -EOPNOTSUPP，其余错误返回负 errno。
 */
int64_t sys_preadv2_pwritev2(int fd, uint64_t iov_addr, int iovcnt, int64_t pos, unsigned flags, int is_write) {
    if (flags & ~(0x1U | 0x2U | 0x4U | 0x8U | 0x10U)) return -95; /* EOPNOTSUPP */
    if (iovcnt < 0 || iovcnt > 1024) return -EINVAL;
    if (pos == -1) {
        int64_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            uint64_t vec[2];
            if (copy_user_in(vec, iov_addr + (uint64_t)i * sizeof(vec), sizeof(vec)))
                return total ? total : -EFAULT;
            if (!vec[1]) continue;
            int64_t r = is_write ? sys_write(fd, vec[0], vec[1]) : sys_read(fd, vec[0], vec[1]);
            if (r < 0) return total ? total : r;
            total += r;
            if ((uint64_t)r < vec[1]) break;
        }
        return total;
    }
    return sys_preadv_pwritev(fd, iov_addr, iovcnt, pos, is_write);
}


/**
 * sys_pread() - 从指定文件偏移读取到用户缓冲区而不修改共享偏移。
 * @fd: 输入只读；可读普通文件的有效描述符。
 * @address: 输出；用户缓冲区地址，零长度时可为空。
 * @count: 输入只读；请求字节数。
 * @position: 输入只读；非负文件偏移，单位为字节。
 *
 * 按用户页边界分段处理；读取后的 IN_ACCESS 通知仅在实际获得数据时发送。
 * Context: 系统调用上下文；用户拷贝可缺页，EXT4 读取可等待设备。
 * Return: 实际读取字节数，EOF 为 0；无前缀时失败返回负 errno。
 */
int64_t sys_pread(int fd, uint64_t address, uint64_t count, int64_t position) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (file->kind == FILE_DEV_LOOP)
        return position < 0 ? -EINVAL : loop_transfer(file, address, count, position, 0);
    if (file->kind != FILE_EXT4 && file->kind != FILE_TMPFS) return -29;
    if ((file->flags & 3U) == 1) return -9;
    uint16_t mode = file->vnode ? file->vnode->mode : file->inode.mode;
    if ((mode & 0xf000) == 0x4000) return -EISDIR;
    if ((mode & 0xf000) != 0x8000 || position < 0 || count > INT64_MAX) return -22;
    if (count && (address >= HAL_USER_TOP || count > HAL_USER_TOP - address)) return -14;
    int perm = check_read_event(file);
    if (perm) return perm;
    if (count) file_accessed(file);
    uint64_t done = 0;
    while (done < count) {
        if (done > INT64_MAX - (uint64_t)position) return done ? (int64_t)done : -22;
        uint8_t *dst = mm_user_access(current->mm, address + done, MM_WRITE);
        if (!dst) return done ? (int64_t)done : -14;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int got;
        if (file->kind == FILE_TMPFS && file->vnode)
            got = tmpfs_read(file->vnode, (uint64_t)position + done, dst, n);
        else if (file->vnode)
            got = vfs_ext4_read(file->vnode, (uint64_t)position + done, dst, n);
        else
            got = ext4_read_file(&file->inode, (uint64_t)position + done, dst, n);
        if (got < 0) return done ? (int64_t)done : -5;
        if (!got) break;
        done += (unsigned)got;
        if ((unsigned)got < n) break;
    }
    if (done) notify_file_event(file, 0x1U);
    return (int64_t)done;
}

static uint64_t pseudo_rdev_for_kind(enum file_kind kind) {
    switch (kind) {
    case FILE_DEV_NULL:    return (1UL << 8) | 3UL;   /* makedev(1, 3) */
    case FILE_DEV_ZERO:    return (1UL << 8) | 5UL;   /* makedev(1, 5) */
    case FILE_DEV_URANDOM: return (1UL << 8) | 9UL;   /* makedev(1, 9) */
    case FILE_DEV_RTC:     return (10UL << 8) | 135UL; /* makedev(10, 135) */
    default:               return 0;
    }
}

/**
 * stat_to_user() - 将文件元数据编码为目标 128 字节 kstat 布局。
 * @st: 输入只读；已取得的文件元数据，不可为 NULL。
 * @address: 输出；用户态至少 128 字节的可写地址。
 *
 * 先清零整块布局，避免未定义填充字节泄漏给用户态。
 * Context: stat 系列系统调用；用户拷贝可触发缺页；调用者须保持 @st 有效。
 * Return: 拷贝成功返回 0；坏用户地址返回 -EFAULT。
 */
static int64_t stat_to_user(const struct file_stat *st, uint64_t address) {
    const struct ext4_file *inode = &st->inode;
    uint8_t stat[128];
    kmemset(stat, 0, sizeof(stat));
    *(uint64_t *)(stat + 0) = 1;
    *(uint64_t *)(stat + 8) = inode->inode;
    *(uint32_t *)(stat + 16) = inode->mode;
    *(uint32_t *)(stat + 20) = inode->nlink;
    *(uint32_t *)(stat + 24) = st->uid;
    *(uint32_t *)(stat + 28) = st->gid;
    *(uint64_t *)(stat + 32) = st->rdev;
    *(uint64_t *)(stat + 48) = inode->size;
    *(uint32_t *)(stat + 56) = 4096;
    *(uint64_t *)(stat + 64) = inode->blocks;
    *(uint64_t *)(stat + 72) = inode->atime;
    *(uint64_t *)(stat + 80) = st->atime_nsec;
    *(uint64_t *)(stat + 88) = inode->mtime;
    *(uint64_t *)(stat + 96) = st->mtime_nsec;
    *(uint64_t *)(stat + 104) = inode->ctime;
    *(uint64_t *)(stat + 112) = st->ctime_nsec;
    return copy_user_out(address, stat, sizeof(stat));
}

/**
 * stat_fd() - 从描述符后端获取文件元数据或合成匿名对象状态。
 * @fd: 输入只读；当前任务的有效文件描述符。
 * @out: 输出；调用者持有的元数据缓冲区，不可为 NULL。
 * @extended: 输入只读；预留的扩展查询标志，当前实现忽略。
 * Context: stat 系列系统调用；后端 getattr 可执行同步 I/O；调用者须保持 fd 表稳定。
 * Return: 成功返回 0；无效 fd 返回 -EBADF，不支持的类别返回 -ENOSYS，后端错误原样返回。
 */
static int stat_fd(int fd, struct file_stat *out, int extended) {
    (void)extended;
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    const struct file_ops *ops = file_get_ops(file);
    if (ops && ops->getattr) return ops->getattr(file, out);
    unsigned mode;
    switch (file->kind) {
    case FILE_CONSOLE_IN: case FILE_CONSOLE_OUT:
        mode = 0020600;
        break;
    case FILE_PIPE_READ: case FILE_PIPE_WRITE:
        mode = 0010600;
        break;
    case FILE_SOCKET: case FILE_UNIX_SOCK:
        mode = 0140600;
        break;
    case FILE_EPOLL: case FILE_EVENTFD: case FILE_SIGNALFD: case FILE_TIMERFD: case FILE_PIDFD:
    case FILE_INOTIFY: case FILE_MQUEUE: case FILE_PERF: case FILE_BPF_MAP:
    case FILE_IO_RING: case FILE_USERFAULT:
    case FILE_FS_CONTEXT: case FILE_DETACHED_MOUNT: case FILE_FANOTIFY:
        mode = 0100600;
        break;
    default:
        return -ENOSYS;
    }
    out->inode = file->inode;
    out->inode.mode = (uint16_t)mode;
    out->inode.nlink = 1;
    out->uid = current->euid;
    out->gid = current->egid;
    return 0;
}

/**
 * sys_fstat() - 将打开对象元数据编码为目标 ABI 的 kstat。
 * @fd: 输入只读；当前任务的有效描述符。
 * @address: 输出；用户态 128 字节 kstat 缓冲区地址。
 * Context: 系统调用上下文；调用者须维持 fd 引用；后端 getattr 可等待 I/O。
 * Return: 成功返回 0；无效 fd、后端错误或坏用户地址返回负 errno。
 */
int64_t sys_fstat(int fd, uint64_t address) {
    struct file_stat st = {0};
    int result = stat_fd(fd, &st, 0);
    return result ? result : stat_to_user(&st, address);
}

static void tmpfs_fill_stat(const struct vfs_inode *node, const struct vfs_mount *mnt,
                            struct file_stat *out) {
    out->inode = (struct ext4_file){
        .inode = (uint32_t)node->ino, .mode = node->mode, .nlink = node->nlink,
        .size = node->size, .blocks = node->blocks,
        .atime = node->atime, .mtime = node->mtime, .ctime = node->ctime
    };
    out->uid = node->uid;
    out->gid = node->gid;
    out->rdev = node->rdev;
    out->mount_root = mnt && node == mnt->root_inode;
    if (!mnt || !mnt->format) {
        out->atime_nsec = node->atime_nsec;
        out->mtime_nsec = node->mtime_nsec;
        out->ctime_nsec = node->ctime_nsec;
    }
    /* These three STATX_ATTR_* encodings coincide with FS_*_FL. */
    if (supports_inode_flags(node, mnt)) {
        out->attributes_mask = VFS_IMMUTABLE | VFS_APPEND | VFS_NODUMP;
        out->attributes = node->inode_flags & out->attributes_mask;
    }
}

static int stat_resolved(const char *logical, const char *physical, struct file_stat *out,
                         int nofollow);

/**
 * stat_path() - 解析路径并查询实际或伪文件元数据。
 * @dirfd: 输入只读；相对路径基准 fd，-100 表示当前目录。
 * @path_address: 输入只读；用户态 NUL 结尾路径地址，不可为零。
 * @flags: 输入只读；AT_SYMLINK_NOFOLLOW/AT_EMPTY_PATH 对应位掩码。
 * @out: 输出；调用者持有的元数据缓冲区，不可为 NULL。
 * @extended: 输入只读；非零表示扩展 stat 查询路径。
 *
 * 空路径配合 AT_EMPTY_PATH 可直接对 fd 查询；伪设备路径按设备类别合成元数据。
 * Context: stat 系列系统调用；路径查找可执行同步 I/O；调用者须保持 fd 表及命名空间稳定。
 * Return: 成功返回 0；标志、路径、文件类型或 I/O 错误返回负 errno。
 */
static int stat_path(int dirfd, uint64_t path_address, unsigned flags,
                     struct file_stat *out, int extended) {
    if (flags & ~(0x100U | 0x1000U)) return -22;
    char path[256], logical[256], physical[288];
    int result = copy_path_at(dirfd, path_address, path);
    if (result) return result;
    if (!path[0] && (flags & 0x1000U)) {
        if (!extended || dirfd != -100) return stat_fd(dirfd, out, extended);
        path[0] = '.';
        path[1] = 0;
    }
    result = resolve_path_how(dirfd, path, logical, physical, 0, 0, !(flags & 0x100U));
    if (result) return result;
    return stat_resolved(logical, physical, out, flags & 0x100U);
}

/* statfs 同样需要查验伪文件是否存在，复用已解析的路径，避免再次读取用户缓冲。 */
static int stat_resolved(const char *logical, const char *physical, struct file_stat *out,
                         int nofollow) {
    if (loop_sysfs(logical, &out->inode, NULL) >= 0) return 0;
    if (kstrcmp(logical, "/dev/loop-control") == 0) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = 0020660; pseudo.inode = 237; pseudo.nlink = 1;
        out->inode = pseudo; out->rdev = (10UL << 8) | 237UL;
        return 0;
    }
    int stat_loop = parse_loop_dev(logical);
    if (stat_loop >= 0) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = 0060660; pseudo.inode = 700U + (uint32_t)stat_loop; pseudo.nlink = 1;
        out->inode = pseudo; out->rdev = loop_rdev((unsigned)stat_loop);
        return 0;
    }
    if (kstrcmp(logical, "/proc/mounts") == 0 || kstrcmp(logical, "/proc/filesystems") == 0) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = 0100444;
        pseudo.size = proc_mounts_len;
        pseudo.nlink = 1;
        out->inode = pseudo;
        return 0;
    }
    if (kstrcmp(logical, "/proc") == 0 ||
        kstrcmp(logical, "/proc/config") == 0 ||
        kstrcmp(logical, "/proc/sys/vm/vfs_cache_pressure") == 0 ||
        !kstrcmp(logical, "/proc/sys/vm/drop_caches") || notify_limit(logical) ||
        kstrcmp(logical, "/proc/version") == 0 ||
        kstrcmp(logical, "/proc/meminfo") == 0 ||
        kstrcmp(logical, "/proc/cpuinfo") == 0 ||
        kstrcmp(logical, "/proc/uptime") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/pid_max") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/tainted") == 0 ||
        is_ipc_sysctl(logical) ||
        kstrcmp(logical, "/proc/cmdline") == 0 ||
        kstrcmp(logical, "/proc/sys/vm/overcommit_memory") == 0 ||
        kstrcmp(logical, "/proc/sys/fs/lease-break-time") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/core_pattern") == 0 ||
        ipc_proc_entry(logical) >= 0 ||
        kstrcmp(logical, "/sys/devices/system/cpu/online") == 0 ||
        kstrcmp(logical, "/sys/devices/system/cpu/possible") == 0 ||
        kstrcmp(logical, "/sys/devices/system/node/has_normal_memory") == 0 ||
        kstrcmp(logical, "/sys/devices/system/node/online") == 0 ||
        kstrcmp(logical, "/dev/null") == 0 || kstrcmp(logical, "/dev/zero") == 0 ||
        kstrcmp(logical, "/dev/urandom") == 0 || kstrcmp(logical, "/dev/misc/rtc") == 0) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = kstrcmp(logical, "/proc") == 0 ? 0040555 :
                      !kstrcmp(logical, "/proc/sys/vm/drop_caches") ? 0100200 :
                      is_ipc_sysctl(logical) || !kstrcmp(logical, "/proc/sys/vm/vfs_cache_pressure") || notify_limit(logical) ?
                      0100644 :
                      logical[1] == 'd' ? 0020666 : 0100444;
        pseudo.nlink = 1;
        uint64_t rdev = 0;
        if (kstrcmp(logical, "/dev/null") == 0) { rdev = (1UL << 8) | 3UL; pseudo.inode = 3; }
        else if (kstrcmp(logical, "/dev/zero") == 0) { rdev = (1UL << 8) | 5UL; pseudo.inode = 5; }
        else if (kstrcmp(logical, "/dev/urandom") == 0) { rdev = (1UL << 8) | 9UL; pseudo.inode = 9; }
        else if (kstrcmp(logical, "/dev/misc/rtc") == 0) { rdev = (10UL << 8) | 135UL; pseudo.inode = 135; }
        out->inode = pseudo;
        out->rdev = rdev;
        return 0;
    }
    if (busybox_applet_alias(logical)) {
        struct ext4_file applet;
        char actual_logical[256], actual_physical[288];
        if (resolve_path(-100, "/busybox", actual_logical, actual_physical) ||
            ext4_open_path(actual_physical, &applet)) return -2;
        applet.mode = 0100755;
        out->inode = applet;
        return 0;
    }
    uint32_t proc_pid;
    enum file_kind proc_kind = proc_path_kind(logical, &proc_pid);
    if (proc_kind != FILE_EXT4) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = proc_kind == FILE_PROC_PID_DIR ? 0040555 : 0100444;
        pseudo.inode = proc_pid;
        pseudo.nlink = 1;
        out->inode = pseudo;
        return 0;
    }
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (current->euid != 0) {
            char prefix[256];
            size_t plen = kstrlen(tmp_rel);
            for (size_t i = 1; i < plen; i++) {
                if (tmp_rel[i] == '/') {
                    kmemcpy(prefix, tmp_rel, i); prefix[i] = 0;
                    struct vfs_inode *dir = NULL;
                    if (tmpfs_lookup(mnt, prefix, &dir) == 0 && dir && (dir->mode & 0xf000U) == 0x4000U) {
                        unsigned shift = (current->fsuid == dir->uid) ? 6U : in_effective_group(dir->gid) ? 3U : 0U;
                        if (!((dir->mode >> shift) & 1U)) return -EACCES;
                    }
                }
            }
        }
        struct vfs_inode *vnode = NULL;
        int r = tmpfs_lookup(mnt, tmp_rel, &vnode);
        if (r) return r;
        tmpfs_fill_stat(vnode, mnt, out);
        return 0;
    }
    if (fat_path_kind(physical) == 1) {
        out->mount_root = 1;
        struct ext4_file dir;
        kmemset(&dir, 0, sizeof(dir));
        dir.mode = 0040755; dir.inode = 1; dir.nlink = 2;
        out->inode = dir;
        return 0;
    }
    struct vfs_inode *vnode = NULL;
    if (!(nofollow ? vfs_ext4_lookup_nofollow(physical, &vnode) :
                     vfs_ext4_lookup_path(physical, &vnode)) && vnode) {
        out->mount_root = !kstrcmp(logical, "/");
        struct ext4_file st = vnode->ext4;
        st.mode = vnode->mode;
        st.size = vnode->size;
        st.nlink = vnode->nlink;
        st.blocks = vnode->blocks;
        st.atime = vnode->atime;
        st.mtime = vnode->mtime;
        st.ctime = vnode->ctime;
        out->inode = st;
        out->uid = vnode->uid;
        out->gid = vnode->gid;
        out->rdev = vnode->rdev;
        return 0;
    }
    if (kstrcmp(logical, "/etc/passwd") == 0 || kstrcmp(logical, "/etc/group") == 0 ||
        kstrcmp(logical, "/etc/hosts") == 0) {
        struct ext4_file pseudo;
        kmemset(&pseudo, 0, sizeof(pseudo));
        pseudo.mode = 0100444;
        pseudo.nlink = 1;
        pseudo.size = kstrcmp(logical, "/etc/passwd") == 0 ? sizeof(passwd_text) - 1 :
                      kstrcmp(logical, "/etc/group") == 0 ? sizeof(group_text) - 1 :
                      sizeof(hosts_text) - 1;
        out->inode = pseudo;
        return 0;
    }
    return -ENOENT;
}

/**
 * sys_open_tree() - 取得已有路径的 O_PATH 引用。
 * @dirfd: 相对路径的基目录或 AT_FDCWD。
 * @path_addr: 用户路径地址。
 * @flags: 支持 CLONE、CLOEXEC、NOFOLLOW、NO_AUTOMOUNT。
 * Context: 与 openat 共用路径解析及 vnode 引用规则。
 * Return: 成功返回 fd，递归克隆和非目录克隆返回 -EOPNOTSUPP。
 */
int64_t sys_open_tree(int dirfd, uint64_t path_addr, unsigned flags) {
    const unsigned clone = 1U, nofollow = 0x100U, no_automount = 0x800U;
    const unsigned empty_path = 0x1000U, recursive = 0x8000U, cloexec = 02000000U;
    if (flags & ~(clone | nofollow | no_automount | empty_path | recursive | cloexec))
        return -EINVAL;
    if ((flags & recursive) && !(flags & clone)) return -EINVAL;
    if (flags & clone) {
        if (current->euid || !(current->cap_eff & (1UL << 21))) return -EPERM;
        if (flags & recursive) return -EOPNOTSUPP;
        if (!path_addr) return -EFAULT;
        struct vfs_inode *root;
        uint32_t source;
        int err = lookup_fh_target(dirfd, path_addr, ((flags & nofollow) ? 0 : FH_FOLLOW) |
                                   ((flags & empty_path) ? FH_EMPTY : 0), &root, &source);
        if (err) return err;
        return open_detached_tree(source, root, flags & cloexec);
    }
    if (flags & empty_path) return -EOPNOTSUPP;
    unsigned open_flags = O_PATH | (flags & cloexec);
    if (flags & nofollow) open_flags |= 0400000U;
    return sys_openat(dirfd, path_addr, open_flags, 0);
}

/**
 * sys_fstatat() - 按目录 fd 和路径查询对象并写出 kstat。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_address: 输入只读；用户态 NUL 结尾路径地址。
 * @address: 输出；用户态 128 字节 kstat 缓冲区地址。
 * @flags: 输入只读；AT_SYMLINK_NOFOLLOW/AT_EMPTY_PATH 等受支持位。
 * Context: 系统调用上下文；路径查找和后端读取可等待 I/O；调用者须串行化目录变更。
 * Return: 成功返回 0；路径、fd、权限或用户地址错误返回负 errno。
 */
int64_t sys_fstatat(int dirfd, uint64_t path_address, uint64_t address, unsigned flags) {
    struct file_stat st = {0};
    int result = stat_path(dirfd, path_address, flags, &st, 0);
    return result ? result : stat_to_user(&st, address);
}

#ifdef HAL_STATX
/**
 * struct statx_time - 目标 ABI 的秒与纳秒时间字段。
 * @sec: 时间秒数，由文件系统后端提供。
 * @nsec: 秒内纳秒数，范围 0..999999999；未提供精度时为零。
 * @reserved: ABI 保留字段，输出时为零。
 */
struct statx_time { int64_t sec; uint32_t nsec; int32_t reserved; };
/**
 * struct linux_statx - 目标用户 ABI 的 256 字节文件状态记录。
 * @mask: 实际填充的 STATX_* 字段位掩码。
 * @blksize: 推荐 I/O 粒度，单位为字节。
 * @attributes: 文件属性位掩码；未提供时为零。
 * @nlink: 硬链接计数。
 * @uid: 所有者用户 ID；不在 @mask 中声明时无效。
 * @gid: 所属组 ID；不在 @mask 中声明时无效。
 * @mode: 文件类型与权限位掩码。
 * @spare: ABI 对齐保留字段。
 * @ino: 文件系统 inode 编号。
 * @size: 文件逻辑长度，单位为字节。
 * @blocks: 已分配 512 字节块数。
 * @attributes_mask: 已知属性位掩码；未提供时为零。
 * @atime: 最近访问时间，秒与纳秒。
 * @btime: 创建时间；未提供时为零。
 * @ctime: 元数据变更时间，秒与纳秒。
 * @mtime: 内容修改时间，秒与纳秒。
 * @rdev_major: 特殊文件设备主编号。
 * @rdev_minor: 特殊文件设备次编号。
 * @dev_major: 文件系统设备主编号。
 * @dev_minor: 文件系统设备次编号。
 * @reserved: ABI 保留空间；构造时清零。
 *
 * 此结构在系统调用栈上构造后复制给用户，不长期持有内核对象。
 */
struct linux_statx {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t nlink, uid, gid;
    uint16_t mode, spare;
    uint64_t ino, size, blocks, attributes_mask;
    struct statx_time atime, btime, ctime, mtime;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t mnt_id;
    uint32_t dio_mem_align, dio_offset_align;
    uint64_t reserved[12];
};
_Static_assert(sizeof(struct linux_statx) == 256, "statx size");
_Static_assert(offsetof(struct linux_statx, mode) == 28, "statx mode offset");
_Static_assert(offsetof(struct linux_statx, atime) == 64, "statx timestamp offset");
_Static_assert(offsetof(struct linux_statx, rdev_major) == 128, "statx device offset");
_Static_assert(offsetof(struct linux_statx, dio_mem_align) == 152, "statx DIO offset");

/**
 * sys_statx() - 按路径查询并写出目标 ABI 的 statx 记录。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path: 输入只读；用户态 NUL 结尾路径地址。
 * @flags: 输入只读；允许的 AT_* 查找与同步标志。
 * @mask: 输入只读；用户请求的 STATX_* 字段位掩码。
 * @address: 输出；用户态 256 字节 statx 缓冲区地址。
 *
 * 仅通过返回 mask 宣告实际可用的字段；未支持的扩展字段保持零值。
 * Context: 系统调用上下文；路径查找可等待 I/O；调用者须串行化目录变更。
 * Return: 成功返回 0；非法标志、路径或用户地址错误返回负 errno。
 */
int64_t sys_statx(int dirfd, uint64_t path, unsigned flags, unsigned mask, uint64_t address) {
    if ((mask & 0x80000000U) || (flags & ~0x7900U) || (flags & 0x6000U) == 0x6000U)
        return -EINVAL;
    struct file_stat st = {0};
    int result = stat_path(dirfd, path, flags & 0x1100U, &st, 1);
    if (result) return result;
    struct linux_statx stat = {
        .attributes_mask = st.attributes_mask | 0x2000U, /* STATX_ATTR_MOUNT_ROOT */
        .attributes = st.attributes | (st.mount_root ? 0x2000U : 0),
        /* BASIC_STATS 只包含 VFS 快照中实际可用的字段，省略所有权字段。 */
        .mask = 0x7ffU & ~0x18U, .blksize = HAL_PAGE_SIZE, .mode = st.inode.mode,
        .nlink = st.inode.nlink, .ino = st.inode.inode, .size = st.inode.size,
        .blocks = st.inode.blocks, .atime.sec = st.inode.atime,
        .mtime.sec = st.inode.mtime, .ctime.sec = st.inode.ctime,
        .atime.nsec = st.atime_nsec, .mtime.nsec = st.mtime_nsec, .ctime.nsec = st.ctime_nsec,
        .rdev_major = (uint32_t)((st.rdev >> 8) & 0xfffU),
        .rdev_minor = (uint32_t)((st.rdev & 0xffU) | ((st.rdev >> 12) & 0xfff00U)),
        .dev_minor = 1
    };
    if ((mask & 0x2000U) && (stat.mode & 0170000U) == 0060000U &&
        ((stat.rdev_major == 7 && stat.rdev_minor < LOOP_DEV_MAX) ||
         (stat.rdev_major == LOOP_PART_MAJOR && stat.rdev_minor < LOOP_DEV_MAX * LOOP_PART_MAX &&
          loop_size(LOOP_DEV_MAX + stat.rdev_minor)))) {
        stat.mask |= 0x2000U; /* STATX_DIOALIGN */
        stat.dio_mem_align = LOOP_DMA_MASK + 1;
        stat.dio_offset_align = loop_logical_size(loop_disk(stat.rdev_minor));
    }
    return copy_user_out(address, &stat, sizeof(stat));
}
#endif

/**
 * sys_getcwd() - 复制当前工作目录并返回含 NUL 的长度。
 * @address: 输出；用户缓冲区地址，不可为 NULL。
 * @size: 输入只读；用户缓冲区容量，单位为字节。
 * Context: 系统调用上下文；调用者须串行化当前任务 fs_context；用户拷贝可缺页。
 * Return: 成功返回含终止 NUL 的字节数；空间不足返回 -ERANGE，坏地址返回 -EFAULT。
 */
int64_t sys_getcwd(uint64_t address, uint64_t size) {
    const char *cwd = current->cwd, *jail = current->fs->jail;
    size_t root = kstrlen(jail);
    if (root) {
        if (kstrlen(cwd) < root || kmemcmp(cwd, jail, root) ||
            (cwd[root] && cwd[root] != '/')) {
            static const char outside[] = "(unreachable)";
            size_t head = sizeof(outside) - 1, len = kstrlen(cwd) + 1;
            if (head + len > size) return -ERANGE;
            if (copy_user_out(address, outside, head) ||
                copy_user_out(address + head, cwd, len)) return -EFAULT;
            return (int64_t)(head + len);
        }
        cwd = cwd[root] ? cwd + root : "/";
    }
    size_t n = kstrlen(cwd) + 1;
    if (n > size) return -ERANGE;
    if (copy_user_out(address, cwd, n)) return -EFAULT;
    return (int64_t)n;
}

/* Shared search and symlink validation. Publish cwd/root only on success. */
static int resolve_directory(uint64_t path_addr, char logical[256]) {
    char path[256], physical[288];
    int error = copy_path_at(-100, path_addr, path);
    if (error) return error;
    unsigned followed = 0;
resolve_again:
    error = resolve_path(-100, path, logical, physical);
    if (error) return error;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        /* 中间分量和最终目录均须可搜索。相对链接以它所在的目录为基准。 */
        size_t plen = kstrlen(tmp_rel), base = kstrlen(logical) - plen;
        if (!plen && (error = directory_access(mnt->root_inode, 1))) return error;
        for (size_t i = 1; i <= plen; i++) {
            if (tmp_rel[i] && tmp_rel[i] != '/') continue;
            struct vfs_inode *dir = NULL;
            char sep = tmp_rel[i];
            tmp_rel[i] = 0;
            error = tmpfs_lookup(mnt, tmp_rel, &dir);
            tmp_rel[i] = sep;
            if (error) return error;
            if ((dir->mode & 0170000U) == 0120000U) {
                if ((mnt->attrs & VFS_NOSYMFOLLOW) || ++followed > 40) return -ELOOP;
                if (!dir->size) return -ENOENT;
                if (dir->size >= sizeof(path)) return -ENAMETOOLONG;
                char target[256];
                if (tmpfs_read(dir, 0, target, dir->size) != (int)dir->size) return -EIO;
                size_t prefix = target[0] == '/' ? 0 : base + i;
                while (prefix && logical[prefix - 1] != '/') prefix--;
                if (prefix + dir->size + plen - i >= sizeof(path)) return -ENAMETOOLONG;
                /* The directory prefix is already namespace-absolute. */
                size_t cut = prefix ? kstrlen(current->fs->jail) : 0;
                if (cut && (prefix <= cut || kmemcmp(logical, current->fs->jail, cut) ||
                            logical[cut] != '/')) return -EXDEV;
                prefix -= cut;
                kmemcpy(path, logical + cut, prefix);
                kmemcpy(path + prefix, target, dir->size);
                kmemcpy(path + prefix + dir->size, tmp_rel + i, plen - i + 1);
                goto resolve_again;
            }
            error = directory_access(dir, 1);
            if (error) return error;
        }
        return 0;
    }
    int fat_path = fat_path_kind(physical);
    if (fat_path == -2) return -2;
    if (fat_path == 1) {
        return 0;
    }
    struct vfs_inode *vnode = NULL;
    if (vfs_ext4_lookup_path(physical, &vnode) || !vnode) return -2;
    if ((vnode->mode & 0xf000) != 0x4000) return -20;
    return directory_access(vnode, 1);
}

int64_t sys_chdir(uint64_t path_addr) {
    char logical[256];
    int error = resolve_directory(path_addr, logical);
    if (error) return error;
    kmemcpy(current->cwd, logical, kstrlen(logical) + 1);
    return 0;
}

/* ==================== timerfd（timerfd_create/settime/gettime） ==================== */
/**
 * sys_timerfd_create() - 分配共享定时器状态并安装新 fd。
 * @clockid: 输入只读；实现支持的时钟编号。
 * @flags: 输入只读；TFD_NONBLOCK 与 TFD_CLOEXEC 位掩码。
 * Context: 系统调用上下文；调用者须串行化 fd 表；可分配文件和状态页。
 * Return: 成功返回非负 fd；非法参数、fd 耗尽或无内存返回负 errno。
 */
int64_t sys_timerfd_create(int clockid, unsigned flags) {
    if (clockid != 0 && clockid != 1 && clockid != 7 && clockid != 8 && clockid != 9 && clockid != 11) return -EINVAL;
    if (flags & ~(04000U | 02000000U)) return -EINVAL;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    struct timerfd_state *st = frame_alloc();
    if (!st) { file_free(file); return -ENOMEM; }
    st->clockid = clockid;
    wq_init(&st->readers);
    list_init(&st->timer_node);
    file_set_kind(file, FILE_TIMERFD);
    file->refs = 1;
    file->flags = (flags & 04000U);
    file->priv = st;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    return fd;
}

/**
 * timespec_to_ticks() - 将秒和纳秒向上取整为硬件 tick。
 * @ts: 输入只读；两元素秒/纳秒数组，不可为 NULL。
 * Context: 定时器系统调用路径；时钟频率初始化后；不休眠。
 * Return: 非零时间至少为一个 tick；零时间或未知频率返回 0。
 */
static uint64_t timespec_to_ticks(const int64_t ts[2]) {
    uint64_t freq = hal_timer_freq();
    if (!freq || (ts[0] == 0 && ts[1] == 0)) return 0;
    uint64_t t = (uint64_t)ts[0] * freq + ((uint64_t)ts[1] * freq + 999999999UL) / 1000000000UL;
    return t ? t : 1;
}

/**
 * ticks_to_timespec() - 将硬件 tick 分解为秒和纳秒。
 * @ticks: 输入只读；时间长度，单位为 tick。
 * @ts: 输出；调用者持有的两元素秒/纳秒数组，不可为 NULL。
 * Context: 定时器系统调用路径；不休眠。
 */
static void ticks_to_timespec(uint64_t ticks, int64_t ts[2]) {
    uint64_t freq = hal_timer_freq();
    if (!freq || !ticks) { ts[0] = 0; ts[1] = 0; return; }
    ts[0] = (int64_t)(ticks / freq);
    ts[1] = (int64_t)(((ticks % freq) * 1000000000UL) / freq);
}

/**
 * sys_timerfd_settime() - 更新定时器期限与周期并可返回旧值。
 * @fd: 输入只读；有效 timerfd 描述符。
 * @flags: 输入只读；TFD_TIMER_ABSTIME 等受支持位。
 * @new_addr: 输入只读；用户 itimerspec 地址，不可为 NULL。
 * @old_addr: 输出；旧 itimerspec 用户地址，零表示不请求。
 * Context: 系统调用上下文；调用者须串行化打开对象状态；用户拷贝可缺页。
 * Return: 成功返回 0；fd、时间值或用户地址错误返回负 errno。
 */
int64_t sys_timerfd_settime(int fd, unsigned flags, uint64_t new_addr, uint64_t old_addr) {
    if (flags & ~3U) return -EINVAL;
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_TIMERFD || !file->priv) return -EINVAL;
    struct timerfd_state *st = (struct timerfd_state *)file->priv;
    int64_t spec[4]; /* interval[2], value[2] */
    if (copy_user_in(spec, new_addr, sizeof(spec))) return -EFAULT;
    if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L ||
        spec[2] < 0 || spec[3] < 0 || spec[3] >= 1000000000L) return -EINVAL;
    uint64_t now = read_time_ticks();
    if (old_addr) {
        int64_t old[4];
        ticks_to_timespec(st->interval_ticks, &old[0]);
        uint64_t rem = (st->expire_ticks && st->expire_ticks > now) ? (st->expire_ticks - now) : 0;
        ticks_to_timespec(rem, &old[2]);
        if (copy_user_out(old_addr, old, sizeof(old))) return -EFAULT;
    }
    st->interval_ticks = timespec_to_ticks(&spec[0]);
    if (spec[2] == 0 && spec[3] == 0) {
        st->expire_ticks = 0;
    } else if (flags & 1U) { /* TFD_TIMER_ABSTIME */
        uint64_t freq = hal_timer_freq();
        uint64_t want_ns = (uint64_t)spec[2] * 1000000000UL + (uint64_t)spec[3];
        uint64_t base_ns = (st->clockid == 0 || st->clockid == 8) ? realtime_nanoseconds() :
            (freq ? (now / freq) * 1000000000UL + ((now % freq) * 1000000000UL) / freq : 0);
        if (want_ns <= base_ns) st->expire_ticks = now;
        else {
            uint64_t dns = want_ns - base_ns;
            uint64_t dt = freq ? (dns / 1000000000UL) * freq + ((dns % 1000000000UL) * freq + 999999999UL) / 1000000000UL : 1;
            st->expire_ticks = now + (dt ? dt : 1);
        }
    } else {
        st->expire_ticks = now + timespec_to_ticks(&spec[2]);
    }
    timerfd_schedule(st);
    return 0;
}

/**
 * sys_timerfd_gettime() - 读取定时器剩余时间与周期。
 * @fd: 输入只读；有效 timerfd 描述符。
 * @curr_addr: 输出；用户 itimerspec 地址，不可为 NULL。
 * Context: 系统调用上下文；调用者须串行化打开对象状态；用户拷贝可缺页。
 * Return: 成功返回 0；无效 fd、类型或用户地址返回负 errno。
 */
int64_t sys_timerfd_gettime(int fd, uint64_t curr_addr) {
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_TIMERFD || !file->priv) return -EINVAL;
    struct timerfd_state *st = (struct timerfd_state *)file->priv;
    uint64_t now = read_time_ticks();
    int64_t cur[4];
    ticks_to_timespec(st->interval_ticks, &cur[0]);
    uint64_t rem = (st->expire_ticks && st->expire_ticks > now) ? (st->expire_ticks - now) : 0;
    ticks_to_timespec(rem, &cur[2]);
    return copy_user_out(curr_addr, cur, sizeof(cur));
}

/* Path and fd variants share an inode-owned attribute list. Resolve
 * symlinks only for the following variants. A socket fd has no regular
 * user attributes, even when the socket also has a directory entry. */
enum attr_op { ATTR_GET, ATTR_SET, ATTR_LIST, ATTR_REMOVE };

static int attr_parse(uint64_t address, char name[256], const char **suffix) {
    int err = copy_user_string(address, name, 256);
    if (err) return err == -ENAMETOOLONG ? -ERANGE : err;
    if (!name[0]) return -ERANGE;
    size_t n = kstrlen(name);
    for (unsigned i = 1; i <= 6; ++i) {
        const char *prefix = vfs_xattr_prefix(i);
        if (!prefix) continue;
        size_t len = kstrlen(prefix);
        if (len > n || kmemcmp(prefix, name, len)) continue;
        if (n == len) return -EINVAL;
        *suffix = name + len;
        return (int)i;
    }
    return -EOPNOTSUPP;
}

static int attr_admin(void) {
    return !current->euid && (current->cap_eff & (1UL << 21));
}

static int attr_permitted(const struct vfs_inode *v, unsigned idx, int write) {
    if (write && (v->inode_flags & (VFS_IMMUTABLE | VFS_APPEND))) return -EPERM;
    if (idx == 4 && !attr_admin()) return write ? -EPERM : -ENODATA;
    if (idx == 6 && write && !attr_admin()) return -EPERM;
    if (idx != 1) return 0;
    unsigned type = v->mode & 0170000U;
    if (type != 0100000U && type != 0040000U) return write ? -EPERM : -ENODATA;
    if (write && type == 0040000U && (v->mode & 01000U) && v->uid != current->euid &&
        (current->euid || !(current->cap_eff & (1UL << 3)))) return -EPERM;
    unsigned shift = current->euid == v->uid ? 6 : in_effective_group(v->gid) ? 3 : 0;
    if ((v->mode >> shift) & (write ? 2U : 4U)) return 0;
    if (!current->euid && (current->cap_eff & (write ? 2U : 6U))) return 0;
    return -EACCES;
}

static int64_t list_attrs(struct vfs_inode *v, uint64_t address, uint64_t size) {
    uint64_t total = 0;
    for (struct vfs_xattr *x = v->xattrs; x; x = x->next) {
        if (x->index == 4 && !attr_admin()) continue;
        const char *prefix = vfs_xattr_prefix(x->index);
        size_t head = kstrlen(prefix), n = x->len + 1;
        if (size) {
            if (total + head + n > size) return -ERANGE;
            if (copy_user_out(address + total, prefix, head) ||
                copy_user_out(address + total + head, x->name, n)) return -EFAULT;
        }
        total += head + n;
    }
    return (int64_t)total;
}

static int attr_copy(struct vfs_xattr *x, uint64_t address, int write) {
    if (x->size && (address >= HAL_USER_TOP || x->size > HAL_USER_TOP - address)) return -EFAULT;
    for (unsigned off = 0; off < x->size; off += HAL_PAGE_SIZE) {
        unsigned n = x->size - off;
        if (n > HAL_PAGE_SIZE) n = HAL_PAGE_SIZE;
        uint8_t *data = vfs_xattr_data(x, off);
        if (write ? copy_user_in(data, address + off, n) :
                    copy_user_out(address + off, data, n)) return -EFAULT;
    }
    return 0;
}

/* follow < 0 selects an fd. The vnode and mount are stable until return. */
static int64_t do_attr(enum attr_op op, int fd, uint64_t path, int follow, uint64_t key,
                       uint64_t address, uint64_t size, unsigned flags) {
    struct vfs_inode *v;
    uint32_t mid;
    if (flags & ~3U) return -EINVAL;
    if (follow >= 0) {
        if (!path) return -EFAULT;
        int r = lookup_fh_target(-100, path, FH_EXT4 | (follow ? FH_FOLLOW : 0), &v, &mid);
        if (r) return r;
    } else {
        struct open_file *file = fd_io_file(current->fd_table, fd);
        if (!file) return -EBADF;
        if (!file->vnode || (file->kind != FILE_TMPFS && file->kind != FILE_EXT4)) {
            if (file->kind != FILE_SOCKET && file->kind != FILE_UNIX_SOCK) return -EOPNOTSUPP;
            if (op == ATTR_LIST) return 0;
            char label[256];
            const char *part;
            int idx = attr_parse(key, label, &part);
            if (idx < 0) return idx;
            return op == ATTR_GET ? -ENODATA : -EPERM;
        }
        v = file->vnode;
        mid = file->path_mount ? file->path_mount : v->mount_id;
    }
    struct vfs_mount *m = mid ? vfs_mount_by_id(mid) : NULL;
    if (m && m->format == &minix_fs) return op == ATTR_LIST ? 0 : -EOPNOTSUPP;
    if (op == ATTR_LIST) return list_attrs(v, address, size);
    char name[256];
    const char *suffix;
    int idx = attr_parse(key, name, &suffix);
    if (idx < 0) return idx;
    if (op != ATTR_GET && m && m->readonly) return -EROFS;
    int err = attr_permitted(v, idx, op != ATTR_GET);
    if (err) return err;
    if (op == ATTR_GET) {
        struct vfs_xattr *x = vfs_xattr_get(v, idx, suffix);
        if (!x) return -ENODATA;
        if (size && size < x->size) return -ERANGE;
        if (size && attr_copy(x, address, 0)) return -EFAULT;
        return x->size;
    }
    if (op == ATTR_REMOVE) {
        err = vfs_xattr_remove(v, idx, suffix);
    } else {
        if (size > VFS_XATTR_MAX) return -E2BIG;
        if (idx == 6 && !kstrcmp(suffix, "capability")) return -EOPNOTSUPP;
        struct vfs_xattr *x = vfs_xattr_alloc(idx, suffix, (unsigned)size);
        if (!x) return -ENOMEM;
        err = attr_copy(x, address, 1);
        if (!err) err = vfs_xattr_install(v, x, flags);
        if (err) vfs_xattr_free(x);
    }
    if (!err) {
        vfs_stamp(v, realtime_nanoseconds(), VFS_CTIME);
        if (follow < 0) notify_file_event(fd_io_file(current->fd_table, fd), FS_ATTRIB);
        else {
            char logical[256];
            if (m && !vfs_inode_path(m, v, logical))
                notify_path_event(v, mid, logical, FS_ATTRIB);
            else inotify_event(v, NULL, NULL, FS_ATTRIB, 0, !v->nlink);
        }
    }
    return err;
}

int64_t sys_setxattr(uint64_t path, uint64_t key, uint64_t value, uint64_t size, int flags, int follow) {
    return do_attr(ATTR_SET, -100, path, follow, key, value, size, (unsigned)flags);
}
int64_t sys_fsetxattr(int fd, uint64_t key, uint64_t value, uint64_t size, int flags) {
    return do_attr(ATTR_SET, fd, 0, -1, key, value, size, (unsigned)flags);
}
int64_t sys_getxattr(uint64_t path, uint64_t key, uint64_t value, uint64_t size, int follow) {
    return do_attr(ATTR_GET, -100, path, follow, key, value, size, 0);
}
int64_t sys_fgetxattr(int fd, uint64_t key, uint64_t value, uint64_t size) {
    return do_attr(ATTR_GET, fd, 0, -1, key, value, size, 0);
}
int64_t sys_listxattr(uint64_t path, uint64_t list, uint64_t size, int follow) {
    return do_attr(ATTR_LIST, -100, path, follow, 0, list, size, 0);
}
int64_t sys_flistxattr(int fd, uint64_t list, uint64_t size) {
    return do_attr(ATTR_LIST, fd, 0, -1, 0, list, size, 0);
}
int64_t sys_removexattr(uint64_t path, uint64_t key, int follow) {
    return do_attr(ATTR_REMOVE, -100, path, follow, key, 0, 0, 0);
}
int64_t sys_fremovexattr(int fd, uint64_t key) {
    return do_attr(ATTR_REMOVE, fd, 0, -1, key, 0, 0, 0);
}

/* Import vector lengths before the first pipe mutation. A short transfer
 * never rewinds a syscall that has already moved some bytes. */
static int64_t pipe_iov(struct open_file *file, uint64_t address, unsigned count,
                        int write, int nonblock) {
    struct pipe_buffer *p = file->pipe;
    uint64_t requested = 0;
    if (write != (file->kind == FILE_PIPE_WRITE)) return -EBADF;
    if (count && (address >= HAL_USER_TOP || 16UL * count > HAL_USER_TOP - address))
        return -EFAULT;
    for (unsigned i = 0; i < count; i++) {
        uint64_t vec[2];
        if (copy_user_in(vec, address + i * 16UL, sizeof(vec))) return -EFAULT;
        if (vec[1] > INT64_MAX - requested) return -EINVAL;
        requested += vec[1];
    }
    if (!requested) return 0;
    nonblock |= file->flags & 04000U;
    if (write) {
        if (!p->readers) {
            deliver_process_signal(current, 13);
            return -EPIPE;
        }
        if (!pipe_space(p) || (requested <= HAL_PAGE_SIZE && pipe_space(p) < requested))
            return wait_for_io(&p->write_wq, WAIT_PIPE, nonblock);
    } else if (!p->count) {
        return p->writers ? wait_for_io(&p->read_wq, WAIT_PIPE, nonblock) : 0;
    }
    int64_t done = 0, error = 0;
    for (unsigned i = 0; i < count; i++) {
        uint64_t vec[2];
        if (copy_user_in(vec, address + i * 16UL, sizeof(vec))) { error = -EFAULT; break; }
        if (!vec[1]) continue;
        if (vec[0] >= HAL_USER_TOP || vec[1] > HAL_USER_TOP - vec[0]) { error = -EFAULT; break; }
        int64_t n = write ? pipe_write_from_mm(p, current->mm, vec[0], vec[1]) :
                            pipe_read_to_mm(p, current->mm, vec[0], vec[1]);
        if (n < 0) { error = n; break; }
        done += n;
        if ((uint64_t)n < vec[1]) break;
    }
    if (!done) return error;
    if (write) { p->read_seq++; wake_pipe_readers(p); }
    else wake_pipe_writers(p);
    return done;
}

/**
 * sys_vmsplice() - 在管道端点与用户 iovec 间执行分段传输。
 * @fd: 输入只读；管道读端或写端描述符。
 * @iov_addr: 输入只读；用户 iovec 数组地址，零项时可为零。
 * @nr_segs: 输入只读；数组项数，最多 1024。
 * @flags: 输入只读；受支持的 splice 标志位掩码。
 *
 * 当前路径通过普通管道读写复制数据；短传输后停止而不继续后续向量。
 * Context: 系统调用上下文；管道读写可能阻塞；调用者须串行化 fd 与管道状态。
 * Return: 实际传输字节数；无传输时失败返回负 errno。
 */
int64_t sys_vmsplice(int fd, uint64_t iov_addr, uint64_t nr_segs, unsigned flags) {
    if (flags & ~0xfU) return -EINVAL;
    if (nr_segs > 1024U) return -EINVAL;
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_PIPE_READ && file->kind != FILE_PIPE_WRITE) return -EBADF;
    return pipe_iov(file, iov_addr, (unsigned)nr_segs,
                    file->kind == FILE_PIPE_WRITE, flags & 2U);
}

/**
 * sys_openat() - 不带额外路径限制的打开入口。
 */
int64_t sys_openat(int dirfd, uint64_t path_addr, unsigned flags, unsigned mode) {
    return openat_how(dirfd, path_addr, flags, mode, 0);
}

/**
 * sys_openat2() - 验证 open_how 后以指定约束解析路径。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户 NUL 结尾路径地址。
 * @how_addr: 输入只读；用户 open_how 结构地址，不可为零。
 * @size: 输入只读；结构字节数，范围 24..HAL_PAGE_SIZE。
 *
 * 扩展尾部必须全零，未知 resolve 位被拒绝；其余参数再交给 sys_openat()。
 * Context: 系统调用上下文；用户拷贝可缺页，后续打开可等待 I/O。
 * Return: 成功返回 fd；结构、路径或打开错误返回负 errno。
 */
int64_t sys_openat2(int dirfd, uint64_t path_addr, uint64_t how_addr, uint64_t size) {
    if (size < 24UL || size > HAL_PAGE_SIZE) return -EINVAL;
    if (!how_addr) return -EFAULT;
    uint64_t how[3];
    if (copy_user_in(how, how_addr, sizeof(how))) return -EFAULT;
    if (size > 24UL) {
        uint8_t b = 0;
        for (uint64_t off = 24UL; off < size; off++) {
            if (copy_user_in(&b, how_addr + off, 1)) return -EFAULT;
            if (b) return -E2BIG;
        }
    }
    uint64_t flags = how[0], mode = how[1], resolve = how[2];
    if (resolve & ~0x3fUL) return -EINVAL;
    if ((resolve & RESOLVE_BENEATH) && (resolve & RESOLVE_IN_ROOT)) return -EINVAL;
    if (flags > UINT32_MAX || mode > 07777UL) return -EINVAL;
    if (!(flags & (0100UL | 020000000UL)) && mode) return -EINVAL;
    if (resolve & RESOLVE_CACHED) return -EAGAIN;
    return openat_how(dirfd, path_addr, (unsigned)flags, (unsigned)mode, (unsigned)resolve);
}

/* ==================== splice / tee / chroot ==================== */
/* Direct and spliced I/O must use the same permissions, parser and limits.
 * A sysctl value fits in the 64-byte UTS field plus its terminating newline. */
static int ipc_sysctl_read_buf(struct open_file *file, uint64_t off, uint8_t *buf, size_t count) {
    if ((file->flags & 3U) == 1) return -EBADF;
    char text[65];
    size_t len;
    if (!kstrcmp(file->path, "/proc/sys/kernel/domainname")) {
        len = kstrlen(uts_domainname);
        kmemcpy(text, uts_domainname, len);
    } else if (!kstrcmp(file->path, "/proc/sys/fs/pipe-max-size")) {
        len = (size_t)(append_decimal(text, pipe_max_size) - text);
    } else {
        return (int)ipc_proc_read(file->path, off, (char *)buf, count);
    }
    text[len++] = '\n';
    if (off >= len) return 0;
    if (count > len - off) count = len - off;
    kmemcpy(buf, text + off, count);
    return (int)count;
}

static int ipc_sysctl_write_buf(struct open_file *file, uint64_t off, const uint8_t *buf, size_t count) {
    if (!(file->flags & 3U)) return -EBADF;
    if (current->euid) return -EACCES;
    if (!count) return 0;
    if (count > 65 || off) return -EINVAL;
    if (!kstrcmp(file->path, "/proc/sys/kernel/domainname")) {
        size_t len = 0;
        while (len < count && buf[len] && buf[len] != '\n') ++len;
        if (len >= sizeof(uts_domainname)) return -EINVAL;
        kmemcpy(uts_domainname, buf, len);
        uts_domainname[len] = 0;
        return (int)count;
    }
    size_t i = 0;
    while (i < count && (buf[i] == ' ' || buf[i] == '\t')) ++i;
    size_t begin = i;
    uint64_t value = 0;
    while (i < count && buf[i] >= '0' && buf[i] <= '9') {
        unsigned digit = buf[i++] - '0';
        if (value > (UINT64_MAX - digit) / 10) return -EINVAL;
        value = value * 10 + digit;
    }
    if (i == begin) return -EINVAL;
    while (i < count && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n')) ++i;
    if (i != count) return -EINVAL;
    if (!kstrcmp(file->path, "/proc/sys/fs/pipe-max-size")) {
        if (value < HAL_PAGE_SIZE || value > PIPE_MAX_SIZE) return -EINVAL;
        pipe_max_size = round_pipe_size((unsigned)value);
    } else {
        int error = ipc_proc_set(file->path, value);
        if (error) return error;
    }
    return (int)count;
}

static int64_t ipc_sysctl_read(struct open_file *file, int fd, uint64_t addr, uint64_t count) {
    (void)fd;
    uint8_t buf[65];
    if (count > sizeof(buf)) count = sizeof(buf);
    int n = ipc_sysctl_read_buf(file, file->offset, buf, count);
    if (n <= 0) return n;
    if (copy_user_out(addr, buf, (size_t)n)) return -EFAULT;
    file->offset += (unsigned)n;
    return n;
}

static int64_t ipc_sysctl_write(struct open_file *file, int fd, uint64_t addr, uint64_t count) {
    (void)fd;
    uint8_t buf[65];
    if (count > sizeof(buf)) return -EINVAL;
    if (count && copy_user_in(buf, addr, count)) return -EFAULT;
    int n = ipc_sysctl_write_buf(file, file->offset, buf, count);
    if (n > 0) file->offset += (unsigned)n;
    return n;
}

/* Commit only spans accepted by the destination. Pipes retain their own
 * buffer pages, and tee() uses the same traversal without consuming them. */
static int64_t splice_copy(struct open_file *fin, struct open_file *fout,
                           struct pipe_buffer *src, struct pipe_buffer *dst,
                           uint64_t off_in, uint64_t off_out, uint64_t len,
                           unsigned flags, int consume) {
    if (((src || fin->kind == FILE_SOCKET) && off_in) ||
        ((dst || fout->kind == FILE_SOCKET) && off_out)) return -ESPIPE;
    if (src && src == dst) return -EINVAL;
    int64_t in = src ? 0 : (int64_t)fin->offset;
    int64_t out = dst ? 0 : (int64_t)fout->offset;
    if (off_in && copy_user_in(&in, off_in, sizeof(in))) return -EFAULT;
    if (off_out && copy_user_in(&out, off_out, sizeof(out))) return -EFAULT;
    if (in < 0 || out < 0) return -EINVAL;
    int nonblock = (flags & 2U) || (src && (fin->flags & 04000U)) ||
                   (dst && (fout->flags & 04000U));
    if (src && !src->count)
        return src->writers ? wait_for_io(&src->read_wq, WAIT_PIPE, nonblock) : 0;
    if (dst && !dst->readers) {
        deliver_process_signal(current, 13);
        return -EPIPE;
    }
    if (dst && !pipe_space(dst))
        return wait_for_io(&dst->write_wq, WAIT_PIPE, nonblock);
    if (src && len > src->count) len = src->count;
    if (dst && len > pipe_space(dst)) len = pipe_space(dst);
    if (len > INT64_MAX - (uint64_t)in || len > INT64_MAX - (uint64_t)out) return -EINVAL;
    size_t done = 0;
    int err = 0;
    while (done < len) {
        size_t n = len - done;
        uint8_t *from = NULL, *to = NULL;
        if (src) {
            unsigned at = (src->head + (unsigned)done) & (src->pipe_sz - 1U);
            size_t off = at & (HAL_PAGE_SIZE - 1U);
            from = src->pages[at >> HAL_PAGE_SHIFT] + off;
            if (n > HAL_PAGE_SIZE - off) n = HAL_PAGE_SIZE - off;
        }
        if (dst) {
            unsigned at = (dst->head + dst->count) & (dst->pipe_sz - 1U);
            size_t off = at & (HAL_PAGE_SIZE - 1U);
            unsigned pg = at >> HAL_PAGE_SHIFT;
            if (!dst->pages[pg]) dst->pages[pg] = frame_alloc();
            if (!dst->pages[pg]) { err = -ENOMEM; break; }
            to = dst->pages[pg] + off;
            if (n > HAL_PAGE_SIZE - off) n = HAL_PAGE_SIZE - off;
        }
        int transferred;
        if (src && dst) {
            kmemcpy(to, from, n);
            transferred = (int)n;
        } else if (!src && fin->kind == FILE_SOCKET) {
            /* Reserve the destination page before taking bytes out of the socket. */
            int64_t result = loop_socket_recv_kernel(fin, to, n, nonblock || done);
            if (current->state == TASK_SLEEPING) return result;
            transferred = (int)result;
        } else if (!dst && fout->kind == FILE_SOCKET) {
            int64_t result = loop_socket_send_kernel(fout, from, n, nonblock || done);
            if (current->state == TASK_SLEEPING) return result;
            transferred = (int)result;
        } else if (!src && fin->kind == FILE_PROC_SYSCTL) {
            transferred = ipc_sysctl_read_buf(fin, (uint64_t)in + done, to, n);
        } else if (!dst && fout->kind == FILE_PROC_SYSCTL) {
            transferred = ipc_sysctl_write_buf(fout, (uint64_t)out + done, from, n);
        } else if (!src) {
            transferred = fin->kind == FILE_TMPFS ?
                tmpfs_read(fin->vnode, (uint64_t)in + done, to, n) :
                vfs_ext4_read(fin->vnode, (uint64_t)in + done, to, n);
        } else {
            transferred = fout->kind == FILE_TMPFS ?
                tmpfs_write(fout->vnode, (uint64_t)out + done, from, n) :
                vfs_ext4_write(fout->vnode, (uint64_t)out + done, from, n);
        }
        if (transferred <= 0) { err = transferred; break; }
        if (dst) dst->count += (unsigned)transferred;
        done += (size_t)transferred;
        if ((size_t)transferred < n) break;
    }
    if (!done) return err;
    if (src && consume) pipe_consume(src, (unsigned)done);
    if (dst) { dst->read_seq++; wake_pipe_readers(dst); }
    if (src && consume) wake_pipe_writers(src);
    if (!src && (fin->kind == FILE_TMPFS || fin->kind == FILE_EXT4)) {
        file_accessed(fin);
        notify_file_event(fin, 1U);
    }
    if (!dst && (fout->kind == FILE_TMPFS || fout->kind == FILE_EXT4))
        notify_file_event(fout, FS_MODIFY);
    if (!src && fin->kind != FILE_SOCKET) {
        in += (int64_t)done;
        if (off_in) {
            if (copy_user_out(off_in, &in, sizeof(in))) return -EFAULT;
        } else fin->offset = (uint64_t)in;
    }
    if (!dst && fout->kind != FILE_SOCKET) {
        out += (int64_t)done;
        if (off_out) {
            if (copy_user_out(off_out, &out, sizeof(out))) return -EFAULT;
        } else fout->offset = (uint64_t)out;
    }
    return (int64_t)done;
}

/**
 * sys_splice() - 按页在管道、文件或流式端点之间传输。
 * @fd_in: 输入只读；源描述符。
 * @off_in: 输入输出；源文件偏移用户指针，零表示使用共享偏移；管道必须为零。
 * @fd_out: 输入只读；目标描述符。
 * @off_out: 输入输出；目标文件偏移用户指针，零表示使用共享偏移；管道必须为零。
 * @len: 输入只读；请求传输字节数，可返回短计数。
 * @flags: 输入只读；接受 SPLICE_F_* 低四位，其他位返回 -EINVAL。
 *
 * 借用管道数据页，目标写入成功后仅消费实际写出的字节。
 * Context: 系统调用上下文；文件 I/O 可等待设备；调用者须串行化管道与打开对象偏移。
 * Return: 实际写出字节数，EOF 为零；参数、资源或管道状态错误返回负 errno。
 */
int64_t sys_splice(int fd_in, uint64_t off_in, int fd_out, uint64_t off_out, uint64_t len, unsigned flags) {
    if (flags & ~15U) return -EINVAL;
    if (!len) return 0;
    struct open_file *fin = fd_io_file(current->fd_table, fd_in);
    struct open_file *fout = fd_io_file(current->fd_table, fd_out);
    if (!fin || !fout) return -EBADF;
    int in_pipe = (fin->kind == FILE_PIPE_READ);
    int out_pipe = (fout->kind == FILE_PIPE_WRITE);
    if (fin->kind == FILE_PIPE_WRITE || fout->kind == FILE_PIPE_READ) return -EBADF;
    if (!in_pipe && (fin->flags & 3U) == 1) return -EBADF;
    if (!out_pipe && !(fout->flags & 3U)) return -EBADF;
    if (!in_pipe && !out_pipe) return -EINVAL;
    if ((in_pipe && off_in) || (out_pipe && off_out)) return -ESPIPE;
    if (in_pipe && out_pipe && fin->pipe == fout->pipe) return -EINVAL;
    if (!out_pipe && (fout->flags & 02000U)) return -EINVAL;
    /* Validate the other endpoint before blocking on an empty pipe. */
    struct pipe_buffer *src = in_pipe || fin->kind == FILE_UNIX_SOCK ? fin->pipe : NULL;
    struct pipe_buffer *dst = out_pipe ? fout->pipe :
                              fout->kind == FILE_UNIX_SOCK ? fout->peer_pipe : NULL;
    struct open_file *regular = src ? fout : fin;
    if (regular->kind == FILE_SOCKET) {
        if (!regular->socket || regular->socket->type != 1 || !regular->socket->connected)
            return -EINVAL;
    } else if ((!src || !dst) && regular->kind != FILE_PROC_SYSCTL) {
        if ((regular->kind != FILE_TMPFS && regular->kind != FILE_EXT4) ||
            !regular->vnode || (regular->vnode->mode & 0xf000U) != 0x8000U)
            return -EINVAL;
        if (!dst && (regular->vnode->seals & VFS_WRITE_SEALS)) return -EPERM;
        if (!dst && (regular->vnode->inode_flags & VFS_PROTECTED)) return -EPERM;
    }
    int perm = check_read_event(fin);
    if (perm) return perm;
    return splice_copy(fin, fout, src, dst, off_in, off_out, len, flags, 1);
}

/**
 * sys_tee() - 复制源管道数据到另一管道而不推进源读指针。
 * @fd_in: 输入只读；源管道读端描述符。
 * @fd_out: 输入只读；目标管道写端描述符。
 * @len: 输入只读；请求复制字节数。
 * @flags: 输入只读；接受 SPLICE_F_* 低四位，NONBLOCK 控制等待行为。
 * Context: 系统调用上下文；调用者须串行化两个管道的头尾与页生命周期。
 * Return: 实际复制字节数，源 EOF 为零；无空间、无读者或参数错误返回负 errno。
 */
int64_t sys_tee(int fd_in, int fd_out, uint64_t len, unsigned flags) {
    if (flags & ~15U) return -EINVAL;
    struct open_file *fin = fd_file_get(current->fd_table, fd_in);
    struct open_file *fout = fd_file_get(current->fd_table, fd_out);
    if (!fin || !fout) return -EBADF;
    if (fin->kind != FILE_PIPE_READ || fout->kind != FILE_PIPE_WRITE) return -EINVAL;
    if (fin->pipe == fout->pipe) return -EINVAL;
    if (!len) return 0;
    return splice_copy(fin, fout, fin->pipe, fout->pipe, 0, 0, len, flags, 0);
}

/* chroot changes the shared fs root, not the working directory or
 * existing dirfds. The suite's physical prefix stays separate. */
int64_t sys_chroot(uint64_t path_addr) {
    char logical[256];
    int err = resolve_directory(path_addr, logical);
    if (err) return err;
    if (current->euid || !(current->cap_eff & (1UL << 18))) return -EPERM;
    if (!logical[1]) logical[0] = 0;
    kmemcpy(current->fs->jail, logical, kstrlen(logical) + 1);
    return 0;
}

/**
 * sys_eventfd2() - 创建共享计数器并安装 eventfd 描述符。
 * @initval: 输入只读；计数器初始值。
 * @flags: 输入只读；EFD_SEMAPHORE/NONBLOCK/CLOEXEC 位掩码。
 * Context: 系统调用上下文；调用者须串行化 fd 表；可分配状态页。
 * Return: 成功返回 fd；参数、容量或分配错误返回负 errno。
 */
int64_t sys_eventfd2(uint32_t initval, unsigned flags) {
    /* EFD_SEMAPHORE=1, EFD_NONBLOCK=04000, EFD_CLOEXEC=02000000 */
    if (flags & ~(1U | 04000U | 02000000U)) return -EINVAL;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    struct eventfd_state *st = frame_alloc();
    if (!st) { file_free(file); return -ENOMEM; }
    st->count = initval;
    st->semaphore = !!(flags & 1U);
    wq_init(&st->readers);
    wq_init(&st->writers);
    file_set_kind(file, FILE_EVENTFD);
    file->refs = 1;
    file->flags = (flags & 04000U) | 2U; /* O_RDWR | optional O_NONBLOCK */
    file->priv = st;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    return fd;
}

/**
 * sys_epoll_create1() - 创建固定容量的 epoll 实例并安装 fd。
 * @flags: 输入只读；仅接受 EPOLL_CLOEXEC 位。
 * Context: 系统调用上下文；调用者须串行化 fd 表；可分配状态页。
 * Return: 成功返回非负 fd；参数、fd 容量或内存错误返回负 errno。
 */
int64_t sys_epoll_create1(unsigned flags) {
    if (flags & ~02000000U) return -EINVAL;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    struct epoll_instance *inst = frame_alloc();
    if (!inst) { file_free(file); return -ENOMEM; }
    file_set_kind(file, FILE_EPOLL);
    file->refs = 1;
    file->flags = 2U;
    file->priv = inst;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    return fd;
}

/**
 * sys_epoll_ctl() - 增加、删除或修改 epoll 监视项。
 * @epfd: 输入只读；有效 epoll 实例描述符。
 * @op: 输入只读；EPOLL_CTL_ADD/DEL/MOD 操作编号。
 * @fd: 输入只读；待监视的有效描述符，不得等于 @epfd。
 * @event_addr: 输入只读；用户 epoll_event 地址，删除时不读取。
 *
 * 嵌套 epoll 检查环路和五层深度；普通文件不作为可监视目标。
 * Context: 系统调用上下文；调用者须串行化 fd 表与实例注册表。
 * Return: 成功返回 0；重名、未注册、环路、容量或地址错误返回负 errno。
 */
int64_t sys_epoll_ctl(int epfd, int op, int fd, uint64_t event_addr) {
    struct open_file *epfile = fd_file_get(current->fd_table, epfd);
    if (!epfile) return -EBADF;
    if (epfile->kind != FILE_EPOLL || !epfile->priv) return -EINVAL;
    if (fd == epfd) return -EINVAL;
    struct open_file *tfile = fd_file_get(current->fd_table, fd);
    if (!tfile) return -EBADF;
    if (tfile == epfile) return -EINVAL;
    if (tfile->kind == FILE_EXT4 || tfile->kind == FILE_TMPFS) return -EPERM;
    struct epoll_instance *inst = (struct epoll_instance *)epfile->priv;
    struct { uint32_t events; uint32_t pad; uint64_t data; } ev;
    if (op != 2) {
        if (!event_addr) return -EFAULT;
        if (copy_user_in(&ev, event_addr, sizeof(ev))) return -EFAULT;
    }
    int found = -1, free_slot = -1;
    for (unsigned i = 0; i < EPOLL_MAX_ENTRIES; i++) {
        if (inst->entries[i].used && inst->entries[i].fd == fd && inst->entries[i].file == tfile)
            found = (int)i;
        else if (!inst->entries[i].used && free_slot < 0)
            free_slot = (int)i;
    }
    if (op == 1) { /* EPOLL_CTL_ADD */
        if (found >= 0) return -EEXIST;
        if (free_slot < 0) return -ENOMEM;
        if (tfile->kind == FILE_EPOLL && tfile->priv) {
            /* 检查嵌套环路（-ELOOP）与超过 5 层嵌套（-EINVAL） */
            struct epoll_instance *cur_i = (struct epoll_instance *)tfile->priv;
            for (unsigned depth = 1; cur_i; depth++) {
                if (cur_i == inst) return -ELOOP;
                if (depth >= 5) return -EINVAL;
                struct epoll_instance *next_i = NULL;
                for (unsigned k = 0; k < EPOLL_MAX_ENTRIES; k++) {
                    if (cur_i->entries[k].used && cur_i->entries[k].file &&
                        cur_i->entries[k].file->kind == FILE_EPOLL && cur_i->entries[k].file->priv) {
                        if (cur_i->entries[k].file->priv == inst) return -ELOOP;
                        next_i = (struct epoll_instance *)cur_i->entries[k].file->priv;
                    }
                }
                cur_i = next_i;
            }
        }
        struct epoll_entry *entry = &inst->entries[free_slot];
        *entry = (struct epoll_entry){
            .used = 1, .fd = fd, .file = tfile, .events = ev.events, .data = ev.data
        };
        if (!tfile->epoll_watchers.next) list_init(&tfile->epoll_watchers);
        list_add(&entry->watcher, &tfile->epoll_watchers);
        wake_pollers();
        return 0;
    }
    if (op == 2) { /* EPOLL_CTL_DEL */
        if (found < 0) return -ENOENT;
        epoll_detach(&inst->entries[found]);
        return 0;
    }
    if (op == 3) { /* EPOLL_CTL_MOD */
        if (found < 0) return -ENOENT;
        inst->entries[found].events = ev.events;
        inst->entries[found].data = ev.data;
        inst->entries[found].delivered = 0;
        inst->entries[found].disabled = 0;
        wake_pollers();
        return 0;
    }
    return -EINVAL;
}

/**
 * sys_epoll_pwait() - 收集就绪事件并在需要时登记等待。
 * @epfd: 输入只读；有效 epoll 实例描述符。
 * @events_addr: 输出；用户 epoll_event 数组地址。
 * @maxevents: 输入只读；最多写出的事件数，范围为 1..1024。
 * @timeout_ms: 输入只读；毫秒期限，零为立即返回，负值为无限等待。
 * @sigmask_addr: 输入只读；可选用户信号掩码地址，零表示不用。
 * @sigsetsize: 输入只读；有掩码时须为 8 字节。
 * Context: 可阻塞的系统调用路径；调用者须维持实例与当前任务 mm 生命周期。
 * Return: 已写事件数，超时为 0；fd、参数或用户地址错误返回负 errno。
 */
int64_t sys_epoll_pwait(int epfd, uint64_t events_addr, int maxevents, int timeout_ms,
                        uint64_t sigmask_addr, uint64_t sigsetsize) {
    if (maxevents <= 0 || maxevents > 1024) return -EINVAL;
    uint64_t sm = 0;
    if (sigmask_addr) {
        if (sigsetsize != 8) return -EINVAL;
        if (copy_user_in(&sm, sigmask_addr, sizeof(sm))) return -EFAULT;
    }
    struct open_file *epfile = fd_file_get(current->fd_table, epfd);
    if (!epfile) return -EBADF;
    if (epfile->kind != FILE_EPOLL || !epfile->priv) return -EINVAL;
    int64_t ready = epoll_task(current, epfd, events_addr, maxevents);
    if (ready != 0 || timeout_ms == 0) return ready;
    if (sigmask_addr) install_wait_sigmask(sm);
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    uint64_t deadline = 0;
    if (timeout_ms > 0) {
        uint64_t freq = hal_timer_freq();
        uint64_t ticks = freq ? ((uint64_t)timeout_ms * freq + 999UL) / 1000UL : (uint64_t)timeout_ms * 10000UL;
        deadline = read_time_ticks() + (ticks ? ticks : 1);
    }
    current->wait.epoll.epfd = epfd;
    current->wait.epoll.events_addr = events_addr;
    current->wait.epoll.maxevents = maxevents;
    wq_add(&poll_wq, &current->wq_entry, current);
    task_sleep(current, WAIT_EPOLL, deadline);
    return 0;
}

/**
 * sys_memfd_create() - 创建无目录项的 tmpfs 文件并安装 fd。
 * @name_addr: 输入只读；用户 NUL 结尾名称地址。
 * @flags: 输入只读；MFD_CLOEXEC/MFD_ALLOW_SEALING 位掩码。
 *
 * 未允许封印时预置 F_SEAL_SEAL；inode 的初始引用转交打开对象持有。
 * Context: 系统调用上下文；调用者须串行化 fd 表与 inode 生命周期；可分配内存。
 * Return: 成功返回 fd；参数、路径复制、容量或内存错误返回负 errno。
 */
int64_t sys_memfd_create(uint64_t name_addr, unsigned flags) {
    /* MFD_CLOEXEC=1, MFD_ALLOW_SEALING=2 */
    if (flags & ~3U) return -EINVAL;
    char name[250]; /* NAME_MAX - strlen("memfd:") + 1 */
    int err = copy_user_string(name_addr, name, sizeof(name));
    if (err == -ENAMETOOLONG) return -EINVAL;
    if (err) return err;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct vfs_inode *vnode = tmpfs_create_anon();
    if (!vnode) return -ENOMEM;
    vnode->uid = current->euid;
    vnode->gid = current->egid;
    vnode->seals = VFS_MEMFD | ((flags & 2U) ? 0U : F_SEAL_SEAL);
    struct open_file *file = file_alloc();
    if (!file) { vfs_inode_put(vnode); return -ENFILE; }
    file_set_kind(file, FILE_TMPFS);
    file->refs = 1;
    file->flags = 2U; /* O_RDWR */
    file->vnode = vnode;
    file->inode.inode = (uint32_t)vnode->ino;
    file->inode.mode = vnode->mode;
    file->inode.nlink = 0;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 1U);
    return fd;
}

/**
 * sys_truncate() - 按路径调整普通文件长度。
 * @path_addr: 输入只读；用户 NUL 结尾路径地址。
 * @length: 输入只读；非负目标长度，单位为字节。
 *
 * 依挂载路由到 tmpfs 或 EXT4，并按当前有效身份检查写权限。
 * Context: 系统调用上下文；调用者须串行化目录、inode 与页缓存；EXT4 可等待 I/O。
 * Return: 成功返回 0；非法长度、只读挂载、权限或路径错误返回负 errno。
 */
int64_t sys_truncate(uint64_t path_addr, int64_t length) {
    if (length < 0) return -EINVAL;
    char path[256], logical[256], physical[288];
    int err = copy_path_at(-100, path_addr, path);
    if (err) return err;
    err = resolve_path_how(-100, path, logical, physical, 0, 0, 1);
    if (err) return err;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (mnt->readonly) return -EROFS;
        struct vfs_inode *vnode = NULL;
        int r = tmpfs_lookup(mnt, tmp_rel, &vnode);
        if (r) return r;
        if ((vnode->mode & 0xf000U) == 0x4000U) return -EISDIR;
        if (current->euid != 0) {
            unsigned perm = (current->euid == vnode->uid) ? ((vnode->mode >> 6) & 7U) :
                            (current->egid == vnode->gid) ? ((vnode->mode >> 3) & 7U) :
                            (vnode->mode & 7U);
            if (!(perm & 2U)) return -EACCES;
        }
        if (executing_file(vnode)) return -ETXTBSY;
        r = tmpfs_truncate(vnode, (uint64_t)length);
        if (!r) notify_path_event(vnode, mnt->id, logical, FS_MODIFY);
        return r;
    }
    struct vfs_inode *vnode = NULL;
    if (vfs_ext4_lookup_path(physical, &vnode) || !vnode) return -ENOENT;
    if ((vnode->mode & 0xf000U) == 0x4000U) return -EISDIR;
    if (current->euid != 0) {
        unsigned perm = (current->euid == vnode->uid) ? ((vnode->mode >> 6) & 7U) :
                        (current->egid == vnode->gid) ? ((vnode->mode >> 3) & 7U) :
                        (vnode->mode & 7U);
        if (!(perm & 2U)) return -EACCES;
    }
    if (executing_file(vnode)) return -ETXTBSY;
    return vfs_ext4_truncate(vnode, (uint64_t)length);
}

/**
 * sys_readahead() - 预取普通文件的至多 32 个缓存页。
 * @fd: 具有读权限的文件描述符。
 * @offset: 非负起始字节偏移。
 * @count: 建议预取的字节数，按 EOF 截断。
 * Context: EXT4 可能等待读盘，tmpfs 数据已驻留。逐页释放临时引用。
 * Return: 接受预读建议返回 0，描述符或参数错误返回负 errno。
 */
int64_t sys_readahead(int fd, int64_t offset, uint64_t count) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file || (file->flags & 3U) == 1) return -EBADF;
    struct vfs_inode *inode = file->vnode;
    if (!inode || (inode->mode & 0xf000U) != 0x8000U) return -EINVAL;
    if (offset < 0) return -EINVAL;
    if (!count || (uint64_t)offset >= inode->size || file->kind == FILE_TMPFS) return 0;
    if (file->kind != FILE_EXT4) return -EINVAL;
    uint64_t available = inode->size - (uint64_t)offset;
    if (count > available) count = available;
    uint64_t first = (uint64_t)offset >> HAL_PAGE_SHIFT;
    uint64_t last = ((uint64_t)offset + count - 1) >> HAL_PAGE_SHIFT;
    for (uint64_t index = first; index <= last && index - first < 32; index++) {
        struct page *page = pagecache_get_or_read(inode, index, 0);
        if (!page) break; /* 预读是建议，未命中页仍由正常读取处理。 */
        page_put(page);
    }
    return 0;
}

/**
 * sys_fadvise64() - 验证文件建议参数与描述符类型。
 * @fd: 输入只读；有效文件描述符。
 * @offset: 输入只读；建议起始文件偏移，当前实现未使用。
 * @len: 输入只读；非负建议长度，单位为字节。
 * @advice: 输入只读；当前接受 0..5 的建议编号。
 *
 * 注意：当前实现不改变缓存策略；成功仅表示建议被接受。
 * Context: 系统调用上下文；调用者须维持 fd 引用；不主动阻塞。
 * Return: 接受返回 0；参数或不可定位类型返回负 errno。
 */
int64_t sys_fadvise64(int fd, int64_t offset, int64_t len, int advice) {
    (void)offset;
    if (len < 0 || advice < 0 || advice > 5) return -EINVAL;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE ||
        file->kind == FILE_SOCKET || file->kind == FILE_UNIX_SOCK) return -ESPIPE;
    return 0;
}

/**
 * sys_sendfile() - 经单页缓冲从文件向支持的输出对象复制数据。
 * @out_fd: 输入只读；可写的目标描述符。
 * @in_fd: 输入只读；可读普通文件描述符。
 * @offset_addr: 输入输出；可选用户文件偏移地址，零表示共享输入偏移。
 * @count: 输入只读；请求复制字节数。
 *
 * 每轮只占用一页缓冲；短写后停止并保留已传前缀，不声称零拷贝。
 * Context: 系统调用上下文；调用者须串行化两个打开对象偏移；文件 I/O 可等待设备。
 * Return: 实际复制字节数，EOF 为零；无前缀时失败返回负 errno。
 */
int64_t sys_sendfile(int out_fd, int in_fd, uint64_t offset_addr, uint64_t count) {
    struct open_file *fin = fd_io_file(current->fd_table, in_fd);
    struct open_file *fout = fd_io_file(current->fd_table, out_fd);
    if (!fin || !fout) return -EBADF;
    if ((fin->flags & 3U) == 1 || (fout->flags & 3U) == 0) return -EBADF;
    if (fin->kind != FILE_EXT4 && fin->kind != FILE_TMPFS) return -EINVAL;
    if ((fin->inode.mode & 0xf000U) != 0x8000U) return -EINVAL;
    if (fout->flags & 02000U) return -EINVAL;
    if (fout->vnode && (fout->vnode->inode_flags & VFS_PROTECTED)) return -EPERM;
    int64_t pos = (int64_t)fin->offset;
    if (offset_addr && copy_user_in(&pos, offset_addr, sizeof(pos))) return -EFAULT;
    if (pos < 0) return -EINVAL;
    if (!count) return 0;
    int perm = check_read_event(fin);
    if (perm) return perm;
    uint8_t *buf = frame_alloc();
    if (!buf) return -ENOMEM;
    uint64_t done = 0;
    while (done < count) {
        size_t chunk = count - done > HAL_PAGE_SIZE ? HAL_PAGE_SIZE : (size_t)(count - done);
        int nr = fin->kind == FILE_TMPFS
            ? tmpfs_read(fin->vnode, (uint64_t)pos, buf, chunk)
            : vfs_ext4_read(fin->vnode, (uint64_t)pos, buf, chunk);
        if (nr <= 0) {
            if (nr < 0 && !done) { frame_release(buf); return nr; }
            break;
        }
        int nw;
        if (fout->kind == FILE_TMPFS) {
            nw = tmpfs_write(fout->vnode, fout->offset, buf, (size_t)nr);
            if (nw > 0) fout->offset += (uint64_t)nw;
        } else if (fout->kind == FILE_EXT4) {
            nw = vfs_ext4_write(fout->vnode, fout->offset, buf, (size_t)nr);
            if (nw > 0) fout->offset += (uint64_t)nw;
        } else if (fout->kind == FILE_SOCKET) {
            int64_t sent = loop_socket_send_kernel(fout, buf, (size_t)nr, done != 0);
            if (current->state == TASK_SLEEPING) {
                frame_release(buf);
                return sent;
            }
            nw = (int)sent;
        } else if (fout->kind == FILE_DEV_NULL || fout->kind == FILE_DEV_ZERO) {
            nw = nr;
        } else {
            frame_release(buf);
            return done ? (int64_t)done : -EINVAL;
        }
        if (nw <= 0) {
            if (nw < 0 && !done) { frame_release(buf); return nw; }
            break;
        }
        pos += nw;
        done += (uint64_t)nw;
        if (nw < nr) break;
    }
    frame_release(buf);
    if (done) {
        file_accessed(fin);
        notify_file_event(fin, 1U);
        if (fout->kind == FILE_TMPFS || fout->kind == FILE_EXT4)
            notify_file_event(fout, FS_MODIFY);
    }
    if (offset_addr) {
        if (copy_user_out(offset_addr, &pos, sizeof(pos))) return -EFAULT;
    } else fin->offset = (uint64_t)pos;
    return (int64_t)done;
}

/**
 * sys_mknodat() - 创建受支持类型的文件系统节点。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；新节点的用户路径地址。
 * @mode: 输入只读；文件类型与权限位掩码。
 * @dev: 输入只读；特殊文件设备号，普通文件忽略。
 *
 * tmpfs 接受常见类型；EXT4 仅走普通文件创建，设备节点要求特权。
 * Context: 系统调用上下文；调用者须串行化目录、挂载和 dcache；EXT4 可等待 I/O。
 * Return: 成功返回 0；类型、权限、路径或后端错误返回负 errno。
 */
int64_t sys_mknodat(int dirfd, uint64_t path_addr, unsigned mode, uint64_t dev) {
    uint32_t ftype = mode & 0xf000U;
    if (!ftype) ftype = 0100000U;
    if (ftype != 0100000U && ftype != 0010000U && ftype != 0140000U &&
        ftype != 0020000U && ftype != 0060000U) return -EINVAL;
    if ((ftype == 0020000U || ftype == 0060000U) && current->euid != 0) return -EPERM;
    char path[256], logical[256], physical[288];
    int err = copy_path_at(dirfd, path_addr, path);
    if (err) return err;
    err = resolve_path(dirfd, path, logical, physical);
    if (err) return err;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        uint16_t fm = (uint16_t)(ftype | (mode & 07777U));
        struct vfs_inode *vn = NULL;
        int r = tmpfs_mknod(mnt, tmp_rel, fm, &vn);
        if (!r && vn) vn->rdev = dev;
        return r;
    }
    if (ftype != 0100000U) return -EPERM;
    struct ext4_file created;
    int r = ext4_create_path(physical, (mode & 07777U) & ~current->fs->umask, &created);
    if (!r) dcache_invalidate_path(physical);
    return r;
}

/**
 * sys_symlinkat() - 在 tmpfs 挂载内创建符号链接。
 * @target_addr: 输入只读；用户 NUL 结尾链接目标地址。
 * @newdirfd: 输入只读；新链接相对路径的基目录 fd。
 * @linkpath_addr: 输入只读；用户新链接路径地址。
 * Context: 系统调用上下文；调用者须串行化目录与页缓存；可分配内存。
 * Return: 成功返回 0；空目标、路径或后端错误返回负 errno；其他后端返回 -EOPNOTSUPP。
 */
int64_t sys_symlinkat(uint64_t target_addr, int newdirfd, uint64_t linkpath_addr) {
    char target[256], linkpath[256], logical[256], physical[288];
    int err = copy_user_string(target_addr, target, sizeof(target));
    if (err) return err;
    if (!target[0]) return -ENOENT;
    err = copy_path_at(newdirfd, linkpath_addr, linkpath);
    if (err) return err;
    err = resolve_path(newdirfd, linkpath, logical, physical);
    if (err) return err;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS)
        return tmpfs_symlink(mnt, target, tmp_rel);
    return -EOPNOTSUPP;
}

/**
 * sys_linkat() - 在同一 tmpfs 挂载内为 inode 增加硬链接。
 * @olddirfd: 输入只读；源相对路径的基目录 fd。
 * @oldpath_addr: 输入只读；用户源路径地址。
 * @newdirfd: 输入只读；目标相对路径的基目录 fd。
 * @newpath_addr: 输入只读；用户新路径地址。
 * @flags: 输入只读；受支持的 AT_* 链接选项位。
 * Context: 系统调用上下文；调用者须串行化两个目录与 inode nlink。
 * Return: 成功返回 0；跨挂载返回 -EXDEV，其他不支持后端返回 -EOPNOTSUPP。
 */
int64_t sys_linkat(int olddirfd, uint64_t oldpath_addr, int newdirfd,
                   uint64_t newpath_addr, unsigned flags) {
    if (flags & ~(0x400U | 0x1000U)) return -EINVAL;
    struct vfs_inode *node = NULL;
    uint32_t old_mount;
    if (!oldpath_addr || !newpath_addr) return -EFAULT;
    unsigned opts = FH_EXT4 | ((flags & 0x400U) ? FH_FOLLOW : 0);
    if (flags & 0x1000U) {
        char first;
        if (copy_user_in(&first, oldpath_addr, 1)) return -EFAULT;
        if (!first && !(current->cap_eff & (1UL << 2))) return -ENOENT;
        opts |= FH_EMPTY;
    }
    int err = lookup_fh_target(olddirfd, oldpath_addr, opts, &node, &old_mount);
    if (err) return err;
    char newpath[256], logical[256], physical[288], rel[256];
    err = copy_path_at(newdirfd, newpath_addr, newpath);
    if (err) return err;
    err = resolve_path(newdirfd, newpath, logical, physical);
    if (err) return err;
    struct vfs_mount *m = vfs_find_mount(logical, rel, sizeof(rel));
    if ((m ? m->id : 0) != old_mount) return -EXDEV;
    if (!m || m->fs_type != VFS_FS_TMPFS) return -EOPNOTSUPP;
    return tmpfs_link_inode(m, node, rel);
}

/**
 * sys_fchdir() - 将任务工作目录切换到已打开目录的路径。
 * @fd: 输入只读；有效目录描述符。
 * Context: 系统调用上下文；调用者须串行化 fd 表与任务 fs_context。
 * Return: 成功返回 0；无效 fd、非目录、无路径或过长返回负 errno。
 */
int64_t sys_fchdir(int fd) {
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    if ((file->inode.mode & 0xf000U) != 0x4000U) return -ENOTDIR;
    if (file->vnode) {
        int err = directory_access(file->vnode, 1);
        if (err) return err;
    }
    if (!file->path[0]) return -ENOENT;
    size_t len = kstrlen(file->path);
    if (len >= sizeof(current->fs->cwd)) return -ENAMETOOLONG;
    kmemcpy(current->cwd, file->path, len + 1);
    return 0;
}

/**
 * sys_flock() - 按打开对象维护整文件共享或独占锁。
 * @fd: 输入只读；有效文件描述符。
 * @operation: 输入只读；LOCK_SH/EX/UN，允许附加 LOCK_NB 位。
 *
 * 冲突立即返回 -EAGAIN；当前实现对无法识别 inode 的对象直接返回成功。
 * 注意：当前路径不执行阻塞等待，调用者不能据此假定阻塞 LOCK_EX 语义完整。
 * Context: 系统调用上下文；调用者须串行化全局文件锁表与文件关闭。
 * Return: 成功返回 0；无效 fd、冲突或锁表耗尽返回负 errno。
 */
int64_t sys_flock(int fd, int operation) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    int op = operation & ~4; /* 剥离 LOCK_NB(4) */
    if (op != 1 && op != 2 && op != 8) return -EINVAL;
    uint32_t fs_type, mount_id;
    uint64_t ino;
    if (file_lock_id(file, &fs_type, &mount_id, &ino)) return 0;
    if (op == 8) { /* LOCK_UN */
        for (unsigned i = 0; i < FILE_LOCK_MAX; i++)
            if (file_locks[i].used && file_locks[i].owner_tgid && file_locks[i].owner_file == file)
                file_locks[i].used = 0;
        return 0;
    }
    int16_t want = (op == 2) ? 1 : 0; /* LOCK_EX=2 -> WRLCK, LOCK_SH=1 -> RDLCK */
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        struct file_lock_entry *l = &file_locks[i];
        if (!l->used || !l->owner_file || !l->owner_tgid || l->owner_file == file) continue;
        if (l->fs_type == fs_type && l->mount_id == mount_id && l->ino == ino &&
            (want == 1 || l->type == 1))
            return -EAGAIN;
    }
    int slot = -1;
    for (unsigned i = 0; i < FILE_LOCK_MAX; i++) {
        if (file_locks[i].used && file_locks[i].owner_tgid && file_locks[i].owner_file == file) {
            slot = (int)i;
            break;
        }
        if (!file_locks[i].used && slot < 0) slot = (int)i;
    }
    if (slot < 0) return -ENOLCK;
    file_locks[slot] = (struct file_lock_entry){
        .used = 1, .fs_type = fs_type, .mount_id = mount_id, .ino = ino,
        .owner_tgid = current->tgid, .owner_file = file,
        .type = want, .start = 0, .end = UINT64_MAX
    };
    return 0;
}

/**
 * sys_fallocate() - 验证预分配请求并按模式调整文件长度。
 * @fd: 输入只读；可写普通文件描述符。
 * @mode: 预分配、保留大小、打洞、清零或页对齐的区间增删。
 * @offset: 输入只读；非负起点，单位为字节。
 * @len: 输入只读；正数范围长度，单位为字节。
 *
 * 打洞以外的操作沿用稀疏扩展，不实际预留物理块。
 * Context: 系统调用上下文；调用者须串行化 inode 与页缓存；扩展可等待 I/O。
 * Return: 成功返回 0；参数、fd、类型或空间错误返回负 errno。
 */
int64_t sys_fallocate(int fd, int mode, int64_t offset, int64_t len) {
    if (offset < 0 || len <= 0) return -EINVAL;
    enum { KEEP = 1, PUNCH = 2, COLLAPSE = 8, ZERO = 16, INSERT = 32 };
    if ((mode & ~(KEEP | PUNCH | COLLAPSE | ZERO | INSERT))) return -EOPNOTSUPP;
    if ((mode & PUNCH) && mode != (PUNCH | KEEP)) return -EOPNOTSUPP;
    if ((mode & (COLLAPSE | INSERT)) && mode != COLLAPSE && mode != INSERT) return -EINVAL;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file || !(file->flags & 3U)) return -EBADF;
    struct vfs_inode *node = file->vnode;
    if (!node || (file->kind != FILE_EXT4 && file->kind != FILE_TMPFS) ||
        (node->mode & 0170000U) != 0100000U) return -ENODEV;
    if (node->inode_flags & VFS_IMMUTABLE) return -EPERM;
    if ((mode & ~KEEP) && (node->inode_flags & VFS_APPEND)) return -EPERM;
    struct vfs_mount *mnt = file_mount(file);
    if (mnt && mnt->readonly) return -EROFS;
    if (offset > INT64_MAX - len) return -EFBIG;
    uint64_t start = offset, end = start + len, next_size = node->size;
    if (mode == COLLAPSE || mode == INSERT) {
        if ((start | end) & (HAL_PAGE_SIZE - 1)) return -EINVAL;
        if (start >= node->size || (mode == COLLAPSE && end >= node->size)) return -EINVAL;
        if (mode == INSERT && node->size > (uint64_t)(INT64_MAX - len)) return -EFBIG;
        next_size = mode == INSERT ? node->size + len : node->size - len;
    } else if (!(mode & KEEP) && end > node->size) next_size = end;
    int err;
    if (file->kind == FILE_EXT4) {
        if (mode) return -EOPNOTSUPP;
        if (end > INT32_MAX) return -EFBIG;
        if (next_size > node->size && (err = vfs_ext4_truncate(node, next_size))) return err;
        if ((err = vfs_ext4_sync_inode(node))) return err;
    } else {
        if (((mode & ~KEEP) && (node->seals & VFS_WRITE_SEALS)) ||
            (next_size > node->size && (node->seals & F_SEAL_GROW)) ||
            (next_size < node->size && (node->seals & F_SEAL_SHRINK))) return -EPERM;
        struct vfs_mount *owner = vfs_mount_by_id(node->mount_id);
        if (owner && owner->format) {
            if (next_size > UINT32_MAX) return -EFBIG;
            if ((mode & KEEP) && !(mode & PUNCH) && end > node->size) return -EOPNOTSUPP;
        }
        if (mode & PUNCH) {
            pagecache_punch_tmpfs(node, start, end);
        } else if (mode == COLLAPSE || mode == INSERT) {
            err = pagecache_shift_tmpfs(node, start, end, mode == INSERT);
            if (err) return err;
        } else {
            err = pagecache_reserve_tmpfs(node, start, end, mode & ZERO);
            if (err) return err;
        }
        node->size = next_size;
        vfs_stamp(node, realtime_nanoseconds(), VFS_MTIME | VFS_CTIME);
    }
    file->inode.size = node->size;
    notify_file_event(file, FS_MODIFY);
    return 0;
}

/**
 * sys_copy_file_range() - 经一页缓冲在两个普通文件间复制数据。
 * @fd_in: 输入只读；可读源描述符。
 * @off_in_addr: 输入输出；可选源偏移用户指针，零表示共享偏移。
 * @fd_out: 输入只读；可写目标描述符。
 * @off_out_addr: 输入输出；可选目标偏移用户指针，零表示共享偏移。
 * @len: 输入只读；请求复制字节数。
 * @flags: 输入只读；必须为零。
 *
 * 部分传输优先返回已复制字节数；后续偏移写回失败可返回 -EFAULT。
 * Context: 系统调用上下文；调用者须串行化两端偏移；文件 I/O 可等待设备。
 * Return: 实际复制字节数；无前缀时失败返回负 errno。
 */
int64_t sys_copy_file_range(int fd_in, uint64_t off_in_addr, int fd_out, uint64_t off_out_addr,
                            uint64_t len, unsigned flags) {
    if (flags) return -EINVAL;
    struct open_file *fin = fd_io_file(current->fd_table, fd_in);
    struct open_file *fout = fd_io_file(current->fd_table, fd_out);
    if (!fin || !fout) return -EBADF;
    if ((fin->inode.mode & 0170000U) == 0040000U || (fout->inode.mode & 0170000U) == 0040000U)
        return -EISDIR;
    if ((fin->kind != FILE_EXT4 && fin->kind != FILE_TMPFS) ||
        (fout->kind != FILE_EXT4 && fout->kind != FILE_TMPFS)) return -EINVAL;
    if ((fin->inode.mode & 0xf000U) != 0x8000U || (fout->inode.mode & 0xf000U) != 0x8000U)
        return -EINVAL;
    if ((fin->flags & 3U) == 1 || (fout->flags & 3U) == 0 || (fout->flags & 02000U)) return -EBADF;
    if (!fin->vnode || !fout->vnode) return -EINVAL;
    if (fout->kind == FILE_TMPFS) {
        struct vfs_mount *mnt = file_mount(fout);
        if (mnt && mnt->readonly) return -EROFS;
        if (fout->vnode->inode_flags & VFS_PROTECTED) return -EPERM;
    }
    int64_t pin = (int64_t)fin->offset, pout = (int64_t)fout->offset;
    if (off_in_addr && copy_user_in(&pin, off_in_addr, sizeof(pin))) return -EFAULT;
    if (off_out_addr && copy_user_in(&pout, off_out_addr, sizeof(pout))) return -EFAULT;
    if (pin < 0 || pout < 0) return -EINVAL;
    /* 先检查原请求的无符号回绕，再按源 EOF 和目标允许的大小截短。 */
    if (len > UINT64_MAX - (uint64_t)pin || len > UINT64_MAX - (uint64_t)pout)
        return -EOVERFLOW;
    if (len && pout == INT64_MAX) return -EFBIG;
    if ((uint64_t)pin >= fin->vnode->size) len = 0;
    else if (len > fin->vnode->size - pin) len = fin->vnode->size - pin;
    if (len > (uint64_t)(INT64_MAX - pout)) len = (uint64_t)(INT64_MAX - pout);
    if (fin->vnode == fout->vnode && len > (uint64_t)(pin < pout ? pout - pin : pin - pout))
        return -EINVAL;
    if (len > (INT32_MAX & ~(HAL_PAGE_SIZE - 1U))) len = INT32_MAX & ~(HAL_PAGE_SIZE - 1U);
    if (!len) return 0;
    int perm = check_read_event(fin);
    if (perm) return perm;
    uint8_t *buf = frame_alloc();
    if (!buf) return -ENOMEM;
    uint64_t done = 0;
    while (done < len) {
        size_t chunk = len - done > HAL_PAGE_SIZE ? HAL_PAGE_SIZE : (size_t)(len - done);
        int nr = fin->kind == FILE_TMPFS
            ? tmpfs_read(fin->vnode, (uint64_t)pin, buf, chunk)
            : vfs_ext4_read(fin->vnode, (uint64_t)pin, buf, chunk);
        if (nr <= 0) {
            if (nr < 0 && !done) { frame_release(buf); return nr; }
            break;
        }
        int nw = fout->kind == FILE_TMPFS
            ? tmpfs_write(fout->vnode, (uint64_t)pout, buf, (size_t)nr)
            : vfs_ext4_write(fout->vnode, (uint64_t)pout, buf, (size_t)nr);
        if (nw <= 0) {
            if (nw < 0 && !done) { frame_release(buf); return nw; }
            break;
        }
        pin += nw;
        pout += nw;
        done += (uint64_t)nw;
        if (nw < nr) break;
    }
    frame_release(buf);
    if (done) {
        fout->inode.size = fout->vnode->size;
        file_accessed(fin);
        notify_file_event(fin, 1U);
        notify_file_event(fout, FS_MODIFY);
    }
    if (off_in_addr) {
        if (copy_user_out(off_in_addr, &pin, sizeof(pin))) return -EFAULT;
    } else fin->offset = (uint64_t)pin;
    if (off_out_addr) {
        if (copy_user_out(off_out_addr, &pout, sizeof(pout))) return -EFAULT;
    } else fout->offset = (uint64_t)pout;
    return (int64_t)done;
}

/**
 * sys_dup() - 为同一打开对象分配新的描述符。
 * @oldfd: 输入只读；有效源描述符。
 *
 * 新 fd 不继承 CLOEXEC；两个 fd 共享文件偏移与状态标志。
 * Context: 系统调用上下文；调用者须串行化 fd 表与打开对象引用。
 * Return: 成功返回新 fd；无效源或容量不足返回负 errno。
 */
int64_t sys_dup(int oldfd) {
    struct open_file *oldfile = fd_file_get(current->fd_table, oldfd);
    if (!oldfile) return -9;
    int newfd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (newfd < 0) return newfd;
    struct fd_entry *ne = fd_entry_ensure(current->fd_table, newfd);
    ne->file = oldfile;
    ne->flags = 0;
    file_ref(oldfile);
    return newfd;
}

/**
 * sys_dup3() - 将指定 fd 绑定到同一打开对象。
 * @oldfd: 输入只读；有效源描述符。
 * @newfd: 输入只读；目标描述符，必须与 @oldfd 不同。
 * @flags: 输入只读；仅允许 O_CLOEXEC 位。
 *
 * 已占用目标先关闭；新 fd 独立持有 CLOEXEC，偏移仍与源 fd 共享。
 * Context: 系统调用上下文；调用者须串行化 fd 表与打开对象引用。
 * Return: 成功返回 @newfd；参数、fd 或分配错误返回负 errno。
 */
int64_t sys_dup3(int oldfd, int newfd, unsigned flags) {
    if (oldfd == newfd || (flags & ~02000000U)) return -22;
    struct open_file *oldfile = fd_file_get(current->fd_table, oldfd);
    if (!oldfile || newfd < 0 || newfd >= fd_limit()) return -9;
    if (fd_file_get(current->fd_table, newfd)) sys_close(newfd);
    struct fd_entry *ne = fd_entry_ensure(current->fd_table, newfd);
    if (!ne) return -ENOMEM;
    ne->file = oldfile;
    ne->flags = !!(flags & 02000000U);
    file_ref(oldfile);
    return newfd;
}

/* 在串行的任务表临界区检查所有存活的共享映射，包括尚未缺页的区间。 */
static int has_writable_mapping(const struct vfs_inode *node) {
    for (unsigned i = 0; i < task_high_water; i++) {
        const struct task *task = task_at(i);
        if (task->state == TASK_UNUSED || task->state >= TASK_ZOMBIE || !task->mm) continue;
        for (unsigned j = 0; j < task->mm->vma_count; j++) {
            const struct vma *v = &task->mm->vmas[j];
            if (v->vnode == node && v->shared && !v->shared_no_write) return 1;
        }
    }
    return 0;
}

/**
 * sys_fcntl() - 控制 fd 标志、打开对象状态、文件锁、封印和管道容量。
 * @fd: 输入只读；当前任务的有效描述符。
 * @command: 输入只读；F_* 操作编号。
 * @arg: 输入输出；按命令解释为整数、用户 flock 指针或位掩码。
 *
 * fd 的 CLOEXEC 与共享文件状态分开更新；POSIX 锁按 tgid，OFD 锁按
 * 打开对象标识所有者。异步通知接收者与信号编号也属于共享打开对象。
 * Context: 系统调用上下文；调用者须串行化 fd 表、全局锁表和 vnode 封印状态。
 * Return: 查询返回标志、容量或新 fd；设置成功返回 0；失败返回负 errno。
 */
int64_t sys_fcntl(int fd, int command, uint64_t arg) {
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    if (!entry || !entry->file) return -9;
    if (command == 0 || command == 1030) {
        if (arg >= (uint64_t)fd_limit()) return -22;
        int newfd = fd_alloc_slot(current->fd_table, (int)arg, fd_limit());
        if (newfd < 0) return newfd;
        struct fd_entry *ne = fd_entry_ensure(current->fd_table, newfd);
        ne->file = entry->file;
        ne->flags = command == 1030;
        file_ref(entry->file);
        return newfd;
    }
    if (command == 1) return entry->flags;
    if (command == 2) { entry->flags = !!(arg & 1); return 0; }
    if (command == 3) return entry->file->flags;
    if (entry->file->flags & O_PATH) return -EBADF;
    if (command == 4) {
        struct open_file *file = entry->file;
        unsigned mask = 04000U | 02000U;
        if (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE) {
            struct open_file **slot = file->kind == FILE_PIPE_READ ?
                &file->pipe->async_reader : &file->pipe->async_writer;
            *slot = (arg & O_ASYNC) ? file : NULL;
            if (*slot) file->async.fd = fd;
            mask |= O_ASYNC;
        }
        if (file->kind == FILE_DEV_LOOP) mask |= O_DIRECT;
        if (file->kind == FILE_TMPFS && file->vnode) {
            if (((arg ^ file->flags) & 02000U) && (file->vnode->inode_flags & VFS_APPEND))
                return -EPERM;
            if ((arg & ~file->flags & 01000000U) && !inode_owner_or_capable(file->vnode))
                return -EPERM;
            mask |= 01000000U;
        }
        file->flags = (file->flags & ~mask) | ((unsigned)arg & mask);
        return 0;
    }
    if ((command >= 8 && command <= 11) || command == 15 || command == 16 || command == 1026)
        return fcntl_async(entry->file, fd, command, arg);
    if (command == 5 || command == 6 || command == 7 ||
        command == 36 || command == 37 || command == 38) {
        /* POSIX 记录锁(5/6/7) 与 OFD 锁(36/37/38) */
        int is_ofd = (command >= 36);
        int base_cmd = is_ofd ? (command - 31) : command; /* 5=GETLK, 6=SETLK, 7=SETLKW */
        struct { int16_t type; int16_t whence; int64_t start; int64_t len; int32_t pid; } fl;
        if (copy_user_in(&fl, arg, sizeof(fl))) return -EFAULT;
        if (is_ofd && fl.pid != 0) return -EINVAL;
        if (fl.type != 0 && fl.type != 1 && fl.type != 2) return -EINVAL;
        if (fl.whence < 0 || fl.whence > 2) return -EINVAL;
        uint32_t acc = entry->file->flags & 3U;
        if (base_cmd != 5) {
            if (fl.type == 0 && acc == 1) return -EBADF; /* F_RDLCK 需可读 */
            if (fl.type == 1 && acc == 0) return -EBADF; /* F_WRLCK 需可写 */
        }
        int64_t base = 0;
        if (fl.whence == 1) base = (int64_t)entry->file->offset;
        else if (fl.whence == 2) base = entry->file->vnode ? (int64_t)entry->file->vnode->size
                                                           : (int64_t)entry->file->inode.size;
        if (base < 0 || fl.start > INT64_MAX - base) return -EOVERFLOW;
        int64_t s = base + fl.start;
        if (s < 0) return -EINVAL;
        struct file_lock_entry r = {
            .used = 1, .type = fl.type, .start = (uint64_t)s, .end = UINT64_MAX,
            .owner_tgid = is_ofd ? 0 : current->tgid,
            .owner_file = is_ofd ? entry->file : NULL
        };
        if (fl.len > 0) {
            if (fl.len - 1 > INT64_MAX - s) return -EOVERFLOW;
            r.end = r.start + (uint64_t)fl.len - 1;
            if (r.end == INT64_MAX) r.end = UINT64_MAX;
        } else if (fl.len < 0) {
            if (s + fl.len < 0) return -EINVAL;
            r.start = (uint64_t)(s + fl.len);
            r.end = (uint64_t)s - 1;
        }
        if (file_lock_id(entry->file, &r.fs_type, &r.mount_id, &r.ino)) return -EBADF;
        if (base_cmd == 5 && fl.type == 2) return -EINVAL;
        int conflict = fl.type == 2 ? -1 : record_blocker(&r);
        if (base_cmd == 5) {
            fl.type = 2; /* F_UNLCK */
            if (conflict >= 0) {
                const struct file_lock_entry *l = &file_locks[conflict];
                fl.type = l->type;
                fl.whence = 0;
                fl.start = (int64_t)l->start;
                fl.len = l->end == UINT64_MAX ? 0 : (int64_t)(l->end - l->start + 1);
                fl.pid = l->owner_file ? -1 : (int32_t)l->owner_tgid;
            }
            return copy_user_out(arg, &fl, sizeof(fl));
        }
        if (conflict >= 0) {
            if (base_cmd != 7) return -EAGAIN;
            return wait_record_lock((unsigned)conflict, is_ofd ? 0 : file_locks[conflict].owner_tgid);
        }
        return replace_record_lock(r);
    }
    if (command == 1033 || command == 1034) {
        /* F_ADD_SEALS(1033) / F_GET_SEALS(1034) */
        if (entry->file->kind != FILE_TMPFS || !entry->file->vnode ||
            !(entry->file->vnode->seals & VFS_MEMFD)) return -EINVAL;
        if (command == 1034) return (int64_t)(entry->file->vnode->seals & 0x1fU);
        if ((entry->file->flags & 3U) == 0) return -EPERM;
        if (arg & ~0x1fUL) return -EINVAL;
        if (entry->file->vnode->seals & F_SEAL_SEAL) return -EPERM;
        if ((arg & F_SEAL_WRITE) && has_writable_mapping(entry->file->vnode)) return -EBUSY;
        entry->file->vnode->seals |= (uint32_t)(arg & 0x1fUL);
        return 0;
    }
    if (command == 1031 || command == 1032) {
        /* F_SETPIPE_SZ(1031) / F_GETPIPE_SZ(1032) */
        if ((entry->file->kind != FILE_PIPE_READ && entry->file->kind != FILE_PIPE_WRITE) ||
            !entry->file->pipe) return -EBADF;
        struct pipe_buffer *p = entry->file->pipe;
        if (command == 1032) return p->pipe_sz;
        return pipe_resize(p, (unsigned)arg);
    }
    return -22;
}

/**
 * sys_getdents64() - 将目录记录编码为目标 ABI 的 linux_dirent64。
 * @fd: 输入只读；已打开目录描述符。
 * @address: 输出；用户记录缓冲区地址。
 * @count: 输入只读；缓冲区容量，单位为字节。
 *
 * 使用打开对象偏移作为目录 cookie；单条记录必须完整放入用户缓冲区。
 * Context: 系统调用上下文；调用者须串行化目录修改与共享偏移；EXT4 可等待 I/O。
 * Return: 实际写出字节数，目录末尾为 0；fd、容量或用户地址错误返回负 errno。
 */
int64_t sys_getdents64(int fd, uint64_t address, uint64_t count) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (file->kind == FILE_PROC_DIR || file->kind == FILE_PROC_PID_DIR ||
        file->kind == FILE_PROC_PID_FD_DIR || file->kind == FILE_PROC_PID_TASK_DIR) {
        uint64_t done = 0;
        for (;;) {
            uint64_t index = file->offset;
            const char *name = 0;
            char pid_name[21];
            unsigned type = 4;
            if (index == 0) name = ".";
            else if (index == 1) name = "..";
            else if (file->kind == FILE_PROC_DIR) {
                while (index < 2 + task_high_water && task_at((unsigned)(index - 2))->state == TASK_UNUSED) index++;
                if (index >= 2 + task_high_water) break;
                char *end = append_decimal(pid_name, task_at((unsigned)(index - 2))->tid);
                *end = 0; name = pid_name;
            } else if (file->kind == FILE_PROC_PID_TASK_DIR) {
                struct task *leader = proc_task(file->inode.inode);
                uint32_t tgid = leader ? leader->tgid : file->inode.inode;
                while (index < 2 + task_high_water) {
                    struct task *tt = task_at((unsigned)(index - 2));
                    if (tt->state != TASK_UNUSED && tt->state < TASK_ZOMBIE && tt->tgid == tgid) break;
                    index++;
                }
                if (index >= 2 + task_high_water) break;
                char *end = append_decimal(pid_name, task_at((unsigned)(index - 2))->tid);
                *end = 0; name = pid_name; type = 4;
            } else if (file->kind == FILE_PROC_PID_FD_DIR) {
                struct task *t = proc_task(file->inode.inode);
                if (!t || !t->fd_table) break;
                while (index < 2 + FD_MAX && !fd_file_get(t->fd_table, (int)(index - 2))) index++;
                if (index >= 2 + FD_MAX) break;
                char *end = append_decimal(pid_name, index - 2);
                *end = 0; name = pid_name; type = 10; /* DT_LNK */
            } else {
                static const char *const entries[] = {"stat", "status", "cmdline", "statm", "maps", "fd"};
                if (index >= 2 + sizeof(entries) / sizeof(entries[0])) break;
                name = entries[index - 2]; type = kstrcmp(name, "fd") == 0 ? 4 : 8;
            }
            size_t n = kstrlen(name);
            size_t rec = (19 + n + 1 + 7) & ~(size_t)7;
            if (rec > count - done) return done ? (int64_t)done : -22;
            uint8_t record[64];
            kmemset(record, 0, sizeof(record));
            *(uint64_t *)(record + 0) = file->kind == FILE_PROC_DIR && index >= 2 ?
                task_at((unsigned)(index - 2))->tid : file->inode.inode;
            *(uint64_t *)(record + 8) = index + 1;
            *(uint16_t *)(record + 16) = (uint16_t)rec;
            record[18] = (uint8_t)type;
            kmemcpy(record + 19, name, n);
            if (copy_user_out(address + done, record, rec)) return done ? (int64_t)done : -14;
            done += rec;
            file->offset = index + 1;
            if (done == count) break;
        }
        return (int64_t)done;
    }
    if ((file->kind != FILE_EXT4 && file->kind != FILE_TMPFS && file->kind != FILE_FAT_DIR &&
         file->kind != FILE_SYS_LOOP) || (file->inode.mode & 0xf000) != 0x4000) return -20;
    if (count > INT64_MAX || address + count < address) return -22;
    if (file->kind == FILE_TMPFS && file->vnode && file->vnode->nlink == 0) return -ENOENT;
    if (file->kind == FILE_TMPFS && file->vnode && !(file->flags & 01000000U))
        tmpfs_touch_atime(file->vnode, file->path_mount);
    uint64_t done = 0;
    while (done < count) {
        uint64_t next = file->offset;
        struct ext4_dirent entry;
        int result = file->kind == FILE_SYS_LOOP ? loop_dirent(file, &next, &entry) :
                     file->kind == FILE_FAT_DIR ? fat_next_root_entry(&next, &entry) :
                     file->kind == FILE_TMPFS ? tmpfs_next_dirent(file->vnode, &next, &entry) :
                     ext4_next_dirent(&file->inode, &next, &entry);
        if (result < 0) return done ? (int64_t)done : -5;
        if (!result) break;
        size_t rec = (19 + (size_t)entry.name_len + 1 + 7) & ~(size_t)7;
        if (rec > count - done) return done ? (int64_t)done : -22;
        uint8_t record[280];
        kmemset(record, 0, rec);
        *(uint64_t *)(record + 0) = entry.inode;
        *(uint64_t *)(record + 8) = next;
        *(uint16_t *)(record + 16) = (uint16_t)rec;
        /* EXT4's internal file_type uses EXT4_FT_*, unlike Linux DT_*. */
        static const uint8_t types[] = {0, 8, 4, 2, 6, 1, 12, 10};
        record[18] = file->kind == FILE_EXT4 ?
            (entry.type < sizeof(types) ? types[entry.type] : 0) : entry.type;
        kmemcpy(record + 19, entry.name, entry.name_len);
        if (copy_user_out(address + done, record, rec)) return done ? (int64_t)done : -14;
        file->offset = next;
        done += rec;
    }
    return (int64_t)done;
}

/**
 * check_inode_access() - 按 inode 权限位和当前任务凭据检查访问请求。
 * @imode: 输入只读；文件类型与 Unix 权限位。
 * @iuid: 输入只读；inode 所有者用户 ID。
 * @igid: 输入只读；inode 所有者组 ID。
 * @mode: 输入只读；R_OK/W_OK/X_OK 位掩码；零只检查存在性。
 * @use_eff: 输入只读；非零使用有效 UID/GID，否则使用真实身份。
 *
 * root 可读写；普通文件执行仍需至少一处执行位，目录执行不受此限。
 * Context: faccessat 路径；不可休眠；调用者须保持当前凭据和 inode 元数据稳定。
 * Return: 允许返回 0；拒绝返回 -EACCES。
 */
int check_inode_access(uint16_t imode, uint32_t iuid, uint32_t igid, int mode, int use_eff) {
    if (!mode) return 0;
    uint32_t uid = use_eff ? current->euid : current->uid;
    uint32_t gid = use_eff ? current->egid : current->gid;
    if (uid == 0) {
        /* root 始终拥有读/写权限；执行权限对目录总是允许，对普通文件需任一 x 位置位 */
        if ((mode & 1) && (imode & 0xf000U) != 0x4000U && !(imode & 0111U))
            return -EACCES;
        return 0;
    }
    unsigned perm;
    if (uid == iuid) perm = (imode >> 6) & 7U;
    else if (gid == igid || supplementary_member(igid)) perm = (imode >> 3) & 7U;
    else perm = imode & 7U;
    if ((mode & 4) && !(perm & 4U)) return -EACCES;
    if ((mode & 2) && !(perm & 2U)) return -EACCES;
    if ((mode & 1) && !(perm & 1U)) return -EACCES;
    return 0;
}

/**
 * do_faccessat() - 路由虚拟路径、tmpfs、FAT 与 EXT4 的访问检查。
 * @dirfd: 输入只读；相对路径基目录描述符或 AT_FDCWD。
 * @path_addr: 输入只读；用户态 NUL 结尾路径地址。
 * @mode: 输入只读；F_OK/R_OK/W_OK/X_OK 位掩码。
 * @flags: 输入只读；AT_EACCESS 等受支持标志位。
 *
 * tmpfs 路径逐级检查目录搜索权限；伪文件和只读 FAT 根目录按各自规则处理。
 * Context: access 系统调用；路径查找可同步读盘；调用者须串行化命名空间及凭据访问。
 * Return: 允许返回 0；无效标志、路径、权限或用户地址返回负 errno。
 */
static int64_t do_faccessat(int dirfd, uint64_t path_addr, int mode, int flags) {
    if ((mode & ~7) || (flags & ~(0x100 | 0x200))) return -EINVAL;
    int use_eff = !!(flags & 0x200); /* AT_EACCESS */
    char path[256], logical[256], physical[288];
    int result = copy_path_at(dirfd, path_addr, path);
    if (result) return result;
    result = resolve_path_how(dirfd, path, logical, physical, 0, 0, !(flags & 0x100U));
    if (result) return result;
    uint32_t proc_pid;
    struct ext4_file sys_attr;
    if (loop_sysfs(logical, &sys_attr, NULL) >= 0)
        return ((mode & 2) || ((mode & 1) && !(sys_attr.mode & 0111))) ? -EACCES : 0;
    if (!kstrcmp(logical, "/proc/sys/vm/drop_caches"))
        return ((mode & 1) || (mode && (use_eff ? current->euid : current->uid))) ? -EACCES : 0;
    if (is_ipc_sysctl(logical) || !kstrcmp(logical, "/proc/sys/vm/vfs_cache_pressure") || notify_limit(logical))
        return ((mode & 1) || ((mode & 2) && (use_eff ? current->euid : current->uid))) ? -EACCES : 0;
    if (kstrcmp(logical, "/proc") == 0 ||
        kstrcmp(logical, "/proc/config") == 0 ||
        kstrcmp(logical, "/proc/version") == 0 ||
        kstrcmp(logical, "/proc/mounts") == 0 ||
        kstrcmp(logical, "/proc/filesystems") == 0 ||
        kstrcmp(logical, "/dev/loop-control") == 0 ||
        parse_loop_dev(logical) >= 0 ||
        kstrcmp(logical, "/proc/meminfo") == 0 ||
        kstrcmp(logical, "/proc/cpuinfo") == 0 ||
        kstrcmp(logical, "/proc/uptime") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/pid_max") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/tainted") == 0 ||
        kstrcmp(logical, "/proc/cmdline") == 0 ||
        kstrcmp(logical, "/proc/sys/vm/overcommit_memory") == 0 ||
        kstrcmp(logical, "/proc/sys/fs/lease-break-time") == 0 ||
        kstrcmp(logical, "/proc/sys/kernel/core_pattern") == 0 ||
        ipc_proc_entry(logical) >= 0 ||
        kstrcmp(logical, "/sys/devices/system/cpu/online") == 0 ||
        kstrcmp(logical, "/sys/devices/system/cpu/possible") == 0 ||
        kstrcmp(logical, "/sys/devices/system/node/has_normal_memory") == 0 ||
        kstrcmp(logical, "/sys/devices/system/node/online") == 0 ||
        proc_path_kind(logical, &proc_pid) != FILE_EXT4) return mode & 2 ? -13 : 0;
    if (busybox_applet_alias(logical)) {
        char alias_logical[256], alias_physical[288];
        struct ext4_file applet;
        if (resolve_path(-100, "/busybox", alias_logical, alias_physical) ||
            ext4_open_path(alias_physical, &applet)) return -2;
        return (mode & 1) && !(applet.mode & 0111) ? -13 : 0;
    }
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (current->euid != 0) {
            char prefix[256];
            size_t plen = kstrlen(tmp_rel);
            for (size_t i = 1; i < plen; i++) {
                if (tmp_rel[i] == '/') {
                    kmemcpy(prefix, tmp_rel, i); prefix[i] = 0;
                    struct vfs_inode *dir = NULL;
                    if (tmpfs_lookup(mnt, prefix, &dir) == 0 && dir && (dir->mode & 0xf000U) == 0x4000U) {
                        unsigned shift = (current->fsuid == dir->uid) ? 6U : in_effective_group(dir->gid) ? 3U : 0U;
                        if (!((dir->mode >> shift) & 1U)) return -EACCES;
                    }
                }
            }
        }
        struct vfs_inode *vnode = NULL;
        int r = tmpfs_lookup(mnt, tmp_rel, &vnode);
        if (r) return r;
        if ((mode & 2) && mnt->readonly) return -EROFS;
        if ((mode & 2) && (vnode->inode_flags & VFS_IMMUTABLE)) return -EPERM;
        if ((mode & 1) && (mnt->attrs & 8) && (vnode->mode & 0170000U) == 0100000U)
            return -EACCES;
        return check_inode_access(vnode->mode, vnode->uid, vnode->gid, mode, use_eff);
    }
    int fat_path = fat_path_kind(physical);
    if (fat_path == -2) return -2;
    if (fat_path == 1) return mode & 2 ? -13 : 0;
    struct vfs_inode *vnode = NULL;
    if (vfs_ext4_lookup_path(physical, &vnode) || !vnode) return -2;
    return check_inode_access(vnode->mode, vnode->uid, vnode->gid, mode, use_eff);
}

/**
 * sys_faccessat() - 按真实身份检查路径访问权限。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户路径地址。
 * @mode: 输入只读；F_OK/R_OK/W_OK/X_OK 位掩码。
 * Context: 系统调用上下文；路径查找可等待设备；调用者须串行化目录变更。
 * Return: 允许返回 0；路径、权限或用户地址错误返回负 errno。
 */
int64_t sys_faccessat(int dirfd, uint64_t path_addr, int mode) {
    return do_faccessat(dirfd, path_addr, mode, 0);
}

/**
 * sys_faccessat2() - 按指定 AT_* 选项检查路径访问权限。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户路径地址。
 * @mode: 输入只读；F_OK/R_OK/W_OK/X_OK 位掩码。
 * @flags: 输入只读；AT_EACCESS 等受支持选项位。
 * Context: 系统调用上下文；路径查找可等待设备；调用者须串行化目录变更。
 * Return: 允许返回 0；非法标志、路径或权限错误返回负 errno。
 */
int64_t sys_faccessat2(int dirfd, uint64_t path_addr, int mode, int flags) {
    return do_faccessat(dirfd, path_addr, mode, flags);
}

/**
 * sys_close_range() - 关闭一段 fd 或统一设置 CLOEXEC。
 * @first: 输入只读；起始 fd 编号。
 * @last: 输入只读；包含端点的结束 fd 编号，超出 FD_MAX 时截断。
 * @flags: 输入只读；CLOSE_RANGE_CLOEXEC 与受支持标志位。
 * Context: 系统调用上下文；调用者须串行化 fd 表；关闭后端可等待 I/O。
 * Return: 成功返回 0；范围或标志无效返回 -EINVAL。
 */
int64_t sys_close_range(unsigned first, unsigned last, unsigned flags) {
    if (first > last || (flags & ~(2U | 4U))) return -EINVAL;
    /* Publish a private descriptor table only after the complete copy has
     * acquired all OFD references. Shared offsets and status flags survive. */
    if ((flags & 2U) && current->fd_table->refs > 1) {
        struct fd_table *table = fd_table_clone(current->fd_table);
        if (!table) return -ENOMEM;
        current->fd_table->refs--;
        current->fd_table = table;
    }
    unsigned hi = last >= FD_MAX ? FD_MAX - 1 : last;
    for (unsigned fd = first; fd <= hi; fd++) {
        struct fd_entry *e = fd_entry_get(current->fd_table, (int)fd);
        if (!e || !e->file) continue;
        if (flags & 4U) e->flags = 1; /* CLOSE_RANGE_CLOEXEC */
        else sys_close((int)fd);
    }
    return 0;
}

/* 文件句柄与通知标记共用同一套路径和符号链接解析规则。mount 是本次
 * 访问的挂载号，inode->mount_id 标识底层卷，绑定挂载时两者可以不同。 */
int lookup_fh_target(int dirfd, uint64_t address, unsigned options,
                     struct vfs_inode **node, uint32_t *mount) {
    char input[256] = "", path[256], physical[288], rel[256];
    int err = address ? copy_path_at(dirfd, address, input) : 0;
    if (err) return err;
    if (!address || (!input[0] && (options & FH_EMPTY) && dirfd != -100)) {
        struct open_file *file = fd_file_get(current->fd_table, dirfd);
        if (!file) return -EBADF;
        if (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE)
            return address ? -EOPNOTSUPP : -EINVAL;
        if (!file->vnode || (file->kind != FILE_TMPFS &&
            !(file->kind == FILE_EXT4 && (options & FH_EXT4)))) return -EOPNOTSUPP;
        *node = file->vnode;
        *mount = file->path_mount ? file->path_mount : (*node)->mount_id;
        return 0;
    }
    if (!input[0] && (options & FH_EMPTY)) input[0] = '.';
    err = resolve_path(dirfd, input, path, physical);
    if (err) return err;
    for (unsigned hop = 0; ; hop++) {
        struct vfs_mount *mnt = vfs_find_mount(path, rel, sizeof(rel));
        if (!mnt) {
            if (!(options & FH_EXT4)) return -EOPNOTSUPP;
            *mount = 0;
            size_t i = kstrlen(physical);
            if ((options & FH_FOLLOW) || !i || physical[i - 1] == '/')
                return vfs_ext4_lookup_path(physical, node);
            /* 普通 EXT4 路径查找会跟随末级符号链接；此处单独查最后的名字。 */
            while (i && physical[i - 1] != '/') i--;
            if (!i) return -ENOENT;
            physical[i - 1] = 0;
            struct vfs_inode *parent;
            err = vfs_ext4_lookup_path(i == 1 ? "/" : physical, &parent);
            if (err) return err;
            if ((parent->mode & 0170000U) != 0040000U) return -ENOTDIR;
            struct ext4_file ef;
            if (ext4_lookup_child(parent->ino, physical + i, kstrlen(physical + i), &ef))
                return -ENOENT;
            *node = vfs_ext4_get_inode(&ef);
            return *node ? 0 : -ENOMEM;
        }
        *mount = mnt->id;
        err = tmpfs_lookup(mnt, rel, node);
        if (err || !(options & FH_FOLLOW) || ((*node)->mode & 0170000U) != 0120000U)
            return err;
        if (hop == 40 || (mnt->attrs & VFS_NOSYMFOLLOW)) return -ELOOP;
        if ((*node)->size >= sizeof(rel)) return -ENAMETOOLONG;
        int len = tmpfs_read(*node, 0, rel, sizeof(rel) - 1);
        if (len <= 0) return len < 0 ? len : -ENOENT;
        rel[len] = 0;
        size_t prefix = rel[0] == '/' ? 0 : kstrlen(path);
        while (prefix && path[prefix - 1] != '/') prefix--;
        if (prefix + (size_t)len >= sizeof(input)) return -ENAMETOOLONG;
        kmemcpy(input, path, prefix);
        kmemcpy(input + prefix, rel, len + 1);
        err = resolve_path(-100, input, path, physical);
        if (err) return err;
    }
}

/**
 * sys_name_to_handle_at() - 将路径编码为 VFS 文件句柄和挂载标识。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户路径地址。
 * @handle_addr: 输入输出；用户 file_handle 缓冲区地址。
 * @mount_id_addr: 输出；用户挂载标识地址。
 * @flags: 输入只读；受支持的 AT_* 位掩码。
 *
 * 句柄空间不足时先回写所需长度再返回 -EOVERFLOW。
 * Context: 系统调用上下文；调用者须串行化目录与 inode 生命周期。
 * Return: 成功返回 0；容量、路径或用户地址错误返回负 errno。
 */
int64_t sys_name_to_handle_at(int dirfd, uint64_t path_addr, uint64_t handle_addr,
                              uint64_t mount_id_addr, unsigned flags) {
    /* AT_EMPTY_PATH、AT_SYMLINK_FOLLOW、AT_HANDLE_FID */
    if (flags & ~(0x1000U | 0x400U | 0x200U)) return -EINVAL;
    if (!path_addr) return -EFAULT;
    struct { uint32_t handle_bytes; int32_t handle_type; } hdr;
    if (copy_user_in(&hdr, handle_addr, sizeof(hdr))) return -EFAULT;
    if (hdr.handle_bytes > 128U) return -EINVAL;
    struct vfs_inode *vnode;
    uint32_t mid;
    unsigned options = FH_EXT4 | (flags & 0x1000U ? FH_EMPTY : 0) |
                       (flags & 0x400U ? FH_FOLLOW : 0);
    int r = lookup_fh_target(dirfd, path_addr, options, &vnode, &mid);
    if (r) return r;
    if (copy_user_out(mount_id_addr, &mid, sizeof(mid))) return -EFAULT;
    uint32_t need = (uint32_t)sizeof(struct vfs_file_handle_payload);
    if (hdr.handle_bytes < need) {
        hdr.handle_bytes = need;
        if (copy_user_out(handle_addr, &hdr.handle_bytes, sizeof(hdr.handle_bytes))) return -EFAULT;
        return -EOVERFLOW;
    }
    hdr.handle_bytes = need;
    hdr.handle_type = 1;
    struct vfs_file_handle_payload pl = vfs_handle(vnode);
    if (copy_user_out(handle_addr, &hdr, sizeof(hdr)) ||
        copy_user_out(handle_addr + sizeof(hdr), &pl, sizeof(pl))) return -EFAULT;
    return 0;
}

/**
 * sys_open_by_handle_at() - 按文件句柄重新定位 inode 并安装打开对象。
 * @mount_fd: 输入只读；挂载相关 fd，或实现允许的 AT_FDCWD 值。
 * @handle_addr: 输入只读；用户 file_handle 结构地址。
 * @flags: 输入只读；打开访问与 CLOEXEC 等标志位掩码。
 * Context: 系统调用上下文；仅特权任务；调用者须串行化 inode 缓存与 fd 表。
 * Return: 成功返回新 fd；过期句柄返回 -ESTALE，其余失败返回负 errno。
 */
int64_t sys_open_by_handle_at(int mount_fd, uint64_t handle_addr, unsigned flags) {
    if (current->euid || !(current->cap_eff & (1UL << 2))) return -EPERM; /* CAP_DAC_READ_SEARCH */
    struct vfs_mount *mnt = NULL;
    if (mount_fd == -100) {
        mnt = vfs_find_mount(current->cwd, NULL, 0);
    } else {
        struct open_file *at = fd_file_get(current->fd_table, mount_fd);
        if (!at) return -EBADF;
        if (!at->vnode || (at->kind != FILE_TMPFS && at->kind != FILE_EXT4)) return -ESTALE;
        if (at->kind == FILE_TMPFS) {
            mnt = vfs_mount_by_id(at->path_mount ? at->path_mount : at->vnode->mount_id);
            if (!mnt) return -ESTALE;
        }
    }
    struct { uint32_t handle_bytes; int32_t handle_type; } hdr;
    if (copy_user_in(&hdr, handle_addr, sizeof(hdr))) return -EFAULT;
    if (hdr.handle_bytes != sizeof(struct vfs_file_handle_payload) || hdr.handle_type != 1)
        return -EINVAL;
    struct vfs_file_handle_payload pl;
    if (copy_user_in(&pl, handle_addr + sizeof(hdr), sizeof(pl))) return -EFAULT;
    /* 用户可任意构造句柄，禁止根据其载荷绕过 mount_fd 选取别的卷。 */
    if (mnt) {
        if (!mnt->root_inode || pl.fs_type != mnt->fs_type ||
            pl.mount_id != mnt->root_inode->mount_id) return -ESTALE;
    } else if (pl.mount_id || pl.fs_type != VFS_FS_EXT4 || pl.ino > UINT32_MAX) {
        return -ESTALE;
    }
    struct vfs_inode *vnode = vfs_icache_get(pl.mount_id, pl.ino);
    if (!vnode && pl.fs_type == VFS_FS_EXT4) {
        struct ext4_file ef;
        if (ext4_stat_inode((uint32_t)pl.ino, &ef) == 0)
            vnode = vfs_ext4_get_inode(&ef);
    }
    if (!vnode || vnode->fs_type != pl.fs_type || !vnode->nlink) return -ESTALE;
    if (flags & O_PATH) flags &= O_PATH | 0200000U | 0400000U | 02000000U;
    unsigned access = flags & 3U;
    if (access == 3) return -EINVAL;
    unsigned type = vnode->mode & 0170000U;
    if (type == 0120000U && !(flags & O_PATH)) return -ELOOP;
    if (type != 0040000U && (flags & 0200000U)) return -ENOTDIR;
    if (type == 0040000U && (access || (flags & 01000U))) return -EISDIR;
    if (mnt && mnt->readonly && (access || (flags & 01000U))) return -EROFS;
    char path[256] = "";
    if (mnt) {
        int r = check_open_access(vnode, flags);
        if (!r) r = check_open_flags(vnode, flags);
        if (r) return r;
        r = vfs_inode_path(mnt, vnode, path);
        if (r) return r;
        if (!(flags & O_PATH)) {
            r = fanotify_permission(vnode, mnt->id, path, FAN_OPEN_PERM, 0);
            if (r) return r;
        }
    }
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    if (flags & 01000U) {
        int r = mnt ? tmpfs_truncate(vnode, 0) : vfs_ext4_truncate(vnode, 0);
        if (r) { file_free(file); return r; }
    }
    file_set_kind(file, vnode->fs_type == VFS_FS_TMPFS ? FILE_TMPFS : FILE_EXT4);
    file->refs = 1;
    file->flags = flags & ~(0300U | 01000U | 02000000U);
    file->path_mount = mnt ? mnt->id : 0;
    kmemcpy(file->path, path, kstrlen(path) + 1);
    file->vnode = vnode;
    vfs_inode_get(vnode);
    if (vnode->fs_type == VFS_FS_TMPFS) {
        file->inode.inode = (uint32_t)vnode->ino;
        file->inode.mode = vnode->mode;
        file->inode.size = vnode->size;
        file->inode.nlink = vnode->nlink;
    } else {
        file->inode = vnode->ext4;
        file->inode.size = vnode->size;
    }
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    if (!(flags & O_PATH)) {
        notify_file_event(file, 0x20U);
        if (flags & 01000U) notify_file_event(file, FS_MODIFY);
    }
    return fd;
}

/**
 * sys_pidfd_open() - 为存活的进程创建 pidfd 描述符。
 * @pid: 输入只读；正数进程编号，线程编号不接受。
 * @flags: 输入只读；当前仅接受 NONBLOCK 位。
 * Context: 系统调用上下文；调用者须串行化任务表与 fd 表。
 * Return: 成功返回新 fd；进程不存在、参数或资源错误返回负 errno。
 */
int64_t sys_pidfd_open(int pid, unsigned flags) {
    if (pid <= 0 || (flags & ~04000U)) return -EINVAL;
    struct task *t = proc_task((uint32_t)pid);
    if (!t || t->state == TASK_UNUSED || t->state == TASK_DEAD) return -ESRCH;
    if (t->is_thread) return -EINVAL;
    return install_pidfd(t, flags);
}

/* clone3 publishes its pidfd before the child can become runnable. */
int install_pidfd(struct task *t, unsigned flags) {
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    file_set_kind(file, FILE_PIDFD);
    file->refs = 1;
    file->flags = flags;
    file->inode.inode = t->tid;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = 1; /* O_CLOEXEC 默认置位 */
    return fd;
}

/* pidfd_getfd shares the open description, including its current offset.
 * PID lookup, permission check and reference acquisition are serialized. */
int64_t sys_pidfd_getfd(int pidfd, int targetfd, unsigned flags) {
    if (flags) return -EINVAL;
    struct open_file *pf = fd_file_get(current->fd_table, pidfd);
    if (!pf || pf->kind != FILE_PIDFD) return -EBADF;
    struct task *target = proc_task(pf->inode.inode);
    if (!target || target->state >= TASK_ZOMBIE || !target->fd_table) return -ESRCH;
    if (!vm_access_permitted(target)) return -EPERM;
    struct open_file *file = fd_file_get(target->fd_table, targetfd);
    if (!file) return -EBADF;
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    file_ref(file);
    entry->file = file;
    entry->flags = 1; /* FD_CLOEXEC */
    return fd;
}

/**
 * sys_pidfd_send_signal() - 对 pidfd 指向的存活进程投递信号。
 * @pidfd: 输入只读；有效 pidfd 描述符。
 * @sig: 输入只读；信号编号，范围 0..64。
 * @info_addr: 输入只读；可选用户 siginfo 地址，零表示默认来源。
 * @flags: 输入只读；当前必须为零。
 *
 * 拒绝用户伪造非负内核 si_code，再复用统一 kill 路径。
 * Context: 系统调用上下文；调用者须串行化任务生命周期与信号状态。
 * Return: 成功返回 0；无效 fd、目标或信息返回负 errno。
 */
int64_t sys_pidfd_send_signal(int pidfd, int sig, uint64_t info_addr, unsigned flags) {
    if (flags || sig < 0 || sig > 64) return -EINVAL;
    struct open_file *file = fd_file_get(current->fd_table, pidfd);
    if (!file || (file->kind != FILE_PIDFD && file->kind != FILE_PROC_PID_DIR))
        return -EBADF;
    return queue_user_signal((int)file->inode.inode, 0, sig, info_addr, 1);
}

/* 与 /proc/mounts 一致。procfs 不分配数据块，也没有固定的 inode 池。 */
static int virtual_statfs_out(uint64_t out, int tree) {
    uint64_t fields[15] = {
        [0] = tree == 2 ? 0x62656572 : 0x9fa0, /* SYSFS_MAGIC / PROC_SUPER_MAGIC */
        [1] = HAL_PAGE_SIZE, [8] = 255, [9] = HAL_PAGE_SIZE,
        [10] = 0x20 | 2 | 4 | 8 /* ST_VALID | ST_NOSUID | ST_NODEV | ST_NOEXEC */
    };
    return copy_user_out(out, fields, sizeof(fields));
}

/* tmpfs 不单设 inode 配额，两个查询入口共享页统计和挂载属性。 */
static int tmpfs_statfs_out(const struct vfs_mount *mnt, uint64_t out) {
    uint64_t fields[15] = {0};
    fields[0] = 0x01021994UL; /* TMPFS_MAGIC */
    fields[1] = fields[9] = HAL_PAGE_SIZE;
    const struct vfs_mount *owner = mnt->bound && mnt->root_inode ?
        vfs_mount_by_id(mnt->root_inode->mount_id) : mnt;
    if (!owner) return -ESTALE;
    fields[2] = owner->page_limit;
    fields[3] = fields[4] = owner->page_limit > owner->resident_pages ?
        owner->page_limit - owner->resident_pages : 0;
    fields[8] = VFS_NAME_MAX - 1;
    if (mnt->loop_image) {
        kmemset(fields, 0, sizeof(fields));
        int err = mnt->format->stat(mnt, fields);
        if (err) return err;
    }
    fields[7] = ((uint64_t)mnt->root_inode->fs_type << 32) | mnt->root_inode->mount_id;
    fields[10] = tmpfs_stat_flags(mnt);
    return copy_user_out(out, fields, sizeof(fields));
}

/**
 * sys_statfs() - 查询路径所属后端的文件系统统计信息。
 * @path_address: 输入只读；用户 NUL 结尾路径地址。
 * @out: 输出；用户 statfs 缓冲区地址，至少容纳 15 个 64 位字段。
 *
 * tmpfs 使用所属挂载实际的页配额；EXT4 读取超级块视图。路径必须真实存在。
 * Context: 系统调用上下文；调用者须串行化挂载与路径变更；EXT4 可等待设备。
 * Return: 成功返回 0；路径、权限或用户地址错误返回负 errno。
 */
int64_t sys_statfs(uint64_t path_address, uint64_t out) {
    char path[256], logical[256], physical[288];
    int result = copy_path_at(-100, path_address, path);
    if (result) return result;
    result = resolve_path_how(-100, path, logical, physical, 0, 0, 1);
    if (result) return result;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (current->euid != 0) {
            char prefix[256];
            size_t plen = kstrlen(tmp_rel);
            for (size_t i = 1; i < plen; i++) {
                if (tmp_rel[i] == '/') {
                    kmemcpy(prefix, tmp_rel, i); prefix[i] = 0;
                    struct vfs_inode *dir = NULL;
                    if (tmpfs_lookup(mnt, prefix, &dir) == 0 && dir && (dir->mode & 0xf000U) == 0x4000U) {
                        unsigned shift = (current->fsuid == dir->uid) ? 6U : in_effective_group(dir->gid) ? 3U : 0U;
                        if (!((dir->mode >> shift) & 1U)) return -EACCES;
                    }
                }
            }
        }
        struct vfs_inode *vnode = NULL;
        int tr = tmpfs_lookup(mnt, tmp_rel, &vnode);
        if (tr) return tr;
        return tmpfs_statfs_out(mnt, out);
    }
    int tree = virtual_tree(logical);
    if (tree == 1 || tree == 2) {
        struct file_stat st = {0};
        result = stat_resolved(logical, physical, &st, 0);
        return result ? result : virtual_statfs_out(out, tree);
    }
    if (busybox_applet_alias(logical)) {
        result = resolve_path(-100, "/busybox", logical, physical);
        if (result) return result;
    }
    struct vfs_inode *vnode = NULL;
    if (vfs_ext4_lookup_path(physical, &vnode)) return -ENOENT;
    uint64_t fields[15];
    ext4_statfs(fields);
    return copy_user_out(out, fields, sizeof(fields));
}

/**
 * sys_fstatfs() - 按打开描述符写出文件系统统计记录。
 * @fd: 输入只读；当前任务的有效描述符。
 * @out: 输出；用户 statfs 缓冲区地址。
 *
 * 已挂载的 tmpfs 从实际挂载实例取属性，其他对象沿用原 EXT4 统计路径。
 * Context: 系统调用上下文；调用者须维持 fd 表；用户拷贝可缺页。
 * Return: 成功返回 0；无效 fd 或用户地址返回负 errno。
 */
int64_t sys_fstatfs(int fd, uint64_t out) {
    struct open_file *file = fd_file_get(current->fd_table, fd);
    if (!file) return -EBADF;
    uint64_t fields[15];
    if (file->kind == FILE_DETACHED_MOUNT) {
        struct vfs_mount *mnt = mount_fd_tree(file);
        return mnt ? tmpfs_statfs_out(mnt, out) : -ESTALE;
    }
    if (file->kind == FILE_TMPFS && file->vnode) {
        struct vfs_mount *mnt = vfs_mount_by_id(file->path_mount ? file->path_mount : file->vnode->mount_id);
        if (mnt) return tmpfs_statfs_out(mnt, out);
    }
    int tree = virtual_tree(file->path);
    if (file->kind != FILE_EXT4 && (tree == 1 || tree == 2))
        return virtual_statfs_out(out, tree);
    ext4_statfs(fields);
    return copy_user_out(out, fields, sizeof(fields));
}

static int64_t copy_link_target(struct vfs_inode *node, uint64_t addr, size_t count) {
    if (!node || (node->mode & 0170000U) != 0120000U) return -EINVAL;
    if (count > node->size) count = node->size;
    if (count > HAL_PAGE_SIZE) return -ENAMETOOLONG;
    char local[256];
    char *dst = count <= sizeof(local) ? local : frame_alloc();
    if (!dst) return -ENOMEM;
    int n;
    if (node->fs_type == VFS_FS_TMPFS) n = tmpfs_read(node, 0, dst, count);
    else if (node->fs_type == VFS_FS_EXT4)
        n = ext4_read_link((uint32_t)node->ino, dst, count) ? -EIO : (int)count;
    else n = -EOPNOTSUPP;
    if (n > 0 && copy_user_out(addr, dst, (size_t)n)) n = -EFAULT;
    if (dst != local) frame_release(dst);
    return n;
}

/**
 * sys_readlinkat() - 读取 proc、tmpfs 或 EXT4 符号链接目标。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户 NUL 结尾链接路径地址。
 * @buf_addr: 输出；用户目标文本缓冲区地址。
 * @bufsiz: 输入只读；缓冲区容量，单位为字节，必须非零。
 *
 * 最多复制 @bufsiz 字节，不追加终止 NUL；普通 EXT4 非链接对象返回 -EINVAL。
 * Context: 系统调用上下文；调用者须串行化路径与 inode 生命周期；查找可等待设备。
 * Return: 实际复制字节数；路径、类型或用户地址错误返回负 errno。
 */
int64_t sys_readlinkat(int dirfd, uint64_t path_addr, uint64_t buf_addr, uint64_t bufsiz) {
    if ((int32_t)bufsiz <= 0) return -EINVAL;
    bufsiz = (uint32_t)bufsiz;
    char path[256], logical[256], physical[288];
    int err = copy_path_at(dirfd, path_addr, path);
    if (err) return err;
    if (!path[0]) {
        if (dirfd == -100) return -ENOENT;
        struct open_file *f = fd_file_get(current->fd_table, dirfd);
        if (!f) return -EBADF;
        if (!f->vnode || (f->vnode->mode & 0170000U) != 0120000U) return -ENOENT;
        return copy_link_target(f->vnode, buf_addr, bufsiz);
    }
    err = resolve_path(dirfd, path, logical, physical);
    if (err) return err;
    const char *target = NULL;
    if (kstrcmp(logical, "/proc/self/exe") == 0) {
        target = current->exe_path[0] ? current->exe_path : "/busybox";
    } else if (!kmemcmp(logical, "/proc/self/fd/", 14)) {
        const char *p = logical + 14;
        while (*p >= '0' && *p <= '9') p++;
        if (*p) return -ENOENT;
        struct open_file *file = fd_file_get(current->fd_table, fdinfo_number(logical));
        if (!file || !file->path[0]) return -ENOENT;
        target = file->path;
    } else if (kmemcmp(logical, "/proc/", 6) == 0) {
        const char *p = logical + 6;
        uint32_t pid = 0;
        while (*p >= '0' && *p <= '9') { pid = pid * 10 + (uint32_t)(*p++ - '0'); }
        if (pid && kstrcmp(p, "/exe") == 0) {
            struct task *t = proc_task(pid);
            if (!t) return -ENOENT;
            target = t->exe_path[0] ? t->exe_path : "/busybox";
        }
    }
    if (target) {
        size_t len = kstrlen(target);
        if (len > bufsiz) len = (size_t)bufsiz;
        if (copy_user_out(buf_addr, target, len)) return -EFAULT;
        return (int64_t)len;
    }
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (current->euid != 0) {
            char prefix[256];
            size_t plen = kstrlen(tmp_rel);
            for (size_t i = 1; i < plen; i++) {
                if (tmp_rel[i] == '/') {
                    kmemcpy(prefix, tmp_rel, i); prefix[i] = 0;
                    struct vfs_inode *dir = NULL;
                    if (tmpfs_lookup(mnt, prefix, &dir) == 0 && dir && (dir->mode & 0xf000U) == 0x4000U) {
                        unsigned shift = (current->fsuid == dir->uid) ? 6U : in_effective_group(dir->gid) ? 3U : 0U;
                        if (!((dir->mode >> shift) & 1U)) return -EACCES;
                    }
                }
            }
        }
        struct vfs_inode *vnode = NULL;
        int r = tmpfs_lookup(mnt, tmp_rel, &vnode);
        if (r) return r;
        return copy_link_target(vnode, buf_addr, bufsiz);
    }
    struct vfs_inode *ev = NULL;
    err = vfs_ext4_lookup_nofollow(physical, &ev);
    return err ? err : copy_link_target(ev, buf_addr, bufsiz);
}

/* 与设备起点相对的字节范围。size 为零表示该表项没有可见分区。 */
struct loop_partition { uint64_t start, size; };

/**
 * struct loop_device - 一个 loop 块设备槽位的后备文件关联。
 * @attached: 非零表示后备文件已绑定，其余字段有效。
 * @ro: 非零禁止通过设备写入后备文件。
 * @block_size: 暴露给块设备接口的逻辑块大小，单位为字节。
 * @offset: 后备文件映射起点，单位为字节。
 * @sizelimit: 最多暴露的字节数；零表示直到文件尾。
 * @capacity: 绑定、重新配置或刷新容量时按完整扇区计算的设备长度。
 * @force_ro: 只读后备文件或只读绑定，块设备请求不能据此获得写权限。
 * @autoclear: 最后一个有效打开对象和挂载树释放时解除关联。
 * @partscan: 本次绑定是否启用分区扫描，直至解绑才可清除。
 * @parts: 已验证的 DOS 主分区表快照。
 * @mount_refs: 已准备或已发布的原始挂载树持有的引用；bind 别名共享所有者。
 * @backing_path: 实际打开路径，与用户提供的 lo_file_name 独立。
 * @file_name: 后备文件的 NUL 结尾展示名称，固定数组由槽位持有。
 * @backing_vnode: 持有引用的 VFS inode；未绑定时为 NULL，解绑时释放。
 * @backing_is_tmpfs: 非零表示后备 inode 属于 tmpfs。
 *
 * 槽位来自静态数组；调用者必须串行化状态访问与后备 inode 生命周期。
 */
struct loop_device {
    int attached;
    int ro;
    uint32_t block_size;
    uint64_t offset;
    uint64_t sizelimit;
    uint64_t capacity;
    int force_ro;
    unsigned autoclear, mount_refs, partscan;
    struct loop_partition parts[LOOP_PART_MAX];
    char backing_path[256];
    char file_name[64];
    struct vfs_inode *backing_vnode;
    int backing_is_tmpfs;
};

static struct loop_device loop_devs[LOOP_DEV_MAX];

static unsigned loop_logical_size(unsigned idx) {
    return loop_devs[idx].block_size ? loop_devs[idx].block_size : 512U;
}

/**
 * loop_effective_size() - 计算后备文件偏移与设备长度限制后的可见容量。
 * @ld: 输入只读；loop 设备槽位，可为 NULL，此时容量为零。
 * Context: loop 读写及容量查询；不可休眠；调用者须保持后备 vnode 有效。
 * Return: 可见字节数；未绑定或偏移超出文件尾返回 0。
 */
static uint64_t loop_effective_size(const struct loop_device *ld) {
    if (!ld || !ld->attached || !ld->backing_vnode) return 0;
    uint64_t sz = ld->backing_vnode->size;
    if (ld->offset >= sz) return 0;
    sz -= ld->offset;
    if (ld->sizelimit && ld->sizelimit < sz) sz = ld->sizelimit;
    return sz & ~511UL;
}

static uint64_t loop_size(unsigned id) {
    const struct loop_device *ld = &loop_devs[loop_disk(id)];
    unsigned part = loop_part(id);
    if (!part) return ld->capacity;
    return part <= LOOP_PART_MAX ? ld->parts[part - 1].size : 0;
}

static char *loop_name(char *p, unsigned id) {
    p = append_text(p, "loop");
    p = append_decimal(p, loop_disk(id));
    if (loop_part(id)) {
        *p++ = 'p';
        p = append_decimal(p, loop_part(id));
    }
    return p;
}

static char *loop_devpath(char *p, unsigned id) {
    p = append_text(p, "/devices/virtual/block/");
    p = loop_name(p, loop_disk(id));
    if (loop_part(id)) {
        *p++ = '/';
        p = loop_name(p, id);
    }
    return p;
}

/* 块设备的 /uevent 属性和内核广播共用设备标识。sysfs 以换行分隔，
 * NETLINK_KOBJECT_UEVENT 以 NUL 分隔，不包含 nlmsghdr。 */
static char *loop_uevent_fields(char *p, unsigned id, char separator) {
    uint64_t dev = loop_rdev(id);
    p = append_text(p, "MAJOR="); p = append_decimal(p, dev >> 8); *p++ = separator;
    p = append_text(p, "MINOR="); p = append_decimal(p, dev & 255); *p++ = separator;
    p = append_text(p, "DEVNAME="); p = loop_name(p, id); *p++ = separator;
    p = append_text(p, loop_part(id) ? "DEVTYPE=partition" : "DEVTYPE=disk"); *p++ = separator;
    if (loop_part(id)) {
        p = append_text(p, "PARTN="); p = append_decimal(p, loop_part(id)); *p++ = separator;
    }
    return p;
}

enum loop_event { LOOP_EVENT_ADD, LOOP_EVENT_REMOVE, LOOP_EVENT_CHANGE };

/* 在对应的槽位、后备文件或容量变更成功提交后调用。序号随本次启动
 * 单调增加，不能因为一个订阅者缺失或队列溢出而重复使用。 */
static void loop_uevent(unsigned id, enum loop_event event, uint64_t old_capacity) {
    static uint64_t seqnum;
    static const char *const actions[] = {"add", "remove", "change"};
    const char *action = actions[event];
    /* 槽位和分区号均为一位，其余输入仅含常量、设备号与 64 位序号。 */
    char msg[256], *p = msg;
    p = append_text(p, action); *p++ = '@';
    p = loop_devpath(p, id); *p++ = 0;
    p = append_text(p, "ACTION="); p = append_text(p, action); *p++ = 0;
    p = append_text(p, "DEVPATH="); p = loop_devpath(p, id); *p++ = 0;
    p = append_text(p, "SUBSYSTEM=block"); *p++ = 0;
    if (event == LOOP_EVENT_CHANGE && old_capacity && loop_size(id) &&
        old_capacity != loop_size(id)) {
        p = append_text(p, "RESIZE=1"); *p++ = 0;
    }
    p = loop_uevent_fields(p, id, 0);
    p = append_text(p, "SEQNUM="); p = append_decimal(p, ++seqnum); *p++ = 0;
    netlink_uevent(msg, (size_t)(p - msg));
}

/* 同一张属性表用于路径解析和目录枚举。分区的 start/size 均为 512 字节扇区数。 */
enum loop_attr {
    LA_DEV, LA_RO, LA_SECTORS, LA_LOGICAL_BLOCK, LA_DMA_ALIGNMENT,
    LA_OFFSET, LA_SIZELIMIT, LA_BACKING, LA_AUTOCLEAR, LA_PARTSCAN,
    LA_UEVENT, LA_START, LA_PARTITION, LA_DIR, LA_QUEUE, LA_LOOP, LA_COUNT
};
static const char *const loop_attrs[LA_COUNT] = {
    [LA_DEV] = "/dev", [LA_RO] = "/ro", [LA_SECTORS] = "/size",
    [LA_LOGICAL_BLOCK] = "/queue/logical_block_size",
    [LA_DMA_ALIGNMENT] = "/queue/dma_alignment",
    [LA_OFFSET] = "/loop/offset", [LA_SIZELIMIT] = "/loop/sizelimit",
    [LA_BACKING] = "/loop/backing_file", [LA_AUTOCLEAR] = "/loop/autoclear",
    [LA_PARTSCAN] = "/loop/partscan", [LA_UEVENT] = "/uevent",
    [LA_START] = "/start", [LA_PARTITION] = "/partition",
    [LA_DIR] = "", [LA_QUEUE] = "/queue", [LA_LOOP] = "/loop"
};

static int loop_visible(unsigned id, unsigned kind) {
    unsigned idx = loop_disk(id);
    if (!(loop_slots & (1U << idx))) return 0;
    if (loop_part(id))
        return loop_size(id) && (kind <= LA_SECTORS || (kind >= LA_UEVENT && kind <= LA_DIR));
    if (kind == LA_START || kind == LA_PARTITION) return 0;
    if (kind == LA_LOOP || (kind >= LA_OFFSET && kind <= LA_PARTSCAN))
        return loop_devs[idx].attached;
    return kind < LA_COUNT;
}

#define LOOP_SYS_BASE 1000U
static unsigned loop_attr_ino(unsigned id, unsigned kind) {
    return LOOP_SYS_BASE + id * LA_COUNT + kind;
}

static int loop_dirent(const struct open_file *file, uint64_t *cookie, struct ext4_dirent *entry) {
    unsigned raw = file->inode.inode - LOOP_SYS_BASE;
    unsigned id = raw / LA_COUNT, dir = raw % LA_COUNT;
    if (dir < LA_DIR || !loop_visible(id, dir)) return 0;
    while (*cookie < 2 + LA_COUNT + LOOP_PART_MAX) {
        unsigned n = (unsigned)*cookie;
        ++*cookie;
        unsigned child = id, kind = dir;
        const char *name;
        char part_name[16];
        if (n < 2) {
            name = n ? ".." : ".";
            if (n) { child = loop_disk(id); kind = LA_DIR; }
        } else if (n < 2 + LA_COUNT) {
            kind = n - 2;
            if (kind == LA_DIR || !loop_visible(id, kind)) continue;
            unsigned parent = (kind >= LA_OFFSET && kind <= LA_PARTSCAN) ? LA_LOOP :
                              (kind == LA_LOGICAL_BLOCK || kind == LA_DMA_ALIGNMENT) ? LA_QUEUE : LA_DIR;
            if (parent != dir) continue;
            name = loop_attrs[kind] + kstrlen(loop_attrs[dir]) + 1;
        } else {
            if (dir != LA_DIR || loop_part(id)) return 0;
            child = id + (n - 1 - LA_COUNT) * LOOP_DEV_MAX;
            if (!loop_visible(child, LA_DIR)) continue;
            *loop_name(part_name, child) = 0;
            name = part_name;
        }
        entry->inode = loop_attr_ino(child, kind);
        entry->type = kind >= LA_DIR ? 4 : 8;
        entry->name_len = (uint8_t)kstrlen(name);
        kmemcpy(entry->name, name, entry->name_len + 1);
        return 1;
    }
    return 0;
}

/* Attribute values come from the same device state as ioctl. */
static int loop_sysfs(const char *path, struct ext4_file *stat, char *text) {
    static const char *const prefixes[] = {
        "/sys/block/loop", "/sys/class/block/loop", "/sys/devices/virtual/block/loop"
    };
    if (path[0] != '/' || path[1] != 's') return -ENOENT;
    size_t len = kstrlen(path);
    const char *suffix = NULL;
    int class_path = 0;
    for (unsigned i = 0; i < sizeof(prefixes)/sizeof(*prefixes); i++) {
        size_t n = kstrlen(prefixes[i]);
        if (len > n && !kmemcmp(path, prefixes[i], n)) {
            suffix = path + n;
            class_path = i == 1;
            break;
        }
    }
    if (!suffix || *suffix < '0' || *suffix > '9') return -ENOENT;
    unsigned idx = *suffix++ - '0';
    if (idx >= LOOP_DEV_MAX) return -ENOENT;
    unsigned id = idx;
    if (kstrlen(suffix) >= 7 && !kmemcmp(suffix, "/loop", 5) &&
        suffix[5] == '0' + (int)idx && suffix[6] == 'p') suffix += 6;
    else if (*suffix == 'p' && !class_path) return -ENOENT;
    if (*suffix == 'p') {
        unsigned part = suffix[1] - '0';
        if (!part || part > LOOP_PART_MAX) return -ENOENT;
        id += part * LOOP_DEV_MAX;
        suffix += 2;
    }
    const struct loop_device *ld = &loop_devs[idx];
    unsigned kind = 0;
    while (kind < LA_COUNT && kstrcmp(suffix, loop_attrs[kind])) kind++;
    if (!loop_visible(id, kind)) return -ENOENT;
    int dir = kind >= LA_DIR;
    if (stat) *stat = (struct ext4_file){
        .inode = loop_attr_ino(id, kind), .mode = dir ? 0040555 : 0100444,
        .nlink = dir ? 2 : 1, .size = dir ? 0 : HAL_PAGE_SIZE
    };
    if (!text) return 0;
    if (dir) return -EISDIR;
    char *p = text;
    uint64_t value;
    switch (kind) {
    case LA_UEVENT: return (int)(loop_uevent_fields(p, id, '\n') - text);
    case LA_DEV: p = append_decimal(p, loop_rdev(id) >> 8); *p++ = ':'; value = loop_rdev(id) & 255; break;
    case LA_RO: value = !!ld->ro; break;
    case LA_SECTORS: value = loop_size(id) / 512; break;
    case LA_START: value = ld->parts[loop_part(id) - 1].start / 512; break;
    case LA_PARTITION: value = loop_part(id); break;
    case LA_LOGICAL_BLOCK: value = loop_logical_size(idx); break;
    case LA_DMA_ALIGNMENT: value = LOOP_DMA_MASK; break;
    case LA_OFFSET: value = ld->offset; break;
    case LA_SIZELIMIT: value = ld->sizelimit; break;
    case LA_AUTOCLEAR: value = ld->autoclear; break;
    case LA_PARTSCAN: value = ld->partscan; break;
    case LA_BACKING: {
        char path[256], rel[256];
        const char *name = ld->backing_path;
        if (ld->backing_is_tmpfs && ld->backing_vnode->nlink) {
            struct vfs_inode *node;
            struct vfs_mount *mnt = vfs_find_mount(name, rel, sizeof(rel));
            if (!mnt || tmpfs_lookup(mnt, rel, &node) || node != ld->backing_vnode) {
                mnt = vfs_mount_by_id(ld->backing_vnode->mount_id);
                if (!vfs_inode_path(mnt, ld->backing_vnode, path)) name = path;
            }
        }
        p = append_text(p, name);
        if (!ld->backing_vnode->nlink) p = append_text(p, " (deleted)");
        *p++ = '\n';
        return (int)(p - text);
    }
    default: return -ENOENT;
    }
    p = append_decimal(p, value);
    *p++ = '\n';
    return (int)(p - text);
}

/**
 * loop_reset_all() - 解除全部 loop 设备与后备文件的关联。
 *
 * 先释放后备 vnode 引用，再清零固定设备槽位。
 * Context: 会话重置路径；可能释放 vnode；调用者必须保证
 * 没有任务同时使用 loop 设备。
 */
void loop_reset_all(void) {
    loop_slots = (1U << LOOP_DEV_MAX) - 1;
    for (unsigned i = 0; i < LOOP_DEV_MAX; i++) {
        if (loop_devs[i].attached && loop_devs[i].backing_vnode)
            vfs_inode_put(loop_devs[i].backing_vnode);
        kmemset(&loop_devs[i], 0, sizeof(loop_devs[i]));
    }
}

/* Linux RV64 UAPI. In the legacy structure __kernel_old_dev_t is 32 bits,
 * while lo_inode and lo_init use unsigned long. Clear padding when exporting. */
struct loop_legacy {
    uint32_t number, device;
    uint64_t inode;
    uint32_t rdevice;
    int32_t offset;
    uint32_t crypt_type, key_size, flags;
    char name[64], key[32];
    uint64_t init[2];
    uint8_t reserved[4];
};
struct loop_status {
    uint64_t device, inode, rdevice, offset, sizelimit;
    uint32_t number, crypt_type, key_size, flags;
    char name[64], crypt_name[64], key[32];
    uint64_t init[2];
};
struct loop_config {
    uint32_t fd, block_size;
    struct loop_status info;
    uint64_t reserved[8];
};
_Static_assert(sizeof(struct loop_legacy) == 160 && offsetof(struct loop_legacy, flags) == 32,
               "loop_info ABI");
_Static_assert(sizeof(struct loop_status) == 232 && offsetof(struct loop_status, flags) == 52,
               "loop_info64 ABI");
_Static_assert(sizeof(struct loop_config) == 304, "loop_config ABI");

#define LO_FLAGS_READ_ONLY 1U
#define LO_FLAGS_AUTOCLEAR 4U
#define LO_FLAGS_PARTSCAN  8U
#define LO_FLAGS_DIRECT_IO 16U

static int loop_valid_block_size(uint64_t size) {
    return size >= 512 && size <= HAL_PAGE_SIZE && !(size & (size - 1));
}

/* Fill a private candidate. No references are acquired until all validation
 * has succeeded, including offset, capacity and flags for LOOP_CONFIGURE. */
static int loop_backing(struct loop_device *candidate, int fd, int readonly) {
    struct open_file *bf = fd_io_file(current->fd_table, fd);
    if (!bf) return -EBADF;
    if ((bf->kind != FILE_TMPFS && bf->kind != FILE_EXT4) || !bf->vnode ||
        (bf->vnode->mode & 0170000U) != 0100000U) return -EINVAL;
    if ((bf->flags & 3U) == 1) return -EBADF;
    candidate->attached = 1;
    candidate->backing_vnode = bf->vnode;
    candidate->backing_is_tmpfs = bf->kind == FILE_TMPFS;
    candidate->force_ro = readonly || !(bf->flags & 3U);
    candidate->ro = candidate->force_ro;
    if (!candidate->ro && (bf->vnode->inode_flags & VFS_PROTECTED)) return -EPERM;
    size_t len = kstrlen(bf->path);
    if (len >= sizeof(candidate->backing_path)) return -ENAMETOOLONG;
    kmemcpy(candidate->backing_path, bf->path, len + 1);
    candidate->capacity = loop_effective_size(candidate);
    return 0;
}

static int loop_set_info(struct loop_device *ld, const struct loop_status *info, int configuring) {
    if (info->offset > INT64_MAX || info->sizelimit > INT64_MAX) return -EOVERFLOW;
    if (info->crypt_type || info->key_size) return -EINVAL;
    if (info->flags & ~(LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR |
                        LO_FLAGS_PARTSCAN | LO_FLAGS_DIRECT_IO)) return -EINVAL;
    /* SET_STATUS cannot change the binding's read-only or direct I/O mode. */
    if (configuring && (info->flags & LO_FLAGS_DIRECT_IO)) return -EOPNOTSUPP;
    if (info->flags & LO_FLAGS_PARTSCAN) ld->partscan = 1;
    ld->autoclear = !!(info->flags & LO_FLAGS_AUTOCLEAR);
    if (configuring || ld->offset != info->offset || ld->sizelimit != info->sizelimit) {
        ld->offset = info->offset;
        ld->sizelimit = info->sizelimit;
        ld->capacity = loop_effective_size(ld);
    }
    kmemcpy(ld->file_name, info->name, sizeof(ld->file_name));
    ld->file_name[sizeof(ld->file_name) - 1] = 0;
    return 0;
}

/* dup 和 fork 共享同一打开对象。O_PATH 仅持有路径，不能占用块设备。
 * file_put 在最后一次 close 调用后端时尚未摘链，此时 refs 已减到零。 */
static int loop_has_openers(unsigned idx, const struct open_file *except, int only_parts) {
    if (!only_parts && loop_devs[idx].mount_refs) return 1;
    struct open_file *f;
    list_for_each_entry(f, &active_files_list, active_node) {
        if (f == except || f->kind != FILE_DEV_LOOP || !f->refs || (f->flags & O_PATH)) continue;
        unsigned id = f->inode.inode;
        if (loop_disk(id) == idx && (!only_parts || loop_part(id))) return 1;
    }
    return 0;
}

static uint32_t loop_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* 仅解析显式启用 PARTSCAN 的 loop 映射首扇区。所有读取和校验在私有候选
 * 上完成；未分区介质得到空表，遇到未实现的 GPT 或扩展分区不发布部分结果。 */
static int loop_scan(struct loop_device *next) {
    uint8_t mbr[512];
    kmemset(next->parts, 0, sizeof(next->parts));
    if (next->capacity < sizeof(mbr)) return 0;
    int n = next->backing_is_tmpfs ?
        tmpfs_read(next->backing_vnode, next->offset, mbr, sizeof(mbr)) :
        vfs_ext4_read(next->backing_vnode, next->offset, mbr, sizeof(mbr));
    if (n < 0) return n;
    if (n != sizeof(mbr)) return -EIO;
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) return 0;
    for (unsigned i = 0; i < LOOP_PART_MAX; i++) {
        /* FAT 启动扇区也有签名，非法引导标志不构成 DOS 分区表。 */
        uint8_t boot = mbr[446 + 16 * i];
        if (boot && boot != 0x80) return 0;
    }
    uint64_t unit = next->block_size;
    for (unsigned i = 0; i < LOOP_PART_MAX; i++) {
        const uint8_t *entry = mbr + 446 + 16 * i;
        unsigned type = entry[4];
        if (!type) continue;
        if (type == 0xee || type == 0x05 || type == 0x0f || type == 0x85) return -EOPNOTSUPP;
        uint64_t start = loop_le32(entry + 8) * unit;
        uint64_t size = loop_le32(entry + 12) * unit;
        if (!size || start >= next->capacity) continue;
        if (!start) return -EINVAL;
        /* 设备缩容时跳过起点已越界的分区，跨越新末尾的分区只暴露有效前缀。 */
        if (size > next->capacity - start) size = next->capacity - start;
        for (unsigned j = 0; j < i; j++) {
            const struct loop_partition *prev = &next->parts[j];
            if (prev->size && prev->start < start + size && start < prev->start + prev->size)
                return -EINVAL;
        }
        next->parts[i] = (struct loop_partition){ .start = start, .size = size };
    }
    return 0;
}

/* 只有提交成功后才对外发布增删。父设备和所有子设备共享一个 backing_vnode 引用。 */
static void loop_publish(struct loop_device *ld, const struct loop_device *next, int notify) {
    unsigned idx = (unsigned)(ld - loop_devs);
    unsigned removed = 0, added = 0;
    for (unsigned i = 0; i < LOOP_PART_MAX; i++) {
        const struct loop_partition *a = &ld->parts[i], *b = &next->parts[i];
        if (a->start == b->start && a->size == b->size) continue;
        if (a->size) removed |= 1U << i;
        if (b->size) added |= 1U << i;
    }
    uint64_t old_capacity = ld->capacity;
    struct vfs_inode *old = ld->backing_vnode;
    if (next->backing_vnode && old != next->backing_vnode) vfs_inode_get(next->backing_vnode);
    *ld = *next;
    if (old && old != ld->backing_vnode) vfs_inode_put(old);
    if (notify) loop_uevent(idx, LOOP_EVENT_CHANGE, old_capacity);
    for (unsigned i = 0; i < LOOP_PART_MAX; i++) {
        unsigned id = idx + (i + 1) * LOOP_DEV_MAX;
        if (removed & (1U << i)) loop_uevent(id, LOOP_EVENT_REMOVE, 0);
        if (added & (1U << i)) loop_uevent(id, LOOP_EVENT_ADD, 0);
    }
}

static int loop_commit(struct loop_device *ld, struct loop_device *next, int scan, int notify) {
    if (scan && next->partscan) {
        if (loop_has_openers((unsigned)(ld - loop_devs), NULL, 1)) return -EBUSY;
        int rc = loop_scan(next);
        if (rc) return rc;
    }
    loop_publish(ld, next, notify);
    return 0;
}

static int loop_attach(struct loop_device *ld, int fd, uint32_t block_size, int readonly,
                       const struct loop_status *info) {
    if (ld->attached) return -EBUSY;
    if (block_size && !loop_valid_block_size(block_size)) return -EINVAL;
    struct loop_device next = { .block_size = block_size ? block_size : 512U };
    if (info && (info->flags & LO_FLAGS_READ_ONLY)) readonly = 1;
    int err = loop_backing(&next, fd, readonly);
    if (!err && info) err = loop_set_info(&next, info, 1);
    if (err) return err;
    return loop_commit(ld, &next, 1, 1);
}

static int loop_change_fd(struct loop_device *ld, int fd) {
    if (!ld->attached) return -ENXIO;
    if (!ld->ro) return -EINVAL;
    struct loop_device next = *ld;
    int err = loop_backing(&next, fd, 1);
    if (err) return err;
    if (next.capacity != ld->capacity) return -EINVAL;
    return loop_commit(ld, &next, 1, 0);
}

static int loop_set_status(struct loop_device *ld, uint64_t arg, int legacy) {
    if (!ld->attached) return -ENXIO;
    struct loop_status info = {0};
    if (legacy) {
        struct loop_legacy old;
        if (copy_user_in(&old, arg, sizeof(old))) return -EFAULT;
        info.offset = old.offset;
        info.crypt_type = old.crypt_type;
        info.key_size = old.key_size;
        info.flags = old.flags;
        kmemcpy(info.name, old.name, sizeof(info.name));
    } else if (copy_user_in(&info, arg, sizeof(info))) return -EFAULT;
    int range_changed = info.offset != ld->offset || info.sizelimit != ld->sizelimit;
    struct loop_device next = *ld;
    int rc = loop_set_info(&next, &info, 0);
    if (rc) return rc;
    return loop_commit(ld, &next, range_changed || !ld->partscan, range_changed);
}

static int loop_get_status(struct loop_device *ld, uint32_t idx, uint64_t arg, int legacy) {
    if (!ld->attached) return -ENXIO;
    uint32_t flags = ld->ro ? LO_FLAGS_READ_ONLY : 0;
    if (ld->autoclear) flags |= LO_FLAGS_AUTOCLEAR;
    if (ld->partscan) flags |= LO_FLAGS_PARTSCAN;
    struct vfs_inode *node = ld->backing_vnode;
    if (legacy) {
        if (ld->offset > INT32_MAX) return -EOVERFLOW;
        struct loop_legacy old;
        kmemset(&old, 0, sizeof(old));
        old.number = idx;
        old.device = 1; /* st_dev returned by stat_to_user */
        old.inode = node->ino;
        old.rdevice = node->rdev;
        old.offset = ld->offset;
        old.flags = flags;
        kmemcpy(old.name, ld->file_name, sizeof(old.name));
        return copy_user_out(arg, &old, sizeof(old));
    }
    struct loop_status info = {
        .device = 1, .inode = node->ino, .rdevice = node->rdev, .offset = ld->offset,
        .sizelimit = ld->sizelimit, .number = idx, .flags = flags
    };
    kmemcpy(info.name, ld->file_name, sizeof(info.name));
    return copy_user_out(arg, &info, sizeof(info));
}

static int loop_control(unsigned req, uint64_t idx) {
    if (req == 0x4C82U) { /* LOOP_CTL_GET_FREE */
        for (unsigned i = 0; i < LOOP_DEV_MAX; i++)
            if ((loop_slots & (1U << i)) && !loop_devs[i].attached) return (int)i;
        for (unsigned i = 0; i < LOOP_DEV_MAX; i++) {
            if (loop_slots & (1U << i)) continue;
            loop_slots |= 1U << i;
            loop_uevent(i, LOOP_EVENT_ADD, 0);
            return (int)i;
        }
        return -ENODEV;
    }
    if (req != 0x4C80U && req != 0x4C81U) return -ENOTTY;
    if (idx >= LOOP_DEV_MAX) return -EINVAL;
    if (req == 0x4C80U) { /* LOOP_CTL_ADD */
        if (loop_slots & (1U << idx)) return -EEXIST;
        loop_slots |= 1U << idx;
        loop_uevent((unsigned)idx, LOOP_EVENT_ADD, 0);
        return (int)idx;
    }
    if (!(loop_slots & (1U << idx))) return -ENODEV;
    if (loop_devs[idx].attached || loop_has_openers((unsigned)idx, NULL, 0)) return -EBUSY;
    loop_slots &= ~(1U << idx);
    loop_uevent((unsigned)idx, LOOP_EVENT_REMOVE, 0);
    return 0;
}

static void loop_detach(unsigned idx) {
    struct loop_device empty = {0};
    loop_publish(&loop_devs[idx], &empty, 1);
}

static void loop_try_autoclear(unsigned idx) {
    struct loop_device *ld = &loop_devs[idx];
    if (ld->attached && ld->autoclear && !loop_has_openers(idx, NULL, 0)) loop_detach(idx);
}

static void dev_loop_ops_close(struct open_file *file, int last_ref) {
    if (last_ref && !(file->flags & O_PATH)) loop_try_autoclear(loop_disk(file->inode.inode));
}

/* 所有者销毁时调用，涵盖已卸载的挂载树和未发布的 fsmount。
 * 会话清理可能已由 loop_reset_all 释放设备持有的独立引用。 */
void loop_mount_put(unsigned idx, const struct vfs_inode *image) {
    if (idx >= LOOP_DEV_MAX) return;
    struct loop_device *ld = &loop_devs[idx];
    if (!ld->mount_refs || ld->backing_vnode != image) return;
    --ld->mount_refs;
    loop_try_autoclear(idx);
}

/* Serialized with loop transfers and mounts by the syscall lock. */
static int64_t loop_ioctl(struct open_file *file, uint64_t request, uint64_t argument) {
    uint32_t req = (uint32_t)request;
    if (file->kind == FILE_DEV_LOOP_CTL) return loop_control(req, argument);
    unsigned id = file->inode.inode, idx = loop_disk(id);
    if (loop_part(id)) {
        if (!loop_size(id)) return -ENXIO;
        if (req == 0x125fU) return -EINVAL; /* BLKRRPART 仅接受整盘。 */
        if (req == 0x125dU || (req >= 0x4c00U && req <= 0x4c0aU)) return -ENOTTY;
    }
    struct loop_device *ld = &loop_devs[idx];
    int admin = !current->euid && (current->cap_eff & (1UL << 21));
    if ((req == 0x4C02U || req == 0x4C04U || req == 0x4C06U ||
         req == 0x4C07U || req == 0x4C09U || req == 0x125dU) &&
        (ld->mount_refs || vfs_image_busy(ld->backing_vnode))) return -EBUSY;
    if ((req == 0x4C02U || req == 0x4C04U || req == 0x4C07U || req == 0x4C08U ||
         req == 0x4C09U) && !(file->flags & 3U) && !admin) return -EPERM;
    switch (req) {
    case 0x4C00U: /* LOOP_SET_FD */
        return loop_attach(ld, (int32_t)argument, 512U, !(file->flags & 3U), NULL);
    case 0x4C01U: /* LOOP_CLR_FD */
        if (!ld->attached) return -ENXIO;
        /* 正在使用的块设备推迟到最后一个打开对象释放时解绑。 */
        if (loop_has_openers(idx, file, 0)) ld->autoclear = 1;
        else loop_detach(idx);
        return 0;
    case 0x4C02U: /* LOOP_SET_STATUS */
    case 0x4C04U: /* LOOP_SET_STATUS64 */
        return loop_set_status(ld, argument, req == 0x4C02U);
    case 0x4C03U: /* LOOP_GET_STATUS */
    case 0x4C05U: /* LOOP_GET_STATUS64 */
        return loop_get_status(ld, idx, argument, req == 0x4C03U);
    case 0x4C06U: /* LOOP_CHANGE_FD */
        return loop_change_fd(ld, (int32_t)argument);
    case 0x4C07U: { /* LOOP_SET_CAPACITY */
        if (!ld->attached) return -ENXIO;
        struct loop_device next = *ld;
        next.capacity = loop_effective_size(ld);
        return loop_commit(ld, &next, 1, 1);
    }
    case 0x4C08U: /* LOOP_SET_DIRECT_IO controls backing file I/O, not O_DIRECT on loop. */
        return ld->attached ? -EINVAL : -ENXIO;
    case 0x4C09U: { /* LOOP_SET_BLOCK_SIZE */
        if (!ld->attached) return -ENXIO;
        if (!loop_valid_block_size(argument)) return -EINVAL;
        struct loop_device next = *ld;
        next.block_size = (uint32_t)argument;
        return loop_commit(ld, &next, next.block_size != ld->block_size, 0);
    }
    case 0x4C0AU: { /* LOOP_CONFIGURE */
        struct loop_config cfg;
        if (copy_user_in(&cfg, argument, sizeof(cfg))) return -EFAULT;
        return loop_attach(ld, (int32_t)cfg.fd, cfg.block_size, !(file->flags & 3U), &cfg.info);
    }
    case 0x125fU: { /* BLKRRPART */
        if (!admin) return -EPERM;
        if (!ld->attached) return -ENXIO;
        if (!ld->partscan) return -EOPNOTSUPP;
        if (ld->mount_refs || vfs_image_busy(ld->backing_vnode)) return -EBUSY;
        struct loop_device next = *ld;
        return loop_commit(ld, &next, 1, 0);
    }
    case 0x80081272U: { /* BLKGETSIZE64 */
        uint64_t bytes = loop_size(id);
        return copy_user_out(argument, &bytes, sizeof(bytes));
    }
    case 0x1260U: { /* BLKGETSIZE */
        uint64_t sectors = loop_size(id) / 512UL;
        return copy_user_out(argument, &sectors, sizeof(sectors));
    }
    case 0x1268U: { /* BLKSSZGET */
        int32_t ss = (int32_t)loop_logical_size(idx);
        return copy_user_out(argument, &ss, sizeof(ss));
    }
    case 0x80081270U: { /* BLKBSZGET */
        int32_t bs = (int32_t)(ld->block_size ? ld->block_size : HAL_PAGE_SIZE);
        return copy_user_out(argument, &bs, sizeof(bs));
    }
    case 0x125eU: { /* BLKROGET */
        int32_t ro = !!ld->ro;
        return copy_user_out(argument, &ro, sizeof(ro));
    }
    case 0x125dU: { /* BLKROSET */
        if (!admin) return -EPERM;
        int32_t ro;
        if (copy_user_in(&ro, argument, sizeof(ro))) return -EFAULT;
        if (!ro && ld->force_ro) return -EACCES;
        ld->ro = !!ro;
        return 0;
    }
    case 0x1261U: /* BLKFLSBUF: loop has no independent data cache. */
        if (!admin) return -EPERM;
        if (!ld->attached) return -ENXIO;
        if (vfs_image_busy(ld->backing_vnode) && vfs_sync_images()) return -EIO;
        if (ld->backing_is_tmpfs)
            return vfs_sync_image(vfs_mount_by_id(ld->backing_vnode->mount_id));
        return vfs_ext4_sync_inode(ld->backing_vnode) || ext4_flush() ? -EIO : 0;
    default:
        return -ENOTTY;
    }
}

/* The LP64 request number encodes sizeof(long), but the pointed-to value
 * in the Linux ABI is a single 32-bit int, for both GET and SET. */
#define FS_IOC_GETFLAGS 0x80086601U
#define FS_IOC_SETFLAGS 0x40086602U
static int ioctl_inode_flags(struct open_file *file, unsigned cmd, uint64_t arg) {
    struct vfs_inode *node = file->vnode;
    if (file->kind != FILE_TMPFS || !node) return -ENOTTY;
    struct vfs_mount *mnt = file_mount(file);
    if (!supports_inode_flags(node, mnt)) return -ENOTTY;
    uint32_t flags = node->inode_flags & VFS_INODE_FLAGS;
    if (cmd == FS_IOC_GETFLAGS) return copy_user_out(arg, &flags, sizeof(flags));
    if (copy_user_in(&flags, arg, sizeof(flags))) return -EFAULT;
    if (mnt && mnt->readonly) return -EROFS;
    if (!inode_owner_or_capable(node)) return -EPERM;
    if (((flags ^ node->inode_flags) & VFS_PROTECTED) &&
        (current->euid || !(current->cap_eff & (1UL << 9)))) /* CAP_LINUX_IMMUTABLE */
        return -EPERM;
    if (flags & ~VFS_INODE_FLAGS) return -EOPNOTSUPP;
    /* Do not promise protection if a writable shared mapping or an active
     * loop filesystem can still change the inode without going through write. */
    if ((flags & ~node->inode_flags & VFS_PROTECTED) &&
        (has_writable_mapping(node) || vfs_image_busy(node))) return -EBUSY;
    node->inode_flags = flags;
    vfs_stamp(node, realtime_nanoseconds(), VFS_CTIME);
    notify_file_event(file, FS_ATTRIB);
    return 0;
}

/**
 * sys_ioctl() - 分派文件属性、loop、管道就绪字节数和 RTC 设备控制请求。
 * @fd: 输入只读；有效设备或管道描述符。
 * @request: 输入只读；设备专用 ioctl 编号。
 * @argument: 输入输出；按请求解释的用户指针或立即数。
 * Context: 系统调用上下文；调用者须串行化设备与 fd 状态；用户拷贝可缺页。
 * Return: 请求成功返回 0 或设备结果；未知请求返回 -ENOTTY，其他错误返回负 errno。
 */
int64_t sys_ioctl(int fd, uint64_t request, uint64_t argument) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
#ifdef MALOU_SHELL
    if (file->kind == FILE_CONSOLE_IN || file->kind == FILE_CONSOLE_OUT)
        return terminal_ioctl((unsigned)request, argument);
#endif
    if (file->kind == FILE_SOCKET) return loop_socket_ioctl((uint32_t)request, argument);
    if ((unsigned)request == FS_IOC_GETFLAGS || (unsigned)request == FS_IOC_SETFLAGS)
        return ioctl_inode_flags(file, (unsigned)request, argument);
    if (file->kind == FILE_PERF) return perf_ioctl(file, (unsigned)request, argument);
    if (file->kind == FILE_USERFAULT) return uffd_ioctl(file, (uint32_t)request, argument);
    if (file->kind == FILE_DEV_LOOP_CTL || file->kind == FILE_DEV_LOOP)
        return loop_ioctl(file, request, argument);
    if ((file->kind == FILE_INOTIFY || file->kind == FILE_FANOTIFY) &&
        (uint32_t)request == 0x541BU) { /* FIONREAD */
        int32_t available = file->kind == FILE_INOTIFY ? inotify_available(file) :
                                                         fanotify_available(file);
        return copy_user_out(argument, &available, sizeof(available));
    }
    if ((file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE) &&
        (uint32_t)request == 0x541BU && file->pipe) { /* FIONREAD */
        int32_t avail = (int32_t)file->pipe->count;
        return copy_user_out(argument, &avail, sizeof(avail));
    }
    if (file->kind == FILE_DEV_RTC && (uint32_t)request == 0x80247009U) {
        uint64_t seconds = realtime_nanoseconds() / 1000000000UL;
        uint64_t days = seconds / 86400UL;
        unsigned since_midnight = (unsigned)(seconds % 86400UL);
        int fields[9] = {0};
        fields[0] = since_midnight % 60;
        fields[1] = (since_midnight / 60) % 60;
        fields[2] = since_midnight / 3600;
        fields[6] = (int)((days + 4) % 7);
        unsigned year = 1970;
        for (;;) {
            unsigned leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
            unsigned year_days = leap ? 366 : 365;
            if (days < year_days) break;
            days -= year_days; year++;
        }
        fields[5] = (int)year - 1900;
        fields[7] = (int)days;
        static const unsigned month_days[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
        unsigned month = 0;
        while (month < 12) {
            unsigned length = month_days[month] + (month == 1 &&
                year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
            if (days < length) break;
            days -= length; month++;
        }
        fields[4] = (int)month;
        fields[3] = (int)days + 1;
        return copy_user_out(argument, fields, sizeof(fields));
    }
    return -25;
}

/**
 * sys_write() - 从当前任务用户缓冲区向描述符后端写入。
 * @fd: 输入只读；当前任务的有效文件描述符。
 * @address: 输入只读；用户缓冲区地址，单位为字节。
 * @count: 输入只读；请求写入字节数。
 *
 * 控制台、文件、管道和套接字分别保留自身的短写与错误语义。
 * Context: 系统调用上下文；管道或套接字可阻塞；调用者必须串行化 fd 状态。
 * Return: 成功返回实际写入字节数；失败返回负 errno。
 */
int64_t sys_write(int fd, uint64_t address, uint64_t count) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    const struct file_ops *ops = file_get_ops(file);
    return ops && ops->write ? ops->write(file, fd, address, count) : -EBADF;
}

/**
 * sys_iov() - 按顺序执行用户 iovec 列表的读或写。
 * @fd: 输入只读；当前任务的有效文件描述符。
 * @address: 输入只读；用户态 iovec 数组地址。
 * @count: 输入只读；向量项数，范围为 0..1024。
 * @write: 输入只读；非零表示写，零表示读。
 *
 * 每项沿用普通读写的短传输语义；前面已有传输时，后续错误返回已传字节数。
 * Context: 系统调用上下文；后端可能阻塞；调用者必须串行化 fd 表及共享偏移。
 * Return: 成功返回总传输字节数；尚未传输时失败返回负 errno。
 */
int64_t sys_iov(int fd, uint64_t address, int count, int write) {
    if (count < 0 || count > 1024) return -22;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (file && file->kind == FILE_SOCKET)
        return loop_socket_iov(file, address, (unsigned)count, write);
    if (file && (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE))
        return pipe_iov(file, address, (unsigned)count, write, 0);
    uint64_t total = 0;
    for (int i = 0; i < count; i++) {
        uint64_t iovec[2];
        if (copy_user_in(iovec, address + (uint64_t)i * sizeof(iovec), sizeof(iovec)))
            return total ? (int64_t)total : -14;
        if (iovec[1] > INT64_MAX - total) return total ? (int64_t)total : -22;
        int64_t result = write ? sys_write(fd, iovec[0], iovec[1]) :
                                 sys_read(fd, iovec[0], iovec[1]);
        if (result < 0) return total ? (int64_t)total : result;
        total += (uint64_t)result;
        if ((uint64_t)result < iovec[1]) break;
    }
    return (int64_t)total;
}

/**
 * sys_mkdirat() - 在目标文件系统创建目录并更新路径缓存。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户 NUL 结尾路径地址。
 * @mode: 输入只读；目录权限位，受当前 umask 约束。
 * Context: 系统调用上下文；调用者须串行化目录、挂载和 dcache；EXT4 可等待 I/O。
 * Return: 成功返回 0；只读、重名、路径或权限错误返回负 errno。
 */
int64_t sys_mkdirat(int dirfd, uint64_t path_addr, unsigned mode) {
    char path[256], logical[256], physical[288];
    int error = copy_path_at(dirfd, path_addr, path);
    if (error) return error;
    error = resolve_path(dirfd, path, logical, physical);
    if (error) return error;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (!tmp_rel[0]) return -EEXIST;
        return tmpfs_mkdir(mnt, tmp_rel, (uint16_t)(mode & 01777U), NULL);
    }
    struct file_stat attr;
    if (virtual_tree(logical) && !stat_resolved(logical, physical, &attr, 0)) return -EEXIST;
    if (fat_path_kind(physical)) return -30;
    struct vfs_inode *vnode = NULL;
    if (vfs_ext4_lookup_path(physical, &vnode) == 0 && vnode) return -17;
    struct ext4_file found;
    int r = ext4_create_path(physical, 0x4000 | (mode & 0777 & ~current->fs->umask), &found);
    if (!r) dcache_invalidate_ext4_all();
    return r;
}

/**
 * sys_unlinkat() - 移除文件或空目录名称并失效对应缓存。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_addr: 输入只读；用户 NUL 结尾路径地址。
 * @flags: 输入只读；仅接受 AT_REMOVEDIR 位。
 *
 * 普通文件定向失效名称，目录删除全量失效 EXT4 路径缓存；存活引用继续持有 inode。
 * Context: 系统调用上下文；调用者须串行化目录、inode 引用和 dcache；EXT4 可等待 I/O。
 * Return: 成功返回 0；类型、路径或后端错误返回负 errno。
 */
int64_t sys_unlinkat(int dirfd, uint64_t path_addr, unsigned flags) {
    if (flags & ~0x200U) return -22;
    char path[256], logical[256], physical[288];
    int error = copy_path_at(dirfd, path_addr, path);
    if (error) return error;
    error = resolve_path(dirfd, path, logical, physical);
    if (error) return error;
    if (flags & 0x200U) {
        size_t len = kstrlen(path);
        while (len && path[len - 1] == '/') len--;
        if (len && path[len - 1] == '.' && (len == 1 || path[len - 2] == '/'))
            return -EINVAL;
        if (len >= 2 && path[len - 1] == '.' && path[len - 2] == '.' &&
            (len == 2 || path[len - 3] == '/')) return -ENOTEMPTY;
    }
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (!tmp_rel[0]) return -EBUSY;
        return tmpfs_unlink(mnt, tmp_rel, flags);
    }
    if (fat_path_kind(physical)) return -30;
    struct vfs_inode *vnode = NULL;
    error = vfs_ext4_lookup_nofollow(physical, &vnode);
    if (error) return error;
    int directory = (vnode->mode & 0xf000) == 0x4000;
    if (!!(flags & 0x200) != directory) return directory ? -21 : -20;
    int r = ext4_unlink_path(physical, flags);
    if (!r) {
        if (directory) dcache_invalidate_ext4_all();
        else dcache_invalidate_path(physical);
        if (directory) vnode->nlink = 0;
        else if (vnode->nlink) vnode->nlink--;
        vfs_inode_reclaim_unlinked(vnode);
    }
    return r;
}

/* 打开对象和 cwd 使用路径快照。仅在实际 rename 提交后更新同挂载内的路径，
 * 保留子路径后缀，避免把同名前缀的另一个文件当成被移动的对象。 */
static void rename_prefix(char *path, const char *old, const char *new_path, int exchange) {
    size_t n = kstrlen(old), len = kstrlen(path);
    if (len < n || kmemcmp(path, old, n) || (path[n] && path[n] != '/')) {
        if (exchange) rename_prefix(path, new_path, old, 0);
        return;
    }
    size_t m = kstrlen(new_path);
    if (m + len - n >= 256) return;
    char suffix[256];
    kmemcpy(suffix, path + n, len - n + 1);
    kmemcpy(path, new_path, m);
    kmemcpy(path + m, suffix, len - n + 1);
}

static void rename_open_paths(struct vfs_mount *mnt, const char *old, const char *new_path,
                              int exchange) {
    struct open_file *file;
    list_for_each_entry(file, &active_files_list, active_node) {
        if (file->kind == FILE_TMPFS && file->path_mount == mnt->id)
            rename_prefix(file->path, old, new_path, exchange);
    }
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state >= TASK_ZOMBIE || t->state == TASK_UNUSED || !t->cwd ||
            t->mount_ns != current->mount_ns) continue;
        if (exchange && t->fs->refs > 1) {
            unsigned j;
            for (j = 0; j < i; j++) {
                struct task *peer = task_at(j);
                if (peer->state != TASK_UNUSED && peer->state < TASK_ZOMBIE &&
                    peer->mount_ns == t->mount_ns && peer->fs == t->fs) break;
            }
            if (j != i) continue;
        }
        rename_prefix(t->cwd, old, new_path, exchange);
        if (t->fs->jail[0]) rename_prefix(t->fs->jail, old, new_path, exchange);
    }
}

/**
 * sys_renameat() - 在同一后端移动名称并失效旧路径视图。
 * @oldfd: 输入只读；源相对路径基目录 fd。
 * @old_address: 输入只读；用户源路径地址。
 * @newfd: 输入只读；目标相对路径基目录 fd。
 * @new_address: 输入只读；用户目标路径地址。
 * @flags: 输入只读；当前必须为零。
 * Context: 系统调用上下文；调用者须串行化两个目录与 dcache；EXT4 可等待 I/O。
 * Return: 成功返回 0；跨挂载、路径或后端错误返回负 errno。
 */
int64_t sys_renameat(int oldfd, uint64_t old_address, int newfd,
                            uint64_t new_address, unsigned flags) {
    if (flags > VFS_RENAME_EXCHANGE) return -EINVAL;
    char old_path[256], new_path[256];
    char old_logical[256], new_logical[256], old_physical[288], new_physical[288];
    int result = copy_path_at(oldfd, old_address, old_path);
    if (result) return result;
    result = copy_path_at(newfd, new_address, new_path);
    if (result) return result;
    result = resolve_path(oldfd, old_path, old_logical, old_physical);
    if (result) return result;
    result = resolve_path(newfd, new_path, new_logical, new_physical);
    if (result) return result;
    char old_rel[256], new_rel[256];
    struct vfs_mount *om = vfs_find_mount(old_logical, old_rel, sizeof(old_rel));
    struct vfs_mount *nm = vfs_find_mount(new_logical, new_rel, sizeof(new_rel));
    if (om || nm) {
        if (!om || !nm || om->fs_type != VFS_FS_TMPFS || nm->fs_type != VFS_FS_TMPFS) return -EXDEV;
        result = tmpfs_rename(om, old_rel, nm, new_rel, flags);
        if (!result && flags == VFS_RENAME_EXCHANGE) {
            rename_open_paths(om, old_logical, new_logical, 1);
        } else if (!result) {
            struct vfs_inode *remaining;
            if (tmpfs_lookup(om, old_rel, &remaining) == -ENOENT)
                rename_open_paths(om, old_logical, new_logical, 0);
        }
        return result;
    }
    if (flags == VFS_RENAME_EXCHANGE) return -EOPNOTSUPP;
    if (flags == VFS_RENAME_NOREPLACE && !kstrcmp(old_physical, new_physical)) {
        struct vfs_inode *node;
        result = vfs_ext4_lookup_nofollow(old_physical, &node);
        return result ? result : -EEXIST;
    }
    result = ext4_rename_path(old_physical, new_physical);
    if (!result) dcache_invalidate_ext4_all();
    return result;
}

/* Disk inode layouts currently expose 32-bit seconds. Keep the resident
 * value consistent with what the backing store can actually reload. */
static uint64_t utime_seconds(int64_t sec, int disk) {
    if (!disk) return (uint64_t)sec;
    if (sec < 0) return 0;
    return sec > 0xffffffffL ? 0xffffffffUL : (uint64_t)sec;
}

/**
 * sys_utimensat() - 按路径或打开文件更新访问与修改时间。
 * @dirfd: 相对路径基目录，或 path 为 NULL 时的目标 fd。
 * @path_address: 用户路径地址；AT_EMPTY_PATH 允许空字符串。
 * @times_address: 可选的两项 timespec 地址，零表示两项均为 UTIME_NOW。
 * @flags: AT_SYMLINK_NOFOLLOW、AT_EMPTY_PATH。
 *
 * 仅当两项均为当前时间时才可凭写权限更新时间。两项均为 OMIT
 * 时不查询文件，不更改 ctime，也不发送通知。
 */
int64_t sys_utimensat(int dirfd, uint64_t path_address,
                      uint64_t times_address, unsigned flags) {
    enum { NOW = 1073741823, OMIT = 1073741822 };
    int64_t ts[4] = {0, NOW, 0, NOW};
    if (times_address && copy_user_in(ts, times_address, sizeof(ts))) return -EFAULT;
    if (ts[1] == OMIT && ts[3] == OMIT) return 0;
    for (unsigned i = 1; i < 4; i += 2)
        if (ts[i] != NOW && ts[i] != OMIT && (ts[i] < 0 || ts[i] >= 1000000000L))
            return -EINVAL;
    if (flags & ~(0x100U | 0x1000U)) return -EINVAL;
    struct open_file *file = NULL;
    if (!path_address) {
        if (dirfd == -100) return -EFAULT;
        if (flags) return -EINVAL;
        file = fd_io_file(current->fd_table, dirfd);
        if (!file) return -EBADF;
    }

    unsigned options = FH_EXT4 | (flags & 0x100U ? 0 : FH_FOLLOW) |
                       (flags & 0x1000U ? FH_EMPTY : 0);
    struct vfs_inode *node;
    uint32_t mid;
    int err = lookup_fh_target(dirfd, path_address, options, &node, &mid);
    if (err) return err;
    struct vfs_mount *mnt = vfs_mount_by_id(mid);
    if (mnt && mnt->readonly) return -EROFS;
    int explicit_times = ts[1] != NOW || ts[3] != NOW;
    if ((node->inode_flags & VFS_IMMUTABLE) ||
        (explicit_times && (node->inode_flags & VFS_APPEND))) return -EPERM;
    if (!inode_owner_or_capable(node)) {
        if (explicit_times) return -EPERM;
        unsigned bit = in_effective_group(node->gid) ? 0020U : 0002U;
        if (!(node->mode & bit) && (current->euid || !(current->cap_eff & (1UL << 1))))
            return -EACCES;
    }

    uint64_t now_ns = realtime_nanoseconds();
    uint64_t now = now_ns / 1000000000UL;
    int disk = node->fs_type == VFS_FS_EXT4 || (mnt && mnt->format);
    uint64_t atime = ts[1] == OMIT ? node->atime : ts[1] == NOW ? now : utime_seconds(ts[0], disk);
    uint64_t mtime = ts[3] == OMIT ? node->mtime : ts[3] == NOW ? now : utime_seconds(ts[2], disk);
    if (node->fs_type == VFS_FS_EXT4) {
        err = ext4_set_times_inode(node->ino, atime, mtime);
        if (err) return err;
        node->ext4.atime = atime;
        node->ext4.mtime = mtime;
        node->ext4.ctime = now;
    }
    node->atime = atime;
    node->mtime = mtime;
    vfs_stamp(node, now_ns, VFS_CTIME);
    if (ts[1] != OMIT)
        node->atime_nsec = disk ? 0 : ts[1] == NOW ? node->ctime_nsec : (uint32_t)ts[1];
    if (ts[3] != OMIT)
        node->mtime_nsec = disk ? 0 : ts[3] == NOW ? node->ctime_nsec : (uint32_t)ts[3];

    /* Linux fsnotify_change reports a single touched field as access or
     * modification, but a combined time update as metadata only. */
    unsigned mask = ts[1] == OMIT ? FS_MODIFY : ts[3] == OMIT ? 0x001U : FS_ATTRIB;
    char path[256];
    if (file) notify_file_event(file, mask);
    else if (mnt && !vfs_inode_path(mnt, node, path)) notify_path_event(node, mid, path, mask);
    else fsnotify_self(node, mask);
    return 0;
}

/* 传统 mount 和新挂载 API 都先填写未发布的树。读取或校验失败时
 * 只销毁这棵树，不撤销已有挂载，也不向设备回写部分结果。 */
int prepare_loop_mount(struct vfs_mount *tree, const char *source, int readonly,
                       const struct loop_fs *format) {
    if (current->euid) return -EPERM;
    if (!source[0]) return -EINVAL;
    int dev = parse_loop_dev(source);
    /* 这两个文件系统后端按完整 inode 读写，不能将分区当作整盘挂载。 */
    if (dev >= LOOP_DEV_MAX) return -EOPNOTSUPP;
    if (dev < 0 || !loop_devs[dev].attached) return -ENOTBLK;
    struct loop_device *ld = &loop_devs[dev];
    if (!ld->backing_is_tmpfs || ld->offset || ld->sizelimit) return -EOPNOTSUPP;
    if (ld->ro && !readonly) return -EACCES;
    if (!readonly && (ld->backing_vnode->inode_flags & VFS_PROTECTED)) return -EPERM;
    if (vfs_image_busy(ld->backing_vnode)) return -EBUSY;
    int err = vfs_prepare_tmpfs(tree, 0755);
    if (err) return err;
    tree->readonly = 0;
    tree->name_max = VFS_NAME_MAX - 1;
    err = format->load(tree, ld->backing_vnode);
    tree->readonly = readonly;
    if (err) tmpfs_destroy_mount(tree);
    else {
        tree->loop_image = ld->backing_vnode;
        vfs_inode_get(tree->loop_image);
        tree->loop_index = dev;
        tree->format = format;
        ld->mount_refs++;
    }
    return err;
}

int loop_source_current(const struct vfs_mount *tree) {
    if (tree->loop_index >= LOOP_DEV_MAX) return 0;
    struct loop_device *ld = &loop_devs[tree->loop_index];
    return ld->attached && ld->backing_vnode == tree->loop_image && !ld->offset &&
           (tree->readonly || !(tree->loop_image->inode_flags & VFS_PROTECTED)) &&
           !ld->sizelimit && (!ld->ro || tree->readonly) && !vfs_image_busy(tree->loop_image);
}

int prepare_loop_remount(struct vfs_mount *mnt, int readonly) {
    if (mnt->loop_index >= LOOP_DEV_MAX) return -ESTALE;
    const struct loop_device *ld = &loop_devs[mnt->loop_index];
    if (!ld->attached || ld->backing_vnode != mnt->loop_image) return -ESTALE;
    if (ld->ro && !readonly) return -EACCES;
    if (!readonly && (mnt->loop_image->inode_flags & VFS_PROTECTED)) return -EPERM;
    return vfs_sync_image(mnt);
}

static int tmpfs_mount_limit(uint64_t data, unsigned *limit) {
    char text[256];
    int err = copy_user_string(data, text, sizeof(text));
    if (err) return err;
    char *opt = text;
    while (*opt) {
        char *name = opt;
        while (*opt && *opt != ',' && *opt != '=') opt++;
        if (*opt != '=') {
            if (*opt) opt++;
            continue;
        }
        *opt++ = 0;
        char *value = opt;
        while (*opt && *opt != ',') opt++;
        if (*opt) *opt++ = 0;
        int blocks = !kstrcmp(name, "nr_blocks");
        if (blocks || !kstrcmp(name, "size")) {
            err = tmpfs_parse_limit(value, blocks, limit);
            if (err) return err;
        }
    }
    return 0;
}

/**
 * sys_mount() - 按文件系统类型挂载 tmpfs、loop 文件系统或辅助 FAT 卷。
 * @source_address: 输入只读；可选用户源设备路径，tmpfs 可为零。
 * @target_address: 输入只读；用户目标目录路径。
 * @type_address: 输入只读；用户文件系统类型字符串。
 * @flags: 输入只读；挂载与重挂载标志位掩码。
 * @data: 输入只读；tmpfs 可传入 size= 或 nr_blocks=。
 * Context: 系统调用上下文；调用者须串行化挂载表、目录和设备状态；可等待 I/O。
 * Return: 成功返回 0；无设备、非目录、参数或后端错误返回负 errno。
 */
int64_t sys_mount(uint64_t source_address, uint64_t target_address,
                         uint64_t type_address, uint64_t flags, uint64_t data) {
    char source[256], target[256], type[32], logical[256], physical[288];
    if ((flags & 0xffff0000UL) == 0xc0ed0000UL) flags &= 0xffffUL;
    if (flags & (VFS_MS_BIND | VFS_MS_MOVE | VFS_MS_PROPAGATION)) {
        if (current->euid) return -EPERM;
        int err = copy_user_string(target_address, target, sizeof(target));
        if (err) return err;
        if (!target[0]) return -ENOENT;
        err = resolve_path(-100, target, logical, physical);
        if (err) return err;
        /* Linux selects MS_BIND before propagation changes and MS_MOVE. */
        if (flags & VFS_MS_BIND) flags &= ~(VFS_MS_PROPAGATION | VFS_MS_MOVE);
        else if (flags & VFS_MS_PROPAGATION) return vfs_change_propagation(logical, (unsigned)flags);
        if (flags & 32U) return -EOPNOTSUPP; /* bind remount */
        char rel[256];
        struct vfs_mount *mnt = vfs_find_mount(logical, rel, sizeof(rel));
        struct vfs_inode *dir = NULL;
        err = mnt ? tmpfs_lookup(mnt, rel, &dir) : vfs_ext4_lookup_path(physical, &dir);
        if (err || !dir) return err ? err : -ENOENT;
        if ((dir->mode & 0170000U) != 0040000U) return -ENOTDIR;
        if (!source_address) return -EINVAL;
        err = copy_user_string(source_address, source, sizeof(source));
        if (err) return err;
        if (!source[0]) return -ENOENT;
        err = resolve_path(-100, source, rel, physical);
        if (err) return err;
        return vfs_bind_mount(rel, logical, (unsigned)flags);
    }
    source[0] = 0;
    if (source_address) {
        int result = copy_user_string(source_address, source, sizeof(source));
        if (result) return result;
    }
    int result = copy_user_string(target_address, target, sizeof(target));
    if (result) return result;
    result = copy_user_string(type_address, type, sizeof(type));
    if (result) return result;
    result = resolve_path(-100, target, logical, physical);
    if (result) return result;
    const struct loop_fs *format = !kstrcmp(type, "minix") ? &minix_fs :
                                   !kstrcmp(type, "ext2") ? &ext2_fs : NULL;
    if (!kstrcmp(type, "tmpfs") || format) {
        if (format && current->euid) return -EPERM;
        /* 校验挂载点目录存在（支持在 EXT4 或已有 tmpfs 内再挂载 tmpfs） */
        char rel[256];
        struct vfs_mount *parent_mnt = vfs_find_mount(logical, rel, sizeof(rel));
        unsigned page_limit = 0;
        if (!format && data) {
            int err = tmpfs_mount_limit(data, &page_limit);
            if (err) return err;
            if (page_limit && (flags & 32U) && parent_mnt &&
                (parent_mnt->bound || page_limit < parent_mnt->resident_pages))
                return -EINVAL;
        }
        if (parent_mnt && parent_mnt->fs_type == VFS_FS_TMPFS) {
            struct vfs_inode *v = NULL;
            int r = tmpfs_lookup(parent_mnt, rel, &v);
            if (r) return r;
            if ((v->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        } else {
            struct vfs_inode *v = NULL;
            if (vfs_ext4_lookup_path(physical, &v) || !v) return -ENOENT;
            if ((v->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        }
        if (format && !(flags & 32U)) {
            struct vfs_mount tree = {0};
            int err = prepare_loop_mount(&tree, source, !!(flags & 1U), format);
            if (err) return err;
            err = vfs_attach_tmpfs(&tree, logical);
            if (err) {
                tmpfs_destroy_mount(&tree);
                return err;
            }
        } else {
            if ((flags & 32U) && format && (!parent_mnt || !parent_mnt->loop_image)) return -EINVAL;
            if ((flags & 32U) && parent_mnt && parent_mnt->loop_image) {
                if (format != parent_mnt->format || kstrcmp(parent_mnt->target, logical)) return -EINVAL;
                int r = prepare_loop_remount(parent_mnt, flags & 1U);
                if (r) return r;
            }
            int err = vfs_mount_tmpfs(logical, !!(flags & 1UL), !!(flags & 32UL));
            if (err) return err;
        }
        struct vfs_mount *mounted = vfs_find_mount(logical, NULL, 0);
        if (page_limit) mounted->page_limit = page_limit;
        mounted->attrs = (flags & 14U) | (flags & 256U ? VFS_NOSYMFOLLOW : 0) |
                         (flags & 1024U ? 0x10U : 0) |
                         (flags & 2048U ? 0x80U : 0) | (flags & (1UL << 24) ? 0x20U : 0);
        return 0;
    }
    if (kstrcmp(type, "vfat") == 0) {
        if (!source_address || flags || data) return -EINVAL;
        struct vfs_inode *v = NULL;
        if (vfs_ext4_lookup_path(physical, &v) || !v) return -ENOENT;
        if ((v->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        return fat_mount_volume(source, physical);
    }
    return -ENODEV;
}

/* Check the referenced mount, including a live alias of its backing
 * tree. The active file list has one entry per open file description. */
int vfs_mount_busy(uint32_t mount_id) {
    struct open_file *file;
    list_for_each_entry(file, &active_files_list, active_node) {
        if (!file->refs || file->kind != FILE_TMPFS || !file->vnode) continue;
        if (file->path_mount == mount_id || file->vnode->mount_id == mount_id)
            return 1;
    }
    return 0;
}

/**
 * vfs_inode_referenced() - 检查 EXT4 inode 是否仍被缓存引用或打开对象持有。
 * @ino: 输入只读；EXT4 inode 编号。
 * Context: inode 回收路径；调用者须串行化 icache 与活动文件链表。
 * Return: 存在引用返回 1，否则返回 0。
 */
int vfs_inode_referenced(uint32_t ino) {
    struct vfs_inode *vnode = vfs_icache_get(0, ino);
    if (vnode && vnode->refs) return 1;
    struct open_file *f;
    list_for_each_entry(f, &active_files_list, active_node) {
        if (f->refs && f->kind == FILE_EXT4 && f->inode.inode == ino)
            return 1;
    }
    return 0;
}

/**
 * sys_umount2() - 按目标路径卸载 tmpfs 或辅助 FAT 卷。
 * @target_address: 输入只读；用户 NUL 结尾挂载目标地址。
 * @flags: 输入只读；仅接受当前实现支持的低两位。
 * Context: 系统调用上下文；调用者须保证挂载引用已处理并串行化挂载表。
 * Return: 成功返回 0；标志、路径或后端卸载失败返回负 errno。
 */
int64_t sys_umount2(uint64_t target_address, uint64_t flags) {
    enum { FORCE = 1, DETACH = 2, EXPIRE = 4, NOFOLLOW = 8 };
    if ((flags & ~15UL) || ((flags & EXPIRE) && (flags & (FORCE | DETACH))))
        return -EINVAL;
    char target[256], logical[256], physical[288], rel[256];
    int result = copy_path_at(-100, target_address, target);
    if (result) return result;
    result = resolve_path_how(-100, target, logical, physical, 0, 0, (flags & NOFOLLOW) ? 0 : WALK_UNMOUNT);
    if (result) return result;
    struct vfs_mount *mnt = vfs_umount_target(logical, rel, sizeof(rel));
    if (mnt && !kstrcmp(mnt->target, logical)) {
        if (current->euid) return -EPERM;
        if (flags & EXPIRE) {
            if (vfs_mount_busy(mnt->id)) return -EBUSY;
            if (!mnt->expire_mark) {
                mnt->expire_mark = 1;
                return -EAGAIN;
            }
        }
        return vfs_umount(logical, !!(flags & DETACH));
    }
    struct vfs_inode *node;
    if (mnt) {
        result = tmpfs_lookup(mnt, rel, &node);
    } else {
        result = fat_unmount_volume(physical);
        if (result != -EINVAL) return result;
        result = vfs_ext4_lookup_path(physical, &node);
    }
    return result ? result : -EINVAL;
}

static int chmod_tmpfs(struct vfs_inode *inode, uint32_t mode) {
    struct vfs_mount *mnt = vfs_mount_by_id(inode->mount_id);
    if (mnt && mnt->readonly) return -EROFS;
    if (inode->inode_flags & VFS_PROTECTED) return -EPERM;
    if (current->fsuid && current->fsuid != inode->uid) return -EPERM;
    if ((mode & 02000U) && !can_set_file_gid(inode->gid)) mode &= ~02000U;
    inode->mode = (uint16_t)((inode->mode & 0170000U) | (mode & 07777U));
    vfs_stamp(inode, realtime_nanoseconds(), VFS_CTIME);
    return 0;
}

/**
 * sys_fchmod() - 修改打开文件的权限位并同步 VFS 视图。
 * @fd: 输入只读；有效文件描述符。
 * @mode: 输入只读；新权限与特殊位低 12 位。
 * Context: 系统调用上下文；调用者须串行化 inode 元数据与打开对象；EXT4 可等待 I/O。
 * Return: 成功返回 0；无效 fd、只读挂载或后端错误返回负 errno。
 */
int64_t sys_fchmod(int fd, uint32_t mode) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind == FILE_TMPFS && file->vnode) {
        int error = chmod_tmpfs(file->vnode, mode);
        if (error) return error;
        file->inode.mode = file->vnode->mode;
        notify_file_event(file, FS_ATTRIB);
        return 0;
    }
    if (file->kind != FILE_EXT4) return 0;
    int r = ext4_chmod_inode(file->inode.inode, (uint16_t)mode);
    if (!r) {
        file->inode.mode = (uint16_t)((file->inode.mode & 0xf000U) | (mode & 07777U));
        if (file->vnode) {
            file->vnode->mode = file->inode.mode;
            file->vnode->ext4.mode = file->inode.mode;
        }
        notify_file_event(file, FS_ATTRIB);
    }
    return r;
}

/**
 * sys_fchmodat() - 按路径修改权限并通知属性变化。
 * @dirfd: 输入只读；相对路径基目录 fd，或 AT_FDCWD。
 * @path_address: 输入只读；用户 NUL 结尾路径地址。
 * @mode: 输入只读；新权限与特殊位低 12 位。
 * @flags: 输入只读；该 ABI 入口仅有三个参数，此寄存器值不使用。
 * Context: 系统调用上下文；调用者须串行化路径与 inode 元数据；EXT4 可等待 I/O。
 * Return: 成功返回 0；权限、只读、路径或用户地址错误返回负 errno。
 */
int64_t sys_fchmodat(int dirfd, uint64_t path_address, uint32_t mode, unsigned flags) {
    (void)flags; /* Linux fchmodat(53) 仅接收 3 个参数，a3 可能含未初始化值 */
    char path[256], logical[256], physical[288];
    int r = copy_path_at(dirfd, path_address, path);
    if (r) return r;
    r = resolve_path_how(dirfd, path, logical, physical, 0, 0, 1);
    if (r) return r;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (mnt->readonly) return -EROFS;
        struct vfs_inode *v = NULL;
        r = tmpfs_lookup(mnt, tmp_rel, &v);
        if (r) return r;
        r = chmod_tmpfs(v, mode);
        if (r) return r;
        notify_path_event(v, mnt->id, logical, FS_ATTRIB);
        return 0;
    }
    if (fat_path_kind(physical)) return -EROFS;
    struct vfs_inode *v = NULL;
    if (vfs_ext4_lookup_path(physical, &v) || !v) return -ENOENT;
    if (current->fsuid != 0 && current->fsuid != v->uid) return -EPERM;
    r = ext4_chmod_inode((uint32_t)v->ino, (uint16_t)mode);
    if (!r) {
        v->mode = (uint16_t)((v->mode & 0xf000U) | (mode & 07777U));
        v->ext4.mode = v->mode;
        notify_path_event(v, 0, logical, FS_ATTRIB);
    }
    return r;
}

/**
 * apply_vnode_chown() - 更新 VFS 所有者并按执行权限清除特权位。
 * @v: 输入输出；有效 inode；NULL 被视作无需修改。
 * @uid: 输入只读；目标用户 ID，UINT32_MAX 表示保持原值。
 * @gid: 输入只读；目标组 ID，UINT32_MAX 表示保持原值。
 * Context: chown 系统调用路径；调用者须串行化 inode 权属与权限更新。
 * Return: 成功返回 0；非特权调用者越权返回 -EPERM。
 */
static int apply_vnode_chown(struct vfs_inode *v, uint32_t uid, uint32_t gid) {
    if (!v) return 0;
    if ((v->inode_flags & VFS_PROTECTED) && (uid != UINT32_MAX || gid != UINT32_MAX))
        return -EPERM;
    if (current->fsuid != 0) {
        if (uid != (uint32_t)-1 && uid != v->uid) return -EPERM;
        if (gid != (uint32_t)-1 && gid != v->gid && gid != current->fsgid) return -EPERM;
    }
    int changed = 0;
    if (uid != (uint32_t)-1) { v->uid = uid; changed = 1; }
    if (gid != (uint32_t)-1) { v->gid = gid; changed = 1; }
    if (changed) vfs_stamp(v, realtime_nanoseconds(), VFS_CTIME);
    if (changed && (v->mode & 0xf000U) == 0x8000U) {
        if (v->mode & 0111U) v->mode &= (uint16_t)~04000U;
        if (v->mode & 0010U) v->mode &= (uint16_t)~02000U;
    }
    return 0;
}

/**
 * sys_fchown() - 修改打开对象关联 inode 的所有者。
 * @fd: 输入只读；有效文件描述符。
 * @uid: 输入只读；目标用户 ID，UINT32_MAX 表示不改。
 * @gid: 输入只读；目标组 ID，UINT32_MAX 表示不改。
 * Context: 系统调用上下文；调用者须串行化 fd 与 inode 元数据。
 * Return: 成功返回 0；无效 fd 或权限不足返回负 errno。
 */
int64_t sys_fchown(int fd, uint32_t uid, uint32_t gid) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (!file->vnode) return -EOPNOTSUPP;
    struct vfs_mount *mnt = file_mount(file);
    if (mnt && mnt->readonly) return -EROFS;
    return apply_vnode_chown(file->vnode, uid, gid);
}

/**
 * sys_fchownat() - 按路径或 AT_EMPTY_PATH 指向的 fd 修改所有者。
 * @dirfd: 输入只读；相对路径基目录 fd，或空路径时目标 fd。
 * @path_address: 输入只读；用户路径地址。
 * @uid: 输入只读；目标用户 ID，UINT32_MAX 表示不改。
 * @gid: 输入只读；目标组 ID，UINT32_MAX 表示不改。
 * @flags: 输入只读；受支持的 AT_* 位掩码。
 * Context: 系统调用上下文；调用者须串行化路径与 inode 元数据。
 * Return: 成功返回 0；只读、权限、路径或参数错误返回负 errno。
 */
int64_t sys_fchownat(int dirfd, uint64_t path_address, uint32_t uid, uint32_t gid, unsigned flags) {
    if (flags & ~(0x100U | 0x1000U)) return -EINVAL;
    char path[256], logical[256], physical[288];
    int r = copy_path_at(dirfd, path_address, path);
    if (r) return r;
    if (!path[0] && (flags & 0x1000U)) return sys_fchown(dirfd, uid, gid);
    r = resolve_path_how(dirfd, path, logical, physical, 0, 0, !(flags & 0x100U));
    if (r) return r;
    char tmp_rel[256];
    struct vfs_mount *mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (mnt->readonly) return -EROFS;
        struct vfs_inode *v = NULL;
        r = tmpfs_lookup(mnt, tmp_rel, &v);
        if (r) return r;
        return apply_vnode_chown(v, uid, gid);
    }
    if (fat_path_kind(physical)) return -EROFS;
    struct vfs_inode *v = NULL;
    if (vfs_ext4_lookup_path(physical, &v) || !v) return -ENOENT;
    return apply_vnode_chown(v, uid, gid);
}

/* ==================== VFS file_ops 后端操作表实现 ==================== */

static uint16_t vfs_poll_rw(struct open_file *file, uint16_t events) {
    (void)file;
    return events & (1 | 4 | 0x40 | 0x100);
}

static uint16_t vfs_poll_writable(struct open_file *file, uint16_t events) {
    (void)file;
    return events & (4 | 0x100);
}

static int vfs_pseudo_getattr(struct open_file *file, struct file_stat *out) {
    out->inode = file->inode;
    out->rdev = pseudo_rdev_for_kind(file->kind);
    return 0;
}

/* 控制台输出 */
/**
 * console_ops_write() - 从用户页分段向串口输出字节。
 * @file: 输入；控制台打开对象，此后端不访问其字段，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输入只读；用户数据起始虚拟地址。
 * @count: 输入只读；待写字节数。
 *
 * 已输出前缀不可撤销；后续用户页故障时返回前缀长度。
 * Context: write 系统调用；串口轮询不可休眠；调用者须串行化控制台输出。
 * Return: 实际写出字节数；无成功前缀时坏地址返回 -EFAULT，长度溢出返回 -EINVAL。
 */
static int64_t console_ops_write(struct open_file *file, int fd,
                                 uint64_t address, uint64_t count) {
    (void)file; (void)fd;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    uint64_t done = 0;
    while (done < count) {
        uint8_t *src = mm_user_access(current->mm, address + done, MM_READ);
        if (!src) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
#ifdef MALOU_SHELL
        for (size_t i = 0; i < n; i++) terminal_putc((char)src[i]);
#else
        for (size_t i = 0; i < n; i++) console_putc((char)src[i]);
#endif
        done += n;
    }
    return (int64_t)done;
}

/* EXT4 常规文件/目录（经由统一页缓存读写） */
/**
 * ext4_ops_read() - 按共享文件偏移读取 EXT4 内容到用户缓冲区。
 * @file: 输入输出；持有 inode/vnode 引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输出；用户可写缓冲区虚拟地址。
 * @count: 输入只读；最多读取字节数。
 *
 * 按用户页边界分段；部分成功后遇错返回已读长度，成功读取触发 IN_ACCESS。
 * Context: 文件读取系统调用；同步 EXT4 读取可等待设备；调用者须串行化共享偏移。
 * Return: 实际字节数，EOF 为 0；无成功前缀时返回负 errno。
 */
static int64_t ext4_ops_read(struct open_file *file, int fd,
                             uint64_t address, uint64_t count) {
    (void)fd;
    if ((file->flags & 3U) == 1) return -EBADF;
    if ((file->inode.mode & 0xf000) == 0x4000) return -EISDIR;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    uint64_t done = 0;
    while (done < count) {
        uint8_t *dst = mm_user_access(current->mm, address + done, MM_WRITE);
        if (!dst) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int got = file->vnode ? vfs_ext4_read(file->vnode, file->offset, dst, n)
                              : ext4_read_file(&file->inode, file->offset, dst, n);
        if (got < 0) return done ? (int64_t)done : -EIO;
        if (!got) break;
        file->offset += (unsigned)got;
        done += (unsigned)got;
        if ((unsigned)got < n) break;
    }
    if (done) notify_file_event(file, 0x1U);
    return (int64_t)done;
}

/**
 * ext4_ops_write() - 按共享偏移或 O_APPEND 末尾写入 EXT4 文件。
 * @file: 输入输出；持有 inode/vnode 引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输入只读；用户数据起始虚拟地址。
 * @count: 输入只读；最多写入字节数。
 *
 * 每次追加写先获取当前文件长度；成功前缀优先于后续缺页或 I/O 错误返回。
 * Context: 文件写入系统调用；同步 EXT4 写入可等待设备；调用者须串行化偏移及 inode 修改。
 * Return: 实际写入字节数；无成功前缀时返回负 errno。
 */
static int64_t ext4_ops_write(struct open_file *file, int fd,
                              uint64_t address, uint64_t count) {
    (void)fd;
    if ((file->flags & 3U) == 0) return -EBADF;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    if (file->flags & 02000U) {
        if (file->vnode) file->offset = file->vnode->size;
        else {
            if (ext4_stat_inode(file->inode.inode, &file->inode)) return -EIO;
            file->offset = file->inode.size;
        }
    }
    uint64_t done = 0;
    while (done < count) {
        uint8_t *src = mm_user_access(current->mm, address + done, MM_READ);
        if (!src) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int written;
        if (file->vnode) {
            written = vfs_ext4_write(file->vnode, file->offset, src, n);
            if (written > 0) file->inode.size = file->vnode->size;
        } else {
            written = ext4_write_file(&file->inode, file->offset, src, n);
        }
        if (written < 0) return done ? (int64_t)done : written;
        file->offset += (unsigned)written;
        if (!written) break;
        done += (size_t)written;
    }
    if (done) notify_file_event(file, FS_MODIFY);
    return (int64_t)done;
}

/**
 * ext4_ops_getattr() - 从活动 vnode 或磁盘刷新 EXT4 打开对象元数据。
 * @file: 输入输出；有效 EXT4 打开对象，不可为 NULL。
 * @out: 输出；调用者持有的文件状态缓冲区，不可为 NULL。
 *
 * vnode 路径读取当前缓存大小与时间；无 vnode 时按 inode 编号重新读取磁盘快照。
 * Context: fstat 路径；可能同步读盘；调用者须保持 vnode 引用和 inode 状态稳定。
 * Return: 成功返回 0；磁盘元数据读取失败返回 -EIO。
 */
static int ext4_ops_getattr(struct open_file *file, struct file_stat *out) {
    if (file->vnode) {
        struct ext4_file st = file->vnode->ext4;
        st.mode = file->vnode->mode;
        st.size = file->vnode->size;
        st.nlink = file->vnode->nlink;
        st.blocks = file->vnode->blocks;
        st.atime = file->vnode->atime;
        st.mtime = file->vnode->mtime;
        st.ctime = file->vnode->ctime;
        out->inode = st;
        out->uid = file->vnode->uid;
        out->gid = file->vnode->gid;
        return 0;
    }
    if (ext4_stat_inode(file->inode.inode, &file->inode)) return -EIO;
    out->inode = file->inode;
    return 0;
}

static void vnode_ops_close(struct open_file *file, int last_ref) {
    if (last_ref && !file->nonotify && !(file->flags & O_PATH)) {
        notify_file_event(file, (file->flags & 3U) ? 0x8U : 0x10U);
    }
    uint32_t owner = file->vnode ? file->vnode->mount_id : 0;
    vfs_inode_put(file->vnode);
    if (last_ref && owner) vfs_reap_detached(owner);
}

/* tmpfs 内存文件/目录 */
/**
 * tmpfs_ops_read() - 从 tmpfs inode 向当前任务用户页读取数据。
 * @file: 输入输出；持有 tmpfs vnode 引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输出；用户可写缓冲区虚拟地址。
 * @count: 输入只读；最多读取字节数。
 *
 * 按页边界分段并更新共享偏移；部分成功后遇错返回已读长度。
 * Context: 文件读取系统调用；用户访问可能缺页；调用者须串行化偏移及 inode 生命周期。
 * Return: 实际读取字节数，EOF 为 0；无成功前缀时返回负 errno。
 */
static int64_t tmpfs_ops_read(struct open_file *file, int fd,
                              uint64_t address, uint64_t count) {
    (void)fd;
    if ((file->flags & 3U) == 1) return -EBADF;
    if (!file->vnode || (file->vnode->mode & 0xf000U) == 0x4000U) return -EISDIR;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    int perm = check_read_event(file);
    if (perm) return perm;
    if (count) file_accessed(file);
    uint64_t done = 0;
    while (done < count) {
        uint8_t *dst = mm_user_access(current->mm, address + done, MM_WRITE);
        if (!dst) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int got = tmpfs_read(file->vnode, file->offset, dst, n);
        if (got < 0) return done ? (int64_t)done : got;
        if (!got) break;
        file->offset += (unsigned)got;
        done += (unsigned)got;
        if ((unsigned)got < n) break;
    }
    if (done) notify_file_event(file, 0x1U);
    return (int64_t)done;
}

/**
 * tmpfs_ops_write() - 遵守 memfd seals 后向 tmpfs 写入用户数据。
 * @file: 输入输出；持有 tmpfs vnode 引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输入只读；用户数据起始虚拟地址。
 * @count: 输入只读；最多写入字节数。
 *
 * F_SEAL_WRITE 禁止写入，F_SEAL_GROW 禁止扩展；成功前缀优先于后续错误。
 * Context: 文件写入系统调用；可能分配页帧；调用者须串行化 seals、偏移及 inode 大小。
 * Return: 实际写入字节数；无成功前缀时返回负 errno。
 */
static int64_t tmpfs_ops_write(struct open_file *file, int fd,
                               uint64_t address, uint64_t count) {
    (void)fd;
    if ((file->flags & 3U) == 0) return -EBADF;
    if (!file->vnode) return -EBADF;
    if (count && (file->vnode->seals & VFS_WRITE_SEALS)) return -EPERM;
    if (count && check_write_flags(file->vnode, file->flags)) return -EPERM;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    if (file->flags & 02000U) file->offset = file->vnode->size;
    uint64_t done = 0;
    while (done < count) {
        uint8_t *src = mm_user_access(current->mm, address + done, MM_READ);
        if (!src) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        int written = tmpfs_write(file->vnode, file->offset, src, n);
        if (written < 0) return done ? (int64_t)done : written;
        file->offset += (unsigned)written;
        if (!written) break;
        done += (size_t)written;
    }
    file->inode.size = file->vnode->size;
    if (done) notify_file_event(file, 0x2U);
    return (int64_t)done;
}

/**
 * tmpfs_ops_getattr() - 从活动 vnode 生成 tmpfs 文件状态。
 * @file: 输入只读；持有 tmpfs vnode 的打开对象，不可为 NULL。
 * @out: 输出；调用者持有的文件状态缓冲区，不可为 NULL。
 *
 * 清零 EXT4 兼容快照后填写 tmpfs 当前 inode、时间、权限与设备号。
 * Context: fstat 路径；不可休眠；调用者须保持 vnode 引用及元数据稳定。
 * Return: 成功返回 0；vnode 已失效返回 -EBADF。
 */
static int tmpfs_ops_getattr(struct open_file *file, struct file_stat *out) {
    if (!file->vnode) return -EBADF;
    tmpfs_fill_stat(file->vnode, file_mount(file), out);
    return 0;
}

/* FAT 挂载根目录 */
static void fat_dir_ops_close(struct open_file *file, int last_ref) {
    (void)file;
    if (last_ref) fat_root_closed();
}

/* 管道与 UNIX socketpair：统一 WaitQueue + sepc 回退重入，零跨 mm 拷贝 */
/**
 * pipe_ops_read() - 从管道读取或登记等待后重试系统调用。
 * @file: 输入输出；持有读端管道引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输出；用户可写缓冲区虚拟地址。
 * @count: 输入只读；请求字节数。
 *
 * 空管道仍有写端时，阻塞模式回退 PC 以便唤醒后重新执行；非阻塞返回 -EAGAIN。
 * Context: 当前任务管道读取；可能使任务进入等待队列；调用者须串行化管道状态。
 * Return: 实际读取字节数或内部重试占位值；参数、非阻塞及用户地址错误返回负 errno。
 */
static int64_t pipe_ops_read(struct open_file *file, int fd,
                             uint64_t address, uint64_t count) {
    (void)fd;
    struct pipe_buffer *pipe = file->pipe;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    if (!count) return 0;
    if (!pipe->count && pipe->writers)
        return wait_for_io(&pipe->read_wq, WAIT_PIPE, file->flags & 04000U);
    int64_t done = pipe_read_to_mm(pipe, current->mm, address, count);
    if (done > 0) wake_pipe_writers(pipe);
    return done;
}

/**
 * pipe_ops_write() - 向管道或 AF_UNIX 对端写入用户数据。
 * @file: 输入输出；持有写端或对端缓冲引用的打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输入只读；用户数据起始虚拟地址。
 * @count: 输入只读；请求字节数。
 *
 * 无读端时发出 SIGPIPE 并返回 -EPIPE；满缓冲的阻塞路径登记等待并回退 PC。
 * Context: 当前任务管道写入；可能使任务进入等待队列；调用者须串行化管道状态。
 * Return: 实际写入字节数或内部重试占位值；无读端、非阻塞及用户地址错误返回负 errno。
 */
static int64_t pipe_ops_write(struct open_file *file, int fd,
                              uint64_t address, uint64_t count) {
    (void)fd;
    struct pipe_buffer *pipe = file->kind == FILE_UNIX_SOCK ? file->peer_pipe : file->pipe;
    if (!pipe->readers) {
        if (current->signal_actions[13 - 1][0] != 1) deliver_process_signal(current, 13);
        return -EPIPE;
    }
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    if (!count) return 0;
    unsigned room = pipe_space(pipe);
    if (!room || (count <= HAL_PAGE_SIZE && count > room))
        return wait_for_io(&pipe->write_wq, WAIT_PIPE, file->flags & 04000U);
    int64_t res = pipe_write_from_mm(pipe, current->mm, address, count);
    if (res > 0) {
        pipe->read_seq++;
        wake_pipe_readers(pipe);
    }
    return res;
}

static uint16_t pipe_read_ops_poll(struct open_file *file, uint16_t events) {
    uint16_t revents = 0;
    if (file->pipe->count) revents |= events & (1 | 0x40);
    if (!file->pipe->writers) revents |= 0x10;
    return revents;
}

static uint16_t pipe_write_ops_poll(struct open_file *file, uint16_t events) {
    uint16_t revents = 0;
    if (!file->pipe->readers) revents |= 8;
    if (pipe_space(file->pipe) >= HAL_PAGE_SIZE) revents |= events & (4 | 0x100);
    return revents;
}

/**
 * unix_sock_ops_poll() - 从双向管道端点状态计算 AF_UNIX 就绪位。
 * @file: 输入只读；持有本端与对端缓冲的打开对象，不可为 NULL。
 * @events: 输入只读；调用者关注的 poll 位掩码。
 * Context: poll/epoll 路径；不可休眠；调用者须串行化两端计数及缓冲容量。
 * Return: 可读、可写、挂断或错误事件的位掩码。
 */
static uint16_t unix_sock_ops_poll(struct open_file *file, uint16_t events) {
    uint16_t revents = 0;
    if (file->pipe->count) revents |= events & (1 | 0x40);
    if (!file->pipe->writers) revents |= 0x10;
    if (!file->peer_pipe->readers) revents |= 8;
    else if (pipe_space(file->peer_pipe)) revents |= events & (4 | 0x100);
    return revents;
}

static void pipe_read_ops_close(struct open_file *file, int last_ref) {
    struct pipe_buffer *pipe = file->pipe;
    if (last_ref) pipe->async_reader = NULL;
    if (pipe->readers) pipe->readers--;
    if (!pipe->readers) wake_pipe_writers(pipe);
    if (!pipe->readers && !pipe->writers) pipe_free(pipe);
}

/**
 * pipe_write_ops_close() - 关闭管道写端并唤醒等待 EOF 的读端。
 * @file: 输入输出；持有管道写端引用的打开对象，不可为 NULL。
 * @last_ref: 输入只读；最终打开对象引用标志，此后端不使用。
 * Context: fd 关闭路径；可释放管道页帧；调用者须串行化端点计数。
 */
static void pipe_write_ops_close(struct open_file *file, int last_ref) {
    struct pipe_buffer *pipe = file->pipe;
    if (last_ref) pipe->async_writer = NULL;
    if (pipe->writers) {
        pipe->writers--;
        if (!pipe->writers) wake_pipe_readers(pipe);
    }
    if (!pipe->readers && !pipe->writers) pipe_free(pipe);
}

/**
 * unix_sock_ops_close() - 减少 AF_UNIX 双向管道端点引用并唤醒对端。
 * @file: 输入输出；持有本端及对端 pipe_buffer 指针的打开对象，不可为 NULL。
 * @last_ref: 输入只读；关闭是否为最后引用，此实现不使用该标志。
 *
 * 读写两方向分别扣除计数；每个缓冲区仅在无读端和写端后释放。
 * Context: fd 关闭路径；可释放管道页帧；调用者须串行化端点计数与等待队列。
 */
static void unix_sock_ops_close(struct open_file *file, int last_ref) {
    (void)last_ref;
    struct pipe_buffer *pipe = file->pipe;
    struct pipe_buffer *peer_pipe = file->peer_pipe;
    if (pipe) {
        if (pipe->readers) pipe->readers--;
        wake_pipe_writers(pipe);
        if (!pipe->readers && !pipe->writers) pipe_free(pipe);
    }
    if (peer_pipe) {
        if (peer_pipe->writers) {
            peer_pipe->writers--;
            wake_pipe_readers(peer_pipe);
        }
        if (!peer_pipe->readers && !peer_pipe->writers) pipe_free(peer_pipe);
    }
}

/* 回环网络套接字 */
static int64_t sock_ops_read(struct open_file *file, int fd,
                             uint64_t address, uint64_t count) {
    (void)file;
    return sys_recvfrom(fd, address, count, 0, 0, 0);
}

static int64_t sock_ops_write(struct open_file *file, int fd,
                              uint64_t address, uint64_t count) {
    (void)file;
    return sys_sendto(fd, address, count, 0, 0, 0);
}

/**
 * sock_ops_poll() - 按监听、流或数据报状态计算 socket 就绪事件。
 * @file: 输入只读；持有活动套接字的打开对象，不可为 NULL。
 * @events: 输入只读；调用者关注的 poll 事件掩码。
 *
 * 流套接字将对端关闭与读端关闭纳入可读/挂断判断，发送缓冲空间决定可写性。
 * Context: poll/epoll 路径；不可休眠；调用者须保持套接字及对端状态稳定。
 * Return: 当前就绪事件位掩码。
 */
static uint16_t sock_ops_poll(struct open_file *file, uint16_t events) {
    uint16_t revents = 0;
    struct loop_socket *s = file->socket;
    if (s->pending_error) revents |= 8;
    if (s->listening) {
        if (s->pending_count) revents |= events & (1 | 0x40);
    } else {
        int connection = s->type == 1 || s->type == 5; /* STREAM 或 SEQPACKET */
        int eof = s->shut_rd || (connection && s->peer_closed);
        if (s->rx_count || s->dgram_count || eof) revents |= events & (1 | 0x40);
        if (eof) revents |= events & 0x2000; /* POLLRDHUP */
        if ((eof && s->shut_wr) || (connection && !s->peer)) revents |= 0x10;
        if (s->type == 1 && s->peer) {
            unsigned used = s->peer->rx_count + s->peer->rx_deferred;
            if (s->shut_wr || (used < (unsigned)s->sndbuf && used < (unsigned)s->peer->rcvbuf &&
                              s->peer->dgram_count < LOOP_UDP_Q))
                revents |= events & (4 | 0x100);
        } else if (s->domain != 1 || !s->peer || s->shut_wr ||
                   (s->peer->dgram_count < LOOP_UDP_Q &&
                    s->peer->dgram_bytes < (unsigned)s->peer->rcvbuf)) {
            revents |= events & (4 | 0x100);
        }
    }
    return revents;
}

static void sock_ops_close(struct open_file *file, int last_ref) {
    if (last_ref) loop_socket_close(file->socket);
}

/* /dev 虚拟设备 */
static int64_t dev_null_ops_read(struct open_file *file, int fd,
                                 uint64_t address, uint64_t count) {
    (void)file; (void)fd; (void)address; (void)count;
    return 0;
}

/**
 * dev_zero_ops_read() - 将零字节流复制到用户缓冲区。
 * @file: 输入；设备打开对象，此后端不读取其字段，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输出；用户可写缓冲区虚拟地址。
 * @count: 输入只读；请求字节数。
 *
 * 按固定小块复用零模板；已完成前缀优先于后续用户拷贝错误。
 * Context: 设备读取路径；用户拷贝可缺页；不获取设备锁。
 * Return: 实际复制字节数；无成功前缀时坏地址返回 -EFAULT，溢出返回 -EINVAL。
 */
static int64_t dev_zero_ops_read(struct open_file *file, int fd,
                                 uint64_t address, uint64_t count) {
    (void)file; (void)fd;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    static const uint8_t zero[256];
    uint64_t done = 0;
    while (done < count) {
        size_t n = count - done > sizeof(zero) ? sizeof(zero) : (size_t)(count - done);
        if (copy_user_out(address + done, zero, n)) return done ? (int64_t)done : -EFAULT;
        done += n;
    }
    return (int64_t)done;
}

static int64_t dev_urandom_ops_read(struct open_file *file, int fd,
                                    uint64_t address, uint64_t count) {
    (void)file; (void)fd;
    return sys_getrandom(address, count, 0);
}

/**
 * dev_sink_ops_write() - 验证用户读取权限后丢弃设备写入数据。
 * @file: 输入；设备打开对象，此后端不读取其字段，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输入只读；用户数据起始虚拟地址。
 * @count: 输入只读；待消费字节数。
 *
 * 注意：当前按起始地址每 4 KiB 探测，未对非对齐缓冲的末尾页单独探测。
 * Context: /dev/null 或 /dev/zero 写路径；用户访问可缺页；不获取设备锁。
 * Return: 成功返回请求字节数；无效范围或页权限返回负 errno。
 */
static int64_t dev_sink_ops_write(struct open_file *file, int fd,
                                  uint64_t address, uint64_t count) {
    (void)file; (void)fd;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    for (uint64_t off = 0; off < count; off += HAL_PAGE_SIZE) {
        if (!mm_user_access(current->mm, address + off, MM_READ)) return -EFAULT;
    }
    return (int64_t)count;
}

/* /proc 伪文件 */
/**
 * proc_ops_read() - 按伪文件种类构造文本并遵守共享文件偏移。
 * @file: 输入输出；有效 proc/虚拟文件打开对象，不可为 NULL。
 * @fd: 输入只读；原描述符编号，此后端不使用。
 * @address: 输出；用户可写缓冲区虚拟地址。
 * @count: 输入只读；最多读取字节数。
 *
 * 动态内容复用全局缓冲；读取任务条目前确认目标仍存在，EOF 由偏移决定。
 * Context: 伪文件读取路径；用户拷贝可缺页；调用者须串行化全局文本缓冲和任务状态。
 * Return: 实际读取字节数，EOF 为 0；坏任务、类别或用户地址返回负 errno。
 */
static int64_t proc_ops_read(struct open_file *file, int fd,
                             uint64_t address, uint64_t count) {
    (void)fd;
    const char *buf = 0;
    size_t size = 0;
    if (file->kind == FILE_PROC_VFS_PRESSURE) {
        if ((file->flags & 3U) == 1) return -EBADF;
        char *p = append_decimal(proc_buffer, vfs_cache_pressure);
        *p++ = '\n';
        size = p - proc_buffer;
        buf = proc_buffer;
    } else if (file->kind == FILE_PROC_CONFIG) {
        size = syscall_config_text(proc_buffer, sizeof(proc_buffer));
        buf = proc_buffer;
    } else if (file->kind == FILE_PROC_VERSION) {
        static const char version[] = "Malou " HAL_MACHINE_NAME " (Linux ABI " HAL_LINUX_RELEASE
                                      ", " __VERSION__ ")\n";
        buf = version;
        size = sizeof(version) - 1;
    } else if (file->kind == FILE_PROC_MEMINFO) {
        size = make_meminfo();
        buf = meminfo_buffer;
    } else if ((file->kind >= FILE_PROC_PID_STAT && file->kind <= FILE_PROC_PID_MAPS) ||
               file->kind == FILE_PROC_PID_SMAPS || file->kind == FILE_PROC_PID_TASK_COMM ||
               file->kind == FILE_PROC_PID_FDINFO) {
        struct task *task = proc_task(file->inode.inode);
        static struct task init_stub;
        if (!task && file->inode.inode == 1) {
            init_stub.tid = 1; init_stub.tgid = 1; init_stub.pgid = 1; init_stub.sid = 1;
            kmemcpy(init_stub.comm, "init", 5);
            task = &init_stub;
        }
        if (!task) return -ESRCH;
        if (file->kind == FILE_PROC_PID_FDINFO) {
            int len = make_fdinfo(task, file->path);
            if (len < 0) return len;
            size = (size_t)len;
        } else {
            size = make_proc_text(file->kind, task);
        }
        buf = proc_buffer;
    } else if (file->kind == FILE_PROC_MOUNTS) {
        size = vfs_format_mounts(proc_buffer, sizeof(proc_buffer));
        buf = proc_buffer;
    } else if (file->kind == FILE_PROC_FILESYSTEMS) {
        static const char fs_text[] = "nodev\ttmpfs\n\text4\n\tvfat\n\text2\n\tminix\n";
        buf = fs_text;
        size = sizeof(fs_text) - 1;
    } else if (file->kind == FILE_PROC_CPUINFO) {
        static const char cpuinfo_text[] =
            "processor\t: 0\n"
            "hart\t\t: 0\n"
            "isa\t\t: rv64imafdc\n"
            "mmu\t\t: sv39\n\n";
        buf = cpuinfo_text;
        size = sizeof(cpuinfo_text) - 1;
    } else if (file->kind == FILE_PROC_UPTIME) {
        uint64_t freq = hal_timer_freq();
        uint64_t ticks = hal_timer_ticks();
        uint64_t sec = freq ? ticks / freq : 0;
        uint64_t cs = freq ? ((ticks % freq) * 100UL) / freq : 0;
        char *p = proc_buffer;
        p = append_decimal(p, sec);
        *p++ = '.';
        *p++ = (char)('0' + (cs / 10));
        *p++ = (char)('0' + (cs % 10));
        *p++ = ' ';
        p = append_decimal(p, sec);
        *p++ = '.';
        *p++ = (char)('0' + (cs / 10));
        *p++ = (char)('0' + (cs % 10));
        *p++ = '\n';
        buf = proc_buffer;
        size = (size_t)(p - proc_buffer);
    } else if (file->kind == FILE_PROC_PID_MAX) {
        static const char pidmax_text[] = "32768\n";
        buf = pidmax_text;
        size = sizeof(pidmax_text) - 1;
    } else if (file->kind == FILE_PROC_TAINTED) {
        static const char tainted_text[] = "0\n";
        buf = tainted_text;
        size = sizeof(tainted_text) - 1;
    } else if (file->kind == FILE_PROC_PIPE_SOFT) {
        static const char pipe_soft_text[] = "16384\n";
        buf = pipe_soft_text;
        size = sizeof(pipe_soft_text) - 1;
    } else if (file->kind == FILE_PROC_SYSVIPC) {
        size = ipc_proc_read(file->path, file->offset, proc_buffer, sizeof(proc_buffer));
        if (count > size) count = size;
        if (count && copy_user_out(address, proc_buffer, count)) return -EFAULT;
        file->offset += count;
        return (int64_t)count;
    } else if (file->kind == FILE_PROC_CMDLINE) {
        static const char cmdline_text[] = "console=ttyS0\n";
        buf = cmdline_text;
        size = sizeof(cmdline_text) - 1;
    } else if (file->kind == FILE_PROC_OVERCOMMIT) {
        static const char oc_text[] = "0\n";
        buf = oc_text;
        size = sizeof(oc_text) - 1;
    } else if (file->kind == FILE_PROC_LEASE) {
        static const char lease_text[] = "45\n";
        buf = lease_text;
        size = sizeof(lease_text) - 1;
    } else if (file->kind == FILE_PROC_CORE_PAT) {
        static const char core_text[] = "core\n";
        buf = core_text;
        size = sizeof(core_text) - 1;
    } else if (file->kind == FILE_PROC_INOTIFY_MAX) {
        if ((file->flags & 3U) == 1) return -EBADF;
        unsigned *limit = notify_limit(file->path);
        if (!limit) return -ENOENT;
        char *p = append_decimal(proc_buffer, *limit);
        *p++ = '\n';
        size = p - proc_buffer;
        buf = proc_buffer;
    } else if (file->kind == FILE_ETC_HOSTS) {
        buf = hosts_text;
        size = sizeof(hosts_text) - 1;
    } else if (file->kind == FILE_SYS_LOOP) {
        int n = loop_sysfs(file->path, NULL, proc_buffer);
        if (n < 0) return n;
        buf = proc_buffer;
        size = (size_t)n;
    } else if (file->kind == FILE_SYS_CPU_ONLINE || file->kind == FILE_SYS_NODE_MEM) {
        static const char zero_line[] = "0\n";
        buf = zero_line;
        size = sizeof(zero_line) - 1;
    } else if (file->kind == FILE_ETC_PASSWD) {
        buf = passwd_text;
        size = sizeof(passwd_text) - 1;
    } else if (file->kind == FILE_ETC_GROUP) {
        buf = group_text;
        size = sizeof(group_text) - 1;
    } else {
        return -EBADF;
    }
    if (file->offset >= size) return 0;
    if (count > size - file->offset) count = size - file->offset;
    if (copy_user_out(address, buf + file->offset, (size_t)count)) return -EFAULT;
    file->offset += count;
    return (int64_t)count;
}

static void epoll_ops_close(struct open_file *file, int last_ref) {
    if (last_ref && file->priv) {
        struct epoll_instance *inst = file->priv;
        for (unsigned i = 0; i < EPOLL_MAX_ENTRIES; i++) {
            if (inst->entries[i].used) epoll_detach(&inst->entries[i]);
        }
        frame_release(file->priv);
        file->priv = NULL;
    }
}

/**
 * eventfd_ops_read() - 消费 eventfd 计数并返回 64 位结果。
 * @file: 输入输出；持有 eventfd 状态的打开对象，不可为 NULL。
 * @fd: 输入只读；描述符编号，此后端不使用。
 * @address: 输出；用户态 8 字节可写地址。
 * @count: 输入只读；缓冲容量，至少 8 字节。
 *
 * semaphore 模式每次消费 1；普通模式一次取走全部计数。
 * Context: 阻塞读在计数为零时登记等待，写入计数后唤醒。
 * Return: 成功返回 8；空计数返回 -EAGAIN，参数、对象或用户地址错误返回负 errno。
 */
static int64_t eventfd_ops_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    if (count < 8) return -EINVAL;
    struct eventfd_state *st = (struct eventfd_state *)file->priv;
    if (!st) return -EBADF;
    if (!st->count) return wait_for_io(&st->readers, WAIT_EVENTFD, file->flags & 04000U);
    uint64_t val = st->semaphore ? 1UL : st->count;
    if (copy_user_out(address, &val, sizeof(val))) return -EFAULT;
    st->count -= val;
    st->write_seq++;
    wq_wake_all(&st->writers);
    wake_pollers();
    return 8;
}

/**
 * eventfd_ops_write() - 向 eventfd 累加一个 64 位用户值。
 * @file: 输入输出；持有 eventfd 状态的打开对象，不可为 NULL。
 * @fd: 输入只读；描述符编号，此后端不使用。
 * @address: 输入只读；用户态 8 字节数值地址。
 * @count: 输入只读；提供的字节数，至少 8。
 *
 * 拒绝 UINT64_MAX 及会使计数超过 UINT64_MAX-1 的写入。
 * Context: 阻塞写在计数将溢出时登记等待，读取计数后唤醒。
 * Return: 成功返回 8；溢出返回 -EAGAIN，参数、对象或用户地址错误返回负 errno。
 */
static int64_t eventfd_ops_write(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    if (count < 8) return -EINVAL;
    struct eventfd_state *st = (struct eventfd_state *)file->priv;
    if (!st) return -EBADF;
    uint64_t add = 0;
    if (copy_user_in(&add, address, sizeof(add))) return -EFAULT;
    if (add == UINT64_MAX) return -EINVAL;
    if (add > UINT64_MAX - 1 - st->count)
        return wait_for_io(&st->writers, WAIT_EVENTFD, file->flags & 04000U);
    st->count += add;
    if (add) {
        st->read_seq++;
        wq_wake_all(&st->readers);
        wake_pollers();
    }
    return 8;
}

/**
 * eventfd_ops_poll() - 根据计数是否可消费或可增加计算就绪位。
 * @file: 输入只读；持有 eventfd 状态的打开对象，不可为 NULL。
 * @events: 输入只读；调用者关注的 poll 位掩码。
 * Context: poll/epoll 路径；不可休眠；调用者须串行化 eventfd 计数。
 * Return: 当前可读或可写事件掩码；状态缺失返回零。
 */
static uint16_t eventfd_ops_poll(struct open_file *file, uint16_t events) {
    struct eventfd_state *st = (struct eventfd_state *)file->priv;
    if (!st) return 0;
    uint16_t rev = 0;
    if ((events & 1U) && st->count > 0) rev |= 1U;
    if ((events & 4U) && st->count < UINT64_MAX - 1) rev |= 4U;
    return rev;
}

static void eventfd_ops_close(struct open_file *file, int last_ref) {
    if (last_ref && file->priv) {
        struct eventfd_state *st = file->priv;
        wq_wake_all(&st->readers);
        wq_wake_all(&st->writers);
        frame_release(file->priv);
        file->priv = NULL;
    }
}

/**
 * timerfd_ops_read() - 读取到期次数并推进周期定时器期限。
 * @file: 输入输出；持有 timerfd 状态的打开对象，不可为 NULL。
 * @fd: 输入只读；描述符编号，此后端不使用。
 * @address: 输出；用户态 8 字节可写地址。
 * @count: 输入只读；缓冲容量，至少 8 字节。
 *
 * 周期定时器按当前 tick 合并逾期次数；一次性定时器读取后解除期限。
 * Context: timerfd 读取路径；阻塞模式可能等待定时器；调用者须串行化定时器状态。
 * Return: 成功返回 8；非阻塞且未到期返回 -EAGAIN，阻塞读取由到期唤醒并重试。
 */
static int64_t timerfd_ops_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    if (count < 8) return -EINVAL;
    struct timerfd_state *st = (struct timerfd_state *)file->priv;
    if (!st) return -EBADF;
    uint64_t now = read_time_ticks();
    if (!st->expire_ticks || now < st->expire_ticks)
        return wait_for_io(&st->readers, WAIT_TIMERFD, file->flags & 04000U);
    uint64_t exp = 1;
    if (st->interval_ticks) {
        uint64_t extra = (now - st->expire_ticks) / st->interval_ticks;
        exp += extra;
    }
    if (copy_user_out(address, &exp, sizeof(exp))) return -EFAULT;
    st->expire_ticks = st->interval_ticks ? st->expire_ticks + exp * st->interval_ticks : 0;
    timerfd_schedule(st);
    return 8;
}

static uint16_t timerfd_ops_poll(struct open_file *file, uint16_t events) {
    struct timerfd_state *st = (struct timerfd_state *)file->priv;
    if (!st || !st->expire_ticks) return 0;
    return ((events & 1U) && read_time_ticks() >= st->expire_ticks) ? 1U : 0;
}

static void timerfd_ops_close(struct open_file *file, int last_ref) {
    if (last_ref && file->priv) {
        struct timerfd_state *st = file->priv;
        list_del(&st->timer_node);
        wq_wake_all(&st->readers);
        frame_release(file->priv);
        file->priv = NULL;
    }
}

static const struct file_ops timerfd_file_ops = { .read = timerfd_ops_read, .poll = timerfd_ops_poll, .close = timerfd_ops_close };
static const struct file_ops epoll_file_ops  = { .close = epoll_ops_close };
static const struct file_ops eventfd_file_ops = { .read = eventfd_ops_read, .write = eventfd_ops_write, .poll = eventfd_ops_poll, .close = eventfd_ops_close };
#ifdef MALOU_SHELL
static int64_t console_ops_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    int64_t result = terminal_read(address, count);
    if (result != -EAGAIN) return result;
    return wait_for_io(&terminal_readers, WAIT_TERMINAL, file->flags & 04000U);
}
static const struct file_ops console_in_ops = {
    .read = console_ops_read, .poll = terminal_poll
};
#else
static const struct file_ops console_in_ops  = { 0 };
#endif
static const struct file_ops console_out_ops = { .write = console_ops_write, .poll = vfs_poll_writable };
static const struct file_ops ext4_file_ops   = { .read = ext4_ops_read, .write = ext4_ops_write, .poll = vfs_poll_rw, .getattr = ext4_ops_getattr, .close = vnode_ops_close };
static const struct file_ops tmpfs_file_ops  = { .read = tmpfs_ops_read, .write = tmpfs_ops_write, .poll = vfs_poll_rw, .getattr = tmpfs_ops_getattr, .close = vnode_ops_close };
static const struct file_ops fat_dir_ops     = { .poll = vfs_poll_rw, .getattr = vfs_pseudo_getattr, .close = fat_dir_ops_close };
static const struct file_ops pipe_read_ops   = { .read = pipe_ops_read, .poll = pipe_read_ops_poll, .close = pipe_read_ops_close };
static const struct file_ops pipe_write_ops  = { .write = pipe_ops_write, .poll = pipe_write_ops_poll, .close = pipe_write_ops_close };
static const struct file_ops unix_sock_ops   = { .read = pipe_ops_read, .write = pipe_ops_write, .poll = unix_sock_ops_poll, .close = unix_sock_ops_close };
static const struct file_ops loop_socket_ops = { .read = sock_ops_read, .write = sock_ops_write, .poll = sock_ops_poll, .close = sock_ops_close };
static const struct file_ops dev_null_ops    = { .read = dev_null_ops_read, .write = dev_sink_ops_write, .poll = vfs_poll_rw, .getattr = vfs_pseudo_getattr };
static const struct file_ops dev_zero_ops    = { .read = dev_zero_ops_read, .write = dev_sink_ops_write, .poll = vfs_poll_rw, .getattr = vfs_pseudo_getattr };
static const struct file_ops dev_urandom_ops = { .read = dev_urandom_ops_read, .poll = vfs_poll_rw, .getattr = vfs_pseudo_getattr };
static const struct file_ops dev_rtc_ops     = { .getattr = vfs_pseudo_getattr };
static void mount_ns_close(struct open_file *file, int last) {
    if (last) mount_ns_put((unsigned)file->inode.inode);
}
static const struct file_ops ipc_sysctl_ops = {
    .read = ipc_sysctl_read, .write = ipc_sysctl_write, .getattr = vfs_pseudo_getattr
};
static const struct file_ops mount_ns_ops = { .close = mount_ns_close, .getattr = vfs_pseudo_getattr };
static int64_t pressure_write(struct open_file *file, int fd, uint64_t addr, uint64_t count) {
    (void)fd;
    if (!(file->flags & 3U)) return -EBADF;
    if (current->euid) return -EACCES;
    if (!count) return 0;
    char str[32];
    if (count > sizeof(str) || file->offset) return -EINVAL;
    if (copy_user_in(str, addr, count)) return -EFAULT;
    size_t i = 0;
    unsigned pressure = 0;
    while (i < count && (str[i] == ' ' || str[i] == '\t')) i++;
    size_t start = i;
    while (i < count && str[i] >= '0' && str[i] <= '9') {
        unsigned digit = str[i++] - '0';
        if (pressure > (0x7fffffffU - digit) / 10) return -EINVAL;
        pressure = pressure * 10 + digit;
    }
    if (i == start) return -EINVAL;
    while (i < count && (str[i] == ' ' || str[i] == '\t' || str[i] == '\n')) i++;
    if (i != count) return -EINVAL;
    if (file->kind == FILE_PROC_DROP_CACHES) {
        if (pressure == 4) return -EOPNOTSUPP; /* 无可切换的 drop_caches 日志通道 */
        if (pressure < 1 || pressure > 3) return -EINVAL;
        if (pressure & 1) pagecache_drop_clean();
        if (pressure & 2) {
            dcache_invalidate_ext4_all();
            fanotify_reclaim();
        }
    } else if (file->kind == FILE_PROC_INOTIFY_MAX) {
        unsigned *limit = notify_limit(file->path);
        if (!limit) return -ENOENT;
        *limit = pressure;
    } else vfs_cache_pressure = pressure;
    file->offset += count;
    return count;
}
static const struct file_ops pressure_ops = {
    .read = proc_ops_read, .write = pressure_write, .getattr = vfs_pseudo_getattr
};
static const struct file_ops drop_caches_ops = {
    .write = pressure_write, .getattr = vfs_pseudo_getattr
};
static const struct file_ops proc_file_ops   = { .read = proc_ops_read, .getattr = vfs_pseudo_getattr };

static uint16_t pidfd_ops_poll(struct open_file *file, uint16_t events) {
    struct task *t = proc_task(file->inode.inode);
    if (!t || t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE)
        return events & 1; /* POLLIN */
    return 0;
}

static const struct file_ops pidfd_file_ops = {
    .poll = pidfd_ops_poll,
};

/**
 * sys_epoll_pwait2() - 将纳秒 timespec 期限转换后等待 epoll 事件。
 * @epfd: 输入只读；有效 epoll 实例描述符。
 * @events_addr: 输出；用户事件数组地址。
 * @maxevents: 输入只读；最多写出的事件数。
 * @timeout_addr: 输入只读；可选用户 timespec 地址，零表示无限等待。
 * @sigmask_addr: 输入只读；可选用户信号掩码地址。
 * @sigsetsize: 输入只读；有掩码时须为 8 字节。
 * Context: 可阻塞的系统调用路径；复用 sys_epoll_pwait() 的等待队列。
 * Return: 就绪事件数或超时零值；参数及用户地址错误返回负 errno。
 */
int64_t sys_epoll_pwait2(int epfd, uint64_t events_addr, int maxevents, uint64_t timeout_addr, uint64_t sigmask_addr, uint64_t sigsetsize) {
    int timeout_ms = -1;
    if (timeout_addr) {
        int64_t ts[2];
        if (copy_user_in(ts, timeout_addr, sizeof(ts))) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000L) return -EINVAL;
        uint64_t ms = (uint64_t)ts[0] * 1000UL + ((uint64_t)ts[1] + 999999UL) / 1000000UL;
        timeout_ms = ms > INT32_MAX ? INT32_MAX : (int)ms;
    }
    return sys_epoll_pwait(epfd, events_addr, maxevents, timeout_ms, sigmask_addr, sigsetsize);
}

static int make_fdinfo(const struct task *task, const char *path) {
    struct fd_entry *entry = fd_entry_get(task->fd_table, fdinfo_number(path));
    if (!entry || !entry->file) return -ENOENT;
    const struct open_file *file = entry->file;
    char *p = append_text(proc_buffer, "pos:\t");
    p = append_decimal(p, file->offset);
    p = append_text(p, "\nflags:\t0");
    unsigned flags = (file->flags & ~02000000U) | (entry->flags ? 02000000U : 0);
    char octal[11];
    unsigned digits = 0;
    do {
        octal[digits++] = (char)('0' + (flags & 7U));
        flags >>= 3;
    } while (flags);
    while (digits) *p++ = octal[--digits];
    p = append_text(p, "\nmnt_id:\t");
    p = append_decimal(p, file->path_mount ? file->path_mount :
                          file->vnode ? file->vnode->mount_id : 0);
    *p++ = '\n';
    if (file->kind == FILE_PIDFD) {
        struct task *target = proc_task(file->inode.inode);
        int alive = target && target->state != TASK_UNUSED && target->state != TASK_DEAD;
        p = append_text(p, "Pid:\t");
        p = alive ? append_decimal(p, file->inode.inode) : append_text(p, "-1");
        p = append_text(p, "\nNSpid:\t");
        p = alive ? append_decimal(p, file->inode.inode) : append_text(p, "-1");
        *p++ = '\n';
    } else if (file->kind == FILE_FANOTIFY) {
        int n = fanotify_fdinfo(file, p, sizeof(proc_buffer) - (p - proc_buffer));
        if (n < 0) return n;
        p += n;
    } else if (file->kind == FILE_INOTIFY) {
        int n = inotify_fdinfo(file, p, sizeof(proc_buffer) - (p - proc_buffer));
        if (n < 0) return n;
        p += n;
    }
    return (int)(p - proc_buffer);
}

/* Direct transfers bypass any block-level cache. The backing inode remains the
 * one authoritative copy for regular file and loop accesses. Positioned I/O
 * never changes the offset shared by dup/fork. */
static int64_t loop_transfer(struct open_file *file, uint64_t address, uint64_t count,
                             uint64_t pos, int write) {
    if (write ? !(file->flags & 3U) : (file->flags & 3U) == 1U) return -EBADF;
    unsigned id = file->inode.inode, idx = loop_disk(id), part = loop_part(id);
    struct loop_device *ld = &loop_devs[idx];
    struct vfs_inode *node = ld->backing_vnode;
    if (!ld->attached || !node) return -EIO;
    if (!count) return 0;
    if (count > INT64_MAX) return -EINVAL;
    if (write) {
        if (ld->ro) return -EROFS;
        if (node->inode_flags & VFS_PROTECTED) return -EPERM;
        if (ld->mount_refs || vfs_image_busy(node)) return -EBUSY;
    }
    uint64_t lim = loop_size(id);
    if (pos >= lim) return write ? -ENOSPC : 0;
    if (count > lim - pos) count = lim - pos;
    uint64_t base = ld->offset + (part ? ld->parts[part - 1].start : 0);
    if ((file->flags & O_DIRECT) &&
        (((pos | count) & (loop_logical_size(idx) - 1U)) || (address & LOOP_DMA_MASK)))
        return -EINVAL;
    if (address >= HAL_USER_TOP || count > HAL_USER_TOP - address) return -EFAULT;
    uint64_t done = 0;
    while (done < count) {
        void *buf = mm_user_access(current->mm, address + done, write ? MM_READ : MM_WRITE);
        if (!buf) return done ? (int64_t)done : -EFAULT;
        size_t n = HAL_PAGE_SIZE - (size_t)((address + done) & (HAL_PAGE_SIZE - 1));
        if (n > count - done) n = (size_t)(count - done);
        uint64_t off = base + pos + done;
        int r;
        if (ld->backing_is_tmpfs)
            r = write ? tmpfs_write(node, off, buf, n) : tmpfs_read(node, off, buf, n);
        else
            r = write ? vfs_ext4_write(node, off, buf, n) : vfs_ext4_read(node, off, buf, n);
        if (r <= 0) return done ? (int64_t)done : r;
        done += (unsigned)r;
        if ((size_t)r < n) break;
    }
    return (int64_t)done;
}

static int64_t dev_loop_ops_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    int64_t n = loop_transfer(file, address, count, file->offset, 0);
    if (n > 0) file->offset += (uint64_t)n;
    return n;
}

static int64_t dev_loop_ops_write(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    (void)fd;
    int64_t n = loop_transfer(file, address, count, file->offset, 1);
    if (n > 0) file->offset += (uint64_t)n;
    return n;
}

static int dev_loop_ops_getattr(struct open_file *file, struct file_stat *out) {
    uint32_t idx = file->inode.inode;
    kmemset(out, 0, sizeof(*out));
    out->inode.mode = (file->kind == FILE_DEV_LOOP) ? 0060660 : 0020660;
    out->inode.inode = (file->kind == FILE_DEV_LOOP) ? (700U + idx) : 237U;
    out->inode.nlink = 1;
    out->rdev = (file->kind == FILE_DEV_LOOP) ? loop_rdev(idx) : ((10UL << 8) | 237UL);
    return 0;
}

static const struct file_ops dev_loop_ops = {
    .read = dev_loop_ops_read, .write = dev_loop_ops_write, .poll = vfs_poll_rw,
    .getattr = dev_loop_ops_getattr, .close = dev_loop_ops_close
};
static const struct file_ops dev_loop_ctl_ops = {
    .poll = vfs_poll_rw, .getattr = dev_loop_ops_getattr
};

/**
 * file_ops_for_kind() - 选择打开文件类别对应的后端操作表。
 * @kind: 输入只读；file_kind 中的有效类别。
 *
 * 表对象采用静态存储期；调用者不得修改或释放返回指针。
 * Context: 文件对象初始化或重建路径；不可休眠；不获取锁。
 * Return: 已支持类别的静态操作表指针；未知类别返回 NULL。
 */
const struct file_ops *file_ops_for_kind(enum file_kind kind) {
    switch (kind) {
    case FILE_CONSOLE_IN:    return &console_in_ops;
    case FILE_CONSOLE_OUT:   return &console_out_ops;
    case FILE_EXT4:          return &ext4_file_ops;
    case FILE_TMPFS:         return &tmpfs_file_ops;
    case FILE_FAT_DIR:       return &fat_dir_ops;
    case FILE_PIPE_READ:     return &pipe_read_ops;
    case FILE_PIPE_WRITE:    return &pipe_write_ops;
    case FILE_UNIX_SOCK:     return &unix_sock_ops;
    case FILE_SOCKET:        return &loop_socket_ops;
    case FILE_DEV_NULL:      return &dev_null_ops;
    case FILE_DEV_ZERO:      return &dev_zero_ops;
    case FILE_DEV_URANDOM:   return &dev_urandom_ops;
    case FILE_DEV_RTC:       return &dev_rtc_ops;
    case FILE_DEV_LOOP_CTL:  return &dev_loop_ctl_ops;
    case FILE_DEV_LOOP:      return &dev_loop_ops;
    case FILE_EPOLL:         return &epoll_file_ops;
    case FILE_EVENTFD:       return &eventfd_file_ops;
    case FILE_SIGNALFD:      return &signalfd_file_ops;
    case FILE_BPF_MAP:       return &page_object_ops;
    case FILE_IO_RING:       return &io_ring_ops;
    case FILE_USERFAULT:     return &uffd_ops;
    case FILE_MOUNT_NS:      return &mount_ns_ops;
    case FILE_FS_CONTEXT: case FILE_DETACHED_MOUNT:
        return &mount_context_ops;
    case FILE_PERF:          return &perf_file_ops;
    case FILE_FANOTIFY:      return &fanotify_ops;
    case FILE_PROC_DROP_CACHES: return &drop_caches_ops;
    case FILE_PROC_INOTIFY_MAX:
    case FILE_PROC_VFS_PRESSURE: return &pressure_ops;
    case FILE_TIMERFD:       return &timerfd_file_ops;
    case FILE_PIDFD:         return &pidfd_file_ops;
    case FILE_INOTIFY:       return &inotify_file_ops;
    case FILE_MQUEUE:        return &mqueue_file_ops;
    case FILE_PROC_SYSCTL:   return &ipc_sysctl_ops;
    case FILE_PROC_PID_FD_DIR:
    case FILE_PROC_PIPE_SOFT:
    case FILE_PROC_SYSVIPC:
    case FILE_PROC_PID_SMAPS:
    case FILE_PROC_PID_TASK_DIR:
    case FILE_PROC_PID_TASK_COMM:
    case FILE_PROC_PID_FDINFO:
    case FILE_PROC_CONFIG:
    case FILE_PROC_VERSION:
    case FILE_PROC_FILESYSTEMS:
        return &proc_file_ops;
    case FILE_PROC_MOUNTS:
    case FILE_PROC_MEMINFO:
    case FILE_PROC_CPUINFO:
    case FILE_PROC_UPTIME:
    case FILE_PROC_PID_MAX:
    case FILE_PROC_TAINTED:
    case FILE_PROC_CMDLINE:
    case FILE_PROC_OVERCOMMIT:
    case FILE_PROC_LEASE:
    case FILE_PROC_CORE_PAT:
    case FILE_SYS_CPU_ONLINE:
    case FILE_SYS_NODE_MEM:
    case FILE_SYS_LOOP:
    case FILE_ETC_PASSWD:
    case FILE_ETC_GROUP:
    case FILE_ETC_HOSTS:
    case FILE_PROC_DIR:
    case FILE_PROC_PID_DIR:
    case FILE_PROC_PID_STAT:
    case FILE_PROC_PID_STATUS:
    case FILE_PROC_PID_TIMERSLACK:
    case FILE_PROC_PID_CMDLINE:
    case FILE_PROC_PID_STATM:
    case FILE_PROC_PID_MAPS:
        return &proc_file_ops;
    }
    return 0;
}

