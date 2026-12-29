/*
 * 系统调用子系统内部共享头文件（供 core/fs/proc/signal/net/ipc/table 协作使用）。
 * 定义任务控制块、打开文件描述、管道/回环套接字对象及跨模块内部接口。
 */
#ifndef SYSCALL_INTERNAL_H
#define SYSCALL_INTERNAL_H

#include "kernel.h"
#include "list.h"
#include "slab.h"
#include "vfs.h"
#include "waitqueue.h"
#include "syscall_nr.h"

#define FD_MAX 1024           /* 每进程最多 4 页，每页 256 项，额外页按需分配 */
#define FD_CHUNK_SHIFT 8
#define FD_CHUNK_ENTRIES (1U << FD_CHUNK_SHIFT)
#define FD_CHUNKS (FD_MAX / FD_CHUNK_ENTRIES)
#define TASK_MAX 512          /* 全局最大并发任务/线程槽位数 */
#define TASK_STACK_SIZE 16384 /* 每个任务独立的 16KiB 内核栈 */

#define PIPE_PAGES 16U
#define PIPE_DEFAULT_SIZE (PIPE_PAGES * HAL_PAGE_SIZE)
#define PIPE_MAX_SIZE ((HAL_PAGE_SIZE / sizeof(uint8_t *)) * HAL_PAGE_SIZE)
extern unsigned pipe_max_size;

#define LOOP_SOCK_PAGES 32
#define LOOP_SOCK_BUF (LOOP_SOCK_PAGES * HAL_PAGE_SIZE) /* 128 KiB */
#define LOOP_UDP_Q 256
#define LOOP_DGRAM_MAX 2048
#define LOOP_UDP_PAGES (LOOP_UDP_Q / 2)
#define LOOP_UDP_BYTES (LOOP_UDP_PAGES * HAL_PAGE_SIZE)
#define LOOP_BACKLOG 16
#define LOOP_UNIX_NAMES_PER_PAGE 32
#define LOOP_UNIX_NAME_PAGES (LOOP_UDP_Q / LOOP_UNIX_NAMES_PER_PAGE)
#define LOOP_MCAST_MAX 8

/**
 * enum file_kind - 打开文件描述（struct open_file）对应的内核后端类型。
 * @FILE_CONSOLE_IN: 控制台标准输入（交互模式从串口读入）。
 * @FILE_CONSOLE_OUT: 控制台标准输出/错误（写至 16550 UART）。
 * @FILE_EXT4: x0 EXT4 文件系统上的普通文件或目录。
 * @FILE_PIPE_READ: 匿名管道读端（绑定 pipe_buffer）。
 * @FILE_PIPE_WRITE: 匿名管道写端（绑定 pipe_buffer）。
 * @FILE_UNIX_SOCK: AF_UNIX socketpair 双向套接字端点（pipe 为收，peer_pipe 为发）。
 * @FILE_FAT_DIR: x1 挂载的 FAT16 辅助卷根目录。
 * @FILE_PROC_MOUNTS: 虚拟文件 /proc/mounts。
 * @FILE_PROC_MEMINFO: 虚拟文件 /proc/meminfo。
 * @FILE_PROC_DIR: 虚拟目录 /proc。
 * @FILE_PROC_PID_DIR: 虚拟目录 /proc/<pid>。
 * @FILE_PROC_PID_STAT: 虚拟文件 /proc/<pid>/stat。
 * @FILE_PROC_PID_STATUS: 虚拟文件 /proc/<pid>/status。
 * @FILE_PROC_PID_CMDLINE: 虚拟文件 /proc/<pid>/cmdline。
 * @FILE_PROC_PID_STATM: 虚拟文件 /proc/<pid>/statm。
 * @FILE_DEV_NULL: 字符设备 /dev/null。
 * @FILE_DEV_ZERO: 字符设备 /dev/zero。
 * @FILE_DEV_RTC: 字符设备 /dev/rtc（支持 RTC_RD_TIME ioctl）。
 * @FILE_DEV_URANDOM: 字符设备 /dev/urandom 与 /dev/random。
 * @FILE_SOCKET: AF_INET 回环 TCP/UDP 套接字（绑定 loop_socket）。
 */
enum file_kind {
    FILE_CONSOLE_IN, FILE_CONSOLE_OUT, FILE_EXT4, FILE_TMPFS, FILE_PIPE_READ, FILE_PIPE_WRITE,
    FILE_UNIX_SOCK, FILE_FAT_DIR, FILE_PROC_MOUNTS, FILE_PROC_MEMINFO, FILE_PROC_CPUINFO,
    FILE_PROC_UPTIME, FILE_PROC_PID_MAX, FILE_PROC_TAINTED, FILE_PROC_SYSCTL,
    FILE_PROC_CMDLINE, FILE_PROC_OVERCOMMIT, FILE_PROC_LEASE, FILE_PROC_CORE_PAT,
    FILE_PROC_INOTIFY_MAX, FILE_SYS_CPU_ONLINE, FILE_SYS_NODE_MEM, FILE_ETC_PASSWD,
    FILE_ETC_GROUP, FILE_ETC_HOSTS, FILE_PROC_DIR, FILE_PROC_PID_DIR, FILE_PROC_PID_STAT,
    FILE_PROC_PID_STATUS, FILE_PROC_PID_TIMERSLACK, FILE_PROC_PID_CMDLINE, FILE_PROC_PID_STATM, FILE_PROC_PID_MAPS,
    FILE_DEV_NULL, FILE_DEV_ZERO, FILE_DEV_RTC, FILE_DEV_URANDOM, FILE_SOCKET,
    FILE_EPOLL, FILE_EVENTFD, FILE_SIGNALFD, FILE_TIMERFD, FILE_PIDFD, FILE_INOTIFY, FILE_MQUEUE,
    FILE_BPF_MAP, FILE_PERF, FILE_FS_CONTEXT, FILE_DETACHED_MOUNT, FILE_FANOTIFY,
    FILE_IO_RING, FILE_USERFAULT, FILE_MOUNT_NS,
    FILE_PROC_PID_FD_DIR, FILE_PROC_PIPE_SOFT, FILE_PROC_SYSVIPC,
    FILE_PROC_PID_SMAPS, FILE_PROC_PID_TASK_DIR, FILE_PROC_PID_TASK_COMM,
    FILE_PROC_PID_FDINFO, FILE_PROC_FILESYSTEMS,
    FILE_PROC_CONFIG, FILE_PROC_VERSION, FILE_PROC_VFS_PRESSURE, FILE_PROC_DROP_CACHES,
    FILE_DEV_LOOP_CTL, FILE_DEV_LOOP, FILE_SYS_LOOP
};

/**
 * struct pipe_buffer - 按页动态分配的环形管道缓冲区。
 * @pages: 默认借用 inline_pages，扩容超过 16 页时独立分配指针页。
 * @head: 下一次读取的字节下标，有效范围 0..pipe_sz-1。
 * @count: 当前缓冲区内有效字节数，有效范围 0..pipe_sz。
 * @readers: 引用本缓冲区的读端计数；归零后写端触发 SIGPIPE/-EPIPE。
 * @writers: 引用本缓冲区的写端计数；归零且 count==0 时读端返回 EOF(0)。
 * @pipe_sz: 管道实际容量，单位为字节，固定为页大小的二次幂倍数。
 * @read_wq: 等待读取条件的任务队列，随缓冲区生命周期有效。
 * @write_wq: 等待写入空间的任务队列，随缓冲区生命周期有效。
 *
 * 缓冲区由打开端持有引用；调用者必须串行化读写索引及端点计数。
 */
struct pipe_buffer {
    uint8_t *inline_pages[PIPE_PAGES];
    uint8_t **pages;
    unsigned head, count, readers, writers;
    uint32_t read_seq, write_seq;
    unsigned pipe_sz;
    struct wait_queue_head read_wq;
    struct wait_queue_head write_wq;
    /* Anonymous pipes have one shared open description per end. These
     * weak references are cleared before freeing the last fd reference. */
    struct open_file *async_reader, *async_writer;
};

/**
 * struct loop_dgram_meta - 单个回环数据报的元数据。
 * @size: 正文字节数，UDP 使用字节环，其他报文使用 LOOP_DGRAM_MAX 定长槽。
 * @port: 发送者端口，网络端口值以主机序保存。
 * @address: 发送者 IPv4 地址，以主机序整数保存。
 *
 * 由接收套接字的数据报队列持有，队列出队时失效。
 */
struct loop_dgram_meta {
    uint16_t size;
    uint16_t port;
    uint32_t address, dst;
    uint16_t coverage:15, mapped:1;
    uint16_t checksum;
};

