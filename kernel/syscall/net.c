/*
 * 回环网络与 AF_UNIX 套接字接口。此文件处理地址解析、数据投递、
 * 连接队列以及等待者唤醒；系统调用入口通过 syscall_internal.h 对外声明。
 * 当前套接字状态没有独立的自旋锁，调用路径依赖任务调度和上层串行化；
 * 若引入并行处理，必须重新核对活动套接字链表与缓冲区的并发保护。
 */
#include "syscall_internal.h"

/* Linux RV64 socket ABI */
enum {
    AF_UNSPEC = 0, AF_UNIX = 1, AF_INET = 2, AF_INET6 = 10, AF_NETLINK = 16,
    NETLINK_ROUTE = 0, NETLINK_KOBJECT_UEVENT = 15, UEVENT_KERNEL_GROUP = 1,
    SOL_NETLINK = 270, NETLINK_ADD_MEMBERSHIP = 1, NETLINK_DROP_MEMBERSHIP = 2,
    SOCK_STREAM = 1, SOCK_DGRAM = 2, SOCK_RAW = 3, SOCK_SEQPACKET = 5,
    SOCK_NONBLOCK = 04000, SOCK_CLOEXEC = 02000000,
    IPPROTO_IP = 0, SOL_SOCKET = 1, IPPROTO_TCP = 6, IPPROTO_UDP = 17,
    IPPROTO_IPV6 = 41, IPPROTO_SCTP = 132, IPPROTO_UDPLITE = 136,
    MSG_OOB = 1, MSG_PEEK = 2, MSG_CTRUNC = 8, MSG_TRUNC = 0x20,
    MSG_DONTWAIT = 0x40, MSG_EOR = 0x80, MSG_WAITALL = 0x100,
    MSG_ERRQUEUE = 0x2000, MSG_NOSIGNAL = 0x4000, MSG_MORE = 0x8000,
    MSG_WAITFORONE = 0x10000, MSG_CMSG_CLOEXEC = 0x40000000
};

/* 内核只实现常驻的本机回环链路。组播、接口查询和路由枚举共享其身份。 */
enum {
    LOOP_IFINDEX = 1, LOOP_IPV4 = 0x7f000001U, ARPHRD_LOOPBACK = 772,
    LOOP_MTU = 65536, LOOP_V4_MAX = LOOP_MTU - 1, LOOP_V6_MAX = LOOP_MTU,
    LOOP_UDP4_MAX = LOOP_V4_MAX - 20 - 8, LOOP_UDP6_MAX = LOOP_V6_MAX - 40 - 8,
    IFF_UP = 1, IFF_LOOPBACK = 8, IFF_RUNNING = 0x40, IFF_LOWER_UP = 0x10000,
    LOOP_IF_FLAGS = IFF_UP | IFF_LOOPBACK | IFF_RUNNING | IFF_LOWER_UP,
    SIOCGIFNAME = 0x8910, SIOCGIFFLAGS = 0x8913, SIOCGIFMTU = 0x8921, SIOCGIFINDEX = 0x8933
};
static const char loop_ifname[] = "lo";

int loop_socket_ioctl(uint32_t request, uint64_t argument) {
    struct {
        char name[16];
        union { int32_t index, mtu; uint16_t flags; uint8_t data[24]; };
    } ifr;
    _Static_assert(sizeof(ifr) == 40, "RV64 ifreq");
    if (request != SIOCGIFNAME && request != SIOCGIFINDEX &&
        request != SIOCGIFFLAGS && request != SIOCGIFMTU)
        return -ENOTTY;
    if (copy_user_in(&ifr, argument, sizeof(ifr))) return -EFAULT;
    if (request == SIOCGIFNAME) {
        if (ifr.index != LOOP_IFINDEX) return -ENODEV;
        kmemset(ifr.name, 0, sizeof(ifr.name));
        kmemcpy(ifr.name, loop_ifname, sizeof(loop_ifname));
    } else {
        if (kmemcmp(ifr.name, loop_ifname, sizeof(loop_ifname))) return -ENODEV;
        if (request == SIOCGIFINDEX) ifr.index = LOOP_IFINDEX;
        else if (request == SIOCGIFMTU) ifr.mtu = LOOP_MTU;
        else ifr.flags = (uint16_t)LOOP_IF_FLAGS;
    }
    return copy_user_out(argument, &ifr, sizeof(ifr));
}

static struct loop_ucred current_cred(void) {
    return (struct loop_ucred){current->tgid, current->euid, current->egid};
}

static int socket_type(unsigned domain, unsigned type, unsigned protocol) {
    unsigned kind = type & 15U;
    if ((type & ~(15U | SOCK_NONBLOCK | SOCK_CLOEXEC)) || kind > 10)
        return -EINVAL;
    if (domain == AF_UNIX) {
        if (protocol && protocol != AF_UNIX) return -EPROTONOSUPPORT;
        if (kind == SOCK_RAW) return SOCK_DGRAM;
        if (kind == SOCK_STREAM || kind == SOCK_DGRAM || kind == SOCK_SEQPACKET)
            return (int)kind;
        return -ESOCKTNOSUPPORT;
    }
    if (domain == AF_NETLINK) {
        if (kind != SOCK_DGRAM && kind != SOCK_RAW) return -ESOCKTNOSUPPORT;
        return protocol == NETLINK_ROUTE || protocol == NETLINK_KOBJECT_UEVENT
               ? (int)kind : -EPROTONOSUPPORT;
    }
    if (domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;
    if (kind == SOCK_STREAM)
        return (!protocol || protocol == IPPROTO_TCP || protocol == IPPROTO_SCTP)
               ? SOCK_STREAM : -EPROTONOSUPPORT;
    if (kind == SOCK_DGRAM)
        return (!protocol || protocol == IPPROTO_UDP || protocol == IPPROTO_UDPLITE)
               ? SOCK_DGRAM : -EPROTONOSUPPORT;
    if (kind == SOCK_RAW || protocol) return -EPROTONOSUPPORT;
    return -ESOCKTNOSUPPORT;
}

/**
 * wake_socket_waiters() - 唤醒套接字或全部活动套接字的等待者。
 * @sock: 输入参数，目标套接字；NULL 表示遍历全部活动套接字。
 *
 * 同时通知 poll 等待者，使描述符事件状态能够重新检查。
 * Context: 在套接字状态改变后调用；不休眠；函数未获取显式 socket 锁。
 */
void wake_socket_waiters(struct loop_socket *sock) {
    if (sock) {
        (void)wq_wake_all(&sock->wq);
    } else {
        struct loop_socket *s;
        list_for_each_entry(s, &active_sockets_list, active_node) {
            (void)wq_wake_all(&s->wq);
        }
    }
    wake_pollers();
}

/* 阻塞当前任务等待指定套接字事件：回退 sepc 至 ecall 并原样返回 a0，唤醒后无缝重试 */
/**
 * block_for_socket() - 将当前任务挂入套接字等待队列并安排重试。
 * @sock: 输入参数，等待的套接字；NULL 时只登记任务等待状态。
 * @timeout_ns: 输入参数，相对超时纳秒数；0 表示无限等待。
 *
 * 回退陷入 PC，让唤醒后的任务重新执行原系统调用并重新检查条件。
 * Context: 系统调用上下文，要求 current 及陷入帧有效；会阻塞当前任务；
 * 调用者不得持有禁止睡眠的锁。
 * Return: 返回原 a0 值，供陷入返回路径保留原系统调用参数。
 */
int64_t block_for_socket(struct loop_socket *sock, uint64_t timeout_ns) {
    uint64_t orig_a0 = hal_tf_syscall_arg(current->frame, 0);
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    current->wait.sock.target = sock;
    uint64_t deadline = 0;
    if (timeout_ns) {
        uint64_t freq = hal_timer_freq();
        uint64_t ticks = (timeout_ns / 1000000000UL) * freq +
                         ((timeout_ns % 1000000000UL) * freq + 999999999UL) / 1000000000UL;
        if (!ticks) ticks = 1;
        deadline = read_time_ticks() + ticks;
    }
    if (sock) wq_add(&sock->wq, &current->wq_entry, current);
    task_sleep(current, WAIT_SOCK, deadline);
    return (int64_t)orig_a0;
}


/* 对端以 MSG_MORE 写入的尾部仍归接收环所有，但在 uncork 前不可读。 */
static void publish_stream(struct loop_socket *receiver) {
    if (!receiver || !receiver->rx_deferred) return;
    receiver->rx_count += receiver->rx_deferred;
    receiver->rx_deferred = 0;
    receiver->cork_deadline = 0;
    wake_socket_waiters(receiver);
}

/* 提前发布或关闭可能使下限偏早，最多多扫描一次，无需维护悬挂的 socket 指针。 */
static uint64_t next_cork_deadline = UINT64_MAX;

uint64_t loop_socket_tick(uint64_t now) {
    if (now < next_cork_deadline) return next_cork_deadline;
    uint64_t next = UINT64_MAX;
    struct loop_socket *s;
    list_for_each_entry(s, &active_sockets_list, active_node) {
        if (!s->cork_deadline) continue;
        if (s->cork_deadline <= now) publish_stream(s);
        else if (s->cork_deadline < next) next = s->cork_deadline;
    }
    next_cork_deadline = next;
    return next;
}

/**
 * loop_socket_close() - 断开对端并释放回环套接字。
 * @socket: 输入输出参数，由打开文件持有的套接字；NULL 无操作。
 *
 * 待接受的连接也会被释放，对端收到关闭状态并被唤醒。
 * Context: 最后一个打开文件引用释放时调用；可释放内存；函数未获取显式 socket 锁。
 */
void loop_socket_close(struct loop_socket *socket) {
    if (!socket) return;
    struct loop_socket *peer = socket->peer;
    /* AF_UNIX datagram connect 是单向的，多个发送者可共享同一接收者。 */
    if (socket->domain == AF_UNIX && socket->type == SOCK_DGRAM) {
        struct loop_socket *sender;
        list_for_each_entry(sender, &active_sockets_list, active_node) {
            if (sender->peer != socket) continue;
            sender->peer = NULL;
            sender->peer_closed = 1;
            wake_socket_waiters(sender);
        }
        peer = NULL;
    }
    for (unsigned i = 0; i < socket->pending_count; i++) {
        struct loop_socket *p = socket->pending[(socket->pending_head + i) % LOOP_BACKLOG];
        if (!p) continue;
        if (p->peer && p->peer->peer == p) {
            struct loop_socket *pp = p->peer;
            pp->peer = 0;
            pp->peer_closed = 1;
            wake_socket_waiters(pp);
        }
        loop_socket_free_raw(p);
    }
    socket->pending_count = 0;
    if (peer && peer->peer == socket) {
        publish_stream(peer);
        peer->peer = 0;
        peer->peer_closed = 1;
    }
    wake_socket_waiters(socket);
    if (peer) wake_socket_waiters(peer);
    loop_socket_free_raw(socket);
}

/**
 * sys_socketpair() - 创建一对 AF_UNIX 本地套接字描述符。
 * @domain: 输入参数，仅接受 AF_UNIX。
 * @type: 输入参数，接受流、数据报或顺序包类型及 NONBLOCK/CLOEXEC 位。
 * @protocol: 输入参数，必须为 0。
 * @sv_addr: 输出参数，指向可写的两个 int；不得为 NULL。
 *
 * 与 connect 创建的套接字使用相同的缓冲、报文边界和背压。发布前任一失败均回滚。
 * Context: 当前任务的系统调用上下文；分配内存并访问用户地址，可以休眠；
 * 函数未获取显式 socket 锁。
 * Return: 成功返回 0；无效族、类型或协议返回相应 socket 错误；
 * 描述符或对象不足返回负 errno，用户地址无效返回 -EFAULT。
 */
int64_t sys_socketpair(int domain, int type, int protocol, uint64_t sv_addr) {
    int kind = socket_type((unsigned)domain, (unsigned)type, (unsigned)protocol);
    if (kind < 0) return kind;
    if (domain != AF_UNIX) return -EOPNOTSUPP;
    int fds[2];
    fds[0] = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fds[0] < 0) return fds[0];
    fds[1] = fd_alloc_slot(current->fd_table, fds[0] + 1, fd_limit());
    if (fds[1] < 0) return fds[1];
    struct loop_socket *p[2] = { loop_socket_alloc(kind), loop_socket_alloc(kind) };
    struct open_file *ends[2] = { file_alloc(), file_alloc() };
    int err = -ENFILE;
    if (!p[0] || !p[1] || !ends[0] || !ends[1]) goto fail;
    if (copy_user_out(sv_addr, fds, sizeof(fds))) {
        err = -EFAULT;
        goto fail;
    }
    for (unsigned i = 0; i < 2; i++) {
        p[i]->domain = AF_UNIX;
        p[i]->peer = p[1 - i];
        p[i]->connected = 1;
        p[i]->peercred = current_cred();
        file_set_kind(ends[i], FILE_SOCKET);
        ends[i]->socket = p[i];
        ends[i]->flags = 2U | (type & SOCK_NONBLOCK);
        ends[i]->refs = 1;
        struct fd_entry *e = fd_entry_ensure(current->fd_table, fds[i]);
        e->file = ends[i];
        e->flags = !!(type & SOCK_CLOEXEC);
    }
    return 0;
fail:
    for (unsigned i = 0; i < 2; i++) {
        file_free(ends[i]);
        loop_socket_free_raw(p[i]);
    }
    return err;
}

