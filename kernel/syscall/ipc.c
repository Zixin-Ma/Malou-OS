/*
 * System V 共享内存、消息队列、信号量与 POSIX 消息队列。
 * 对外接口为本文件的 sys_* 入口以及各类池的重置函数。
 * 对象存放在固定池中，目前未使用独立锁；调用路径必须保证池状态
 * 和映射引用的串行化，阻塞语义按各入口的实际实现说明。
 */
#include "syscall_internal.h"
#include "page.h"

#define SHM_MAX 64
#define SHM_MAX_PAGES 64
#define MQ_MAX_QUEUES 16U
#define MQ_MAX_MSGS   32U
#define MQ_MSG_PAGES  4U
#define MQ_MAX_BYTES  (MQ_MSG_PAGES * HAL_PAGE_SIZE)
#define MQ_DEFAULT_MSGS 10U
#define MQ_DEFAULT_BYTES 8192U

/* Sysctl limits affect new objects. Existing IDs and queued data survive
 * reductions. Fixed pool sizes remain the hard bounds, even for root. */
static uint64_t shmmax = SHM_MAX_PAGES * HAL_PAGE_SIZE;
static unsigned mq_queues_max = MQ_MAX_QUEUES;
static unsigned mq_msg_max = MQ_DEFAULT_MSGS;
static unsigned mq_msgsize_max = MQ_DEFAULT_BYTES;
static unsigned shm_cursor, msg_cursor, sem_cursor;

/**
 * struct shm_segment - System V 共享内存段描述符。
 * @used: 槽位占用标志，0 为空闲，非 0 为活跃。
 * @id: 内核分配的非负 shmid。
 * @key: 用户 IPC 键值；0 表示 IPC_PRIVATE。
 * @marked_rmid: 延迟删除标志；挂接引用归零时回收。
 * @locked: SHM_LOCK 状态标志；当前仅记录请求状态。
 * @uid: 所有者用户 ID。
 * @gid: 所有者组 ID。
 * @cuid: 创建者用户 ID。
 * @cgid: 创建者组 ID。
 * @mode: 访问权限位掩码。
 * @size: 申请长度，单位为字节。
 * @npages: 已分配 4 KiB 页数，范围为 1 至 SHM_MAX_PAGES。
 * @attaches: 当前映射挂接次数；归零后允许回收已删除段。
 * @pages: 前 @npages 项有效，由段池持有页帧引用。
 *
 * 静态池持有对象；调用者必须串行化池状态及页帧引用修改。
 */
struct shm_segment {
    int used, id, key, marked_rmid, locked;
    uint32_t uid, gid, cuid, cgid;
    uint16_t mode;
    size_t size;
    unsigned npages, attaches;
    uint32_t cpid, lpid;
    uint64_t atime, dtime, ctime;
    void *pages[SHM_MAX_PAGES];
};
static struct shm_segment shm_segments[SHM_MAX];
static unsigned shm_generation[SHM_MAX];
static void ipc_msg_sem_reset(void);

/**
 * shm_maybe_free() - 在 IPC_RMID 后等待最后一个附着者离开再释放页帧。
 * @s: 输入输出；有效共享段槽位，不可为 NULL。
 * Context: shmdt/shmctl 路径；可释放页帧；调用者须串行化段状态与附着计数。
 */
static void shm_maybe_free(struct shm_segment *s) {
    if (!s->used || !s->marked_rmid || s->attaches) return;
    phys_to_page(s->pages[0])->flags &= ~PG_SHM_HEAD;
    for (unsigned i = 0; i < s->npages; i++) if (s->pages[i]) frame_release(s->pages[i]);
    kmemset(s, 0, sizeof(*s));
}

/* Count an attachment at the head PTE, also on fork, exec and exit.
 * The page table retains its reference while the segment owner is dropped. */
void shm_mapping_changed(void *page, int attached) {
    for (unsigned i = 0; i < SHM_MAX; ++i) {
        struct shm_segment *s = shm_segments + i;
        if (!s->used || s->pages[0] != page) continue;
        if (current) s->lpid = current->tgid;
        if (attached) {
            s->attaches++;
            s->atime = realtime_nanoseconds() / 1000000000UL;
        } else {
            if (s->attaches) s->attaches--;
            s->dtime = realtime_nanoseconds() / 1000000000UL;
            shm_maybe_free(s);
        }
        return;
    }
}

/**
 * shm_reset_all() - 释放全部共享内存段并重置 IPC 池。
 *
 * 释放段池持有的页帧引用，并清空消息队列和信号量池。
 * Context: 整体重置路径；调用者必须保证没有任务仍引用这些对象；
 * 可释放页帧，未获取显式 IPC 锁。
 */
void shm_reset_all(void) {
    for (unsigned i = 0; i < SHM_MAX; i++) {
        if (!shm_segments[i].used) continue;
        phys_to_page(shm_segments[i].pages[0])->flags &= ~PG_SHM_HEAD;
        for (unsigned j = 0; j < shm_segments[i].npages; j++)
            if (shm_segments[i].pages[j]) frame_release(shm_segments[i].pages[j]);
        kmemset(&shm_segments[i], 0, sizeof(shm_segments[i]));
    }
    kmemset(shm_generation, 0, sizeof(shm_generation));
    ipc_msg_sem_reset();
}

/**
 * ipc_check_perm() - 按当前任务凭据检查 IPC 对象权限位。
 * @obj_uid: 输入只读；对象所有者用户 ID。
 * @obj_gid: 输入只读；对象所有者组 ID。
 * @cuid: 创建者用户 ID，IPC_SET 不改变此字段。
 * @cgid: 创建者组 ID。
 * @obj_mode: 输入只读；对象的 Unix 权限位掩码。
 * @req_flags: 输入只读；调用者要求的读写权限位掩码。
 * Context: IPC 系统调用；不可休眠；调用者须保持当前任务凭据稳定。
 * Return: 允许返回 0；权限不足返回 -EACCES。
 */
static int ipc_check_perm(uint32_t obj_uid, uint32_t obj_gid, uint32_t cuid, uint32_t cgid,
                          uint16_t obj_mode, unsigned req_flags) {
    if (current->euid == 0) return 0;
    unsigned req = req_flags & 0666U;
    if (!req) return 0;
    int group = current->egid == obj_gid || current->egid == cgid;
    if (!group) group = supplementary_member(obj_gid) || supplementary_member(cgid);
    unsigned shift = (current->euid == obj_uid || current->euid == cuid) ? 6U : group ? 3U : 0U;
    unsigned granted = (obj_mode >> shift) & 7U;
    unsigned need = 0;
    if (req & 0444U) need |= 4U;
    if (req & 0222U) need |= 2U;
    return (granted & need) == need ? 0 : -EACCES;
}
#define IPC_PERM(obj, mask) ipc_check_perm((obj)->uid, (obj)->gid, (obj)->cuid, (obj)->cgid, (obj)->mode, (mask))

/**
 * sys_shmget() - 创建或查找指定键的共享内存段。
 * @key: 输入参数，IPC 键；0 表示总是新建。
 * @size: 输入参数，申请字节数；新段不得为 0，最多 SHM_MAX_PAGES 页。
 * @flags: 输入参数，创建、排他及权限位掩码。
 *
 * 新段预先分配全部页；失败时撤销已取得的页引用。
 * Context: 当前任务的系统调用上下文；可分配页帧；未获取显式 IPC 锁。
 * Return: 成功返回非负 shmid；查找、权限、容量或分配失败返回负 errno。
 */
int64_t sys_shmget(int key, size_t size, int flags) {
    if (key != 0) {
        for (unsigned i = 0; i < SHM_MAX; i++) {
            if (!shm_segments[i].used || shm_segments[i].key != key) continue;
            if ((flags & 01000) && (flags & 02000)) return -17; /* IPC_CREAT|IPC_EXCL */
            if (size > shm_segments[i].size) return -22;
            int perm = IPC_PERM(&shm_segments[i], (unsigned)flags);
            if (perm) return perm;
            return shm_segments[i].id;
        }
        if (!(flags & 01000)) return -2; /* ENOENT */
    }
    if ((flags & 04000) || !size || size > shmmax) return -EINVAL; /* no SHM_HUGETLB */
    size_t npages = (size + HAL_PAGE_SIZE - 1) / HAL_PAGE_SIZE;
    struct shm_segment *s = 0;
    for (unsigned n = 0; n < SHM_MAX; ++n) {
        unsigned i = (shm_cursor + n) % SHM_MAX;
        if (!shm_segments[i].used) { s = &shm_segments[i]; break; }
    }
    if (!s) return -28; /* ENOSPC */
    kmemset(s, 0, sizeof(*s));
    for (unsigned i = 0; i < npages; i++) {
        s->pages[i] = frame_alloc();
        if (!s->pages[i]) {
            for (unsigned j = 0; j < i; j++) frame_release(s->pages[j]);
            return -12;
        }
    }
    s->used = 1;
    unsigned slot = (unsigned)(s - shm_segments);
    shm_cursor = (slot + 1U) % SHM_MAX;
    s->id = (int)((shm_generation[slot]++ * SHM_MAX + slot) & 0x7fffffffU);
    s->ctime = realtime_nanoseconds() / 1000000000UL;
    s->cpid = current->tgid;
    phys_to_page(s->pages[0])->flags |= PG_SHM_HEAD;
    s->key = key;
    s->uid = s->cuid = current->euid;
    s->gid = s->cgid = current->egid;
    s->mode = (uint16_t)(flags & 0777U);
    s->size = size;
    s->npages = (unsigned)npages;
    return s->id;
}