/* 抽象名的所有字节都参与比较。路径多留一个字节供内核添加 NUL。 */
struct loop_unix_name {
    uint8_t abstract, len;
    char path[109];
};

struct loop_ucred {
    uint32_t pid, uid, gid;
};

_Static_assert(sizeof(struct loop_unix_name) * LOOP_UNIX_NAMES_PER_PAGE <= HAL_PAGE_SIZE,
               "AF_UNIX source names exceed page size");
/* datagram 按槽记录地址与长度；一对一 SCTP 使用字节环存数据，
 * 此处只记录每条有序消息还未交付的字节数。协议在 socket 生命周期内固定。 */
union loop_records {
    struct loop_dgram_meta packet[LOOP_UDP_Q];
    uint32_t remaining[LOOP_UDP_Q];
};
_Static_assert(sizeof(union loop_records) <= HAL_PAGE_SIZE,
               "datagram metadata exceeds page size");

/**
 * struct loop_socket - 回环传输、本地通信和内核通知套接字状态。
 * @active_node: 活动套接字链表节点，从分配到释放期间有效。
 * @type: 流或数据报类型编号。
 * @listening: 非零表示流监听状态。
 * @bound: 非零表示本地地址已绑定。
 * @protocol: 规范化后的协议号，非阻塞状态只通过打开文件的 flags 维护。
 * @shut_rd: 非零表示读向关闭。
 * @shut_wr: 非零表示写向关闭。
 * @peer_closed: 非零表示对端已关闭写向或连接。
 * @connected: 非零表示已指定对端。
 * @domain: AF_UNIX、AF_INET、AF_INET6 或 AF_NETLINK 地址族编号。
 * @port: 本地端口，主机序；0 表示未分配。
 * @peer_port: 对端端口，主机序；0 表示未指定。
 * @address: 本地 IPv4 地址，以主机序整数保存；0 表示通配。
 * @peer_address: 对端 IPv4 地址，以主机序整数保存。
 * @local_name: 本端 AF_UNIX 地址。
 * @peer_name: 连接时保存的对端地址，避免引用已关闭的对端。
 * @peercred: 对端在 listen、connect 或 socketpair 时的身份快照。
 * @unix_sources: 按需分配的发送者地址页，和队列槽位一一对应。
 * @peer: 对端控制块借用指针；断开后为 NULL。
 * @pending: 监听队列中的待接受连接，由监听对象持有。
 * @pending_head: 待接受队列首下标，范围 0 至 LOOP_BACKLOG 减 1。
 * @pending_count: 待接受连接数，最多 LOOP_BACKLOG。
 * @rx_pages: TCP、SCTP 或 AF_UNIX stream 接收环的按需分配页，由本套接字持有。
 * @rx_head: TCP、SCTP、UDP 或 AF_UNIX stream 接收环首字节下标，单位为字节。
 * @rx_count: TCP、SCTP 或 AF_UNIX stream 接收环有效字节数，最多 LOOP_SOCK_BUF。
 * @records: 数据报或有序消息元数据页；未分配时为 NULL。
 * @udp_pages: 数据报正文页数组，按队列槽位分配并由本对象持有。
 * @dgram_head: 数据报队列首槽位下标。
 * @dgram_count: 已排队数据报数，最多 LOOP_UDP_Q。
 * @receive_timeout_ns: 接收超时，单位为纳秒；0 表示无限等待。
 * @sndbuf: 报告的发送缓冲容量，单位为字节。
 * @rcvbuf: 报告的接收缓冲容量，单位为字节。
 * @reuseaddr: 非零表示允许相应地址复用分支。
 * @nodelay: TCP_NODELAY 报告状态。
 * @wq: 套接字事件等待队列，随对象生命周期有效。
 *
 * 控制块由打开文件或监听队列持有；当前无独立 socket 锁，
 * 调用路径必须串行化活动链表和缓冲区访问。
 */
struct loop_socket {
    struct list_head active_node;
    unsigned type, listening, bound, backlog;
    unsigned shut_rd, shut_wr, peer_closed, connected;
    uint16_t domain, protocol;
    uint16_t port, peer_port;
    uint32_t address, peer_address;
    struct loop_unix_name local_name, peer_name;
    uint64_t unix_ino;
    uint32_t unix_mount;
    struct loop_ucred peercred;
    struct loop_unix_name *unix_sources[LOOP_UNIX_NAME_PAGES];
    struct loop_socket *peer;
    struct loop_socket *pending[LOOP_BACKLOG];
    unsigned pending_head, pending_count;
    /* 流协议存接收环。UDP 接收使用 udp_pages，此数组可存 MSG_MORE 的附加页。 */
    uint8_t *rx_pages[LOOP_SOCK_PAGES];
    unsigned rx_head, rx_count;
    union loop_records *records;
    uint8_t *udp_pages[LOOP_UDP_PAGES];
    unsigned dgram_head, dgram_count;
    uint64_t receive_timeout_ns, send_timeout_ns;
    /* rx_deferred 指向已占用接收环的尾部，尚未由 TCP 发布给读端。 */
    uint64_t cork_deadline;
    unsigned rx_deferred;
    uint8_t *dgram_cork;
    uint16_t cork_len, cork_port;
    uint32_t cork_ip;
    uint8_t cork_mapped;
    unsigned dgram_bytes;
    uint16_t nl_reserved; /* 由持有打开对象引用的内核消息生产者预留的队列槽数 */
    uint16_t nl_groups;   /* 本机已实现的 Netlink 多播组掩码 */
    int pending_error;
    uint16_t mss, user_mss;
    uint8_t tcp_cork, user_port, user_address, syn_deferred;
    int sndbuf, rcvbuf, reuseaddr, nodelay;
    uint8_t oobinline, reuseport, v6only, mapped;
    uint8_t keepalive, broadcast, dontroute, multicast_loop;
    uint16_t tx_coverage, rx_coverage;
    uint8_t rx_coverage_set;
    uint32_t multicast[LOOP_MCAST_MAX];
    struct wait_queue_head wq;
};

struct open_file;
/**
 * struct file_stat - 打开对象对外报告的元数据。
 * @inode: EXT4 兼容的文件元数据快照；后端填充，调用者按值持有。
 * @rdev: 特殊设备号；普通文件为 0。
 * @uid: 所有者用户 ID。
 * @gid: 所有者组 ID。
 * @mount_root: 路径或 fd 是否对应挂载根。
 */
struct file_stat {
    struct ext4_file inode;
    uint64_t rdev;
    uint32_t uid;
    uint32_t gid;
    int mount_root;
    uint32_t attributes, attributes_mask;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
};

/**
 * struct file_ops - 打开文件后端的多态操作表（VFS 虚表）。
 * @read: 读取至当前任务用户缓冲区；NULL 表示不支持读（返回 -EBADF）。
 * @write: 从当前任务用户缓冲区写入；NULL 表示不支持写（返回 -EBADF）。
 * @poll: 计算当前文件的就绪事件掩码；NULL 表示无就绪事件。
 * @getattr: 取得打开对象的元数据；NULL 表示不支持（返回 -ENOSYS）。
 * @close: 每次关闭 fd 时的后端清理回调；@last_ref 非零表示引用计数已归零。
 */
struct file_ops {
    int64_t (*read)(struct open_file *file, int fd, uint64_t address, uint64_t count);
    int64_t (*write)(struct open_file *file, int fd, uint64_t address, uint64_t count);
    uint16_t (*poll)(struct open_file *file, uint16_t events);
    int (*getattr)(struct open_file *file, struct file_stat *out);
    void (*close)(struct open_file *file, int last_ref);
};

/**
 * struct open_file - 多个描述符共享的打开文件状态。
 * @active_node: 活动文件链表节点，分配后至最后引用释放前有效。
 * @kind: 当前后端类别，决定操作表及有效联合字段。
 * @ops: 后端操作表，由类别设置；对象存活期间有效。
 * @offset: 共享文件位置，单位为字节。
 * @flags: 打开对象级访问及状态标志，不包含 CLOEXEC。
 * @refs: 描述符和其他持有者的引用数，归零后回收。
 * @inode: 文件元数据快照，文件后端有效。
 * @vnode: 缓存 inode 引用；NULL 表示无 vnode。
 * @pipe: 管道或 AF_UNIX 接收缓冲区；其他类别为 NULL。
 * @peer_pipe: AF_UNIX 发送缓冲区；其他类别为 NULL。
 * @socket: 回环网络套接字控制块；其他类别为 NULL。
 * @priv: EPOLL、EVENTFD 等后端私有对象；其他类别可为 NULL。
 * @signalfd_mask: 信号描述符的共享选取掩码，与 priv 共用存储。
 * @path: NUL 结尾路径快照；无路径后端可为空串。
 *
 * 对象由描述符表引用持有；offset 与 flags 随 dup/fork 共享，
 * 调用者必须串行化可变状态和后端引用修改。
 */