/**
 * install_socket_fd() - 将已分配回环套接字发布到当前任务 fd 表。
 * @socket: 输入；调用者持有的套接字对象，不可为 NULL；成功后由打开对象引用。
 * @flags: 输入只读；NONBLOCK/CLOEXEC 对应标志位掩码。
 * Context: socket 创建路径；不可休眠；调用者须串行化 fd 表与套接字引用。
 * Return: 成功返回非负 fd；描述符或打开对象不足返回负 errno。
 */
static int install_socket_fd(struct loop_socket *socket, unsigned flags) {
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -23;
    file_set_kind(file, FILE_SOCKET);
    file->socket = socket;
    file->flags = 2U | (flags & SOCK_NONBLOCK);
    file->refs = 1;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = !!(flags & 02000000U);
    return fd;
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static int is_multicast(uint32_t ip) {
    return (ip & 0xf0000000U) == 0xe0000000U;
}

/* 单机回环路由。::1 与 v4-mapped 地址在端口匹配和回传时保持区别。 */
static int read_loop_address(const struct loop_socket *s, uint64_t addr, unsigned len,
                             uint32_t *ip, uint16_t *port, uint8_t *mapped) {
    uint8_t raw[128];
    if (len < 2 || len > sizeof(raw)) return -EINVAL;
    if (copy_user_in(raw, addr, len)) return -EFAULT;
    unsigned family = raw[0] | ((unsigned)raw[1] << 8);
    *mapped = 0;
    if (s->domain == AF_INET6 && family != AF_INET) {
        if (len < 24) return -EINVAL;
        if (family != AF_INET6) return -EAFNOSUPPORT;
        if (read_be32(raw + 8) || read_be32(raw + 12)) return -EADDRNOTAVAIL;
        uint32_t prefix = read_be32(raw + 16);
        *ip = read_be32(raw + 20);
        if (!prefix && *ip <= 1U) {
            if (*ip) *ip = LOOP_IPV4;
        } else if (prefix == 0xffffU && !s->v6only) {
            *mapped = 1;
        } else return -EADDRNOTAVAIL;
    } else {
        if (len < 16) return -EINVAL;
        if (family != AF_INET && (family != AF_UNSPEC || read_be32(raw + 4)))
            return -EAFNOSUPPORT;
        if (s->domain == AF_INET6) {
            if (s->v6only) return -EAFNOSUPPORT;
            *mapped = 1;
        }
        *ip = read_be32(raw + 4);
    }
    *port = (uint16_t)((unsigned)raw[2] << 8 | raw[3]);
    if (!*ip || (*ip >> 24) == 127 || (s->type == SOCK_DGRAM && is_multicast(*ip)))
        return 0;
    return -EADDRNOTAVAIL;
}

static int read_unix_address(uint64_t addr, unsigned len, struct loop_unix_name *name) {
    uint8_t raw[110];
    if (len < 2 || len > sizeof(raw)) return -EINVAL;
    if (copy_user_in(raw, addr, len)) return -EFAULT;
    if (raw[0] != AF_UNIX || raw[1]) return -EINVAL;
    kmemset(name, 0, sizeof(*name));
    name->abstract = len == 2 || raw[2] == 0;
    for (unsigned i = 2; i < len; i++) {
        if (!name->abstract && !raw[i]) break;
        name->path[name->len++] = (char)raw[i];
    }
    return 0;
}

/* 文件名查找以实际 inode 为准，已 unlink 的旧端点不应截获同名新连接。 */
static int unix_path_inode(const struct loop_unix_name *name, int create,
                           struct vfs_inode **out) {
    char logical[256], physical[288], rel[256];
    int err = resolve_path(-100, name->path, logical, physical);
    if (err) return err;
    struct vfs_mount *mnt = vfs_find_mount(logical, rel, sizeof(rel));
    /* 查找现有名字不要求该文件系统能创建 socket 节点。
     * 缺失路径透传 ENOENT，存在但没有活动端点由 unix_lookup 返回 ECONNREFUSED。 */
    if (!mnt && !create) return vfs_ext4_lookup_path(physical, out);
    if (!mnt || mnt->fs_type != VFS_FS_TMPFS) return -EOPNOTSUPP;
    if (!create) return tmpfs_lookup(mnt, rel, out);
    uint16_t mode = 0140000U | (0777U & ~current->fs->umask);
    err = tmpfs_mknod(mnt, rel, mode, out);
    return err == -EEXIST ? -EADDRINUSE : err;
}

static int unix_lookup(const struct loop_unix_name *name, unsigned type,
                       struct loop_socket **out) {
    struct vfs_inode *inode = NULL;
    if (!name->len) return -EINVAL;
    if (!name->abstract) {
        int err = unix_path_inode(name, 0, &inode);
        if (err) return err;
    }
    struct loop_socket *s;
    list_for_each_entry(s, &active_sockets_list, active_node) {
        if (s->domain != AF_UNIX || !s->bound || s->local_name.abstract != name->abstract)
            continue;
        if (name->abstract) {
            if (s->type != type || s->local_name.len != name->len ||
                kmemcmp(s->local_name.path, name->path, name->len)) continue;
        } else {
            if (s->unix_ino != inode->ino || s->unix_mount != inode->mount_id) continue;
            if (s->type != type) return -EPROTOTYPE;
        }
        *out = s;
        return 0;
    }
    return -ECONNREFUSED;
}

/* 地址拷贝遵循 Linux 的有符号输入长度与完整输出长度约定。 */
static int write_loop_address(const struct loop_socket *s, uint64_t addr, uint64_t lenp,
                              uint32_t ip, uint16_t port, uint8_t mapped,
                              const struct loop_unix_name *name) {
    int32_t size;
    if (copy_user_in(&size, lenp, sizeof(size))) return -EFAULT;
    if (size < 0) return -EINVAL;
    uint8_t raw[111] = {0};
    raw[0] = (uint8_t)s->domain;
    unsigned full = 2;
    if (s->domain == AF_NETLINK) {
        full = 12;
        uint32_t groups = port;
        kmemcpy(raw + 4, &ip, sizeof(ip));
        kmemcpy(raw + 8, &groups, sizeof(groups));
    } else if (s->domain == AF_UNIX) {
        if (name && name->len) {
            kmemcpy(raw + 2, name->path, name->len);
            full += name->len + !name->abstract;
        }
    } else {
        raw[2] = (uint8_t)(port >> 8);
        raw[3] = (uint8_t)port;
        full = s->domain == AF_INET ? 16 : 28;
        if (s->domain == AF_INET6 && !mapped) {
            if (ip) raw[23] = 1;
        } else {
            uint8_t *p = raw + (mapped ? 20 : 4);
            if (mapped) raw[18] = raw[19] = 0xff;
            p[0] = (uint8_t)(ip >> 24);
            p[1] = (uint8_t)(ip >> 16);
            p[2] = (uint8_t)(ip >> 8);
            p[3] = (uint8_t)ip;
        }
    }
    unsigned n = (unsigned)size < full ? (unsigned)size : full;
    if (n && copy_user_out(addr, raw, n)) return -EFAULT;
    return copy_user_out(lenp, &full, sizeof(full)) ? -EFAULT : 0;
}

static uint16_t allocate_loop_port(unsigned protocol) {
    for (unsigned tries = 0; tries < 16384; tries++) {
        uint16_t candidate = next_loop_port++;
        if (next_loop_port < 49152) next_loop_port = 49152;
        int busy = 0;
        struct loop_socket *s;
        list_for_each_entry(s, &active_sockets_list, active_node) {
            if (s->bound && s->protocol == protocol && s->port == candidate) {
                busy = 1;
                break;
            }
        }
        if (!busy) return candidate;
    }
    return 0;
}

/**
 * sys_socket() - 创建本地回环或 AF_UNIX 套接字。
 * @domain: 输入参数，AF_UNIX、AF_INET、AF_INET6 或 AF_NETLINK。
 * @type: 输入参数，流或数据报类型，可带 NONBLOCK/CLOEXEC 位。
 * @protocol: 输入参数，0 或与流、数据报匹配的 TCP/UDP 协议号。
 * Context: 当前任务的系统调用上下文；可分配内存；未获取显式 socket 锁。
 * Return: 成功返回描述符；族、类型、协议或标志无效返回对应负 errno；
 * 资源不足返回描述符分配错误或 -ENFILE。
 */
int64_t sys_socket(unsigned domain, unsigned type, unsigned protocol) {
    int kind = socket_type(domain, type, protocol);
    if (kind < 0) return kind;
    struct loop_socket *socket = loop_socket_alloc((unsigned)kind);
    if (!socket) return -ENFILE;
    socket->domain = (uint16_t)domain;
    if (domain == AF_INET || domain == AF_INET6)
        socket->protocol = protocol ? protocol : (kind == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
    if (domain == AF_NETLINK) socket->protocol = (uint16_t)protocol;
    if (socket->protocol == IPPROTO_TCP) socket->mss = 536;
    int fd = install_socket_fd(socket, type);
    if (fd < 0) loop_socket_close(socket);
    return fd;
}

struct sockaddr_nl {
    uint16_t family, pad;
    uint32_t pid, groups;
};

static int netlink_addr(uint64_t address, unsigned len, struct sockaddr_nl *nl,
                        uint32_t allowed_groups) {
    if (len < sizeof(*nl) || len > 128) return -EINVAL;
    if (copy_user_in(nl, address, sizeof(*nl))) return -EFAULT;
    if (nl->family != AF_NETLINK) return -EINVAL;
    if (nl->groups & ~allowed_groups) return -EOPNOTSUPP;
    return 0;
}

static int netlink_bind(struct loop_socket *s, uint32_t pid) {
    uint32_t id = pid ? pid : current->tgid;
    if (s->bound) return !pid || s->address == pid ? 0 : -EINVAL;
    for (;;) {
        int busy = 0;
        struct loop_socket *other;
        list_for_each_entry(other, &active_sockets_list, active_node) {
            if (other->domain == AF_NETLINK && other->protocol == s->protocol &&
                other->bound && other->address == id) {
                busy = 1;
                break;
            }
        }
        if (!busy) break;
        if (pid) return -EADDRINUSE;
        id = (int32_t)id >= 0 ? UINT32_MAX : id - 1;
    }
    s->address = id;
    s->bound = 1;
    return 0;
}

static int socket_reserve_records(struct loop_socket *s) {
    if (!s->records) s->records = frame_alloc();
    return s->records ? 0 : -ENOMEM;
}

/* 预留与实际入队分开。调用者在两者之间持有打开文件引用，不能只保存 fd。
 * 预留槽紧跟已发布报文，FIFO 出队不改变尾槽位置。投递不分配内存。 */
static int netlink_reserve(struct loop_socket *s, size_t len) {
    if (len > LOOP_DGRAM_MAX) return -EMSGSIZE;
    if (s->dgram_count + s->nl_reserved >= LOOP_UDP_Q) return -EAGAIN;
    if (socket_reserve_records(s)) return -ENOMEM;
    unsigned tail = (s->dgram_head + s->dgram_count + s->nl_reserved) % LOOP_UDP_Q;
    if (!s->udp_pages[tail / 2]) {
        s->udp_pages[tail / 2] = frame_alloc();
        if (!s->udp_pages[tail / 2]) return -ENOMEM;
    }
    s->nl_reserved++;
    return 0;
}

static void netlink_enqueue(struct loop_socket *s, const uint8_t *buf, size_t len,
                            uint16_t groups) {
    KASSERT(s->domain == AF_NETLINK && s->nl_reserved && len <= LOOP_DGRAM_MAX);
    unsigned i = (s->dgram_head + s->dgram_count) % LOOP_UDP_Q;
    uint8_t *slot = s->udp_pages[i / 2] + (i & 1U) * LOOP_DGRAM_MAX;
    kmemcpy(slot, buf, len);
    /* NETLINK 的地址字段是源端口 ID（内核为 0），port 保存多播组掩码。 */
    s->records->packet[i] = (struct loop_dgram_meta){.size = (uint16_t)len, .port = groups};
    s->nl_reserved--;
    s->dgram_count++;
    s->dgram_bytes += (unsigned)len;
    wake_socket_waiters(s);
}

int netlink_kernel_attach(struct open_file *file, size_t len) {
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET || file->socket->domain != AF_NETLINK) return -EINVAL;
    return netlink_reserve(file->socket, len);
}

void netlink_kernel_deliver(struct open_file *file, const uint8_t *buf, size_t len) {
    netlink_enqueue(file->socket, buf, len, 0);
}

/* 内核组广播不等待用户态。设备状态已提交，单个接收者的队列溢出
 * 只应让该接收者得到 ENOBUFS 和 POLLERR，其他订阅者仍可正常接收。
 * syscall 锁保护活动套接字链表，每个 socket 入队一次，dup 不重复订阅。 */
void netlink_uevent(const char *buf, size_t len) {
    struct loop_socket *s;
    list_for_each_entry(s, &active_sockets_list, active_node) {
        if (s->domain != AF_NETLINK || s->protocol != NETLINK_KOBJECT_UEVENT ||
            !(s->nl_groups & UEVENT_KERNEL_GROUP)) continue;
        if (s->dgram_bytes + len > (unsigned)s->rcvbuf || netlink_reserve(s, len)) {
            if (!s->pending_error) s->pending_error = ENOBUFS;
            wake_socket_waiters(s);
            continue;
        }
        netlink_enqueue(s, (const uint8_t *)buf, len, UEVENT_KERNEL_GROUP);
    }
}

/**
 * sys_bind() - 将回环或本地套接字绑定到地址。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @address: 输入参数，用户地址结构；不得为 NULL。
 * @length: 输入参数，地址结构的字节长度。
 *
 * 端口 0 从临时端口区分配；AF_UNIX 文件路径在 tmpfs 上创建节点。
 * Context: 系统调用上下文；读取用户地址并可能分配内存；未获取显式 socket 锁。
 * Return: 成功返回 0；描述符、地址、端口冲突或资源错误返回负 errno。
 */
int64_t sys_bind(int fd, uint64_t address, unsigned length) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct loop_socket *socket = file->socket;
    if (socket->domain == AF_NETLINK) {
        struct sockaddr_nl nl;
        unsigned allowed = socket->protocol == NETLINK_KOBJECT_UEVENT ? UEVENT_KERNEL_GROUP : 0;
        int err = netlink_addr(address, length, &nl, allowed);
        if (err) return err;
        err = netlink_bind(socket, nl.pid);
        if (!err) socket->nl_groups = (uint16_t)nl.groups;
        return err;
    }
    if (socket->bound) return -EINVAL;
    if (socket->domain == AF_UNIX) {
        struct loop_unix_name name;
        int err = read_unix_address(address, length, &name);
        if (err) return err;
        if (name.abstract) {
            struct loop_socket *used;
            if (!name.len) {
                /* Linux 内核自动绑定使用 NUL 后跟五个十六进制数字。 */
                static unsigned auto_id;
                unsigned tries;
                for (tries = 0; tries < (1U << 20); tries++) {
                    unsigned id = auto_id++;
                    name.len = 6;
                    for (unsigned i = 0; i < 5; i++)
                        name.path[5 - i] = "0123456789abcdef"[(id >> (i * 4)) & 15U];
                    if (unix_lookup(&name, socket->type, &used)) break;
                }
                if (tries == (1U << 20)) return -EAGAIN;
            } else if (!unix_lookup(&name, socket->type, &used)) return -EADDRINUSE;
        } else {
            struct vfs_inode *inode = NULL;
            err = unix_path_inode(&name, 1, &inode);
            if (err) return err;
            socket->unix_ino = inode->ino;
            socket->unix_mount = inode->mount_id;
        }
        socket->local_name = name;
        socket->bound = 1;
        return 0;
    }
    uint32_t ip; uint16_t port; uint8_t mapped;
    int result = read_loop_address(socket, address, length, &ip, &port, &mapped);
    if (result) return result;
    if (port && port < 1024 && (current->euid || !(current->cap_eff & (1UL << 10))))
        return -EACCES; /* CAP_NET_BIND_SERVICE */
    socket->user_port = port != 0;
    socket->user_address = ip != 0;
    if (!port) port = allocate_loop_port(socket->protocol);
    if (!port) return -99;
    struct loop_socket *s;
    list_for_each_entry(s, &active_sockets_list, active_node) {
        if (s->bound && s->domain != AF_UNIX && s->protocol == socket->protocol &&
            s->port == port && (s->address == 0 || ip == 0 || s->address == ip) &&
            !(socket->reuseport && s->reuseport) &&
            !(socket->reuseaddr && s->reuseaddr && !s->listening))
            return -EADDRINUSE;
    }
    socket->mapped = mapped;
    socket->address = ip;
    socket->port = port;
    socket->bound = 1;
    return 0;
}