/**
 * sys_shmat() - 将共享内存段映射到当前进程地址空间（shared=1 匿名 VMA）。
 * @shmid: 输入只读；sys_shmget() 返回的段标识。
 * @shmaddr: 输入只读；非零时要求精确地址，SHM_RND 允许向下对齐。
 * @flags: 输入只读；SHM_RDONLY(010000) 时映射为只读，否则读写。
 *
 * Context: 系统调用上下文；映射可能分配页表；调用者必须串行化当前地址空间访问。
 * Return: 成功返回映射起始虚拟地址；失败返回负 errno（-EINVAL/-ENOMEM）。
 */
int64_t sys_shmat(int shmid, uint64_t shmaddr, int flags) {
    if (shmaddr & (HAL_PAGE_SIZE - 1)) {
        if (!(flags & 020000)) return -EINVAL; /* SHM_RND */
        shmaddr &= ~(HAL_PAGE_SIZE - 1);
        if (!shmaddr) return -EINVAL;
    }
    if (flags & 040000) return shmaddr ? -EOPNOTSUPP : -EINVAL; /* SHM_REMAP */
    if (flags & 0100000) return -EOPNOTSUPP; /* SHM_EXEC */
    struct shm_segment *s = 0;
    for (unsigned i = 0; i < SHM_MAX; i++)
        if (shm_segments[i].used && shm_segments[i].id == shmid) { s = &shm_segments[i]; break; }
    if (!s) return -22;
    if (IPC_PERM(s, (flags & 010000) ? 0444 : 0666)) return -EACCES;
    uint64_t prot = (flags & 010000) ? MM_READ : (MM_READ | MM_WRITE); /* SHM_RDONLY */
    uint64_t addr = shmaddr;
    int r = mm_map_shm(current->mm, s->pages, s->npages, prot, &addr);
    if (r) return r;
    return (int64_t)addr;
}

/**
 * sys_shmdt() - 解除当前进程地址空间中起始于 shmaddr 的共享内存映射。
 * @shmaddr: 输入只读；页对齐的共享内存映射起始虚拟地址。
 *
 * Context: 系统调用上下文；解除映射可能释放页表；调用者必须串行化当前地址空间访问。
 * Return: 成功返回 0；地址未对齐或未匹配共享 VMA 返回 -EINVAL。
 */