struct open_file {
    struct list_head active_node;
    struct list_head epoll_watchers;
    enum file_kind kind;
    const struct file_ops *ops;
    uint64_t offset;
    unsigned flags, refs;
    struct {
        int32_t type, pid;
        uint32_t uid, euid;
        unsigned signo;
        int fd;
    } async;
    uint32_t path_mount; /* 打开路径的挂载号，绑定挂载时可不同于 inode 所属卷 */
    uint32_t nonotify;   /* fanotify 提交给读者的 fd 不再递归产生通知 */
    struct ext4_file inode;
    struct vfs_inode *vnode;
    struct pipe_buffer *pipe;
    struct pipe_buffer *peer_pipe; /* FILE_UNIX_SOCK 发送方向缓冲区 */
    struct loop_socket *socket;
    union {
        void *priv;
        uint64_t signalfd_mask;    /* dup/fork 共享掩码，待决信号属于读取任务 */
    };
    char path[256];
};

const struct file_ops *file_ops_for_kind(enum file_kind kind);
extern const struct file_ops signalfd_file_ops;
extern const struct file_ops page_object_ops, perf_file_ops, mount_context_ops;
extern const struct file_ops fanotify_ops;
extern const struct file_ops io_ring_ops;
extern const struct file_ops uffd_ops;
int64_t sys_userfaultfd(unsigned flags);
int64_t uffd_ioctl(struct open_file *file, uint32_t cmd, uint64_t arg);
int uffd_handle_fault(uint64_t address, uint64_t access);
extern const struct file_ops mqueue_file_ops;
int64_t sys_io_uring_setup(unsigned entries, uint64_t params);
int64_t sys_io_uring_register(int fd, unsigned opcode, uint64_t arg, unsigned count);
int64_t sys_io_uring_enter(int fd, unsigned submit, unsigned minimum, unsigned flags,
                           uint64_t sig, uint64_t sigsize);
int64_t io_ring_mmap(struct open_file *file, uint64_t addr, uint64_t length,
                     uint64_t prot, uint64_t flags, uint64_t offset);
int64_t sys_fanotify_init(unsigned flags, unsigned event_flags);
int64_t sys_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dirfd, uint64_t path);
void notify_file_event(struct open_file *file, unsigned mask);
#define O_ASYNC       020000U
#define DN_ACCESS     0x01U
#define DN_MODIFY     0x02U
#define DN_CREATE     0x04U
#define DN_DELETE     0x08U
#define DN_RENAME     0x10U
#define DN_ATTRIB     0x20U
#define DN_MULTISHOT  0x80000000U
enum async_reason { ASYNC_IN = 1, ASYNC_OUT = 2, ASYNC_MSG = 3 };
int64_t fcntl_async(struct open_file *file, int fd, int command, uint64_t arg);
void fasync_send(const struct open_file *file, int fd, enum async_reason reason);
extern unsigned dnotify_count;
void dnotify_flush(struct open_file *file);
void dnotify_event(struct vfs_inode *dir, unsigned mask);
#define FAN_OPEN_PERM      0x10000U
#define FAN_ACCESS_PERM    0x20000U
#define FAN_OPEN_EXEC_PERM 0x40000U
int fanotify_permission(struct vfs_inode *node, uint32_t mount, const char *path,
                        unsigned requested, int created);
int fanotify_created(struct vfs_inode *node, uint32_t mount, const char *path);
void fanotify_cancel(struct task *task);
int32_t fanotify_available(const struct open_file *file);
extern unsigned fan_max_groups, fan_max_marks, fan_max_events;
extern unsigned ino_max_groups, ino_max_marks, ino_max_events;
void fanotify_reclaim(void);
int inotify_watched(const struct vfs_inode *node);
int inotify_active(void);
#define FH_FOLLOW 1U
#define FH_EMPTY  2U
#define FH_EXT4   4U
int lookup_fh_target(int dirfd, uint64_t address, unsigned options,
                     struct vfs_inode **node, uint32_t *mount);
int check_inode_access(uint16_t mode, uint32_t uid, uint32_t gid, int access, int use_eff);
int inotify_fdinfo(const struct open_file *file, char *dst, size_t capacity);
int32_t inotify_available(const struct open_file *file);
extern const struct file_ops inotify_file_ops;
void inotify_event(struct vfs_inode *node, struct vfs_inode *parent, const char *name,
                   uint32_t mask, uint32_t cookie, int detached);
void inotify_unmount(uint32_t mount);
void notify_path_event(struct vfs_inode *node, uint32_t mount, const char *path, unsigned mask);
int64_t notify_wait(struct open_file *file, int fd);
void notify_wake(void *queue);
int fanotify_fdinfo(const struct open_file *file, char *dst, size_t capacity);
char *append_hex(char *out, uint64_t value);
char *append_text(char *out, const char *value);
int install_page_object(enum file_kind kind, unsigned flags, void *state);
int64_t sys_bpf(unsigned cmd, uint64_t attr, unsigned size);
int64_t sys_perf_event_open(uint64_t attr, int pid, int cpu, int group, unsigned long flags);
int64_t perf_ioctl(struct open_file *file, unsigned request, uint64_t arg);
void perf_task_exit(struct task *task);
int64_t sys_fsopen(uint64_t name, unsigned flags);
int prepare_loop_mount(struct vfs_mount *tree, const char *source, int readonly,
                       const struct loop_fs *format);
int loop_source_current(const struct vfs_mount *tree);
int prepare_loop_remount(struct vfs_mount *mnt, int readonly);
int64_t sys_fspick(int dirfd, uint64_t path, unsigned flags);
int64_t sys_fsconfig(int fd, unsigned cmd, uint64_t key, uint64_t value, int aux);
int64_t sys_fsmount(int fd, unsigned flags, unsigned attrs);
int64_t sys_move_mount(int from, uint64_t oldpath, int to, uint64_t newpath, unsigned flags);
/**
 * file_set_kind() - 安装打开对象类别及对应操作表。
 * @file: 输入输出参数，尚未发布或独占的打开文件；不得为 NULL。
 * @kind: 输入参数，file_kind 枚举值。
 * Context: 文件对象初始化路径；不休眠；调用者须独占 @file。
 */
static inline void file_set_kind(struct open_file *file, enum file_kind kind) {
    file->kind = kind;
    file->ops = file_ops_for_kind(kind);
}

/**
 * struct fd_entry - 单个描述符槽位。
 * @file: 所指的打开文件对象；NULL 表示空槽位，由 fd 表持有引用。
 * @flags: 描述符级标志位，包括 CLOEXEC；受 fd 表串行化保护。
 */
struct fd_entry { struct open_file *file; unsigned flags; };
/**
 * struct fd_table - 可共享的分块描述符表。
 * @refs: 共享此表的任务数；最后引用负责释放表块。
 * @chunks: 按需分配的槽位页；NULL 表示该块未分配，由表持有。
 *
 * 表内容与引用变化依赖调用路径串行化。
 */
struct fd_table { unsigned refs; struct fd_entry *chunks[FD_CHUNKS]; };
_Static_assert(FD_CHUNKS * FD_CHUNK_ENTRIES == FD_MAX, "whole fd table chunks");
_Static_assert(FD_CHUNK_ENTRIES * sizeof(struct fd_entry) == HAL_PAGE_SIZE,
               "one page per fd table chunk");
/**
 * struct fs_context - 可共享的任务路径上下文。
 * @refs: 使用该上下文的任务数。
 * @umask: 新文件权限屏蔽位，低九位有效。
 * @root_prefix: NUL 结尾物理根前缀，空串表示磁盘根。
 * @jail: 当前逻辑根目录的名称空间路径，空串表示默认根。
 * @cwd: NUL 结尾逻辑当前目录，须为绝对路径。
 * @dynamic: unshare 分配的独立页帧，最后引用关闭时归还。
 *
 * 所有字段在任务间共享时由调用路径串行化修改。
 */
struct fs_context { unsigned refs; unsigned umask; char root_prefix[32], cwd[256], jail[256]; unsigned dynamic; };
/**
 * struct signal_context - 可共享的信号动作表。
 * @refs: 使用动作表的任务数。
 * @actions: 信号 1 至 64 对应的处理函数、标志、restorer 和掩码。
 *
 * 表由线程组持有，修改时须串行化同一上下文的访问。
 */