/**
 * sys_getsockname() - 读出套接字的本地地址。
 * @fd: 输入参数，当前任务的 socket 描符。
 * @address: 输出参数，用户地址缓冲区；长度为 0 时可为 NULL。
 * @length_address: 输入输出参数，用户空间地址长度；不得为 NULL。
 * Context: 系统调用上下文；可访问用户地址；未获取显式 socket 锁。
 * Return: 成功返回 0；描述符无效或用户地址错误返回负 errno。
 */
int64_t sys_getsockname(int fd, uint64_t address, uint64_t length_address) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct loop_socket *s = file->socket;
    uint16_t port = s->domain == AF_NETLINK ? s->nl_groups : s->port;
    return write_loop_address(s, address, length_address, s->address, port,
                              s->mapped, &s->local_name);
}

/**
 * sys_getpeername() - 读出已连接套接字的对端地址。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @address: 输出参数，用户地址缓冲区；长度为 0 时可为 NULL。
 * @length_address: 输入输出参数，用户空间地址长度；不得为 NULL。
 * Context: 系统调用上下文；可访问用户地址；未获取显式 socket 锁。
 * Return: 成功返回 0；未连接返回 -ENOTCONN，其余错误返回负 errno。
 */
int64_t sys_getpeername(int fd, uint64_t address, uint64_t length_address) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct loop_socket *s = file->socket;
    if (!s->connected && !s->peer) return -ENOTCONN;
    return write_loop_address(s, address, length_address, s->peer_address, s->peer_port,
                              s->mapped, &s->peer_name);
}

/* 当前只有一个回环接口。接口号 0 由路由选择回环，1 指定回环。 */
static int multicast_member(const struct loop_socket *s, uint32_t ip) {
    for (unsigned i = 0; i < LOOP_MCAST_MAX; i++)
        if (s->multicast[i] == ip) return (int)i;
    return -1;
}

static int multicast_group(struct loop_socket *s, unsigned opt, uint64_t addr, unsigned len) {
    uint8_t raw[136];
    uint32_t group, iface = 0;
    if (opt == 42 || opt == 45) { /* MCAST_JOIN_GROUP / MCAST_LEAVE_GROUP */
        if (len < sizeof(raw)) return -EINVAL;
        if (copy_user_in(raw, addr, sizeof(raw))) return -EFAULT;
        kmemcpy(&iface, raw, sizeof(iface));
        if (raw[8] != AF_INET || raw[9]) return -EINVAL;
        group = read_be32(raw + 12);
    } else { /* IP_ADD_MEMBERSHIP / IP_DROP_MEMBERSHIP */
        if (len < 8) return -EINVAL;
        if (copy_user_in(raw, addr, len >= 12 ? 12 : 8)) return -EFAULT;
        group = read_be32(raw);
        if (len >= 12) kmemcpy(&iface, raw + 8, sizeof(iface));
        if (read_be32(raw + 4) && raw[4] != 127) return -ENODEV;
    }
    if (!is_multicast(group)) return -EINVAL;
    if (iface && iface != LOOP_IFINDEX) return -ENODEV;
    int slot = multicast_member(s, group);
    if (opt == 42 || opt == 35) {
        if (slot >= 0) return -EADDRINUSE;
        slot = multicast_member(s, 0);
        if (slot < 0) return -ENOBUFS;
        s->multicast[slot] = group;
    } else {
        if (slot < 0) return -EADDRNOTAVAIL;
        s->multicast[slot] = 0;
    }
    return 0;
}

static int set_sock_timeout(uint64_t *dest, uint64_t addr, unsigned len) {
    int64_t tv[2];
    if (len < sizeof(tv)) return -EINVAL;
    if (copy_user_in(tv, addr, sizeof(tv))) return -EFAULT;
    if (tv[1] < 0 || tv[1] >= 1000000) return -33; /* EDOM */
    if (tv[0] < 0) *dest = 1;
    else if ((uint64_t)tv[0] >= UINT64_MAX / 1000000000UL) *dest = 0;
    else *dest = (uint64_t)tv[0] * 1000000000UL + (uint64_t)tv[1] * 1000UL;
    return 0;
}