int64_t sys_shmdt(uint64_t shmaddr) {
    if (!shmaddr || (shmaddr & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    for (unsigned i = 0; i < current->mm->vma_count; i++) {
        const struct vma *v = &current->mm->vmas[i];
        if (v->start == shmaddr && v->kind == VMA_ANON && v->shared) {
            void *first_page = mm_lookup_user(current->mm, shmaddr);
            struct page *p = first_page ? phys_to_page(first_page) : NULL;
            if (!p || !(p->flags & PG_SHM_HEAD)) return -EINVAL;
            return mm_unmap(current->mm, shmaddr, v->end - v->start);
        }
    }
    return -EINVAL;
}

/**
 * sys_shmctl() - 查询、修改或删除共享内存段。
 * @shmid: 输入只读；目标共享内存段标识。
 * @cmd: 输入只读；控制命令编号。
 * @buf: 输入输出参数，可为 0；统计或设置信息时指向用户空间结构。
 *
 * Context: 系统调用上下文；可能复制用户数据或释放页帧；未获取显式 IPC 锁。
 * Return: IPC_INFO 和 SHM_INFO 返回池上界；其他成功返回 0；
 * 权限、命令、标识或用户地址错误返回负 errno。
 */
int64_t sys_shmctl(int shmid, int cmd, uint64_t buf) {
    cmd &= ~0x100; /* 去除 IPC_64 标志 */
    int high = 0;
    for (unsigned i = 0; i < SHM_MAX; i++) if (shm_segments[i].used) high = (int)i;
    if (cmd == 3) { /* IPC_INFO */
        if (!buf) return -EFAULT;
        uint64_t info[9] = { shmmax, 1, SHM_MAX, SHM_MAX, SHM_MAX * SHM_MAX_PAGES };
        if (copy_user_out(buf, info, sizeof(info))) return -EFAULT;
        return high;
    }
    if (cmd == 14) { /* SHM_INFO */
        if (!buf) return -EFAULT;
        uint64_t info[6] = {0, 0, 0, 0, 0, 0};
        for (unsigned i = 0; i < SHM_MAX; i++) {
            if (!shm_segments[i].used) continue;
            info[0]++;
            info[1] += shm_segments[i].npages;
            info[2] += shm_segments[i].npages;
        }
        if (copy_user_out(buf, info, sizeof(info))) return -EFAULT;
        return high;
    }
    struct shm_segment *s = 0;
    int by_index = cmd == 13 || cmd == 15; /* SHM_STAT, SHM_STAT_ANY */
    for (unsigned i = 0; i < SHM_MAX; i++) {
        if (!shm_segments[i].used) continue;
        if ((by_index ? (int)i : shm_segments[i].id) == shmid) { s = &shm_segments[i]; break; }
    }
    if (!s) return -EINVAL;
    if (cmd == 0) { /* IPC_RMID */
        if (current->euid != 0 && current->euid != s->uid && current->euid != s->cuid) return -EPERM;
        s->marked_rmid = 1;
        s->key = 0;
        shm_maybe_free(s);
        return 0;
    }
    if (cmd == 11) { /* SHM_LOCK */
        if (current->euid != 0) return -EPERM;
        s->locked = 1;
        return 0;
    }
    if (cmd == 12) { /* SHM_UNLOCK */
        if (current->euid != 0) return -EPERM;
        s->locked = 0;
        return 0;
    }
    if (cmd == 2 || by_index) { /* IPC_STAT, SHM_STAT, SHM_STAT_ANY */
        if (cmd != 15 && IPC_PERM(s, 0444)) return -EACCES;
        if (!buf) return -EFAULT;
        uint8_t ds[112];
        kmemset(ds, 0, sizeof(ds));
        *(int32_t *)(ds + 0) = s->key;
        *(uint32_t *)(ds + 4) = s->uid;
        *(uint32_t *)(ds + 8) = s->gid;
        *(uint32_t *)(ds + 12) = s->cuid;
        *(uint32_t *)(ds + 16) = s->cgid;
        *(uint32_t *)(ds + 20) = s->mode | (s->locked ? 02000U : 0U) | (s->marked_rmid ? 01000U : 0U);
        *(uint64_t *)(ds + 48) = s->size;
        *(uint64_t *)(ds + 56) = s->atime;
        *(uint64_t *)(ds + 64) = s->dtime;
        *(uint64_t *)(ds + 72) = s->ctime;
        *(uint32_t *)(ds + 80) = s->cpid;
        *(uint32_t *)(ds + 84) = s->lpid;
        *(uint64_t *)(ds + 88) = s->attaches;
        if (copy_user_out(buf, ds, sizeof(ds))) return -EFAULT;
        return by_index ? s->id : 0;
    }
    if (cmd == 1) { /* IPC_SET */
        if (current->euid != 0 && current->euid != s->uid && current->euid != s->cuid) return -EPERM;
        if (!buf) return -EFAULT;
        uint8_t ds[112];
        if (copy_user_in(ds, buf, sizeof(ds))) return -EFAULT;
        s->uid = *(uint32_t *)(ds + 4);
        s->gid = *(uint32_t *)(ds + 8);
        s->mode = (uint16_t)(*(uint32_t *)(ds + 20) & 0777U);
        s->ctime = realtime_nanoseconds() / 1000000000UL;
        return 0;
    }
    return -EINVAL;
}

/* ==================== System V 消息队列（msgget/msgctl/msgsnd/msgrcv） ==================== */
#define MSGQ_MAX 64U
static unsigned msgmni = MSGQ_MAX;
#define MSG_MAX_PER_Q 32U
#define MSG_MAX_BYTES 2048U

/**
 * struct msg_item - 消息队列中的一个消息。
 * @mtype: 正整数消息类型，用于类型筛选。
 * @size: 正文字节数，最多 MSG_MAX_BYTES。
 * @data: 正文页帧；空消息为 NULL，由队列持有并释放。
 */
struct msg_item {
    int64_t mtype;
    uint16_t size;
    uint8_t *data;
};
/**
 * struct msg_queue - 固定池中的 System V 消息队列。
 * @used: 槽位占用标志。
 * @id: 非负队列标识。
 * @key: IPC 键；0 表示私有队列。
 * @mode: 访问权限位掩码。
 * @uid: 所有者用户 ID。
 * @gid: 所有者组 ID。
 * @lspid: 最近发送者的进程 ID。
 * @lrpid: 最近接收者的进程 ID。
 * @qbytes: 正文容量上限，单位为字节。
 * @cbytes: 当前正文总量，单位为字节。
 * @stime: 最近发送时间，单位为 Unix 秒。
 * @rtime: 最近接收时间，单位为 Unix 秒。
 * @ctime: 最近状态变更时间，单位为 Unix 秒。
 * @count: 当前消息数，最多 MSG_MAX_PER_Q。
 * @items: 前 @count 项有效；正文页由队列持有。
 *
 * 静态池持有本对象；调用者必须串行化队列修改。
 */
struct msg_queue {
    int used, id, key;
    uint16_t mode;
    uint32_t uid, gid, cuid, cgid, lspid, lrpid;
    uint64_t qbytes, cbytes, stime, rtime, ctime;
    unsigned count;
    struct msg_item items[MSG_MAX_PER_Q];
};
static struct msg_queue msg_queues[MSGQ_MAX];
static unsigned msg_generation[MSGQ_MAX];

/* ==================== System V 信号量（semget/semctl/semop/semtimedop） ==================== */
#define SEMSET_MAX 16U
#define SEM_PER_SET 32U

/**
 * struct sem_set - 固定池中的 System V 信号量集合。
 * @used: 槽位占用标志。
 * @id: 非负集合标识。
 * @key: IPC 键；0 表示私有集合。
 * @mode: 访问权限位掩码。
 * @uid: 所有者用户 ID。
 * @gid: 所有者组 ID。
 * @nsems: 有效信号量数，最多 SEM_PER_SET。
 * @vals: 前 @nsems 项的非负计数。
 * @pids: 前 @nsems 项最近操作进程 ID。
 * @otime: 最近操作时间，单位为 Unix 秒。
 * @ctime: 最近状态变更时间，单位为 Unix 秒。
 *
 * 静态池持有本对象；调用者必须串行化状态修改。
 */
struct sem_set {
    int used, id, key;
    uint16_t mode;
    uint32_t uid, gid, cuid, cgid;
    unsigned nsems;
    int32_t vals[SEM_PER_SET];
    uint32_t pids[SEM_PER_SET];
    uint64_t otime, ctime;
};
static struct sem_set sem_sets[SEMSET_MAX];
static unsigned sem_generation[SEMSET_MAX];

/* Each undo list has at least one live task, including shared CLONE_SYSVSEM lists. */
struct sem_undo {
    unsigned refs;
    int16_t adj[SEMSET_MAX][SEM_PER_SET];
};
static struct sem_undo undo_pool[TASK_MAX];

/* A line has at most 16 fields. Emit only the slice requested by read(2)
 * so a full segment table cannot overflow the shared proc buffer. */
static size_t ipc_row(char *buf, size_t space, uint64_t *skip, const uint64_t *v, unsigned n, int table) {
    char row[16 * 22], *p = row;
    for (unsigned i = 0; i < n; i++) {
        uint64_t x = v[i];
        unsigned base = (table && i == 2) ? 8 : 10;
        if (table && !i && (int32_t)x < 0) { *p++ = '-'; x = -(int64_t)(int32_t)x; }
        char digits[20];
        unsigned len = 0;
        do { digits[len++] = (char)('0' + x % base); x /= base; } while (x);
        while (len) *p++ = digits[--len];
        *p++ = i + 1 == n ? '\n' : ' ';
    }
    size_t size = (size_t)(p - row);
    if (*skip >= size) { *skip -= size; return 0; }
    size -= *skip;
    if (size > space) size = space;
    kmemcpy(buf, row + *skip, size);
    *skip = 0;
    return size;
}

enum ipc_entry {
    IPC_MSG, IPC_SEM, IPC_SHM, IPC_SEM_LIMITS, IPC_SHMMAX, IPC_SHMMNI,
    IPC_SHMALL, IPC_MSGMNI, IPC_MQ_QUEUES, IPC_MQ_MSG, IPC_MQ_SIZE
};
static const char *const ipc_paths[] = {
    "/proc/sysvipc/msg", "/proc/sysvipc/sem", "/proc/sysvipc/shm",
    "/proc/sys/kernel/sem", "/proc/sys/kernel/shmmax", "/proc/sys/kernel/shmmni",
    "/proc/sys/kernel/shmall", "/proc/sys/kernel/msgmni",
    "/proc/sys/fs/mqueue/queues_max", "/proc/sys/fs/mqueue/msg_max",
    "/proc/sys/fs/mqueue/msgsize_max"
};

int ipc_proc_entry(const char *path) {
    for (unsigned i = 0; i < sizeof(ipc_paths) / sizeof(*ipc_paths); ++i)
        if (!kstrcmp(path, ipc_paths[i])) return (int)i;
    return -1;
}

int ipc_proc_writable(const char *path) {
    int e = ipc_proc_entry(path);
    return e == IPC_SHMMAX || e == IPC_MSGMNI ||
           e == IPC_MQ_QUEUES || e == IPC_MQ_MSG || e == IPC_MQ_SIZE;
}

int ipc_proc_set(const char *path, uint64_t value) {
    switch (ipc_proc_entry(path)) {
    case IPC_SHMMAX:
        if (value > SHM_MAX_PAGES * HAL_PAGE_SIZE) return -EINVAL;
        shmmax = value;
        break;
    case IPC_MSGMNI:
        if (value > MSGQ_MAX) return -EINVAL;
        msgmni = (unsigned)value;
        break;
    case IPC_MQ_QUEUES:
        if (value > MQ_MAX_QUEUES) return -EINVAL;
        mq_queues_max = (unsigned)value;
        break;
    case IPC_MQ_MSG:
        if (!value || value > MQ_MAX_MSGS) return -EINVAL;
        mq_msg_max = (unsigned)value;
        break;
    case IPC_MQ_SIZE:
        if (value < 128 || value > MQ_MAX_BYTES) return -EINVAL;
        mq_msgsize_max = (unsigned)value;
        break;
    default:
        return -EACCES;
    }
    return 0;
}

size_t ipc_proc_read(const char *path, uint64_t off, char *out, size_t cap) {
    int e = ipc_proc_entry(path);
    if (e < 0) return 0;
    if (e >= IPC_SEM_LIMITS) {
        const uint64_t limits[] = {SEM_PER_SET, SEM_PER_SET * SEMSET_MAX, SEM_MAX_OPS, SEMSET_MAX,
                                   shmmax, SHM_MAX, SHM_MAX_PAGES * SHM_MAX, msgmni,
                                   mq_queues_max, mq_msg_max, mq_msgsize_max};
        return e == IPC_SEM_LIMITS ? ipc_row(out, cap, &off, limits, 4, 0) :
            ipc_row(out, cap, &off, limits + 4 + (e - IPC_SHMMAX), 1, 0);
    }
    static const char *const headers[] = {
        "key msqid perms cbytes qnum lspid lrpid uid gid cuid cgid stime rtime ctime\n",
        "key semid perms nsems uid gid cuid cgid otime ctime\n",
        "key shmid perms size cpid lpid nattch uid gid cuid cgid atime dtime ctime rss swap\n"
    };
    size_t done = 0, h = kstrlen(headers[e]);
    if (off < h) {
        done = h - off < cap ? h - off : cap;
        kmemcpy(out, headers[e] + off, done);
        off = 0;
    } else off -= h;
    if (e == IPC_MSG) {
        for (unsigned i = 0; i < MSGQ_MAX && done < cap; ++i) {
            struct msg_queue *q = msg_queues + i;
            if (!q->used) continue;
            uint64_t row[] = {q->key, q->id, q->mode, q->cbytes, q->count, q->lspid, q->lrpid, q->uid,
                              q->gid, q->cuid, q->cgid, q->stime, q->rtime, q->ctime};
            done += ipc_row(out + done, cap - done, &off, row, 14, 1);
        }
    } else if (e == IPC_SEM) {
        for (unsigned i = 0; i < SEMSET_MAX && done < cap; ++i) {
            struct sem_set *s = sem_sets + i;
            if (!s->used) continue;
            uint64_t row[] = {s->key, s->id, s->mode, s->nsems, s->uid, s->gid,
                              s->cuid, s->cgid, s->otime, s->ctime};
            done += ipc_row(out + done, cap - done, &off, row, 10, 1);
        }
    } else {
        for (unsigned i = 0; i < SHM_MAX && done < cap; ++i) {
            struct shm_segment *s = shm_segments + i;
            if (!s->used) continue;
            uint64_t row[] = {s->key, s->id, s->mode | (s->locked ? 02000U : 0U) | (s->marked_rmid ? 01000U : 0U),
                              s->size, s->cpid, s->lpid, s->attaches, s->uid, s->gid, s->cuid, s->cgid,
                              s->atime, s->dtime, s->ctime, s->npages * HAL_PAGE_SIZE, 0};
            done += ipc_row(out + done, cap - done, &off, row, 16, 1);
        }
    }
    return done;
}

/**
 * ipc_msg_sem_reset() - 释放消息数据页并清空消息队列及信号量池。
 * Context: IPC 会话重置路径；可释放页帧；调用者须保证无并发任务引用这些对象。
 */
static void ipc_msg_sem_reset(void) {
    for (unsigned i = 0; i < MSGQ_MAX; i++) {
        if (!msg_queues[i].used) continue;
        for (unsigned j = 0; j < msg_queues[i].count; j++)
            if (msg_queues[i].items[j].data) frame_release(msg_queues[i].items[j].data);
        kmemset(&msg_queues[i], 0, sizeof(msg_queues[i]));
    }
    shm_cursor = msg_cursor = sem_cursor = 0;
    kmemset(msg_generation, 0, sizeof(msg_generation));
    kmemset(sem_sets, 0, sizeof(sem_sets));
    kmemset(sem_generation, 0, sizeof(sem_generation));
    kmemset(undo_pool, 0, sizeof(undo_pool));
}

/**
 * sys_msgget() - 查找或创建 System V 消息队列。
 * @key: 输入参数，IPC 键；0 表示私有队列。
 * @flags: 输入参数，IPC_CREAT、IPC_EXCL 及权限位。
 * Context: 系统调用上下文；访问固定池；未获取显式 IPC 锁。
 * Return: 成功返回队列 ID；不存在、冲突、权限不足或池满返回负 errno。
 */
int64_t sys_msgget(int key, unsigned flags) {
    int create = !!(flags & 01000U);
    int excl = !!(flags & 02000U);
    if (key != 0) {
        for (unsigned i = 0; i < MSGQ_MAX; i++) {
            if (msg_queues[i].used && msg_queues[i].key == key) {
                if (create && excl) return -EEXIST;
                int perm = IPC_PERM(&msg_queues[i], flags);
                if (perm) return perm;
                return msg_queues[i].id;
            }
        }
        if (!create) return -ENOENT;
    }
    unsigned used = 0;
    for (unsigned i = 0; i < MSGQ_MAX; ++i) used += msg_queues[i].used;
    if (used >= msgmni) return -ENOSPC;
    for (unsigned n = 0; n < MSGQ_MAX; ++n) {
        unsigned i = (msg_cursor + n) % MSGQ_MAX;
        if (!msg_queues[i].used) {
            msg_cursor = (i + 1U) % MSGQ_MAX;
            struct msg_queue *q = &msg_queues[i];
            kmemset(q, 0, sizeof(*q));
            q->used = 1;
            q->id = (int)((msg_generation[i]++ * MSGQ_MAX + i) & 0x7fffffffU);
            q->key = key;
            q->mode = (uint16_t)(flags & 0777U);
            q->uid = q->cuid = current->euid;
            q->gid = q->cgid = current->egid;
            q->qbytes = 16384;
            q->ctime = realtime_nanoseconds() / 1000000000UL;
            return q->id;
        }
    }
    return -ENOSPC;
}

/* Serialized with the scheduler. A blocked call retries the original ecall
 * only on a queue change. IPC_RMID and caught signals finish it directly. */
static int64_t msg_wait(int id, int sending) {
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    current->wait.msg.id = id;
    current->wait.msg.sending = sending;
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    task_sleep(current, WAIT_SYSV_MSG, 0);
    return (int64_t)hal_tf_syscall_arg(current->frame, 0);
}

static void msg_wake(int id, int sending) {
    for (unsigned i = 0; i < task_high_water; ++i) {
        struct task *t = task_at(i);
        if (t->state != TASK_SLEEPING || t->wait_reason != WAIT_SYSV_MSG ||
            t->wait.msg.id != id) continue;
        if (sending < 0) {
            hal_tf_advance_syscall_pc(t->frame);
            hal_tf_set_ret(t->frame, (uint64_t)-EIDRM);
        } else if (t->wait.msg.sending != sending) continue;
        task_wake(t);
    }
}

static struct msg_queue *msgq_find(int msqid) {
    for (unsigned i = 0; i < MSGQ_MAX; i++)
        if (msg_queues[i].used && msg_queues[i].id == msqid) return &msg_queues[i];
    return NULL;
}

/**
 * sys_msgctl() - 查询、修改或删除消息队列。
 * @msqid: 输入参数，目标队列 ID；全局信息命令可忽略。
 * @cmd: 输入参数，控制命令编号，可带 IPC_64 位。
 * @buf_addr: 输入输出参数，用户态控制结构地址；依命令可为 0。
 * Context: 系统调用上下文；可访问用户内存并释放消息页；未获取显式 IPC 锁。
 * Return: 查询信息返回最高槽位索引，其他成功返回 0；
 * 无效命令、权限、地址或队列返回负 errno。
 */
int64_t sys_msgctl(int msqid, int cmd, uint64_t buf_addr) {
    cmd &= ~0x100; /* 去除 IPC_64 标志 */
    if (cmd == 3 || cmd == 12) { /* IPC_INFO / MSG_INFO */
        if (!buf_addr) return -EFAULT;
        int32_t info[8] = {16384, 16, MSG_MAX_BYTES, 16384, (int32_t)msgmni, 16, 16, 16};
        if (cmd == 12) {
            int32_t used = 0, msgs = 0, bytes = 0;
            for (unsigned i = 0; i < MSGQ_MAX; i++) {
                if (!msg_queues[i].used) continue;
                used++;
                msgs += (int32_t)msg_queues[i].count;
                bytes += (int32_t)msg_queues[i].cbytes;
            }
            info[0] = used; info[1] = msgs; info[6] = bytes;
        }
        if (copy_user_out(buf_addr, info, sizeof(info))) return -EFAULT;
        int max_idx = 0;
        for (unsigned i = 0; i < MSGQ_MAX; i++) if (msg_queues[i].used) max_idx = (int)i;
        return max_idx;
    }
    int by_index = cmd == 11 || cmd == 13;
    struct msg_queue *q = by_index ?
        ((unsigned)msqid < MSGQ_MAX ? &msg_queues[msqid] : NULL) : msgq_find(msqid);
    if (!q || !q->used) return -EINVAL;
    if ((cmd == 0 || cmd == 1) && current->euid && current->euid != q->uid &&
        current->euid != q->cuid) return -EPERM;
    if (cmd == 0) { /* IPC_RMID */
        msg_wake(q->id, -1);
        for (unsigned j = 0; j < q->count; j++)
            if (q->items[j].data) frame_release(q->items[j].data);
        kmemset(q, 0, sizeof(*q));
        return 0;
    }
    if (cmd == 2 || by_index) { /* IPC_STAT / MSG_STAT / MSG_STAT_ANY */
        if (cmd != 13 && IPC_PERM(q, 0444)) return -EACCES;
        if (!buf_addr) return -EFAULT;
        uint8_t ds[120];
        kmemset(ds, 0, sizeof(ds));
        *(int32_t *)(ds + 0) = q->key;
        *(uint32_t *)(ds + 4) = q->uid;
        *(uint32_t *)(ds + 8) = q->gid;
        *(uint32_t *)(ds + 12) = q->cuid;
        *(uint32_t *)(ds + 16) = q->cgid;
        *(uint32_t *)(ds + 20) = q->mode;
        *(uint64_t *)(ds + 48) = q->stime;
        *(uint64_t *)(ds + 56) = q->rtime;
        *(uint64_t *)(ds + 64) = q->ctime;
        *(uint64_t *)(ds + 72) = q->cbytes;
        *(uint64_t *)(ds + 80) = q->count;
        *(uint64_t *)(ds + 88) = q->qbytes;
        *(uint32_t *)(ds + 96) = q->lspid;
        *(uint32_t *)(ds + 100) = q->lrpid;
        if (copy_user_out(buf_addr, ds, sizeof(ds))) return -EFAULT;
        return by_index ? q->id : 0;
    }
    if (cmd == 1) { /* IPC_SET */
        if (!buf_addr) return -EFAULT;
        uint8_t ds[120];
        if (copy_user_in(ds, buf_addr, sizeof(ds))) return -EFAULT;
        uint64_t qb = *(uint64_t *)(ds + 88);
        if (qb > 16384 && current->euid != 0) return -EPERM;
        q->uid = *(uint32_t *)(ds + 4);
        q->gid = *(uint32_t *)(ds + 8);
        q->mode = (uint16_t)(*(uint32_t *)(ds + 20) & 0777U);
        q->qbytes = qb;
        msg_wake(q->id, 1);
        msg_wake(q->id, 0);
        q->ctime = realtime_nanoseconds() / 1000000000UL;
        return 0;
    }
    return -EINVAL;
}

/**
 * sys_msgsnd() - 向 System V 队列加入一条消息。
 * @msqid: 输入参数，目标队列 ID。
 * @msgp_addr: 输入参数，用户态消息类型及正文地址；不得为 NULL。
 * @msgsz: 输入参数，正文字节数，最多 MSG_MAX_BYTES。
 * @flags: IPC_NOWAIT 时队列满返回 -EAGAIN，否则阻塞到有空间、信号或删除。
 * Context: 系统调用上下文；可分配页并访问用户内存；未获取显式 IPC 锁。
 * Return: 成功返回 0；容量、地址、分配或参数错误返回负 errno。
 */
int64_t sys_msgsnd(int msqid, uint64_t msgp_addr, uint64_t msgsz, unsigned flags) {
    struct msg_queue *q = msgq_find(msqid);
    if (!q) return -EINVAL;
    if (msgsz > MSG_MAX_BYTES) return -EINVAL;
    int64_t mtype = 0;
    if (copy_user_in(&mtype, msgp_addr, sizeof(mtype))) return -EFAULT;
    if (mtype <= 0) return -EINVAL;
    if (IPC_PERM(q, 0222)) return -EACCES;
    if (q->count >= MSG_MAX_PER_Q || q->count >= q->qbytes || q->cbytes + msgsz > q->qbytes)
        return (flags & 04000U) ? -EAGAIN : msg_wait(msqid, 1);
    uint8_t *buf = NULL;
    if (msgsz) {
        buf = frame_alloc();
        if (!buf) return -ENOMEM;
        if (copy_user_in(buf, msgp_addr + sizeof(int64_t), (size_t)msgsz)) {
            frame_release(buf);
            return -EFAULT;
        }
    }
    q->items[q->count++] = (struct msg_item){ .mtype = mtype, .size = (uint16_t)msgsz, .data = buf };
    q->cbytes += msgsz;
    q->lspid = current->tgid;
    q->stime = realtime_nanoseconds() / 1000000000UL;
    msg_wake(msqid, 0);
    return 0;
}

/**
 * sys_msgrcv() - 按类型筛选并取出一条 System V 消息。
 * @msqid: 输入参数，目标队列 ID。
 * @msgp_addr: 输出参数，用户态类型及正文缓冲区；不得为 NULL。
 * @msgsz: 输入参数，正文缓冲区字节数。
 * @msgtyp: 输入参数，0 取首条，正值匹配类型，负值取限定范围内最小类型。
 * @flags: 输入参数，支持 IPC_NOWAIT、MSG_EXCEPT、MSG_COPY 和 MSG_NOERROR。
 * Context: 系统调用上下文；访问用户内存并释放消息页；未获取显式 IPC 锁。
 * Return: 成功返回正文实际字节数；无消息、空间不足或地址无效返回负 errno。
 */
int64_t sys_msgrcv(int msqid, uint64_t msgp_addr, uint64_t msgsz, int64_t msgtyp, unsigned flags) {
    struct msg_queue *q = msgq_find(msqid);
    if (!q) return -EINVAL;
    if (msgsz > INT64_MAX) return -EINVAL;
    int pick = -1;
    int peek = !!(flags & 040000U); /* MSG_COPY */
    if (peek && ((flags & 020000U) || !(flags & 04000U))) return -EINVAL;
    if (IPC_PERM(q, 0444)) return -EACCES;
    if (peek) {
        if ((uint64_t)msgtyp < q->count) pick = (int)msgtyp;
    } else if (msgtyp == 0) {
        if (q->count) pick = 0;
    } else if (msgtyp > 0) {
        int except = !!(flags & 020000U); /* MSG_EXCEPT */
        for (unsigned i = 0; i < q->count; i++) {
            if (except ? (q->items[i].mtype != msgtyp) : (q->items[i].mtype == msgtyp)) {
                pick = (int)i;
                break;
            }
        }
    } else {
        int64_t lim = msgtyp == INT64_MIN ? INT64_MAX : -msgtyp;
        int64_t best = INT64_MAX;
        for (unsigned i = 0; i < q->count; i++) {
            if (q->items[i].mtype <= lim && (pick < 0 || q->items[i].mtype < best)) {
                best = q->items[i].mtype;
                pick = (int)i;
            }
        }
    }
    if (pick < 0) return (flags & 04000U) ? -ENOMSG : msg_wait(msqid, 0);
    struct msg_item it = q->items[pick];
    if (it.size > msgsz && !(flags & 010000U)) return -E2BIG; /* MSG_NOERROR */
    size_t copy_n = it.size > msgsz ? (size_t)msgsz : (size_t)it.size;
    if (copy_user_out(msgp_addr, &it.mtype, sizeof(it.mtype)) ||
        (copy_n && copy_user_out(msgp_addr + sizeof(int64_t), it.data, copy_n)))
        return -EFAULT;
    if (peek) return (int64_t)copy_n;
    if (it.data) frame_release(it.data);
    q->cbytes -= it.size;
    for (unsigned j = (unsigned)pick + 1; j < q->count; j++) q->items[j - 1] = q->items[j];
    q->count--;
    q->lrpid = current->tgid;
    q->rtime = realtime_nanoseconds() / 1000000000UL;
    msg_wake(msqid, 1);
    return (int64_t)copy_n;
}

/**
 * sys_semget() - 查找或建立 System V 信号量集合。
 * @key: 输入参数，IPC 键；0 表示私有集合。
 * @nsems: 输入参数，新集合的信号量数，范围 1 至 SEM_PER_SET；
 * 查找已有集合时可为 0。
 * @flags: 输入参数，IPC_CREAT、IPC_EXCL 及权限位。
 * Context: 系统调用上下文；访问固定池；未获取显式 IPC 锁。
 * Return: 成功返回集合 ID；不存在、冲突、容量或参数错误返回负 errno。
 */
int64_t sys_semget(int key, int nsems, unsigned flags) {
    if (nsems < 0 || (unsigned)nsems > SEM_PER_SET) return -EINVAL;
    int create = !!(flags & 01000U);
    int excl = !!(flags & 02000U);
    if (key != 0) {
        for (unsigned i = 0; i < SEMSET_MAX; i++) {
            if (sem_sets[i].used && sem_sets[i].key == key) {
                if (create && excl) return -EEXIST;
                if (nsems && (unsigned)nsems > sem_sets[i].nsems) return -EINVAL;
                if (IPC_PERM(&sem_sets[i], flags)) return -EACCES;
                return sem_sets[i].id;
            }
        }
        if (!create) return -ENOENT;
    }
    if (nsems <= 0) return -EINVAL;
    for (unsigned n = 0; n < SEMSET_MAX; ++n) {
        unsigned i = (sem_cursor + n) % SEMSET_MAX;
        if (!sem_sets[i].used) {
            sem_cursor = (i + 1U) % SEMSET_MAX;
            struct sem_set *s = &sem_sets[i];
            kmemset(s, 0, sizeof(*s));
            s->used = 1;
            s->id = (int)((sem_generation[i]++ * SEMSET_MAX + i) & 0x7fffffffU);
            s->key = key;
            s->nsems = (unsigned)nsems;
            s->mode = (uint16_t)(flags & 0777U);
            s->uid = s->cuid = current->euid;
            s->gid = s->cgid = current->egid;
            s->ctime = realtime_nanoseconds() / 1000000000UL;
            return s->id;
        }
    }
    return -ENOSPC;
}

static struct sem_set *semset_find(int semid) {
    for (unsigned i = 0; i < SEMSET_MAX; i++)
        if (sem_sets[i].used && sem_sets[i].id == semid) return &sem_sets[i];
    return NULL;
}

static struct sem_undo *sem_get_undo(struct task *t) {
    if (t->sem_undo) return t->sem_undo;
    for (unsigned i = 0; i < TASK_MAX; i++) {
        struct sem_undo *u = undo_pool + i;
        if (u->refs) continue;
        kmemset(u, 0, sizeof(*u));
        u->refs = 1;
        return t->sem_undo = u;
    }
    return NULL;
}

void sem_share_undo(struct task *child) {
    /* A newly allocated child occupies one slot without owning a list yet. */
    child->sem_undo = sem_get_undo(current);
    KASSERT(child->sem_undo);
    child->sem_undo->refs++;
}

static void sem_clear_undo(struct sem_set *s, int num) {
    for (unsigned i = 0; i < TASK_MAX; ++i) {
        if (!undo_pool[i].refs) continue;
        int16_t *adj = undo_pool[i].adj[s - sem_sets];
        if (num < 0) kmemset(adj, 0, SEM_PER_SET * sizeof(*adj));
        else adj[num] = 0;
    }
}

static int sem_waiting(struct task *t, struct sem_set *s) {
    return t->state == TASK_SLEEPING && t->wait_reason == WAIT_SYSV_SEM &&
           t->wait.sem.id == s->id;
}

/* Simulate the complete vector including repeated indices. A positive
 * result indicates a blocking operation, with no change to either array. */
static int sem_try(struct sem_set *s, struct task *t, struct sem_request *r) {
    int32_t values[SEM_PER_SET];
    int16_t delta[SEM_PER_SET];
    int16_t *undo = t->sem_undo ? t->sem_undo->adj[s - sem_sets] : NULL;
    kmemcpy(values, s->vals, sizeof(values));
    if (undo) kmemcpy(delta, undo, sizeof(delta));
    for (unsigned i = 0; i < r->count; i++) {
        const struct sem_op *op = r->ops + i;
        unsigned n = op->num;
        int val = values[n] + op->op;
        if ((!op->op && val) || val < 0) {
            r->blocked = i;
            return (op->flags & 04000U) ? -EAGAIN : 1;
        }
        if (val > 32767) return -ERANGE;
        if (op->flags & 0x1000U) { /* SEM_UNDO */
            if (!undo) return -ENOMEM;
            int adj = delta[n] - op->op;
            if (adj < -32768 || adj > 32767) return -ERANGE;
            delta[n] = (int16_t)adj;
        }
        values[n] = val;
    }
    kmemcpy(s->vals, values, sizeof(values));
    if (undo) kmemcpy(undo, delta, sizeof(delta));
    for (unsigned i = 0; i < r->count; i++) s->pids[r->ops[i].num] = t->tgid;
    s->otime = realtime_nanoseconds() / 1000000000UL;
    return 0;
}

/* Under scheduler serialization, complete eligible waiters before returning
 * to userspace. A later completion can make an earlier set of ops runnable. */
static void sem_notify(struct sem_set *s, int removed) {
    int changed;
    do {
        changed = 0;
        for (unsigned i = 0; i < task_high_water; i++) {
            struct task *t = task_at(i);
            if (!sem_waiting(t, s)) continue;
            int ret = removed ? -EIDRM : sem_try(s, t, &t->wait.sem);
            if (ret > 0) continue;
            hal_tf_set_ret(t->frame, (uint64_t)ret);
            task_wake(t);
            if (!ret) changed = 1;
        }
    } while (changed);
}

void sem_exit(struct task *t) {
    struct sem_undo *u = t->sem_undo;
    t->sem_undo = NULL;
    if (--u->refs) return;
    for (unsigned i = 0; i < SEMSET_MAX; i++) {
        struct sem_set *s = sem_sets + i;
        if (!s->used) continue;
        int changed = 0;
        for (unsigned j = 0; j < s->nsems; j++) {
            if (!u->adj[i][j]) continue;
            int val = s->vals[j] + u->adj[i][j];
            s->vals[j] = val < 0 ? 0 : val > 32767 ? 32767 : val;
            s->pids[j] = t->tgid;
            changed = 1;
        }
        if (changed) {
            s->otime = realtime_nanoseconds() / 1000000000UL;
            sem_notify(s, 0);
        }
    }
}

/**
 * sys_semctl() - 控制集合或指定信号量。
 * @semid: 输入参数，目标集合 ID。
 * @semnum: 输入参数，集合内的信号量索引；集合级命令可忽略。
 * @cmd: 输入参数，IPC_RMID、IPC_STAT、GETVAL、SETVAL 等受支持命令。
 * @arg: 输入输出参数，依命令为整数值或用户态结构地址，可为 0。
 * Context: 系统调用上下文；可访问用户内存；未获取显式 IPC 锁。
 * Return: 成功返回命令规定的值或 0；无效索引、命令或地址返回负 errno。
 */
int64_t sys_semctl(int semid, int semnum, int cmd, uint64_t arg) {
    cmd &= ~0x100;
    if (cmd == 3 || cmd == 19) { /* IPC_INFO / SEM_INFO */
        int32_t info[10] = {SEMSET_MAX * SEM_PER_SET, SEMSET_MAX, SEMSET_MAX * SEM_PER_SET,
            TASK_MAX, SEM_PER_SET, SEM_MAX_OPS, SEMSET_MAX * SEM_PER_SET,
            sizeof(struct sem_undo), 32767, 32767};
        int high = 0, count = 0, total = 0;
        for (unsigned i = 0; i < SEMSET_MAX; ++i) {
            if (!sem_sets[i].used) continue;
            high = (int)i;
            count++;
            total += (int)sem_sets[i].nsems;
        }
        if (cmd == 19) { info[7] = count; info[9] = total; }
        return copy_user_out(arg, info, sizeof(info)) ? -EFAULT : high;
    }
    int by_index = cmd == 18 || cmd == 20;
    struct sem_set *s = by_index ?
        ((unsigned)semid < SEMSET_MAX ? &sem_sets[semid] : NULL) : semset_find(semid);
    if (!s || !s->used) return -EINVAL;
    if (cmd == 0 || cmd == 1) {
        if (current->euid && current->euid != s->uid && current->euid != s->cuid) return -EPERM;
    } else if (cmd == 2 || (cmd >= 11 && cmd <= 18)) {
        unsigned need = (cmd == 16 || cmd == 17) ? 0222 : 0444;
        if (IPC_PERM(s, need)) return -EACCES;
    }
    switch (cmd) {
    case 0: /* IPC_RMID */
        sem_notify(s, 1);
        sem_clear_undo(s, -1);
        kmemset(s, 0, sizeof(*s));
        return 0;
    case 18: /* SEM_STAT */
    case 20: /* SEM_STAT_ANY */
    case 2: /* IPC_STAT */ {
        if (!arg) return -EFAULT;
        uint8_t ds[88];
        kmemset(ds, 0, sizeof(ds));
        *(int32_t *)(ds + 0) = s->key;
        *(uint32_t *)(ds + 4) = s->uid;
        *(uint32_t *)(ds + 8) = s->gid;
        *(uint32_t *)(ds + 12) = s->cuid;
        *(uint32_t *)(ds + 16) = s->cgid;
        *(uint32_t *)(ds + 20) = s->mode;
        *(uint64_t *)(ds + 48) = s->otime;
        *(uint64_t *)(ds + 56) = s->ctime;
        *(uint64_t *)(ds + 64) = s->nsems;
        if (copy_user_out(arg, ds, sizeof(ds))) return -EFAULT;
        return by_index ? s->id : 0;
    }
    case 1: /* IPC_SET */ {
        if (!arg) return -EFAULT;
        uint8_t ds[88];
        if (copy_user_in(ds, arg, sizeof(ds))) return -EFAULT;
        s->uid = *(uint32_t *)(ds + 4);
        s->gid = *(uint32_t *)(ds + 8);
        s->mode = (uint16_t)(*(uint32_t *)(ds + 20) & 0777U);
        s->ctime = realtime_nanoseconds() / 1000000000UL;
        return 0;
    }
    case 11: /* GETPID */
        if (semnum < 0 || (unsigned)semnum >= s->nsems) return -EINVAL;
        return s->pids[semnum];
    case 12: /* GETVAL */
        if (semnum < 0 || (unsigned)semnum >= s->nsems) return -EINVAL;
        return s->vals[semnum];
    case 13: /* GETALL */ {
        if (!arg) return -EFAULT;
        uint16_t out[SEM_PER_SET];
        for (unsigned i = 0; i < s->nsems; i++) out[i] = (uint16_t)s->vals[i];
        return copy_user_out(arg, out, s->nsems * sizeof(uint16_t));
    }
    case 14: /* GETNCNT */
    case 15: { /* GETZCNT */
        if ((unsigned)semnum >= s->nsems) return -EINVAL;
        int n = 0;
        for (unsigned i = 0; i < task_high_water; ++i) {
            struct task *t = task_at(i);
            if (!sem_waiting(t, s)) continue;
            struct sem_op op = t->wait.sem.ops[t->wait.sem.blocked];
            if (op.num == semnum && (op.op == 0) == (cmd == 15)) n++;
        }
        return n;
    }
    case 16: /* SETVAL */ {
        if (semnum < 0 || (unsigned)semnum >= s->nsems) return -EINVAL;
        int val = (int32_t)arg;
        if (val < 0 || val > 32767) return -ERANGE;
        sem_clear_undo(s, semnum);
        s->vals[semnum] = val;
        s->pids[semnum] = current->tgid;
        s->ctime = realtime_nanoseconds() / 1000000000UL;
        sem_notify(s, 0);
        return 0;
    }
    case 17: /* SETALL */ {
        if (!arg) return -EFAULT;
        uint16_t in[SEM_PER_SET];
        if (copy_user_in(in, arg, s->nsems * sizeof(uint16_t))) return -EFAULT;
        for (unsigned i = 0; i < s->nsems; i++)
            if (in[i] > 32767) return -ERANGE;
        sem_clear_undo(s, -1);
        for (unsigned i = 0; i < s->nsems; i++) {
            s->vals[i] = in[i];
            s->pids[i] = current->tgid;
        }
        s->ctime = realtime_nanoseconds() / 1000000000UL;
        sem_notify(s, 0);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

/* A relative timeout is converted exactly once. The blocked task owns
 * the copied operation array until completion, removal, signal or expiry. */
int64_t sys_semtimedop(int semid, uint64_t sops_addr, uint64_t nsops, uint64_t timeout_addr) {
    if (semid < 0 || !nsops) return -EINVAL;
    if (nsops > SEM_MAX_OPS) return -E2BIG;
    struct sem_request req = { .id = semid, .count = (unsigned)nsops };
    if (copy_user_in(req.ops, sops_addr, nsops * sizeof(req.ops[0]))) return -EFAULT;
    uint64_t deadline = 0;
    if (timeout_addr) {
        int64_t ts[2];
        if (copy_user_in(ts, timeout_addr, sizeof(ts))) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
        uint64_t now = read_time_ticks(), hz = hal_timer_freq();
        uint64_t frac = ((uint64_t)ts[1] * hz + 999999999UL) / 1000000000UL;
        deadline = frac > UINT64_MAX - now || (uint64_t)ts[0] > (UINT64_MAX - now - frac) / hz ?
                   UINT64_MAX : now + (uint64_t)ts[0] * hz + frac;
    }
    struct sem_set *s = semset_find(semid);
    if (!s) return -EINVAL;
    unsigned alter = 0, undo = 0;
    for (unsigned i = 0; i < req.count; i++) {
        if (req.ops[i].num >= s->nsems) return -EFBIG;
        if (req.ops[i].op) alter = 1;
        undo |= req.ops[i].flags & 0x1000U;
    }
    if (IPC_PERM(s, alter ? 0222 : 0444)) return -EACCES;
    if (undo && !sem_get_undo(current)) return -ENOMEM;
    int ret = sem_try(s, current, &req);
    if (ret <= 0) {
        if (!ret && alter) sem_notify(s, 0);
        return ret;
    }
    if (timeout_addr && deadline <= read_time_ticks()) return -EAGAIN;
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    current->wait.sem = req;
    task_sleep(current, WAIT_SYSV_SEM, deadline);
    return 0;
}

/* ==================== POSIX 消息队列（mq_open/unlink/timedsend/timedreceive/notify/getsetattr） ==================== */

/**
 * struct mq_msg - POSIX 消息队列中的消息槽位。
 * @prio: 消息优先级，范围为 0 至 32767。
 * @size: 正文字节数，最多 MQ_MAX_BYTES。
 * @pages: 正文页帧，按需分配；队列负责释放。
 */
struct mq_msg {
    uint32_t prio;
    uint32_t size;
    uint8_t *pages[MQ_MSG_PAGES];
};

/**
 * struct posix_mqueue - 固定池中的 POSIX 消息队列。
 * @used: 槽位占用标志。
 * @unlinked: 名字已删除标志；最后一个引用关闭时回收。
 * @refs: 打开描述符引用数。
 * @name: NUL 结尾队列名，最多 255 字节。
 * @uid: 所有者用户 ID。
 * @gid: 所有者组 ID。
 * @mode: 访问权限位掩码。
 * @maxmsg: 容量上限，单位为消息，最多 MQ_MAX_MSGS。
 * @msgsize: 单条正文上限，单位为字节，最多 MQ_MAX_BYTES。
 * @count: 当前消息数；前 @count 个槽位有效。
 * @msgs: 按优先级维护的消息槽位，由队列持有正文页。
 * @notify_tgid: 已登记通知的线程组 ID，0 表示无登记。
 * @notify_signo: 通知信号编号，0 表示不发送信号。
 *
 * 静态池持有本对象；调用者必须串行化引用和消息修改。
 */
struct posix_mqueue {
    int used;
    int unlinked;
    unsigned refs;
    char name[256];
    uint32_t uid, gid;
    uint16_t mode;
    uint64_t maxmsg;
    uint64_t msgsize;
    unsigned count;
    struct mq_msg msgs[MQ_MAX_MSGS];
    struct wait_queue_head readers, writers;
    uint32_t notify_tgid;
    int notify_signo;
    uint64_t notify_value;
    struct open_file *notify_socket;
    uint8_t notify_cookie[32];
};

static struct posix_mqueue posix_mqueues[MQ_MAX_QUEUES];

static void mq_free_msg(struct mq_msg *m) {
    for (unsigned i = 0; i < MQ_MSG_PAGES; ++i) {
        if (m->pages[i]) frame_release(m->pages[i]);
        m->pages[i] = NULL;
    }
}

/* Linux's SIGEV_THREAD ABI uses a netlink datagram, not a kernel-created
 * userspace thread. The last cookie byte distinguishes notification (1)
 * from cancellation (2). Remove the one-shot registration before delivery. */
static void mq_finish_notify(struct posix_mqueue *q, int wake) {
    uint32_t tgid = q->notify_tgid;
    int sig = q->notify_signo;
    struct open_file *socket = q->notify_socket;
    q->notify_tgid = 0;
    q->notify_signo = 0;
    q->notify_socket = NULL;
    if (socket) {
        q->notify_cookie[sizeof(q->notify_cookie) - 1] = wake ? 1 : 2;
        netlink_kernel_deliver(socket, q->notify_cookie, sizeof(q->notify_cookie));
        file_put(socket);
    } else if (wake && sig) {
        struct task *t = proc_task(tgid);
        if (t && t->state < TASK_ZOMBIE) {
            struct pending_siginfo info = { .code = -3, /* SI_MESGQ */
                .pid = current->tgid, .uid = current->uid, .value = q->notify_value };
            (void)deliver_signal_info(t, sig, info);
        }
    }
}

static void mq_free_slot(struct posix_mqueue *q) {
    if (q->notify_tgid) mq_finish_notify(q, 0);
    for (unsigned i = 0; i < q->count; i++) mq_free_msg(&q->msgs[i]);
    kmemset(q, 0, sizeof(*q));
}

static void mq_close(struct open_file *file, int last) {
    struct posix_mqueue *q = file->priv;
    if (!q || !q->used) return;
    if (current && q->notify_tgid == current->tgid) mq_finish_notify(q, 0);
    if (last && q->refs && --q->refs == 0) {
        /* 共享 fd 表的其他任务可能正在等待，先让它们重查描述符。 */
        wq_wake_all(&q->readers);
        wq_wake_all(&q->writers);
        if (q->unlinked) mq_free_slot(q);
    }
}

static uint16_t mq_poll(struct open_file *file, uint16_t events) {
    struct posix_mqueue *q = file->priv;
    return (q->count ? events & 0x41U : 0) |
           (q->count < q->maxmsg ? events & 0x104U : 0);
}

const struct file_ops mqueue_file_ops = { .close = mq_close, .poll = mq_poll };

/**
 * mqueue_reset_all() - 释放全部 POSIX 消息队列。
 * Context: 整体重置路径；调用者必须保证没有描述符仍引用队列；
 * 可释放正文页，未获取显式 IPC 锁。
 */
void mqueue_reset_all(void) {
    for (unsigned i = 0; i < MQ_MAX_QUEUES; i++)
        if (posix_mqueues[i].used) mq_free_slot(&posix_mqueues[i]);
}

/**
 * mq_validate_name() - 核验 POSIX 消息队列名称的单分量约束。
 * @name: 输入只读；NUL 结尾名称，不可为 NULL。
 *
 * 同时接受 libc 去掉前导斜杠后的内核原生名称；不接受内部斜杠及点目录。
 * Context: mq_open/mq_unlink 路径；不可休眠；调用者须保持名称缓冲有效。
 * Return: 合法返回 0；空名或非法分量返回 -EINVAL。
 */
static int mq_validate_name(const char *name) {
    if (!name[0]) return -EINVAL;
    if (name[0] != '/') {
        /* Linux mq_open 接受不带前导 '/' 的内核原生名（libc 会去掉 '/'） */
        for (size_t i = 0; name[i]; i++)
            if (name[i] == '/') return -EINVAL;
        if (kstrcmp(name, ".") == 0 || kstrcmp(name, "..") == 0) return -EINVAL;
        return 0;
    }
    if (!name[1]) return -EINVAL;
    for (size_t i = 1; name[i]; i++)
        if (name[i] == '/') return -EINVAL;
    return 0;
}

static const char *mq_norm_name(const char *name) {
    return name[0] == '/' ? name + 1 : name;
}

static struct posix_mqueue *mq_find_name(const char *norm) {
    for (unsigned i = 0; i < MQ_MAX_QUEUES; i++)
        if (posix_mqueues[i].used && !posix_mqueues[i].unlinked &&
            kstrcmp(posix_mqueues[i].name, norm) == 0)
            return &posix_mqueues[i];
    return NULL;
}

/**
 * sys_mq_open() - 查找或创建 POSIX 消息队列并安装描述符。
 * @name_addr: 输入参数，用户态 NUL 结尾队列名；不得为 NULL。
 * @oflag: 输入参数，访问方式、创建、排他及非阻塞标志。
 * @mode: 输入参数，新队列的权限位掩码。
 * @attr_addr: 输入参数，可选新队列属性结构；为 0 使用默认容量。
 * Context: 系统调用上下文；可分配文件对象并访问用户内存；
 * 未获取显式 IPC 锁。
 * Return: 成功返回描述符；名称、属性、权限或资源错误返回负 errno。
 */
int64_t sys_mq_open(uint64_t name_addr, unsigned oflag, unsigned mode, uint64_t attr_addr) {
    char name[260];
    int r = copy_user_string(name_addr, name, sizeof(name));
    if (r) return r;
    if (kstrlen(mq_norm_name(name)) > 255) return -ENAMETOOLONG;
    if (mq_validate_name(name)) return -EINVAL;
    if ((oflag & 3U) == 3U) return -EINVAL;
    const char *norm = mq_norm_name(name);
    struct posix_mqueue *q = mq_find_name(norm);
    int created = !q;
    if (q) {
        if ((oflag & (0100U | 0200U)) == (0100U | 0200U)) return -EEXIST;
        unsigned access = (oflag & 3U) == 0 ? 0444U : (oflag & 3U) == 1 ? 0222U : 0666U;
        if (ipc_check_perm(q->uid, q->gid, q->uid, q->gid, q->mode, access)) return -EACCES;
    } else {
        if (!(oflag & 0100U)) return -ENOENT;
        int privileged = !current->euid && (current->cap_eff & (1UL << 24)); /* CAP_SYS_RESOURCE */
        uint64_t maxmsg = mq_msg_max < MQ_DEFAULT_MSGS ? mq_msg_max : MQ_DEFAULT_MSGS;
        uint64_t msgsize = mq_msgsize_max < MQ_DEFAULT_BYTES ? mq_msgsize_max : MQ_DEFAULT_BYTES;
        if (attr_addr) {
            int64_t a[8];
            if (copy_user_in(a, attr_addr, sizeof(a))) return -EFAULT;
            if (a[1] <= 0 || a[1] > (int64_t)MQ_MAX_MSGS ||
                a[2] <= 0 || a[2] > (int64_t)MQ_MAX_BYTES) return -EINVAL;
            maxmsg = (uint64_t)a[1];
            msgsize = (uint64_t)a[2];
        }
        if (!privileged && (maxmsg > mq_msg_max || msgsize > mq_msgsize_max)) return -EINVAL;
        unsigned used = 0;
        for (unsigned i = 0; i < MQ_MAX_QUEUES; ++i) {
            if (posix_mqueues[i].used) used++;
            else if (!q) q = &posix_mqueues[i];
        }
        if (!q || (!privileged && used >= mq_queues_max)) return -ENOSPC;
        kmemset(q, 0, sizeof(*q));
        q->used = 1;
        q->uid = current->euid;
        q->gid = current->egid;
        q->mode = (uint16_t)(mode & ~current->fs->umask & 0777U);
        q->maxmsg = maxmsg;
        q->msgsize = msgsize;
        wq_init(&q->readers);
        wq_init(&q->writers);
        kmemcpy(q->name, norm, kstrlen(norm) + 1);
    }
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) {
        if (created) mq_free_slot(q);
        return fd;
    }
    struct open_file *file = file_alloc();
    if (!file) {
        if (created) mq_free_slot(q);
        return -ENFILE;
    }
    file_set_kind(file, FILE_MQUEUE);
    file->refs = 1;
    file->flags = oflag & (3U | 04000U);
    file->priv = q;
    q->refs++;
    struct fd_entry *e = fd_entry_ensure(current->fd_table, fd);
    e->file = file;
    e->flags = 1; /* mq_open 默认 O_CLOEXEC */
    return fd;
}

/**
 * sys_mq_unlink() - 删除 POSIX 消息队列名字。
 * @name_addr: 输入参数，用户态队列名；不得为 NULL。
 *
 * 打开描述符仍持有队列，最后一个引用关闭后才释放正文页。
 * Context: 系统调用上下文；访问用户内存；未获取显式 IPC 锁。
 * Return: 成功返回 0；名称、权限或地址错误返回负 errno。
 */
int64_t sys_mq_unlink(uint64_t name_addr) {
    char name[260];
    int r = copy_user_string(name_addr, name, sizeof(name));
    if (r) return r;
    if (kstrlen(mq_norm_name(name)) > 255) return -ENAMETOOLONG;
    if (mq_validate_name(name)) return -EINVAL;
    struct posix_mqueue *q = mq_find_name(mq_norm_name(name));
    if (!q) return -ENOENT;
    if (current->euid != 0 && current->euid != q->uid) return -EACCES;
    q->unlinked = 1;
    if (!q->refs) mq_free_slot(q);
    return 0;
}

/* 调用者在调度临界区检查容量。仅在需要睡眠时转换 CLOCK_REALTIME
 * 绝对期限，唤醒后由原任务重试并重新检查队列及用户参数。 */
static int64_t mq_wait(struct open_file *f, uint64_t timeout, struct wait_queue_head *queue) {
    int64_t ts[2];
    if (timeout) {
        if (copy_user_in(ts, timeout, sizeof(ts))) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000L) return -EINVAL;
    }
    if (!queue) return 0;
    if (f->flags & 04000U) return -EAGAIN;
    uint64_t deadline = 0;
    if (timeout) {
        uint64_t now = read_time_ticks(), wall = realtime_nanoseconds(), hz = hal_timer_freq();
        uint64_t end = (uint64_t)ts[0] > (UINT64_MAX - ts[1]) / 1000000000UL
            ? UINT64_MAX : (uint64_t)ts[0] * 1000000000UL + ts[1];
        if (end <= wall) return -ETIMEDOUT;
        uint64_t delta = end - wall;
        uint64_t ticks = (delta / 1000000000UL) * hz +
                         ((delta % 1000000000UL) * hz + 999999999UL) / 1000000000UL;
        deadline = ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
    }
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    wq_add(queue, &current->wq_entry, current);
    hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
    task_sleep(current, WAIT_MQUEUE, deadline);
    return (int64_t)hal_tf_syscall_arg(current->frame, 0);
}

/**
 * sys_mq_timedsend() - 按优先级向 POSIX 队列提交消息。
 * @mqdes: 输入参数，具有写权限的消息队列描述符。
 * @msg_ptr: 输入参数，用户态正文；零长度时可为 0。
 * @msg_len: 输入参数，正文字节数，不超过队列的 msgsize。
 * @prio: 输入参数，优先级，范围 0 至 32767。
 * @abs_timeout: 输入参数，可选 CLOCK_REALTIME 绝对期限。
 * Context: 系统调用上下文；可分配页并访问用户内存；未获取显式 IPC 锁。
 * Return: 成功返回 0；容量、超时、地址或分配错误返回负 errno。
 */
int64_t sys_mq_timedsend(int mqdes, uint64_t msg_ptr, uint64_t msg_len, unsigned prio, uint64_t abs_timeout) {
    struct open_file *f = fd_file_get(current->fd_table, mqdes);
    if (!f || f->kind != FILE_MQUEUE || !f->priv) return -EBADF;
    if ((f->flags & 3U) == 0) return -EBADF;
    if (prio >= 32768U) return -EINVAL;
    struct posix_mqueue *q = (struct posix_mqueue *)f->priv;
    if (msg_len > q->msgsize) return -90; /* EMSGSIZE */
    int64_t ret = mq_wait(f, abs_timeout, q->count >= q->maxmsg ? &q->writers : NULL);
    if (ret || current->state == TASK_SLEEPING) return ret;
    struct mq_msg nm = { .prio = prio, .size = (uint32_t)msg_len };
    if (msg_ptr + msg_len < msg_ptr) return -EFAULT;
    for (size_t off = 0; off < msg_len; off += HAL_PAGE_SIZE) {
        size_t bytes = msg_len - off;
        if (bytes > HAL_PAGE_SIZE) bytes = HAL_PAGE_SIZE;
        unsigned i = (unsigned)(off / HAL_PAGE_SIZE);
        nm.pages[i] = frame_alloc();
        if (!nm.pages[i]) { mq_free_msg(&nm); return -ENOMEM; }
        if (copy_user_in(nm.pages[i], msg_ptr + off, bytes)) {
            mq_free_msg(&nm);
            return -EFAULT;
        }
    }
    unsigned pos = q->count;
    while (pos > 0 && q->msgs[pos - 1].prio < prio) {
        q->msgs[pos] = q->msgs[pos - 1];
        pos--;
    }
    q->msgs[pos] = nm;
    int was_empty = (q->count == 0);
    q->count++;
    int delivered = wq_wake_one(&q->readers);
    if (was_empty) wake_pollers();
    if (was_empty && !delivered && q->notify_tgid) mq_finish_notify(q, 1);
    return 0;
}

/**
 * sys_mq_timedreceive() - 取出 POSIX 队列中优先级最高的消息。
 * @mqdes: 输入参数，具有读权限的消息队列描述符。
 * @msg_ptr: 输出参数，用户态正文缓冲区；不得为 NULL。
 * @msg_len: 输入参数，缓冲区字节数，不小于队列的 msgsize。
 * @prio_addr: 输出参数，可选优先级地址；为 0 时忽略。
 * @abs_timeout: 输入参数，可选 CLOCK_REALTIME 绝对期限。
 * Context: 系统调用上下文；访问用户内存并释放正文页；未获取显式 IPC 锁。
 * Return: 成功返回正文实际字节数；空队列、地址或容量错误返回负 errno。
 */
int64_t sys_mq_timedreceive(int mqdes, uint64_t msg_ptr, uint64_t msg_len, uint64_t prio_addr, uint64_t abs_timeout) {
    struct open_file *f = fd_file_get(current->fd_table, mqdes);
    if (!f || f->kind != FILE_MQUEUE || !f->priv) return -EBADF;
    if ((f->flags & 3U) == 1) return -EBADF;
    struct posix_mqueue *q = (struct posix_mqueue *)f->priv;
    if (msg_len < q->msgsize) return -90; /* EMSGSIZE */
    int64_t ret = mq_wait(f, abs_timeout, !q->count ? &q->readers : NULL);
    if (ret || current->state == TASK_SLEEPING) return ret;
    struct mq_msg m = q->msgs[0];
    if (msg_ptr + m.size < msg_ptr) return -EFAULT;
    for (size_t off = 0; off < m.size; off += HAL_PAGE_SIZE) {
        size_t bytes = m.size - off;
        if (bytes > HAL_PAGE_SIZE) bytes = HAL_PAGE_SIZE;
        if (copy_user_out(msg_ptr + off, m.pages[off / HAL_PAGE_SIZE], bytes)) return -EFAULT;
    }
    if (prio_addr && copy_user_out(prio_addr, &m.prio, sizeof(m.prio))) return -EFAULT;
    mq_free_msg(&m);
    for (unsigned i = 1; i < q->count; i++) q->msgs[i - 1] = q->msgs[i];
    q->count--;
    wq_wake_one(&q->writers);
    if (q->count + 1U == q->maxmsg) wake_pollers();
    return (int64_t)m.size;
}

/**
 * sys_mq_notify() - 设置或撤销队列的单个通知登记。
 * @mqdes: 输入参数，消息队列描述符。
 * @sevp_addr: 输入参数，用户态通知配置；0 表示撤销本线程组登记。
 * Context: 系统调用上下文；读取用户内存；未获取显式 IPC 锁。
 * Return: 成功返回 0；登记被占用、参数或地址错误返回负 errno。
 */
int64_t sys_mq_notify(int mqdes, uint64_t sevp_addr) {
    struct { uint64_t sival; int32_t signo; int32_t notify; } sev;
    if (sevp_addr) {
        if (copy_user_in(&sev, sevp_addr, sizeof(sev))) return -EFAULT;
        if (sev.notify != 0 && sev.notify != 1 && sev.notify != 2) return -EINVAL;
        if (sev.notify == 0 && (sev.signo <= 0 || sev.signo > 64)) return -EINVAL;
    }
    struct open_file *f = fd_file_get(current->fd_table, mqdes);
    if (!f || f->kind != FILE_MQUEUE || !f->priv) return -EBADF;
    struct posix_mqueue *q = (struct posix_mqueue *)f->priv;
    if (!sevp_addr) {
        if (q->notify_tgid == current->tgid) mq_finish_notify(q, 0);
        return 0;
    }
    if (q->notify_tgid) return -EBUSY;
    if (sev.notify == 2) {
        struct open_file *socket = fd_file_get(current->fd_table, sev.signo);
        if (copy_user_in(q->notify_cookie, sev.sival, sizeof(q->notify_cookie))) return -EFAULT;
        int err = netlink_kernel_attach(socket, sizeof(q->notify_cookie));
        if (err) return err;
        file_ref(socket);
        q->notify_socket = socket;
    }
    q->notify_tgid = current->tgid;
    q->notify_value = sev.sival;
    q->notify_signo = sev.notify == 0 ? sev.signo : 0;
    return 0;
}

/**
 * sys_mq_getsetattr() - 读出并可修改消息队列描述符的非阻塞标志。
 * @mqdes: 输入参数，消息队列描述符。
 * @newattr_addr: 输入参数，可选新属性；只接受 NONBLOCK 位。
 * @oldattr_addr: 输出参数，可选旧属性缓冲区。
 * Context: 系统调用上下文；访问用户内存；未获取显式 IPC 锁。
 * Return: 成功返回 0；描述符、地址或标志无效返回负 errno。
 */
int64_t sys_mq_getsetattr(int mqdes, uint64_t newattr_addr, uint64_t oldattr_addr) {
    struct open_file *f = fd_file_get(current->fd_table, mqdes);
    if (!f || f->kind != FILE_MQUEUE || !f->priv) return -EBADF;
    struct posix_mqueue *q = (struct posix_mqueue *)f->priv;
    if (oldattr_addr) {
        int64_t old[8] = { (int64_t)(f->flags & 04000U), (int64_t)q->maxmsg, (int64_t)q->msgsize, (int64_t)q->count };
        if (copy_user_out(oldattr_addr, old, sizeof(old))) return -EFAULT;
    }
    if (newattr_addr) {
        int64_t na[8];
        if (copy_user_in(na, newattr_addr, sizeof(na))) return -EFAULT;
        if (na[0] & ~04000L) return -EINVAL;
        f->flags = (f->flags & ~04000U) | ((unsigned)na[0] & 04000U);
    }
    return 0;
}