struct signal_context { unsigned refs; uint64_t actions[64][4]; };
/**
 * struct pending_siginfo - 待投递信号的发送者元数据。
 * @pid: 发送者进程 ID。
 * @uid: 发送者用户 ID。
 * @code: 信号来源码，如 SI_USER 或 SI_TKILL。
 *
 * 按值保存在任务中，受目标任务信号状态的串行化保护。
 */
struct pending_siginfo {
    uint32_t pid, uid;
    int32_t code, error;
    uint64_t value;
    uint32_t timer_token; /* Kernel-only identity of the armed timer. */
    uint32_t sigio; /* Kernel I/O notification. pid/value encode band/fd. */
};
struct queued_signal;

struct resource_usage {
    uint64_t user, system; /* Hardware ticks. */
    uint64_t peak_kib;
};

/* Shared only by CLONE_THREAD. Groups can outlive their original leader. */
struct group_usage {
    unsigned refs;
    unsigned fatal_status; /* pending termination, including the core-dump bit */
    struct resource_usage retired, children;
};

/**
 * fd_entry_get() - 查找已存在的描述符槽位。
 * @tbl: 输入参数，描述符表；NULL 返回 NULL。
 * @fd: 输入参数，范围 0 至 FD_MAX 减 1。
 * Context: 描述符访问路径；不休眠；调用者须稳定表块生命周期。
 * Return: 已分配的槽位指针；未分配或参数无效返回 NULL。
 */
static inline struct fd_entry *fd_entry_get(struct fd_table *tbl, int fd) {
    if (!tbl || fd < 0 || fd >= FD_MAX) return NULL;
    struct fd_entry *chunk = tbl->chunks[(unsigned)fd >> FD_CHUNK_SHIFT];
    return chunk ? &chunk[(unsigned)fd & (FD_CHUNK_ENTRIES - 1)] : NULL;
}

/**
 * fd_file_get() - 借用描述符指向的打开文件对象。
 * @tbl: 输入参数，描述符表；NULL 返回 NULL。
 * @fd: 输入参数，范围 0 至 FD_MAX 减 1。
 * Context: 描述符访问路径；不休眠；调用者须稳定表和文件引用。
 * Return: 非空槽位的打开文件指针；否则返回 NULL，不增加引用。
 */
static inline struct open_file *fd_file_get(struct fd_table *tbl, int fd) {
    struct fd_entry *e = fd_entry_get(tbl, fd);
    return e ? e->file : NULL;
}

#define O_PATH 010000000U

/* 路径引用可用于 *at、fstat 和 dup，但没有数据访问权限。 */
static inline struct open_file *fd_io_file(struct fd_table *tbl, int fd) {
    struct open_file *file = fd_file_get(tbl, fd);
    return file && !(file->flags & O_PATH) ? file : NULL;
}

/**
 * enum task_state - 任务生命周期状态。
 * @TASK_UNUSED: 槽位空闲，未分配给任何任务。
 * @TASK_RUNNABLE: 就绪或正在运行。
 * @TASK_SLEEPING: 阻塞等待（定时器、子进程、管道、futex、poll/select、套接字或信号）。
 * @TASK_ZOMBIE: 进程已退出，等待父进程 wait4 回收。
 * @TASK_DEAD: 线程或已回收进程，等待调度器释放地址空间并归还槽位。
 */
enum task_state {
    TASK_UNUSED   = 0,
    TASK_RUNNABLE = 1,
    TASK_SLEEPING = 2,
    TASK_ZOMBIE   = 3,
    TASK_DEAD     = 4,
};

/**
 * enum wait_reason - 任务等待状态及 wait_ctx 的有效分支。
 * @WAIT_NONE: 未等待，不读取 wait_ctx。
 * @WAIT_SLEEP: 定时睡眠，使用 sleep 分支。
 * @WAIT_CHILD: 等待子进程，使用 child 分支。
 * @WAIT_FUTEX: Futex 等待，使用 futex 分支。
 * @WAIT_PIPE: 管道读写等待，使用 pipe 分支。
 * @WAIT_POLL: poll 等待，使用 poll 分支。
 * @WAIT_SELECT: select 等待，使用 select 分支。
 * @WAIT_SOCK: 套接字事件等待，使用 sock 分支。
 * @WAIT_SIGNAL: 信号等待，使用 sig 分支。
 * @WAIT_VFORK: 等待 vfork 子进程释放共享地址空间。
 * @WAIT_EPOLL: epoll 事件等待，使用 epoll 分支。
 * @WAIT_SIGNALFD: 读信号描述符，唤醒时重新检查掩码和待决集合。
 * @WAIT_FANOTIFY: 等待通知队列，唤醒后重试原读操作。
 * @WAIT_MQUEUE: POSIX 消息队列等待，条件满足后在原任务中重试。
 * @WAIT_RECORD_LOCK: 阻塞式记录锁等待，锁区间变化后重查冲突。
 *
 * 状态由调度路径修改，调用者必须串行化等待上下文切换。
 */
enum wait_reason {
    WAIT_NONE   = 0,
    WAIT_SLEEP  = 1,
    WAIT_CHILD  = 2,
    WAIT_FUTEX  = 3,
    WAIT_PIPE   = 4,
    WAIT_POLL   = 5,
    WAIT_SELECT = 6,
    WAIT_SOCK   = 7,
    WAIT_SIGNAL = 8,
    WAIT_VFORK  = 9,
    WAIT_EPOLL  = 10,
    WAIT_SIGNALFD = 11,
    WAIT_FANOTIFY = 12,
    WAIT_MQUEUE = 13,
    WAIT_RECORD_LOCK = 14,
    WAIT_UFFD_READ = 15,
    WAIT_UFFD_FAULT = 16,
    WAIT_SYSV_SEM = 17,
    WAIT_SYSV_MSG = 18,
    WAIT_EVENTFD = 19,
    WAIT_TIMERFD = 20,
#ifdef MALOU_SHELL
    WAIT_TERMINAL = 21,
#endif
};

/**
 * union wait_ctx - 互斥的阻塞上下文载荷。
 * @child: 子进程筛选 pid、选项、用户状态地址及 waitid 标志；
 * 用户地址只在等待任务的 mm 存活期间有效。
 * @futex: Futex 的 mm 键、用户地址和位集筛选，等待桶持有任务节点。
 * @pipe: 管道对象、用户缓冲区、总字节数、已完成数和方向；
 * 管道引用由打开文件持有。
 * @poll: poll 用户数组地址与元素数，等待期间保持有效。
 * @select: nfds 及三组用户位图地址，0 表示对应位图缺席。
 * @epoll: epoll 描述符、用户事件数组地址和最大事件数。
 * @sock: 借用的目标套接字指针，等待期间必须保持存活。
 * @sig: 等待信号集及可选用户 siginfo 地址。
 * @sleep: 可选剩余时间用户地址与绝对时间标志。
 *
 * 仅当 task.state 为 TASK_SLEEPING 时，按 wait_reason 读取对应分支；
 * 任务唤醒路径负责清理队列登记并串行化此联合体。
 */
#define SEM_MAX_OPS 32U
struct sem_op { uint16_t num; int16_t op; uint16_t flags; };
struct sem_request {
    int id;
    unsigned count, blocked;
    struct sem_op ops[SEM_MAX_OPS];
};

union wait_ctx {
    struct sem_request sem;
    struct { int id, sending; } msg;
    struct {
        int pid;
        unsigned options;
        uint64_t status_address, rusage_address;
        int is_waitid;
    } child;
    struct {
        uint64_t key_mm;
        uint64_t address;
        uint32_t bitset;
    } futex;
    struct {
        struct pipe_buffer *buf;
        uint64_t address;
        uint64_t count;
        uint64_t done;
        unsigned is_write;
    } pipe;
    struct {
        uint64_t address;
        uint64_t count;
    } poll;
    struct {
        int nfds;
        uint64_t r, w, e;
    } select;
    struct {
        int epfd;
        uint64_t events_addr;
        int maxevents;
    } epoll;
    struct {
        struct loop_socket *target;
    } sock;
    struct {
        uint64_t wait_set;
        uint64_t wait_info;
    } sig;
    int signalfd;
    uint32_t lock_blocker_tgid;
    struct {
        struct uffd_context *context;
        uint64_t address;
        unsigned write, reported;
    } fault;
    struct {
        uint64_t rem_addr;
        int is_abstime;
    } sleep;
};