/* 仅允许实际实现的选项。非本层请求不能越过协议检查。 */
int64_t sys_setsockopt(int fd, unsigned level, unsigned option,
                        uint64_t value_address, unsigned length) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    if ((int32_t)length < 0) return -EINVAL;
    struct loop_socket *s = file->socket;
    if (level == SOL_SOCKET && (option == 20 || option == 21))
        return set_sock_timeout(option == 20 ? &s->receive_timeout_ns : &s->send_timeout_ns,
                                value_address, length);
    if (level == IPPROTO_IP && (s->domain == AF_INET || s->domain == AF_INET6) &&
        (option == 35 || option == 36 || option == 42 || option == 45))
        return multicast_group(s, option, value_address, length);
    int32_t val = 0;
    if (level == IPPROTO_IP && option == 34 && length == 1) {
        if (copy_user_in(&val, value_address, 1)) return -EFAULT;
    } else {
        if (length < sizeof(val)) return -EINVAL;
        if (copy_user_in(&val, value_address, sizeof(val))) return -EFAULT;
    }
    if (level == SOL_NETLINK && s->domain == AF_NETLINK &&
        s->protocol == NETLINK_KOBJECT_UEVENT &&
        (option == NETLINK_ADD_MEMBERSHIP || option == NETLINK_DROP_MEMBERSHIP)) {
        /* setsockopt 接收组号，bind 和 getsockname 使用位掩码。 */
        if (val != 1) return -EINVAL;
        s->nl_groups = option == NETLINK_ADD_MEMBERSHIP ? UEVENT_KERNEL_GROUP : 0;
        return 0;
    }
    if (level == SOL_SOCKET) {
        switch (option) {
        case 2: s->reuseaddr = !!val; break;
        case 5: s->dontroute = !!val; break;
        case 6: s->broadcast = !!val; break;
        case 7: case 8: case 32: case 33: { /* SO_{SND,RCV}BUF[FORCE] */
            if (option >= 32 && (current->euid || !(current->cap_eff & (1UL << 12))))
                return -EPERM;
            unsigned max = s->type == SOCK_STREAM ? LOOP_SOCK_BUF : LOOP_UDP_Q * LOOP_DGRAM_MAX;
            unsigned n = (unsigned)val > max / 2U ? max : (unsigned)val * 2U;
            if (option == 7 || option == 32) s->sndbuf = n < 4608 ? 4608 : (int)n;
            else s->rcvbuf = n < 2304 ? 2304 : (int)n;
            wake_socket_waiters(s);
            if (s->peer) wake_socket_waiters(s->peer);
            break;
        }
        case 9: s->keepalive = !!val; break;
        case 10: s->oobinline = !!val; break;
        case 15: s->reuseport = !!val; break;
        default: return -ENOPROTOOPT;
        }
    } else if (level == IPPROTO_TCP && s->protocol == IPPROTO_TCP) {
        switch (option) {
        case 1:
            s->nodelay = !!val;
            if (val) publish_stream(s->peer);
            break;
        case 2:
            if (val && (val < 88 || val > 32767)) return -EINVAL;
            s->user_mss = (uint16_t)val;
            if (!s->connected) s->mss = val ? (uint16_t)val : 536;
            break;
        case 3:
            s->tcp_cork = !!val;
            if (!val) publish_stream(s->peer);
            break;
        default: return -ENOPROTOOPT;
        }
    } else if (level == IPPROTO_IPV6 && s->domain == AF_INET6) {
        if (option == 1) { /* IPV6_ADDRFORM */
            if (val != AF_INET) return -EINVAL;
            if (!s->connected) return -ENOTCONN;
            if (!s->mapped || s->v6only) return -EADDRNOTAVAIL;
            s->domain = AF_INET;
            s->mapped = 0;
        } else if (option == 26) { /* IPV6_V6ONLY */
            if (s->bound) return -EINVAL;
            s->v6only = !!val;
        } else return -ENOPROTOOPT;
    } else if (level == IPPROTO_IP && (s->domain == AF_INET || s->domain == AF_INET6) && option == 34) {
        if (val != 0 && val != 1) return -EINVAL;
        s->multicast_loop = (uint8_t)val;
    } else if (level == IPPROTO_UDPLITE && s->protocol == IPPROTO_UDPLITE) {
        if (val < 0) return -EINVAL;
        if (val && val < 8) val = 8;
        if (val > 65535) val = 65535;
        if (option == 10) s->tx_coverage = (uint16_t)val;
        else if (option == 11) {
            s->rx_coverage = (uint16_t)val;
            s->rx_coverage_set = 1;
        } else return -ENOPROTOOPT;
    } else return -ENOPROTOOPT;
    return 0;
}

int64_t sys_getsockopt(int fd, unsigned level, unsigned option,
                        uint64_t value_address, uint64_t length_address) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct loop_socket *s = file->socket;
    int32_t slen = 0;
    if (copy_user_in(&slen, length_address, sizeof(slen))) return -EFAULT;
    if (slen < 0) return -EINVAL;
    int32_t val = 0;
    int64_t tv[2];
    struct loop_ucred cred = {0, UINT32_MAX, UINT32_MAX};
    const void *data = &val;
    unsigned size = sizeof(val);
    if (level == SOL_SOCKET) {
        switch (option) {
        case 2: val = s->reuseaddr; break;
        case 3: val = (int32_t)s->type; break;
        case 4: val = s->pending_error; s->pending_error = 0; break;
        case 5: val = s->dontroute; break;
        case 6: val = s->broadcast; break;
        case 7: val = s->sndbuf; break;
        case 8: val = s->rcvbuf; break;
        case 9: val = s->keepalive; break;
        case 10: val = s->oobinline; break;
        case 15: val = s->reuseport; break;
        case 17: /* SO_PEERCRED */
            if (s->domain == AF_UNIX && s->peercred.pid) cred = s->peercred;
            data = &cred;
            size = sizeof(cred);
            break;
        case 20: case 21: {
            uint64_t ns = option == 20 ? s->receive_timeout_ns : s->send_timeout_ns;
            tv[0] = ns / 1000000000UL;
            tv[1] = (ns % 1000000000UL) / 1000UL;
            data = tv;
            size = sizeof(tv);
            break;
        }
        case 30: val = (int32_t)s->listening; break;
        case 38: val = s->protocol; break;
        case 39: val = s->domain; break;
        default: return -ENOPROTOOPT;
        }
    } else if (level == IPPROTO_TCP && s->protocol == IPPROTO_TCP) {
        if (option == 1) val = s->nodelay;
        else if (option == 2) val = s->mss;
        else if (option == 3) val = s->tcp_cork;
        else return -ENOPROTOOPT;
    } else if (level == IPPROTO_IPV6 && s->domain == AF_INET6) {
        if (option == 26) val = s->v6only;
        else if (option == 24) { /* IPV6_MTU */
            if (!s->connected) return -ENOTCONN;
            val = LOOP_MTU;
        } else return -ENOPROTOOPT;
    } else if (level == IPPROTO_IP && (s->domain == AF_INET || s->domain == AF_INET6)) {
        if (option == 34) val = s->multicast_loop;
        else if (option == 14) { /* IP_MTU */
            if (!s->connected) return -ENOTCONN;
            val = LOOP_MTU;
        } else return -ENOPROTOOPT;
    } else if (level == IPPROTO_UDPLITE && s->protocol == IPPROTO_UDPLITE) {
        if (option == 10) val = s->tx_coverage;
        else if (option == 11) val = s->rx_coverage;
        else return -ENOPROTOOPT;
    } else return -EOPNOTSUPP;
    unsigned out = (unsigned)slen < size ? (unsigned)slen : size;
    if (out && copy_user_out(value_address, data, out)) return -EFAULT;
    return copy_user_out(length_address, &out, sizeof(out)) ? -EFAULT : 0;
}

/**
 * sys_shutdown() - 关闭套接字的读、写或双向传输。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @how: 输入参数，0 为读、1 为写、2 为双向。
 *
 * 写向关闭会通知对端，双方等待者被唤醒重新判断 EOF 或 EPIPE。
 * Context: 系统调用上下文；不休眠；未获取显式 socket 锁。
 * Return: 成功返回 0；无效描述符、对象或方向返回负 errno。
 */
int64_t sys_shutdown(int fd, int how) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    if (file->socket->domain == AF_NETLINK) return -EOPNOTSUPP;
    if (how < 0 || how > 2) return -EINVAL;
    struct loop_socket *s = file->socket;
    if (!s->connected && !s->listening && s->domain != AF_UNIX) return -ENOTCONN;
    if (how == 0 || how == 2) s->shut_rd = 1;
    if (how == 1 || how == 2) {
        s->shut_wr = 1;
        if (s->peer && s->type != SOCK_DGRAM) {
            publish_stream(s->peer);
            s->peer->peer_closed = 1;
        }
    }
    wake_socket_waiters(s);
    if (s->peer) wake_socket_waiters(s->peer);
    return 0;
}

/* 单缓冲区、iovec 和内核 sendfile 共享同一收发路径。每条消息只导入一次
 * iovec 元数据。常用的小向量留在栈上，长向量最多申请四页。 */
struct socket_vec {
    uint64_t addr, size;
};

#define VECS_PER_PAGE (HAL_PAGE_SIZE / sizeof(struct socket_vec))
#define SOCK_IOV_MAX 1024U
struct socket_io {
    uint64_t addr, size;
    const uint8_t *kernel;
    uint8_t *kernel_out;
    struct socket_vec **pages;
    unsigned index;
    uint64_t offset;
};

/* 已验证总长。UDP 的拷贝只有在全部成功后才发布，TCP 由调用者提交完整分段。 */
static int socket_copy(struct socket_io *io, uint8_t *bytes, size_t len, int to_user) {
    if (!len) return 0;
    if (io->kernel_out) {
        kmemcpy(io->kernel_out, bytes, len);
        io->kernel_out += len;
        return 0;
    }
    if (io->kernel) {
        kmemcpy(bytes, io->kernel, len);
        io->kernel += len;
        return 0;
    }
    if (!io->pages) {
        int err = to_user ? copy_user_out(io->addr, bytes, len)
                          : copy_user_in(bytes, io->addr, len);
        if (err) return -EFAULT;
        io->addr += len;
        return 0;
    }
    while (len) {
        struct socket_vec *page = io->pages[io->index / VECS_PER_PAGE];
        struct socket_vec *vec = &page[io->index % VECS_PER_PAGE];
        uint64_t pos = vec->addr + io->offset;
        size_t take = vec->size - io->offset;
        if (take > len) take = len;
        if (take && (to_user ? copy_user_out(pos, bytes, take) : copy_user_in(bytes, pos, take)))
            return -EFAULT;
        bytes += take;
        len -= take;
        io->offset += take;
        if (io->offset == vec->size) {
            io->index++;
            io->offset = 0;
        }
    }
    return 0;
}

/* 无收端的本地数据报也要从用户缓冲区实际取数。SCTP 隐式关联在
 * 发布连接前同样要求首条消息可读。使用迭代器副本，保留实际发送位置。 */
static int socket_import_payload(struct socket_io io) {
    uint8_t scratch[256];
    while (io.size) {
        size_t n = io.size < sizeof(scratch) ? (size_t)io.size : sizeof(scratch);
        if (socket_copy(&io, scratch, n, 0)) return -EFAULT;
        io.size -= n;
    }
    return 0;
}

static int socket_error(struct loop_socket *s) {
    int err = s->pending_error;
    s->pending_error = 0;
    return -err;
}

static int broken_stream(unsigned flags) {
    if (!(flags & MSG_NOSIGNAL) && current->signal_actions[13 - 1][0] != 1)
        deliver_process_signal(current, 13);
    return -EPIPE;
}