/**
 * struct task - 线程级运行状态和共享进程对象的引用入口。
 * @tid: 唯一线程 ID，槽位存活期间不变。
 * @tgid: 线程组 ID，通常为组首线程 ID。
 * @parent_tgid: 父进程线程组 ID，用于 wait4 与领养。
 * @pgid: 进程组 ID，作业控制路径修改。
 * @sid: 会话 ID，setsid 路径修改。
 * @sched_policy: 调度策略编号，决定实时或普通就绪队列。
 * @sched_priority: 实时优先级 1 至 99；普通策略为 0。
 * @cpu_affinity: 允许 CPU 位掩码；当前有效位为 bit 0。
 * @uid: 实际用户 ID。
 * @euid: 有效用户 ID，参与权限校验。
 * @saved_uid: 保存的用户 ID。
 * @gid: 实际组 ID。
 * @egid: 有效组 ID，参与权限校验。
 * @saved_gid: 保存的组 ID。
 * @cap_eff: 有效 capability 位掩码。
 * @cap_prm: 允许 capability 位掩码。
 * @cap_inh: 可继承 capability 位掩码。
 * @cap_ambient: 环境能力集，始终是允许集和可继承集的子集。
 * @cap_bounding: 能力上界，通过 PR_CAPBSET_DROP 单向缩减。
 * @securebits: 环境能力提升限制及其锁定位。
 * @groups: 排序后的不可变附属组 ID 表，由引用计数管理。
 * @nice: 普通调度优先级，范围 -20 至 19。
 * @pdeath_sig: 父进程退出时请求的信号编号，0 表示未设置。
 * @personality: 进程 ABI 人格标志。
 * @ioprio: 编码后的 I/O 优先级；0 表示默认值。
 * @timer_slack_ns: 计时器容许偏差，单位为纳秒。
 * @default_timer_slack_ns: 创建线程时继承的默认偏差，重置时使用。
 * @dumpable: 非零表示允许转储核心文件。
 * @no_new_privs: 非零表示不得获得新权限。
 * @sched_reset_on_fork: 非零表示子进程重置调度策略。
 * @nofile_cur: 打开描述符软限制，单位为个。
 * @nofile_max: 打开描述符硬限制，单位为个。
 * @stack_cur: 栈软限制，单位为字节。
 * @stack_max: 栈硬限制，单位为字节。
 * @rlimits: 各资源软硬限制数组，按资源编号索引。
 * @mm: 用户地址空间指针；共享线程可共用，由最后使用者销毁。
 * @frame: 当前用户陷入帧，任务内核栈存活期间有效。
 * @slot: 静态任务池下标，0 为顶层任务。
 * @owns_mm: 非零表示 clone 时为此槽位创建独立 mm。
 * @state: 生命周期状态，由调度和退出路径修改。
 * @is_thread: 非零表示与线程组共享进程身份。
 * @exit_status: 退出码，僵尸状态下供父进程读取。
 * @exit_signal: 导致终止的信号编号；0 表示正常退出。
 * @stopped: 作业控制停止标志。
 * @job_status: 停止或继续事件状态，父进程读取后清除。
 * @signal_mask: 当前线程屏蔽的信号位掩码。
 * @saved_signal_mask: 安装临时信号掩码前的线程掩码。
 * @restore_sigmask: ppoll 或 sigsuspend 返回时需要恢复原掩码。
 * @signal_pending: 当前线程待投递信号位掩码。
 * @altstack_sp: 备用信号栈用户地址；0 表示禁用。
 * @altstack_size: 备用信号栈长度，单位为字节。
 * @altstack_flags: 备用信号栈状态位。
 * @signal_info: 各信号的发送者快照，按信号编号减一索引。
 * @pending_child_status: 最近子进程事件的退出状态。
 * @signal_ctx: 可共享信号动作上下文引用，任务退出时释放。
 * @signal_actions: 指向 @signal_ctx 中动作数组的借用指针。
 * @clear_tid_address: 退出时清零并唤醒 Futex 的用户地址；0 表示未设置。
 * @robust_head: 用户态 robust Futex 链表头；0 表示未登记。
 * @vfork_parent_tid: 等待此任务释放 mm 的父线程 ID；0 表示无等待者。
 * @wait_reason: 当前等待原因，决定 @wait 的有效分支。
 * @wait: 仅睡眠期间有效的等待参数。
 * @user_ticks: 已结算用户态运行时间，单位为硬件 ticks。
 * @kernel_ticks: 已结算内核态运行时间，单位为硬件 ticks。
 * @user_started: 最近进入用户态时刻，单位为硬件 ticks。
 * @kernel_started: 最近进入内核态时刻，单位为硬件 ticks。
 * @sleep_ticks: 当前内核段内的睡眠时间，单位为硬件 ticks。
 * @slice_start: 当前轮转时间片起点，单位为本线程累计 CPU ticks。
 * @sleep_deadline: 绝对唤醒时刻，单位为硬件 ticks；0 表示无限等待。
 * @sleep_started: 最近进入睡眠状态时刻，单位为硬件 ticks。
 * @itimer_deadline: 三类 interval timer 下次期限，按 which 索引，单位为 ticks。
 * @itimer_interval: 对应计时器周期，单位为 ticks。
 * @fs: 可共享的工作目录与根前缀上下文引用。
 * @root_prefix: 指向 @fs 根前缀的借用指针。
 * @cwd: 指向 @fs 当前目录的借用指针。
 * @comm: NUL 结尾任务短名称，最多 15 字节。
 * @exe_path: NUL 结尾可执行路径快照。
 * @fd_table: 可共享描述符表引用，退出时释放。
 * @rq_node: 所属就绪队列节点，未入队时为自环。
 * @sleep_node: 有期限睡眠队列节点，未入队时为自环。
 * @pid_node: 线程 ID 哈希桶节点。
 * @futex_node: Futex 等待桶节点。
 * @wq_entry: 通用等待队列登记项。
 *
 * 静态任务池持有槽位；共享对象通过 refs 与任务生命周期关联。
 * 调用者必须在调度路径中串行化状态、链表、信号及等待字段。
 */
struct task {
    uint32_t tid, tgid, parent_tgid, pgid, sid;
    uint32_t parent_tid, notify_signal;
    uint64_t birth, io_group;
    uint8_t child_subreaper, execed;
    unsigned mount_ns;
    uint32_t sched_policy, sched_priority;
    uint64_t cpu_affinity;
    uint32_t uid, euid, saved_uid, gid, egid, saved_gid;
    uint32_t fsuid, fsgid;
    uint64_t cap_eff, cap_prm, cap_inh, cap_ambient, cap_bounding;
    unsigned securebits;
    struct group_set *groups;
    int32_t nice;
    uint32_t pdeath_sig;
    uint32_t personality;
    uint32_t ioprio;
    uint64_t timer_slack_ns, default_timer_slack_ns;
    uint8_t dumpable;
    uint8_t no_new_privs;
    uint8_t sched_reset_on_fork;
    uint8_t restore_sigmask;
    uint64_t nofile_cur, nofile_max, stack_cur, stack_max;
    uint64_t rlimits[16][2];
    struct mm *mm;
    struct trap_frame *frame;
    unsigned slot, owns_mm;
    enum task_state state;
    unsigned is_thread;
    int64_t exit_status;
    unsigned exit_signal;
    unsigned stopped;
    uint32_t job_status;
    uint64_t signal_mask;
    uint64_t saved_signal_mask;
    uint64_t signal_pending;
    uint64_t altstack_sp, altstack_size;
    int32_t altstack_flags;
    struct pending_siginfo signal_info[64];
    struct queued_signal *signal_head, *signal_tail;
    unsigned signal_extra;
    int32_t pending_child_status;
    struct signal_context *signal_ctx;
    uint64_t (*signal_actions)[4];
    uint64_t clear_tid_address;
    uint64_t robust_head;
    uint32_t vfork_parent_tid;
    struct sem_undo *sem_undo;
    struct fan_event *fan_wait; /* 权限应答在原系统调用重试前保持有效 */
    enum wait_reason wait_reason;
    union wait_ctx wait;
    uint64_t user_ticks, kernel_ticks, user_started, kernel_started, sleep_ticks;
    uint64_t slice_start;
    struct group_usage *usage;
    uint64_t sleep_deadline, sleep_started;
    uint64_t itimer_deadline[3], itimer_interval[3];
    struct fs_context *fs;
    char *root_prefix, *cwd;
    char comm[16];
    char exe_path[256];
    struct fd_table *fd_table;
    struct list_head rq_node;
    struct list_head sleep_node;
    struct list_head pid_node;
    struct list_head futex_node;
    struct wait_queue_entry wq_entry;
};

/**
 * KASSERT() - 在不可恢复的内部不变量失败时记录并关机。
 * @cond: 输入参数，必须为真的布尔表达式，只求值一次。
 * Context: 内核调试与状态校验路径；失败时调用 shutdown()，不返回。
 */
#define KASSERT(cond) do { \
    if (!(cond)) { \
        log_text("KASSERT failed: " #cond " at " __FILE__ "\n"); \
        shutdown(1); \
    } \
} while (0)

/* xv6 风格统一系统调用处理函数指针签名 */
/**
 * syscall_fn - 从陷入帧读取 ABI 参数并返回系统调用结果的函数类型。
 * @frame: 输入输出参数，当前任务陷入帧；不得为 NULL。
 *
 * Context: 系统调用分发路径；具体睡眠和锁要求由目标入口决定。
 * Return: 成功值或负 errno；特殊陷入入口可自行更新陷入帧。
 */
typedef int64_t (*syscall_fn)(struct trap_frame *frame);

/* core.c 拥有的全局共享状态 */
extern const char proc_mounts[];
extern const size_t proc_mounts_len;
extern struct task initial_task;
extern struct task init_task;
extern struct task child_tasks[TASK_MAX - 1];
extern struct fs_context task_fs_contexts[TASK_MAX];
extern struct signal_context task_signal_contexts[TASK_MAX];
extern struct mm child_mms[TASK_MAX - 1];
extern uint8_t task_stacks[TASK_MAX][TASK_STACK_SIZE];
extern struct task *current;
void group_set_get(struct group_set *set);
void group_set_put(struct group_set *set);
int supplementary_member(uint32_t gid);
static inline uint64_t task_memlock_limit(void) {
    return (current->cap_eff & (1UL << 14)) ? UINT64_MAX : current->rlimits[8][0];
}
extern unsigned next_tid;
extern unsigned task_high_water;
extern int64_t root_exit_status;
extern int schedule_requested;
extern int yield_current;
extern struct list_head futex_buckets[64];
extern struct open_file console_in;
extern struct open_file console_out;
extern struct open_file console_err;
extern struct list_head active_files_list;
extern struct list_head active_sockets_list;
extern uint16_t next_loop_port;
extern struct exec_state prepared_exec;
extern char exec_strings[64][256];
extern char syslog_buffer[8192];
extern char meminfo_buffer[256];
extern char proc_buffer[32768];
extern uint8_t signal_frame_buffer[1088];

/* core.c 导出内部函数与动态对象池接口 */
struct task *task_at(unsigned slot);
uint32_t fs_prepare_etc(const char *root);
uint32_t fs_prepare_modules(const char *root);
int fd_limit(void);
struct fd_table *fd_table_alloc(void);
struct fd_table *fd_table_clone(const struct fd_table *src);
void fd_table_free(struct fd_table *tbl);
struct fd_entry *fd_entry_ensure(struct fd_table *tbl, int fd);
int fd_alloc_slot(struct fd_table *tbl, int min_fd, int limit);
struct open_file *file_alloc(void);
void file_free(struct open_file *file);
struct pipe_buffer *pipe_alloc(void);
void pipe_free(struct pipe_buffer *pipe);
struct loop_socket *loop_socket_alloc(unsigned type);
void loop_socket_free_raw(struct loop_socket *sock);
struct task *proc_task(uint32_t pid);
struct task *find_sched_task(int pid);
void task_make_runnable(struct task *t, int at_head);
void task_set_stopped(struct task *t, unsigned stopped);
int wait_matches(const struct task *parent, int pid, const struct task *child, unsigned options);
void task_sleep(struct task *t, enum wait_reason reason, uint64_t deadline);
void task_wake(struct task *t);
void task_set_inactive(struct task *t, enum task_state new_state);
void task_reparent_on_exit(struct task *exiting);
void task_set_sched_param(struct task *t, uint32_t policy, uint32_t prio);
void task_set_itimer(struct task *t, unsigned which, uint64_t deadline, uint64_t interval);
void task_fp_sync(struct task *t);
void task_fp_drop(struct task *t);
int task_fp_handle_trap(struct trap_frame *frame);
unsigned futex_bucket_idx(const struct mm *mm, uint64_t addr);
uint64_t read_time_ticks(void);
uint64_t wake_sleepers(void);
void release_task_mm(struct task *task);
struct trap_frame *schedule_next(void);
int copy_mm_out(struct mm *mm, uint64_t address, const void *src, size_t count);
int copy_user_out(uint64_t address, const void *src, size_t count);
int copy_mm_in(struct mm *mm, void *dst, uint64_t address, size_t count);
int copy_user_in(void *dst, uint64_t address, size_t count);
int copy_user_string(uint64_t address, char *out, size_t capacity);

/* signal.c 导出内部函数 */
void task_finish(int64_t status);
void finish_task_group(struct task *target, int64_t status, unsigned exit_signal);
struct trap_frame *prepare_user_return(struct trap_frame *frame);
void signal_page_fault(uint64_t address, uint64_t access);
void deliver_process_signal(struct task *target, int signal);
int deliver_signal_info(struct task *target, int signal, struct pending_siginfo info);
void install_wait_sigmask(uint64_t mask);
void release_queued_signals(struct task *task);
int64_t queue_user_signal(int pid, int tgid, int sig, uint64_t info_addr, int pidfd);
int64_t sys_tgkill(int tgid, int tid, int signal);
int64_t sys_tkill(int tid, int signal);
int64_t sys_kill(int pid, int signal);
int64_t sys_rt_sigreturn(struct trap_frame *frame);
int64_t sys_rt_sigaction(int signal, uint64_t new_action, uint64_t old_action, uint64_t size);
int64_t sys_rt_sigprocmask(int how, uint64_t set, uint64_t old, uint64_t size);
int64_t sys_rt_sigpending(uint64_t address, uint64_t size);
int64_t sys_signalfd4(int fd, uint64_t address, uint64_t size, unsigned flags);
int64_t sys_rt_sigsuspend(uint64_t mask_addr, uint64_t sigsetsize);
int64_t sys_rt_sigtimedwait(uint64_t set_address, uint64_t info_address,
                            uint64_t timeout_address, uint64_t size);
int64_t sys_sigaltstack(uint64_t ss_addr, uint64_t old_ss_addr);

/* net.c 导出内部函数 */
void wake_socket_waiters(struct loop_socket *sock);
int64_t block_for_socket(struct loop_socket *sock, uint64_t timeout_ns);
void loop_socket_close(struct loop_socket *socket);
uint64_t loop_socket_tick(uint64_t now);
int64_t loop_socket_send_kernel(struct open_file *file, const uint8_t *buf, size_t len, int partial);
int64_t loop_socket_recv_kernel(struct open_file *file, uint8_t *buf, size_t len, int nonblock);
int loop_socket_ioctl(uint32_t request, uint64_t argument);
void netlink_uevent(const char *buf, size_t len);
int netlink_kernel_attach(struct open_file *file, size_t len);
void netlink_kernel_deliver(struct open_file *file, const uint8_t *buf, size_t len);
int64_t loop_socket_iov(struct open_file *file, uint64_t addr, unsigned count, int write);
int64_t sys_socket(unsigned domain, unsigned type, unsigned protocol);
int64_t sys_socketpair(int domain, int type, int protocol, uint64_t sv_addr);
int64_t sys_bind(int fd, uint64_t address, unsigned length);
int64_t sys_listen(int fd, int backlog);
int64_t sys_accept(int fd, uint64_t address, uint64_t length_address);
int64_t sys_accept4(int fd, uint64_t address, uint64_t length_address, unsigned flags);
int64_t sys_connect(int fd, uint64_t address, unsigned length);
int64_t sys_getsockname(int fd, uint64_t address, uint64_t length_address);
int64_t sys_getpeername(int fd, uint64_t address, uint64_t length_address);
int64_t sys_sendto(int fd, uint64_t data_address, uint64_t count,
                   unsigned flags, uint64_t destination, unsigned length);
int64_t sys_recvfrom(int fd, uint64_t data_address, uint64_t count,
                     unsigned flags, uint64_t source, uint64_t length_address);
int64_t sys_setsockopt(int fd, unsigned level, unsigned option,
                       uint64_t value_address, unsigned length);
int64_t sys_getsockopt(int fd, unsigned level, unsigned option,
                       uint64_t value_address, uint64_t length_address);
int64_t sys_shutdown(int fd, int how);