static int64_t send_stream(struct loop_socket *s, struct socket_io *io, unsigned flags) {
    struct loop_socket *peer = s->peer;
    if (!peer || s->shut_wr || peer->shut_rd) return broken_stream(flags);
    if (flags & MSG_OOB) return -EOPNOTSUPP;
    int record = s->protocol == IPPROTO_SCTP;
    if (!io->size) {
        if (record) return -EINVAL;
        if (!(flags & MSG_MORE) && !s->tcp_cork) publish_stream(peer);
        return 0;
    }
    unsigned used = peer->rx_count + peer->rx_deferred;
    unsigned capacity = (unsigned)s->sndbuf;
    if (capacity > (unsigned)peer->rcvbuf) capacity = (unsigned)peer->rcvbuf;
    if (record && io->size > capacity) return -EMSGSIZE;
    if (used >= capacity ||
        (record && (io->size > capacity - used || peer->dgram_count == LOOP_UDP_Q))) {
        publish_stream(peer);
        if (flags & MSG_DONTWAIT) return -EAGAIN;
        return block_for_socket(s, s->send_timeout_ns);
    }
    if (record && socket_reserve_records(peer)) return -ENOMEM;
    size_t take = capacity - used;
    if (take > io->size) take = io->size;
    size_t done = 0;
    int err = 0;
    while (done < take) {
        size_t tail = (peer->rx_head + used + done) % LOOP_SOCK_BUF;
        unsigned pg = (unsigned)(tail >> HAL_PAGE_SHIFT);
        size_t off = tail & (HAL_PAGE_SIZE - 1);
        size_t chunk = HAL_PAGE_SIZE - off;
        if (chunk > take - done) chunk = take - done;
        if (!peer->rx_pages[pg]) {
            peer->rx_pages[pg] = frame_alloc();
            if (!peer->rx_pages[pg]) { err = -ENOMEM; break; }
        }
        err = socket_copy(io, peer->rx_pages[pg] + off, chunk, 0);
        if (err) break;
        done += chunk;
    }
    /* 单流有序 SCTP：完整复制才发布本条消息，失败时环尾保持原位置。 */
    if (!done || (record && err)) return err;
    if (record) {
        unsigned tail = (peer->dgram_head + peer->dgram_count) % LOOP_UDP_Q;
        peer->records->remaining[tail] = (uint32_t)done;
        peer->dgram_count++;
    }
    if (s->protocol == IPPROTO_TCP && ((flags & MSG_MORE) || s->tcp_cork) &&
        peer->rx_deferred + done < s->mss && used + done < capacity) {
        peer->rx_deferred += (unsigned)done;
        if (!peer->cork_deadline) {
            peer->cork_deadline = read_time_ticks() + (hal_timer_freq() + 4) / 5;
            if (peer->cork_deadline < next_cork_deadline)
                next_cork_deadline = peer->cork_deadline;
        }
    } else {
        peer->rx_count += (unsigned)done + peer->rx_deferred;
        peer->rx_deferred = 0;
        peer->cork_deadline = 0;
        wake_socket_waiters(peer);
    }
    return (int64_t)done;
}

static int64_t recv_stream(struct loop_socket *s, struct socket_io *io, unsigned flags,
                           uint64_t source, uint64_t lenp, unsigned *out_flags) {
    if (!s->connected) return -ENOTCONN;
    if (!io->size) return 0;
    if (!s->rx_count) {
        if (s->peer_closed || s->shut_rd || !s->peer) return 0;
        if (flags & MSG_DONTWAIT) return -EAGAIN;
        return block_for_socket(s, s->receive_timeout_ns);
    }
    uint32_t *remaining = s->protocol == IPPROTO_SCTP
                          ? &s->records->remaining[s->dgram_head] : NULL;
    size_t take = remaining ? *remaining : s->rx_count;
    if (take > io->size) take = io->size;
    size_t done = 0;
    unsigned pos = s->rx_head;
    while (done < take) {
        unsigned pg = pos >> HAL_PAGE_SHIFT;
        size_t off = pos & (HAL_PAGE_SIZE - 1);
        size_t chunk = HAL_PAGE_SIZE - off;
        if (chunk > take - done) chunk = take - done;
        if (!(flags & MSG_TRUNC) && socket_copy(io, s->rx_pages[pg] + off, chunk, 1)) {
            if (!done) return -EFAULT;
            break;
        }
        pos = (pos + (unsigned)chunk) % LOOP_SOCK_BUF;
        done += chunk;
    }
    if (remaining && done == *remaining && out_flags) *out_flags |= MSG_EOR;
    if (!(flags & MSG_PEEK)) {
        if (remaining) {
            *remaining -= (uint32_t)done;
            if (!*remaining) {
                s->dgram_head = (s->dgram_head + 1) % LOOP_UDP_Q;
                s->dgram_count--;
            }
        }
        s->rx_count -= (unsigned)done;
        /* 空环没有有效首地址。重新从页首写入，避免前一条短消息让后续
         * 大块传输一直错位。未发布的 cork 数据同样占用环中的字节。 */
        s->rx_head = s->rx_count || s->rx_deferred ? pos : 0;
        if (s->peer) wake_socket_waiters(s->peer);
    }
    if (source && remaining) {
        int err = write_loop_address(s, source, lenp, s->peer_address, s->peer_port,
                                     s->mapped, NULL);
        if (err) return err;
    } else if (source) {
        /* TCP recvfrom 不返回地址，仍须校验传入的有符号 socklen。 */
        int32_t len;
        if (copy_user_in(&len, lenp, sizeof(len))) return -EFAULT;
        if (len < 0) return -EINVAL;
        len = 0;
        if (copy_user_out(lenp, &len, sizeof(len))) return -EFAULT;
    }
    return (int64_t)done;
}

static int receives_family(const struct loop_socket *s, int ipv4);

/* UDP-Lite 伪首部覆盖完整长度，报文部分仅校验声明的前缀。 */
static uint16_t udplite_checksum(const struct loop_dgram_meta *meta, uint16_t dst_port,
                                 const uint8_t *payload, int ipv4) {
    unsigned bytes = meta->coverage ? meta->coverage - 8U : meta->size;
    unsigned sum = IPPROTO_UDPLITE + meta->size + 8U + meta->port + dst_port + meta->coverage;
    if (ipv4) {
        sum += (meta->address >> 16) + (meta->address & 0xffffU);
        sum += (meta->dst >> 16) + (meta->dst & 0xffffU);
    } else sum += 2; /* ::1 到 ::1 */
    for (unsigned i = 0; i < bytes; i += 2) {
        sum += (unsigned)payload[i] << 8;
        if (i + 1 < bytes) sum += payload[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return sum == 0xffffU ? 0xffffU : (uint16_t)~sum;
}

static int udp_match(const struct loop_socket *target, const struct loop_socket *sender,
                     uint32_t ip, uint16_t port, int ipv4) {
    if (!target->bound || target->port != port || target->protocol != sender->protocol ||
        !receives_family(target, ipv4) || target->shut_rd ||
        (target->address && target->address != ip)) return 0;
    if (target->connected && (target->peer_port != sender->port ||
        target->peer_address != (sender->address ? sender->address : LOOP_IPV4))) return 0;
    if (is_multicast(ip) && (!sender->multicast_loop || multicast_member(target, ip) < 0))
        return 0;
    return 1;
}

/* UDP 的元数据按条保存，正文占用按需分配的字节环。生产者完成所有
 * 用户拷贝后才增加 dgram_bytes 和 dgram_count；失败不提交半条消息。
 * 读端只在非 MSG_PEEK 的成功出队后推进 rx_head。 */
_Static_assert(LOOP_UDP_BYTES >= LOOP_UDP4_MAX && LOOP_SOCK_BUF >= LOOP_UDP4_MAX,
               "local UDP payload exceeds receiver or cork ring");

static int udp_ring_copy(struct loop_socket *s, unsigned pos, struct socket_io *io,
                         size_t len, int to_user) {
    while (len) {
        pos %= LOOP_UDP_BYTES;
        unsigned pg = pos >> HAL_PAGE_SHIFT;
        unsigned off = pos & (HAL_PAGE_SIZE - 1);
        size_t n = HAL_PAGE_SIZE - off;
        if (n > len) n = len;
        if (!s->udp_pages[pg]) {
            if (to_user) return -EIO;
            s->udp_pages[pg] = frame_alloc();
            if (!s->udp_pages[pg]) return -ENOMEM;
        }
        if (socket_copy(io, s->udp_pages[pg] + off, n, to_user)) return -EFAULT;
        pos += (unsigned)n;
        len -= n;
    }
    return 0;
}

/* UDP 不占用流协议的接收页，故可复用其页指针存放后续 MSG_MORE
 * 数据。首个页指针同时标识零长度的已开启 cork，全部页都由 socket 持有。 */
static int append_udp_cork(struct loop_socket *s, struct socket_io *io) {
    size_t left = io->size;
    while (left) {
        unsigned pg = s->cork_len >> HAL_PAGE_SHIFT;
        unsigned off = s->cork_len & (HAL_PAGE_SIZE - 1);
        size_t n = HAL_PAGE_SIZE - off;
        if (n > left) n = left;
        uint8_t **page = pg ? &s->rx_pages[pg] : &s->dgram_cork;
        if (!*page) {
            *page = frame_alloc();
            if (!*page) return -ENOMEM;
        }
        if (socket_copy(io, *page + off, n, 0)) return -EFAULT;
        s->cork_len += (uint16_t)n;
        left -= n;
    }
    return 0;
}

static void clear_udp_cork(struct loop_socket *s) {
    if (!s->dgram_cork) return;
    frame_release(s->dgram_cork);
    s->dgram_cork = NULL;
    s->cork_len = 0;
    for (unsigned i = 1; i < LOOP_SOCK_PAGES && s->rx_pages[i]; i++) {
        frame_release(s->rx_pages[i]);
        s->rx_pages[i] = NULL;
    }
}

static int udp_ring_enqueue(struct loop_socket *sender, struct loop_socket *target,
                            struct socket_io *io) {
    unsigned pos = target->rx_head + target->dgram_bytes;
    for (unsigned i = 0, left = sender->cork_len; left; i++) {
        struct socket_io prefix = {.kernel = i ? sender->rx_pages[i] : sender->dgram_cork};
        unsigned n = left < HAL_PAGE_SIZE ? left : HAL_PAGE_SIZE;
        int err = udp_ring_copy(target, pos, &prefix, n, 0);
        if (err) return err;
        pos += n;
        left -= n;
    }
    return udp_ring_copy(target, pos, io, io->size, 0);
}

/* UDP 允许接收队列溢出丢包，AF_UNIX 和 SEQPACKET 必须背压。 */
static int64_t enqueue_packet(struct loop_socket *sender, struct loop_socket *target,
                              struct socket_io io, uint32_t dst, int ipv4, unsigned flags) {
    unsigned total = (unsigned)io.size + sender->cork_len;
    if (target->dgram_count >= LOOP_UDP_Q ||
        ((target->protocol != IPPROTO_UDP || target->dgram_count) &&
         target->dgram_bytes + total > (unsigned)target->rcvbuf)) {
        if (target->domain == AF_UNIX) {
            if (total > (unsigned)target->rcvbuf) return -EMSGSIZE;
            if (flags & MSG_DONTWAIT) return -EAGAIN;
            return block_for_socket(target, sender->send_timeout_ns);
        }
        wake_socket_waiters(target);
        yield_current = schedule_requested = 1;
        return -ENOBUFS;
    }
    if (socket_reserve_records(target)) return -ENOMEM;
    unsigned idx = (target->dgram_head + target->dgram_count) % LOOP_UDP_Q;
    uint8_t *payload = NULL;
    if (target->protocol == IPPROTO_UDP) {
        int err = udp_ring_enqueue(sender, target, &io);
        if (err) return err;
    } else {
        unsigned page = idx / 2U;
        if (!target->udp_pages[page]) {
            target->udp_pages[page] = frame_alloc();
            if (!target->udp_pages[page]) return -ENOMEM;
        }
        payload = target->udp_pages[page] + (idx % 2U) * LOOP_DGRAM_MAX;
        if (sender->cork_len) kmemcpy(payload, sender->dgram_cork, sender->cork_len);
        if (socket_copy(&io, payload + sender->cork_len, (size_t)io.size, 0)) return -EFAULT;
    }
    struct loop_dgram_meta *meta = &target->records->packet[idx];
    meta->size = (uint16_t)total;
    meta->port = sender->port;
    meta->address = sender->address ? sender->address : LOOP_IPV4;
    meta->dst = dst;
    meta->mapped = target->domain == AF_INET6 && ipv4;
    if (target->domain == AF_UNIX) {
        unsigned np = idx / LOOP_UNIX_NAMES_PER_PAGE;
        if (!target->unix_sources[np] && sender->local_name.len) {
            target->unix_sources[np] = frame_alloc();
            if (!target->unix_sources[np]) return -ENOMEM;
        }
        if (target->unix_sources[np])
            target->unix_sources[np][idx % LOOP_UNIX_NAMES_PER_PAGE] = sender->local_name;
    }
    if (target->protocol == IPPROTO_UDPLITE) {
        meta->coverage = sender->tx_coverage < total + 8U ? sender->tx_coverage : 0;
        if (meta->coverage && target->rx_coverage_set &&
            (!target->rx_coverage || meta->coverage < target->rx_coverage)) return 0;
        meta->checksum = udplite_checksum(meta, target->port, payload, ipv4);
    }
    target->dgram_count++;
    target->dgram_bytes += total;
    wake_socket_waiters(target);
    /* 包数或字节预算接近耗尽，给已唤醒的接收者一个排空队列的机会。 */
    if (target->dgram_count >= LOOP_UDP_Q ||
        target->dgram_bytes + total > (unsigned)target->rcvbuf)
        yield_current = schedule_requested = 1;
    return 0;
}

static int64_t send_packet(struct loop_socket *s, struct socket_io *io, unsigned flags,
                           uint64_t dest, unsigned len) {
    if (flags & MSG_OOB) return -EOPNOTSUPP;
    if (s->shut_wr) return -EPIPE;
    unsigned max = s->protocol == IPPROTO_UDP ? LOOP_UDP4_MAX : LOOP_DGRAM_MAX;
    if (io->size > max - s->cork_len) {
        clear_udp_cork(s);
        return -EMSGSIZE;
    }
    if (s->domain == AF_UNIX) {
        struct loop_socket *to = s->peer;
        if (dest && len && s->type == SOCK_DGRAM) {
            struct loop_unix_name name;
            int err = read_unix_address(dest, len, &name);
            if (err) return err;
            err = unix_lookup(&name, SOCK_DGRAM, &to);
            if (err) return err;
        }
        if (!to) {
            if (s->type == SOCK_SEQPACKET)
                return s->peer_closed ? broken_stream(flags) : -ENOTCONN;
            return s->peer_closed ? -ECONNREFUSED : -ENOTCONN;
        }
        if (to->peer && to->peer != s) return -EPERM;
        if (to->shut_rd) return -EPIPE;
        int64_t r = enqueue_packet(s, to, *io, 0, 0, flags);
        if (r || current->state == TASK_SLEEPING) return r;
        return (int64_t)io->size;
    }
    uint32_t ip; uint16_t port; uint8_t mapped;
    if (s->dgram_cork) {
        ip = s->cork_ip;
        port = s->cork_port;
        mapped = s->cork_mapped;
    } else if (dest && len) {
        int err = read_loop_address(s, dest, len, &ip, &port, &mapped);
        if (err) return err;
    } else if (s->connected) {
        ip = s->peer_address;
        port = s->peer_port;
        mapped = s->mapped;
    } else return -EDESTADDRREQ;
    if (!port) return -EINVAL;
    if (s->domain == AF_INET6 && !mapped && s->protocol == IPPROTO_UDP &&
        io->size + s->cork_len > LOOP_UDP6_MAX) {
        clear_udp_cork(s);
        return -EMSGSIZE;
    }
    if (!ip) ip = LOOP_IPV4;
    if (!s->bound) {
        s->port = allocate_loop_port(s->protocol);
        if (!s->port) return -EADDRNOTAVAIL;
        s->bound = 1;
    }
    if (flags & MSG_MORE) {
        if (!s->dgram_cork) {
            s->dgram_cork = frame_alloc();
            if (!s->dgram_cork) return -ENOMEM;
            s->cork_ip = ip;
            s->cork_port = port;
            s->cork_mapped = mapped;
        }
        int err = append_udp_cork(s, io);
        if (err) {
            clear_udp_cork(s);
            return err;
        }
        return (int64_t)io->size;
    }
    int ipv4 = s->domain == AF_INET || mapped;
    int multi = is_multicast(ip);
    struct loop_socket *target = NULL, *candidate;
    int64_t result = 0;
    list_for_each_entry(candidate, &active_sockets_list, active_node) {
        if (!udp_match(candidate, s, ip, port, ipv4)) continue;
        if (multi) {
            result = enqueue_packet(s, candidate, *io, ip, ipv4, flags);
            if (result && result != -ENOBUFS) break;
            target = candidate;
        } else {
            if (!target || candidate->connected || candidate->address) target = candidate;
            if (candidate->connected) break;
        }
    }
    if (!multi && target) result = enqueue_packet(s, target, *io, ip, ipv4, flags);
    if ((!target && !result) || result == -ENOBUFS) {
        result = socket_import_payload(*io);
        if (!result && !target && !multi && s->connected) {
            s->pending_error = ECONNREFUSED;
            wake_socket_waiters(s);
        }
    }
    clear_udp_cork(s);
    return result < 0 ? result : (int64_t)io->size;
}

static void pop_packet(struct loop_socket *s) {
    unsigned len = s->records->packet[s->dgram_head].size;
    s->dgram_bytes -= len;
    if (s->protocol == IPPROTO_UDP)
        s->rx_head = s->dgram_bytes ? (s->rx_head + len) % LOOP_UDP_BYTES : 0;
    s->dgram_head = (s->dgram_head + 1) % LOOP_UDP_Q;
    s->dgram_count--;
    if (s->domain == AF_UNIX) wake_socket_waiters(s);
}

static int64_t recv_packet(struct loop_socket *s, struct socket_io *io, unsigned flags,
                           uint64_t source, uint64_t lenp, unsigned *out_flags) {
    while (s->dgram_count) {
        unsigned idx = s->dgram_head;
        struct loop_dgram_meta *meta = &s->records->packet[idx];
        uint8_t *payload = s->protocol == IPPROTO_UDP ? NULL :
                           s->udp_pages[idx / 2U] + (idx % 2U) * LOOP_DGRAM_MAX;
        if (s->protocol == IPPROTO_UDPLITE &&
            udplite_checksum(meta, s->port, payload, s->domain == AF_INET || meta->mapped)
            != meta->checksum) {
            pop_packet(s);
            continue;
        }
        unsigned size = meta->size;
        size_t copied = io->size < size ? (size_t)io->size : size;
        if (s->protocol == IPPROTO_UDP) {
            int err = udp_ring_copy(s, s->rx_head, io, copied, 1);
            if (err) return err;
        } else if (socket_copy(io, payload, copied, 1)) return -EFAULT;
        if (source) {
            const struct loop_unix_name *name = NULL;
            if (s->domain == AF_UNIX) {
                struct loop_unix_name *page = s->unix_sources[idx / LOOP_UNIX_NAMES_PER_PAGE];
                if (page) name = &page[idx % LOOP_UNIX_NAMES_PER_PAGE];
            }
            int err = write_loop_address(s, source, lenp, meta->address, meta->port,
                                         meta->mapped, name);
            if (err) return err;
        }
        if (out_flags && copied < size) *out_flags |= MSG_TRUNC;
        if (!(flags & MSG_PEEK)) pop_packet(s);
        return flags & MSG_TRUNC ? (int64_t)size : (int64_t)copied;
    }
    if (s->shut_rd || (s->type == SOCK_SEQPACKET && s->peer_closed)) return 0;
    if (s->type == SOCK_SEQPACKET && !s->connected) return -ENOTCONN;
    if (flags & MSG_DONTWAIT) return -EAGAIN;
    return block_for_socket(s, s->receive_timeout_ns);
}

static int64_t connect_socket(struct open_file *file, uint64_t address, unsigned length,
                              unsigned nonblock);

/* NETLINK_ROUTE 的只读链路枚举。回复的 nlmsg_pid 是接收端口号，
 * sockaddr_nl 的发送者仍为内核 0。整个多段响应共用一个队列槽。 */
struct route_header {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, pid;
};
struct route_link {
    uint8_t family, pad;
    uint16_t type;
    int32_t index;
    uint32_t flags, change;
};

static int64_t netlink_route_send(struct open_file *file, struct socket_io *io,
                                  uint64_t destination, unsigned length) {
    enum {
        RTM_NEWLINK = 16, RTM_GETLINK = 18, IFLA_IFNAME = 3, IFLA_MTU = 4,
        NLM_F_REQUEST = 1, NLM_F_MULTI = 2, NLM_F_DUMP = 0x300, NLMSG_DONE = 3
    };
    if (destination) {
        struct sockaddr_nl nl;
        int err = netlink_addr(destination, length, &nl, 0);
        if (err) return err;
        if (nl.pid) return -EOPNOTSUPP;
    }
    struct { struct route_header h; struct route_link info; } req = {0};
    if (io->size < sizeof(req.h) + 1) return -EINVAL;
    if (io->size > sizeof(req)) return -EOPNOTSUPP;
    if (socket_copy(io, (uint8_t *)&req, io->size, 0)) return -EFAULT;
    if (req.h.len < sizeof(req.h) + 1 || req.h.len > io->size ||
        io->size > ((req.h.len + 3) & ~3U)) return -EINVAL;
    if (req.h.type != RTM_GETLINK || req.h.flags != (NLM_F_REQUEST | NLM_F_DUMP))
        return -EOPNOTSUPP;
    /* 接受旧 rtgenmsg 和无过滤条件的 ifinfomsg。 */
    if (req.h.len > sizeof(req.h) + 4 &&
        (req.h.len != sizeof(req) || req.info.type || req.info.index ||
         req.info.flags || req.info.change)) return -EOPNOTSUPP;
    if (req.info.family != AF_UNSPEC && req.info.family != AF_INET &&
        req.info.family != AF_INET6) return -EAFNOSUPPORT;
    struct loop_socket *s = file->socket;
    int err = netlink_bind(s, 0);
    if (err) return err;
    struct {
        struct route_header h;
        struct route_link info;
        struct { uint16_t len, type; char name[4]; } attr;
        struct { uint16_t len, type; uint32_t size; } mtu;
        struct route_header done;
        int32_t status;
    } reply = {0};
    _Static_assert(sizeof(reply) == 68, "RV64 RTM_NEWLINK and NLMSG_DONE");
    reply.h = (struct route_header){sizeof(req) + sizeof(reply.attr) + sizeof(reply.mtu), RTM_NEWLINK,
                                    NLM_F_MULTI, req.h.seq, s->address};
    reply.info.type = ARPHRD_LOOPBACK;
    reply.info.index = LOOP_IFINDEX;
    reply.info.flags = LOOP_IF_FLAGS;
    reply.attr.len = 4 + sizeof(loop_ifname);
    reply.attr.type = IFLA_IFNAME;
    kmemcpy(reply.attr.name, loop_ifname, sizeof(loop_ifname));
    reply.mtu.len = sizeof(reply.mtu);
    reply.mtu.type = IFLA_MTU;
    reply.mtu.size = LOOP_MTU;
    reply.done = (struct route_header){sizeof(reply.done) + sizeof(reply.status),
                                       NLMSG_DONE, NLM_F_MULTI, req.h.seq, s->address};
    err = netlink_kernel_attach(file, sizeof(reply));
    if (err) return err;
    netlink_kernel_deliver(file, (const uint8_t *)&reply, sizeof(reply));
    return (int64_t)io->size;
}

static int64_t loop_send(struct open_file *file, struct socket_io *io, unsigned flags,
                         uint64_t destination, unsigned length) {
    struct loop_socket *s = file->socket;
    if (file->flags & SOCK_NONBLOCK) flags |= MSG_DONTWAIT;
    if (destination && length > 128) return -EINVAL;
    if (s->pending_error) return socket_error(s);
    if (s->domain == AF_NETLINK) {
        if (s->protocol != NETLINK_ROUTE) return -EOPNOTSUPP;
        return netlink_route_send(file, io, destination, length);
    }
    if (s->protocol == IPPROTO_SCTP && !s->connected) {
        if (!destination || !length) return -ENOTCONN;
        if (!io->size) return -EINVAL;
        if (io->size > (unsigned)s->sndbuf) return -EMSGSIZE;
        int err = socket_import_payload(*io);
        if (err) return err;
        int64_t result = connect_socket(file, destination, length, flags & MSG_DONTWAIT);
        if (current->state == TASK_SLEEPING || (result && result != -EINPROGRESS)) return result;
    }
    if (s->type == SOCK_STREAM) return send_stream(s, io, flags);
    return send_packet(s, io, flags, destination, length);
}

static int64_t loop_receive(struct open_file *file, struct socket_io *io, unsigned flags,
                            uint64_t source, uint64_t lenp, unsigned *out_flags) {
    struct loop_socket *s = file->socket;
    if (file->flags & SOCK_NONBLOCK) flags |= MSG_DONTWAIT;
    if (flags & MSG_ERRQUEUE) return -EAGAIN;
    if (flags & MSG_OOB) return s->type == SOCK_STREAM ? -EINVAL : -EOPNOTSUPP;
    if (s->pending_error && !s->rx_count && !s->dgram_count) return socket_error(s);
    if (s->type == SOCK_STREAM) return recv_stream(s, io, flags, source, lenp, out_flags);
    return recv_packet(s, io, flags, source, lenp, out_flags);
}

int64_t sys_sendto(int fd, uint64_t data_address, uint64_t count,
                   unsigned flags, uint64_t destination, unsigned length) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct socket_io io = {.addr = data_address, .size = count};
    return loop_send(file, &io, flags, destination, length);
}

int64_t sys_recvfrom(int fd, uint64_t data_address, uint64_t count,
                     unsigned flags, uint64_t source, uint64_t length_address) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct socket_io io = {.addr = data_address, .size = count};
    return loop_receive(file, &io, flags, source, length_address, NULL);
}