/* fs.c 导出内部函数 */
int resolve_path(int dirfd, const char *path, char *logical, char *physical);
void file_ref(struct open_file *file);
void file_put(struct open_file *file);
void release_task_handles(struct task *task);
void wake_pollers(void);
#ifdef MALOU_SHELL
uint64_t terminal_tick(uint64_t now);
int64_t terminal_ioctl(unsigned request, uint64_t arg);
int64_t terminal_read(uint64_t address, uint64_t count);
uint16_t terminal_poll(struct open_file *file, uint16_t events);
void terminal_putc(char c);
extern struct wait_queue_head terminal_readers;
#endif
uint64_t timerfd_tick(uint64_t now);
void advance_scheduler_timer(uint64_t deadline);
size_t syscall_config_text(char *dst, size_t capacity);
void poll_wq_reset(void);
void record_locks_reset(void);
int64_t sys_openat(int dirfd, uint64_t path_addr, unsigned flags, unsigned mode);
int64_t sys_open_tree(int dirfd, uint64_t path_addr, unsigned flags);
int open_detached_tree(uint32_t source, struct vfs_inode *root, unsigned cloexec);
struct vfs_mount *mount_fd_tree(struct open_file *file);
int64_t sys_mount_setattr(int dirfd, uint64_t address, unsigned flags, uint64_t attr, uint64_t size);
int64_t sys_fchmod(int fd, uint32_t mode);
int64_t sys_fchmodat(int dirfd, uint64_t path_address, uint32_t mode, unsigned flags);
int64_t sys_fchown(int fd, uint32_t uid, uint32_t gid);
int64_t sys_fchownat(int dirfd, uint64_t path_address, uint32_t uid, uint32_t gid, unsigned flags);
int64_t sys_close(int fd);
int64_t sys_pipe2(uint64_t address, unsigned flags);
int64_t sys_lseek(int fd, int64_t displacement, int whence);
int64_t sys_read(int fd, uint64_t address, uint64_t count);
int64_t sys_write(int fd, uint64_t address, uint64_t count);
int64_t sys_pread(int fd, uint64_t address, uint64_t count, int64_t position);
int64_t sys_pwrite(int fd, uint64_t address, uint64_t count, int64_t position);
int64_t sys_iov(int fd, uint64_t address, int count, int write);
int64_t sys_preadv_pwritev(int fd, uint64_t iov_addr, int iovcnt, int64_t pos, int is_write);
int64_t sys_fstat(int fd, uint64_t address);
#ifdef HAL_STATX
int64_t sys_statx(int dirfd, uint64_t path, unsigned flags, unsigned mask, uint64_t address);
#endif
int64_t sys_fstatat(int dirfd, uint64_t path_address, uint64_t stat_address, unsigned flags);
int64_t sys_getcwd(uint64_t address, uint64_t size);
int64_t sys_chdir(uint64_t path_addr);
int64_t sys_eventfd2(uint32_t initval, unsigned flags);
int64_t sys_timerfd_create(int clockid, unsigned flags);
int64_t sys_timerfd_settime(int fd, unsigned flags, uint64_t new_addr, uint64_t old_addr);
int64_t sys_timerfd_gettime(int fd, uint64_t curr_addr);
int64_t sys_setxattr(uint64_t path_addr, uint64_t name_addr, uint64_t val_addr, uint64_t size, int flags, int follow);
int64_t sys_fsetxattr(int fd, uint64_t name_addr, uint64_t val_addr, uint64_t size, int flags);
int64_t sys_getxattr(uint64_t path_addr, uint64_t name_addr, uint64_t val_addr, uint64_t size, int follow);
int64_t sys_fgetxattr(int fd, uint64_t name_addr, uint64_t val_addr, uint64_t size);
int64_t sys_listxattr(uint64_t path_addr, uint64_t list_addr, uint64_t size, int follow);
int64_t sys_flistxattr(int fd, uint64_t list_addr, uint64_t size);
int64_t sys_removexattr(uint64_t path_addr, uint64_t name_addr, int follow);
int64_t sys_fremovexattr(int fd, uint64_t name_addr);
int64_t sys_splice(int fd_in, uint64_t off_in, int fd_out, uint64_t off_out, uint64_t len, unsigned flags);
int64_t sys_tee(int fd_in, int fd_out, uint64_t len, unsigned flags);
int64_t sys_chroot(uint64_t path_addr);
int64_t sys_capget(uint64_t hdr_addr, uint64_t data_addr);
int64_t sys_capset(uint64_t hdr_addr, uint64_t data_addr);
int64_t sys_mincore(uint64_t addr, uint64_t length, uint64_t vec_addr);
int64_t sys_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size, unsigned flags, uint64_t new_addr);
int64_t sys_epoll_create1(unsigned flags);
int64_t sys_epoll_ctl(int epfd, int op, int fd, uint64_t event_addr);
int64_t sys_epoll_pwait(int epfd, uint64_t events_addr, int maxevents, int timeout_ms,
                        uint64_t sigmask_addr, uint64_t sigsetsize);
int64_t sys_mknodat(int dirfd, uint64_t path_addr, unsigned mode, uint64_t dev);
int64_t sys_symlinkat(uint64_t target_addr, int newdirfd, uint64_t linkpath_addr);
int64_t sys_linkat(int olddirfd, uint64_t oldpath_addr, int newdirfd,
                   uint64_t newpath_addr, unsigned flags);
int64_t sys_truncate(uint64_t path_addr, int64_t length);
int64_t sys_sendfile(int out_fd, int in_fd, uint64_t offset_addr, uint64_t count);
int64_t sys_memfd_create(uint64_t name_addr, unsigned flags);
int64_t sys_fadvise64(int fd, int64_t offset, int64_t len, int advice);
int64_t sys_readahead(int fd, int64_t offset, uint64_t count);
int64_t sys_clock_settime(int clock, uint64_t address);
int64_t sys_getpriority(int which, int who);
int64_t sys_setpriority(int which, int who, int prio);
int64_t sys_prctl(int option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5);
int64_t sys_unshare(unsigned flags);
int64_t sys_setns(int fd, unsigned type);
int64_t sys_fchdir(int fd);
int64_t sys_flock(int fd, int operation);
int64_t sys_fallocate(int fd, int mode, int64_t offset, int64_t len);
int64_t sys_copy_file_range(int fd_in, uint64_t off_in, int fd_out, uint64_t off_out,
                            uint64_t len, unsigned flags);
int64_t sys_dup(int oldfd);
int64_t sys_dup3(int oldfd, int newfd, unsigned flags);
int64_t sys_fcntl(int fd, int command, uint64_t arg);
int64_t sys_getdents64(int fd, uint64_t address, uint64_t count);
int64_t sys_faccessat(int dirfd, uint64_t path_addr, int mode);
int64_t sys_faccessat2(int dirfd, uint64_t path_addr, int mode, int flags);
int64_t sys_close_range(unsigned first, unsigned last, unsigned flags);
int64_t sys_name_to_handle_at(int dirfd, uint64_t path_addr, uint64_t handle_addr,
                              uint64_t mount_id_addr, unsigned flags);
int64_t sys_open_by_handle_at(int mount_fd, uint64_t handle_addr, unsigned flags);
int vm_access_permitted(const struct task *task);
int64_t sys_pidfd_getfd(int pidfd, int targetfd, unsigned flags);
int64_t sys_pidfd_open(int pid, unsigned flags);
int install_pidfd(struct task *t, unsigned flags);
int64_t sys_pidfd_send_signal(int pidfd, int sig, uint64_t info_addr, unsigned flags);
int64_t sys_inotify_init1(unsigned flags);
int64_t sys_inotify_add_watch(int fd, uint64_t path_addr, uint32_t mask);
int64_t sys_inotify_rm_watch(int fd, int wd);
int64_t sys_mq_open(uint64_t name_addr, unsigned oflag, unsigned mode, uint64_t attr_addr);
int64_t sys_mq_unlink(uint64_t name_addr);
int64_t sys_mq_timedsend(int mqdes, uint64_t msg_ptr, uint64_t msg_len, unsigned prio, uint64_t abs_timeout);
int64_t sys_mq_timedreceive(int mqdes, uint64_t msg_ptr, uint64_t msg_len, uint64_t prio_addr, uint64_t abs_timeout);
int64_t sys_mq_notify(int mqdes, uint64_t sevp_addr);
int64_t sys_mq_getsetattr(int mqdes, uint64_t newattr_addr, uint64_t oldattr_addr);
void mqueue_reset_all(void);
int64_t sys_epoll_pwait2(int epfd, uint64_t events_addr, int maxevents, uint64_t timeout_addr, uint64_t sigmask_addr, uint64_t sigsetsize);
int64_t sys_preadv2_pwritev2(int fd, uint64_t iov_addr, int iovcnt, int64_t pos, unsigned flags, int is_write);
int64_t sys_statfs(uint64_t path_address, uint64_t out);
int64_t sys_fstatfs(int fd, uint64_t out);
int64_t sys_readlinkat(int dirfd, uint64_t path_addr, uint64_t buf_addr, uint64_t bufsiz);
int64_t sys_ioctl(int fd, uint64_t request, uint64_t argument);
int64_t sys_mkdirat(int dirfd, uint64_t path_addr, unsigned mode);
int64_t sys_unlinkat(int dirfd, uint64_t path_addr, unsigned flags);
int64_t sys_renameat(int oldfd, uint64_t old_address, int newfd,
                     uint64_t new_address, unsigned flags);