int64_t loop_socket_send_kernel(struct open_file *file, const uint8_t *buf, size_t len, int partial) {
    struct socket_io io = {.kernel = buf, .size = len};
    return loop_send(file, &io, partial ? MSG_DONTWAIT : 0, 0, 0);
}

int64_t loop_socket_recv_kernel(struct open_file *file, uint8_t *buf, size_t len, int nonblock) {
    if (file->socket->type != SOCK_STREAM) return -EINVAL;
    struct socket_io io = {.kernel_out = buf, .size = len};
    return loop_receive(file, &io, nonblock ? MSG_DONTWAIT : 0, 0, 0, NULL);
}

static int64_t socket_vector(struct open_file *file, uint64_t vector_addr, unsigned count,
                             int write, unsigned flags, uint64_t name, uint64_t name_len,
                             unsigned *out_flags) {
    if (count > SOCK_IOV_MAX) return -EMSGSIZE;
    struct socket_vec small[8];
    struct socket_vec *pages[SOCK_IOV_MAX / VECS_PER_PAGE];
    struct socket_io io = {.pages = pages};
    unsigned allocated = 0;
    int64_t ret = -EFAULT;
    for (unsigned i = 0; i < count; ) {
        unsigned n = count - i;
        if (n > VECS_PER_PAGE) n = VECS_PER_PAGE;
        struct socket_vec *vec = small;
        if (count > sizeof(small) / sizeof(small[0])) {
            vec = frame_alloc();
            if (!vec) { ret = -ENOMEM; goto out; }
            allocated++;
        }
        pages[i / VECS_PER_PAGE] = vec;
        if (copy_user_in(vec, vector_addr + i * sizeof(*vec), n * sizeof(*vec))) goto out;
        for (unsigned j = 0; j < n; j++) {
            if (vec[j].size > INT64_MAX - io.size) { ret = -EINVAL; goto out; }
            if (vec[j].size && (vec[j].addr >= HAL_USER_TOP ||
                vec[j].size > HAL_USER_TOP - vec[j].addr)) goto out;
            io.size += vec[j].size;
        }
        i += n;
    }
    if (count == 1) {
        io.addr = small[0].addr;
        io.pages = NULL;
    }
    if (write) ret = loop_send(file, &io, flags, name, (unsigned)name_len);
    else ret = loop_receive(file, &io, flags, name, name_len, out_flags);
out:
    while (allocated) frame_release(pages[--allocated]);
    return ret;
}

int64_t loop_socket_iov(struct open_file *file, uint64_t addr, unsigned count, int write) {
    if (!count) return 0;
    return socket_vector(file, addr, count, write, 0, 0, 0, NULL);
}

/**
 * sys_listen() - 将已绑定的流套接字设为监听状态。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @backlog: 输入参数，非负的期望等待队列长度；实际队列由 LOOP_BACKLOG 限制。
 * Context: 系统调用上下文；不休眠；未获取显式 socket 锁。
 * Return: 成功返回 0；描述符、套接字类型或参数无效返回负 errno。
 */
int64_t sys_listen(int fd, int backlog) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct loop_socket *socket = file->socket;
    if (socket->domain == AF_NETLINK || socket->type == SOCK_DGRAM) return -EOPNOTSUPP;
    if (socket->connected) return -EINVAL;
    if (!socket->bound) {
        if (socket->domain == AF_UNIX) return -EINVAL;
        socket->port = allocate_loop_port(socket->protocol);
        if (!socket->port) return -EADDRINUSE;
        socket->bound = 1;
    }
    if (socket->domain == AF_UNIX) socket->peercred = current_cred();
    socket->backlog = (unsigned)backlog >= LOOP_BACKLOG ? LOOP_BACKLOG : (unsigned)backlog + 1;
    socket->listening = 1;
    return 0;
}

/* 同端口的 IPv4 与 IPv6 只有在 IPv6 双栈通配或 v4-mapped 的情况下可互通。 */
static int receives_family(const struct loop_socket *s, int ipv4) {
    if (s->domain == AF_INET) return ipv4;
    if (s->domain != AF_INET6) return 0;
    if (!ipv4) return !s->mapped;
    return !s->v6only && (!s->address || s->mapped);
}

/* AF_UNSPEC 断开已有连接，保留由调用者显式绑定的地址或端口和文件状态。 */
static int disconnect_socket(struct loop_socket *s) {
    if (s->domain == AF_UNIX && s->type != SOCK_DGRAM) return -EINVAL;
    if (s->protocol == IPPROTO_SCTP) return -EAFNOSUPPORT;
    if (s->listening) return -EINVAL;
    if (s->peer && s->type != SOCK_DGRAM) {
        struct loop_socket *peer = s->peer;
        peer->peer = NULL;
        peer->peer_closed = 1;
        peer->pending_error = ECONNRESET;
        wake_socket_waiters(peer);
    }
    s->peer = NULL;
    s->peer_address = s->peer_port = 0;
    s->peer_closed = s->connected = 0;
    s->shut_rd = s->shut_wr = 0;
    s->pending_error = 0;
    if (s->type == SOCK_STREAM) {
        s->rx_head = s->rx_count = s->rx_deferred = 0;
        if (s->protocol == IPPROTO_TCP) s->mss = s->user_mss ? s->user_mss : 536;
        s->cork_deadline = 0;
    }
    if (s->domain != AF_UNIX) {
        if (!s->user_port) s->bound = s->port = 0;
        if (!s->user_address) s->mapped = s->address = 0;
    }
    wake_socket_waiters(s);
    return 0;
}

int64_t sys_connect(int fd, uint64_t address, unsigned length) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    return connect_socket(file, address, length, file->flags & SOCK_NONBLOCK);
}

/* SYN 阶段的窗口还没有应用缩放因子。发送 MSS 不能超过路由净负载、
 * 对端公告窗口的一半和两端显式的 MSS 上限。该值也用于决定何时发布
 * MSG_MORE/TCP_CORK 缓冲的数据。 */
static uint16_t tcp_loop_mss(const struct loop_socket *tx, const struct loop_socket *rx) {
    unsigned limit = tx->domain == AF_INET || tx->mapped ? LOOP_V4_MAX - 40 : LOOP_V6_MAX - 60;
    unsigned window = (unsigned)rx->rcvbuf;
    if (window > UINT16_MAX) window = UINT16_MAX;
    if (limit > (window + 1) / 2) limit = (window + 1) / 2;
    if (rx->user_mss && limit > rx->user_mss) limit = rx->user_mss;
    if (tx->user_mss && limit > tx->user_mss) limit = tx->user_mss;
    return (uint16_t)limit;
}

static int64_t connect_socket(struct open_file *file, uint64_t address, unsigned length,
                              unsigned nonblock) {
    if (length < 2 || length > 128) return -EINVAL;
    uint16_t family;
    if (copy_user_in(&family, address, sizeof(family))) return -EFAULT;
    struct loop_socket *client = file->socket;
    if (client->domain == AF_NETLINK) {
        if (family == AF_UNSPEC) { client->connected = 0; return 0; }
        struct sockaddr_nl nl;
        int err = netlink_addr(address, length, &nl, 0);
        if (err) return err;
        if (nl.pid) return -EOPNOTSUPP;
        client->connected = 1;
        return netlink_bind(client, 0);
    }
    if (family == AF_UNSPEC) return disconnect_socket(client);
    if (client->listening || (client->type != SOCK_DGRAM && client->connected))
        return -EISCONN;
    struct loop_socket *listener = NULL;
    if (client->domain == AF_UNIX) {
        struct loop_unix_name name;
        int err = read_unix_address(address, length, &name);
        if (err) return err;
        err = unix_lookup(&name, client->type, &listener);
        if (err) return err;
        if (client->type == SOCK_DGRAM) {
            if (listener->peer && listener->peer != client) return -EPERM;
            client->peer = listener;
            client->peer_name = listener->local_name;
            client->connected = 1;
            client->peer_closed = 0;
            return 0;
        }
        if (!listener->listening) return -ECONNREFUSED;
    } else {
        uint32_t ip; uint16_t port; uint8_t mapped;
        int err = read_loop_address(client, address, length, &ip, &port, &mapped);
        if (err) return err;
        if (!ip) ip = LOOP_IPV4;
        if (client->type == SOCK_STREAM) {
            /* 阻塞 TCP 在发起握手前允许同优先级就绪任务运行一次。
             * 此时尚未查找监听端、分配本地端口或向对端提交任何操作。
             * 就绪队列含哨兵，当前任务是唯一成员时前驱、后继相同。 */
            if (client->protocol == IPPROTO_TCP && !nonblock && !client->syn_deferred &&
                !current->sched_priority && current->rq_node.next != current->rq_node.prev) {
                client->syn_deferred = 1;
                hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
                yield_current = schedule_requested = 1;
                return hal_tf_syscall_arg(current->frame, 0);
            }
            client->syn_deferred = 0;
            struct loop_socket *s;
            list_for_each_entry(s, &active_sockets_list, active_node) {
                if (!s->listening || s->port != port || s->protocol != client->protocol ||
                    !receives_family(s, client->domain == AF_INET || mapped) ||
                    (s->address && s->address != ip)) continue;
                listener = s;
                break;
            }
            if (!listener) return -ECONNREFUSED;
        }
        if (!client->bound) {
            client->port = allocate_loop_port(client->protocol);
            if (!client->port) return -EADDRNOTAVAIL;
            client->bound = 1;
        }
        if (!client->address) client->address = LOOP_IPV4;
        client->mapped = mapped;
        client->peer_address = ip;
        client->peer_port = port;
        if (client->type == SOCK_DGRAM) {
            client->connected = port != 0;
            return 0;
        }
    }
    if (listener->pending_count >= listener->backlog) {
        if (nonblock) return -EAGAIN;
        return block_for_socket(listener, client->send_timeout_ns);
    }
    struct loop_socket *server = loop_socket_alloc(listener->type);
    if (!server) return -ENFILE;
    server->domain = listener->domain;
    server->protocol = listener->protocol;
    server->receive_timeout_ns = listener->receive_timeout_ns;
    server->send_timeout_ns = listener->send_timeout_ns;
    server->sndbuf = listener->sndbuf;
    server->rcvbuf = listener->rcvbuf;
    server->reuseaddr = listener->reuseaddr;
    server->nodelay = listener->nodelay;
    server->user_mss = listener->user_mss;
    server->v6only = listener->v6only;
    /* 组播成员资格属于监听对象，不随已连接套接字复制。 */
    if (client->domain == AF_UNIX) {
        server->local_name = listener->local_name;
        server->peer_name = client->local_name;
        server->peercred = current_cred();
        client->peer_name = listener->local_name;
        client->peercred = listener->peercred;
    } else {
        server->mapped = server->domain == AF_INET6 &&
                         (client->domain == AF_INET || client->mapped);
        server->address = client->peer_address;
        server->port = client->peer_port;
        server->peer_address = client->address;
        server->peer_port = client->port;
        server->bound = 1;
    }
    if (client->protocol == IPPROTO_TCP) {
        client->mss = tcp_loop_mss(client, server);
        server->mss = tcp_loop_mss(server, client);
    }
    server->connected = client->connected = 1;
    server->peer = client;
    client->peer = server;
    client->peer_closed = 0;
    listener->pending[(listener->pending_head + listener->pending_count) % LOOP_BACKLOG] = server;
    listener->pending_count++;
    wake_socket_waiters(listener);
    return client->domain != AF_UNIX && nonblock ? -EINPROGRESS : 0;
}

/**
 * sys_accept4() - 取得监听队列中的一个连接。
 * @fd: 输入参数，当前任务的监听 socket 描述符。
 * @address: 输出参数，可选对端地址缓冲区；为 0 时不写出。
 * @length_address: 输入输出参数，地址缓冲区长度；address 为 0 时可为 0。
 * @flags: 输入参数，仅允许 NONBLOCK 和 CLOEXEC 位。
 *
 * 在地址写出及新描述符安装成功后才移除待接受连接。
 * Context: 系统调用上下文；可阻塞等待连接或分配描述符；未获取显式 socket 锁。
 * Return: 成功返回新描述符；非阻塞且无连接返回 -EAGAIN；
 * 其余失败返回负 errno。
 */
int64_t sys_accept4(int fd, uint64_t address, uint64_t length_address, unsigned flags) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    if (flags & ~(04000U | 02000000U)) return -EINVAL;
    struct loop_socket *listener = file->socket;
    if (listener->domain == AF_NETLINK || listener->type == SOCK_DGRAM) return -EOPNOTSUPP;
    if (!listener->listening) return -EINVAL;
    if (!listener->pending_count) {
        if (file->flags & SOCK_NONBLOCK) return -EAGAIN;
        return block_for_socket(listener, listener->receive_timeout_ns);
    }
    struct loop_socket *server = listener->pending[listener->pending_head];
    if (address) {
        int err = write_loop_address(server, address, length_address, server->peer_address,
                                     server->peer_port, server->mapped, &server->peer_name);
        if (err) return err;
    }
    int newfd = install_socket_fd(server, flags);
    if (newfd < 0) return newfd;
    listener->pending[listener->pending_head] = NULL;
    listener->pending_head = (listener->pending_head + 1) % LOOP_BACKLOG;
    listener->pending_count--;
    wake_socket_waiters(listener);
    return newfd;
}

/**
 * sys_accept() - 以默认标志接受一个连接。
 * @fd: 输入参数，当前任务的监听 socket 描述符。
 * @address: 输出参数，可选对端地址缓冲区；为 0 时不写出。
 * @length_address: 输入输出参数，地址缓冲区长度；address 为 0 时可为 0。
 * Context: 与 sys_accept4() 相同；可能阻塞；未获取显式 socket 锁。
 * Return: 成功返回新描述符；失败返回 sys_accept4() 的负 errno。
 */
int64_t sys_accept(int fd, uint64_t address, uint64_t length_address) {
    return sys_accept4(fd, address, length_address, 0);
}

/* ==================== sendmsg / recvmsg / sendmmsg / recvmmsg ==================== */
/**
 * struct user_msghdr - 用户态 RISC-V64 消息头的内核镜像。
 * @msg_name: 可选地址指针；0 表示不指定或不返回地址。
 * @msg_namelen: 地址缓冲区字节数，接收后可更新。
 * @_pad0: ABI 对齐填充；读取后不参与处理。
 * @msg_iov: 用户态 iovec 数组指针，由调用者持有并保持有效。
 * @msg_iovlen: 数组元素数，当前最多接受 1024。
 * @msg_control: 控制消息指针；当前实现不解析。
 * @msg_controllen: 控制消息字节数；接收路径写为 0。
 * @msg_flags: 接收结果标志；含 MSG_TRUNC 和 MSG_CMSG_CLOEXEC。
 * @_pad1: ABI 对齐填充；不参与处理。
 *
 * 整体按用户 ABI 复制，字段中的指针仍是用户虚拟地址。
 */
struct user_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    int32_t  _pad1;
};

_Static_assert(sizeof(struct user_msghdr) == 56, "msghdr RV64");
_Static_assert(__builtin_offsetof(struct user_msghdr, msg_flags) == 48, "msg_flags RV64");
_Static_assert(sizeof(struct socket_vec) == 16, "iovec RV64");
_Static_assert(sizeof(struct loop_ucred) == 12, "ucred RV64");

int64_t sys_sendmsg(int fd, uint64_t msg_addr, unsigned flags) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct user_msghdr hdr;
    if (copy_user_in(&hdr, msg_addr, sizeof(hdr))) return -EFAULT;
    if (hdr.msg_iovlen > SOCK_IOV_MAX) return -EMSGSIZE;
    if (hdr.msg_name && (int32_t)hdr.msg_namelen < 0) return -EINVAL;
    if (hdr.msg_controllen) {
        if (!hdr.msg_control) return -EFAULT;
        if (file->socket->domain == AF_UNIX || file->socket->domain == AF_NETLINK ||
            file->socket->protocol == IPPROTO_SCTP) return -EOPNOTSUPP;
    }
    return socket_vector(file, hdr.msg_iov, (unsigned)hdr.msg_iovlen, 1,
                         flags, hdr.msg_name, hdr.msg_namelen, NULL);
}

int64_t sys_recvmsg(int fd, uint64_t msg_addr, unsigned flags) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    struct user_msghdr hdr;
    if (copy_user_in(&hdr, msg_addr, sizeof(hdr))) return -EFAULT;
    if (hdr.msg_name && (int32_t)hdr.msg_namelen < 0) return -EINVAL;
    if (hdr.msg_iovlen > SOCK_IOV_MAX) return -EMSGSIZE;
    unsigned msg_flags = flags & MSG_CMSG_CLOEXEC;
    int64_t ret = socket_vector(file, hdr.msg_iov, (unsigned)hdr.msg_iovlen, 0, flags,
                                hdr.msg_name, msg_addr + 8, &msg_flags);
    if (ret < 0 || current->state == TASK_SLEEPING) return ret;
    uint64_t control_len = 0;
    if (copy_user_out(msg_addr + 40, &control_len, sizeof(control_len)) ||
        copy_user_out(msg_addr + 48, &msg_flags, sizeof(msg_flags))) return -EFAULT;
    return ret;
}

/**
 * sys_sendmmsg() - 批量发送消息并逐项填写长度。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @msgvec_addr: 输入输出参数，用户空间 mmsghdr 数组；不得为 NULL。
 * @vlen: 输入参数，消息数；大于 1024 时截断。
 * @flags: 输入参数，发送标志。
 *
 * 已成功提交的消息数优先于后续失败返回。
 * Context: 系统调用上下文；可阻塞及访问用户内存；未获取显式 socket 锁。
 * Return: 成功返回已发送消息数；首项失败返回负 errno。
 */
int64_t sys_sendmmsg(int fd, uint64_t msgvec_addr, unsigned vlen, unsigned flags) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    if (!vlen) return 0;
    if (vlen > 1024U) vlen = 1024U;
    unsigned sent = 0;
    for (unsigned i = 0; i < vlen; i++) {
        uint64_t entry_addr = msgvec_addr + (uint64_t)i * 64UL;
        int64_t r = sys_sendmsg(fd, entry_addr, sent ? flags | MSG_DONTWAIT : flags);
        if (current->state == TASK_SLEEPING) return r;
        if (r < 0) return sent ? (int64_t)sent : r;
        uint32_t mlen = (uint32_t)r;
        if (copy_user_out(entry_addr + 56, &mlen, sizeof(mlen))) return sent ? (int64_t)sent : -EFAULT;
        sent++;
    }
    return (int64_t)sent;
}

/**
 * sys_recvmmsg() - 批量接收消息并逐项填写长度。
 * @fd: 输入参数，当前任务的 socket 描述符。
 * @msgvec_addr: 输入输出参数，用户空间 mmsghdr 数组；不得为 NULL。
 * @vlen: 输入参数，消息数；大于 1024 时截断。
 * @flags: 输入参数，接收标志；首项之后强制非阻塞。
 * @timeout_addr: 输入参数，可选 timespec；当前只校验，不作为等待期限。
 *
 * 已接收的消息数优先于后续错误返回。
 * Context: 系统调用上下文；首项可阻塞并访问用户内存；未获取显式 socket 锁。
 * Return: 成功返回已接收消息数；首项失败返回负 errno。
 */
int64_t sys_recvmmsg(int fd, uint64_t msgvec_addr, unsigned vlen, unsigned flags, uint64_t timeout_addr) {
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_SOCKET) return -ENOTSOCK;
    if (timeout_addr) {
        int64_t ts[2];
        if (copy_user_in(ts, timeout_addr, sizeof(ts))) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000L) return -EINVAL;
    }
    if (!vlen) return 0;
    if (vlen > 1024U) vlen = 1024U;
    unsigned got = 0;
    for (unsigned i = 0; i < vlen; i++) {
        uint64_t entry_addr = msgvec_addr + (uint64_t)i * 64UL;
        unsigned f = (i > 0) ? (flags | 0100U) : flags; /* 后续消息非阻塞 */
        int64_t r = sys_recvmsg(fd, entry_addr, f);
        if (current->state == TASK_SLEEPING) return r;
        if (r < 0) {
            if (got && r == -EAGAIN) break;
            return got ? (int64_t)got : r;
        }
        uint32_t mlen = (uint32_t)r;
        if (copy_user_out(entry_addr + 56, &mlen, sizeof(mlen))) return got ? (int64_t)got : -EFAULT;
        got++;
        if (r == 0 && file->socket->type == SOCK_STREAM) break;
    }
    return (int64_t)got;
}