int64_t sys_utimensat(int dirfd, uint64_t path_address,
                      uint64_t times_address, unsigned flags);
int64_t sys_mount(uint64_t source_address, uint64_t target_address,
                  uint64_t type_address, uint64_t flags, uint64_t data);
int64_t sys_umount2(uint64_t target_address, uint64_t flags);
int64_t sys_ppoll(uint64_t address, uint64_t count, uint64_t timeout,
                  uint64_t sigmask, uint64_t sigsetsize);
int64_t sys_pselect6(int nfds, uint64_t r_addr, uint64_t w_addr,
                     uint64_t e_addr, uint64_t timeout, uint64_t sigmask);

/* proc.c 导出内部函数 */
int busybox_applet_alias(const char *path);
int wake_futex(uint64_t address, uint32_t bitset, int maximum);
int64_t sys_futex(uint64_t address, unsigned operation, uint32_t value,
                  uint64_t timeout, uint64_t address2, uint32_t bitset);
int64_t sys_set_robust_list(uint64_t head, uint64_t length);
int64_t sys_get_robust_list(int pid, uint64_t head_address, uint64_t length_address);
uint64_t to_clock_ticks(uint64_t ticks);
int64_t sys_times(uint64_t address);
int64_t sys_getrusage(int who, uint64_t address);
struct resource_usage task_usage(const struct task *t, int who);
void enforce_cpu_limit(struct task *t);
int wait_child_usage(struct task *parent, struct task *child, uint64_t address, int consume);
int64_t sys_prlimit(int pid, unsigned resource, uint64_t new_address, uint64_t old_address);
int64_t sys_getcpu(uint64_t cpu_addr, uint64_t node_addr, uint64_t tcache);
int64_t sys_nanosleep(uint64_t request, uint64_t remainder);
int64_t sys_clock_nanosleep(int clock, int flags, uint64_t request, uint64_t remainder);
int64_t sys_gettimeofday(uint64_t tv, uint64_t tz);
int64_t sys_settimeofday(uint64_t tv, uint64_t tz);
int64_t sys_clock_gettime(int clock, uint64_t address);
int64_t sys_clock_getres(int clock, uint64_t address);
int64_t sys_uname(uint64_t address);
int64_t sys_syslog(int action, uint64_t out, int length);
int64_t sys_sysinfo(uint64_t address);
int64_t sys_getrandom(uint64_t buf_addr, uint64_t count, unsigned flags);
int64_t sys_sched_setscheduler(int pid, int policy, uint64_t param_addr);
int64_t sys_sched_getscheduler(int pid);
int64_t sys_sched_getparam(int pid, uint64_t param_addr);
int64_t sys_sched_setparam(int pid, uint64_t param_addr);
int64_t sys_sched_setattr(int pid, uint64_t attr_addr, unsigned flags);
int64_t sys_sched_getattr(int pid, uint64_t attr_addr, unsigned size, unsigned flags);
int64_t sys_timer_create(int clockid, uint64_t sevp_addr, uint64_t timerid_addr);
int64_t sys_timer_gettime(int timerid, uint64_t curr_addr);
int64_t sys_timer_getoverrun(int timerid);
int64_t sys_timer_settime(int timerid, int flags, uint64_t new_addr, uint64_t old_addr);
int64_t sys_timer_delete(int timerid);
int64_t sys_process_vm(int pid, uint64_t local, uint64_t lcnt, uint64_t remote,
                       uint64_t rcnt, uint64_t flags, int write);
int64_t sys_kcmp(int pid1, int pid2, int type, uint64_t idx1, uint64_t idx2);
int64_t sys_ioprio_set(int which, int who, int ioprio);
int64_t sys_ioprio_get(int which, int who);
int64_t sys_adjtimex(uint64_t tx_addr);
int64_t sys_clock_adjtime(int clockid, uint64_t tx_addr);
int64_t sys_reboot(int magic1, int magic2, unsigned cmd, uint64_t arg);
int64_t sys_ptrace(int64_t request, int pid, uint64_t addr, uint64_t data);
int64_t sys_execveat(struct trap_frame *frame);
int64_t sys_openat2(int dirfd, uint64_t path_addr, uint64_t how_addr, uint64_t size);
int64_t sys_vmsplice(int fd, uint64_t iov_addr, uint64_t nr_segs, unsigned flags);
void loop_reset_all(void);
void posix_timers_reset_all(void);
void posix_timers_forget(uint32_t tgid);
uint32_t posix_timer_overrun(const struct task *task, const struct pending_siginfo *info, int consume);
void posix_timers_tick(uint64_t now, uint64_t *earliest);
int64_t sys_sched_setaffinity(int pid, uint64_t size, uint64_t mask_addr);
int64_t sys_sched_getaffinity(int pid, uint64_t size, uint64_t mask_addr);
int64_t sys_setpgid(int pid, int pgid);
int64_t sys_getpgid(int pid);
int64_t sys_getsid(int pid);
int64_t sys_setsid(void);
int64_t sys_clone(struct trap_frame *frame);
int64_t sys_clone3(struct trap_frame *frame);
int copy_child_exit_info(struct mm *mm, uint64_t address, const struct task *child);
int64_t sys_wait4(struct trap_frame *frame);
int64_t sys_waitid(int idtype, uint32_t id, uint64_t infop_addr, unsigned options, uint64_t rusage_addr);
int64_t sys_sethostname(uint64_t name_addr, uint64_t len);
int64_t sys_setdomainname(uint64_t name_addr, uint64_t len);
int64_t sys_personality(uint64_t persona);
int64_t sys_msgget(int key, unsigned flags);
int64_t sys_msgctl(int msqid, int cmd, uint64_t buf_addr);
int64_t sys_msgsnd(int msqid, uint64_t msgp_addr, uint64_t msgsz, unsigned flags);
int64_t sys_msgrcv(int msqid, uint64_t msgp_addr, uint64_t msgsz, int64_t msgtyp, unsigned flags);
int64_t sys_semget(int key, int nsems, unsigned flags);
int64_t sys_semctl(int semid, int semnum, int cmd, uint64_t arg);
int64_t sys_semtimedop(int semid, uint64_t sops_addr, uint64_t nsops, uint64_t timeout_addr);
void sem_share_undo(struct task *child);
void sem_exit(struct task *task);
int64_t sys_execve(struct trap_frame *frame);
int64_t sys_mmap(uint64_t address, uint64_t length, uint64_t prot,
                 uint64_t flags, int fd, uint64_t offset);
int64_t sys_munmap(uint64_t address, uint64_t length);

/* ipc.c 导出内部函数 */
int64_t sys_shmget(int key, size_t size, int flags);
int64_t sys_shmat(int shmid, uint64_t shmaddr, int flags);
int64_t sys_shmdt(uint64_t shmaddr);
int64_t sys_shmctl(int shmid, int cmd, uint64_t buf);
void shm_reset_all(void);
int ipc_proc_entry(const char *path);
int ipc_proc_writable(const char *path);
int ipc_proc_set(const char *path, uint64_t value);
extern char uts_domainname[65];
size_t ipc_proc_read(const char *path, uint64_t off, char *out, size_t cap);
int64_t sys_sendmsg(int fd, uint64_t msg_addr, unsigned flags);
int64_t sys_recvmsg(int fd, uint64_t msg_addr, unsigned flags);
int64_t sys_sendmmsg(int fd, uint64_t msgvec_addr, unsigned vlen, unsigned flags);
int64_t sys_recvmmsg(int fd, uint64_t msgvec_addr, unsigned vlen, unsigned flags, uint64_t timeout_addr);

/* table.c 导出内部函数 */
void dispatch_trap(struct trap_frame *frame);

#endif
