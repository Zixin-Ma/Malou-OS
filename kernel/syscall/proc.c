/*
 * 进程与线程相关系统调用，包括 Futex、时钟、调度、定时器、
 * 等待、内存映射及执行装载。接口由 syscall_internal.h 声明。
 * 任务和固定池状态依赖调度路径串行化；地址空间操作遵循 mm
 * 的页引用及页表纪律，此文件不提供统一的大锁。
 */
#include "syscall_internal.h"

unsigned active_mount_ns(void) {
    return current ? current->mount_ns : 0;
}

int64_t sys_setns(int fd, unsigned type) {
    struct open_file *f = fd_io_file(current->fd_table, fd);
    if (!f) return -EBADF;
    if (f->kind != FILE_MOUNT_NS || (type && type != 0x20000U)) return -EINVAL;
    if (current->euid) return -EPERM;
    if (current->fs->refs > 1) return -EINVAL;
    unsigned ns = (unsigned)f->inode.inode;
    mount_ns_get(ns);
    mount_ns_put(current->mount_ns);
    current->mount_ns = ns;
    return 0;
}

/* 在发布任一私有副本前完成全部分配。未共享的对象已经符合 unshare 语义。 */
int64_t sys_unshare(unsigned flags) {
    const unsigned fs = 0x200U, files = 0x400U, newns = 0x20000U;
    if (flags & ~(fs | files | newns)) return -EINVAL;
    if (flags & newns) {
        if (current->euid) return -EPERM;
        flags |= fs;
    }
    struct fs_context *private_fs = NULL;
    if ((flags & fs) && current->fs->refs > 1) {
        private_fs = frame_alloc();
        if (!private_fs) return -ENOMEM;
        *private_fs = *current->fs;
        private_fs->refs = 1;
        private_fs->dynamic = 1;
    }
    int ns = 0;
    if (flags & newns) {
        ns = mount_ns_copy(current->mount_ns);
        if (ns < 0) {
            if (private_fs) frame_release(private_fs);
            return ns;
        }
    }
    if ((flags & files) && current->fd_table->refs > 1) {
        struct fd_table *table = fd_table_clone(current->fd_table);
        if (!table) {
            mount_ns_put((unsigned)ns);
            if (private_fs) frame_release(private_fs);
            return -ENOMEM;
        }
        current->fd_table->refs--;
        current->fd_table = table;
    }
    if (ns) {
        mount_ns_put(current->mount_ns);
        current->mount_ns = (unsigned)ns;
    }
    if (private_fs) {
        current->fs->refs--;
        current->fs = private_fs;
        current->root_prefix = private_fs->root_prefix;
        current->cwd = private_fs->cwd;
    }
    return 0;
}

static const char *const busybox_applets[] = {
    "[", "ash", "awk", "basename", "bash", "cal", "cat", "chmod", "chown",
    "blockdev", "chattr", "chgrp", "chroot", "chrt", "clear", "cmp", "cp", "cut",
    "date", "dd", "df", "diff", "dirname", "fallocate", "flock", "fsync",
    "dmesg", "du", "echo", "env", "expr", "false", "find", "free", "grep",
    "gunzip", "gzip", "head", "hexdump", "hostname", "hwclock", "id",
    "kill", "killall", "ln", "losetup", "ls", "lsattr", "md5sum", "mkdir", "mke2fs",
    "mkfifo", "mkfs.ext2", "mkfs.minix", "mknod", "mkswap", "mktemp", "more",
    "mount", "mv", "od", "pgrep", "pidof", "pkill", "printf", "ps", "pwd",
    "readlink", "realpath", "rm", "rmdir", "sed", "seq", "setfattr", "setsid",
    "sh", "sleep", "sort", "stat", "taskset", "truncate", "unlink", "usleep",
    "strings", "sync", "tail", "tar", "tee", "test", "touch", "tr", "true",
    "umount", "uname", "uniq", "uptime", "wc", "which", "whoami", "xargs", "yes"
};
/**
 * busybox_applet_alias() - 识别 /bin 与 /usr/bin 下的 BusyBox applet 名。
 * @path: 输入参数，NUL 结尾的绝对路径；不得为 NULL。
 * Context: 执行路径解析期间；不休眠，不获取锁。
 * Return: 已列入 applet 表返回 1，否则返回 0。
 */
int busybox_applet_alias(const char *path) {
    const char *name = NULL;
    if (kstrlen(path) > 5 && kmemcmp(path, "/bin/", 5) == 0) name = path + 5;
    else if (kstrlen(path) > 9 && kmemcmp(path, "/usr/bin/", 9) == 0) name = path + 9;
    else return 0;
    if (!name[0]) return 0;
    for (unsigned i = 0; i < sizeof(busybox_applets) / sizeof(busybox_applets[0]); i++)
        if (kstrcmp(name, busybox_applets[i]) == 0) return 1;
    return 0;
}

/**
 * futex_make_key() - 将用户地址归一化为私有或共享等待键。
 * @address: 输入参数，当前任务的用户 Futex 地址。
 * @is_private: 输入参数，非零强制按 mm 与虚拟地址键控。
 * @key_mm: 输出参数，地址空间标识；共享物理键时写 0。
 * @key_addr: 输出参数，用户虚拟地址或对应的物理页内地址。
 *
 * 共享页可跨不同 mm 唤醒；无法解析物理地址时回退到私有键。
 * Context: Futex 系统调用路径；可能触发缺页；调用者必须稳定当前 mm。
 */
static void futex_make_key(uint64_t address, int is_private, uint64_t *key_mm, uint64_t *key_addr) {
    if (!is_private) {
        void *phys = mm_user_access(current->mm, address, MM_READ);
        if (phys) {
            *key_mm = 0;
            *key_addr = (uint64_t)(uintptr_t)phys;
            return;
        }
    }
    *key_mm = (uint64_t)(uintptr_t)current->mm;
    *key_addr = address;
}

/**
 * wake_futex_key() - 按地址空间/物理页键从哈希桶唤醒匹配任务。
 * @key_mm: 输入只读；私有 futex 的 mm 标识，共享键使用零。
 * @key_addr: 输入只读；私有用户地址或共享物理地址，单位为字节。
 * @bitset: 输入只读；与等待者掩码求交的唤醒位集。
 * @maximum: 输入只读；最多唤醒任务数，须非负。
 *
 * 只唤醒仍处于 WAIT_FUTEX 且键和位集均匹配的任务。
 * Context: futex 唤醒路径；不可休眠；调用者须串行化等待桶与任务状态。
 * Return: 实际唤醒任务数。
 */
static int wake_futex_key(uint64_t key_mm, uint64_t key_addr, uint32_t bitset, int maximum) {
    int woken = 0;
    unsigned h = futex_bucket_idx((const struct mm *)(uintptr_t)key_mm, key_addr);
    struct task *task, *tmp;
    list_for_each_entry_safe(task, tmp, &futex_buckets[h], futex_node) {
        if (woken >= maximum) break;
        if (task->state != TASK_SLEEPING || task->wait_reason != WAIT_FUTEX ||
            task->wait.futex.key_mm != key_mm ||
            task->wait.futex.address != key_addr ||
            !(task->wait.futex.bitset & bitset)) continue;
        task->sleep_ticks += read_time_ticks() - task->sleep_started;
        hal_tf_set_ret(task->frame, 0);
        task_wake(task);
        woken++;
    }
    return woken;
}

/**
 * wake_futex() - 唤醒当前地址空间或共享页上的 Futex 等待者。
 * @address: 输入参数，用户 Futex 地址。
 * @bitset: 输入参数，非零匹配位掩码。
 * @maximum: 输入参数，最多唤醒的任务数，非负。
 *
 * 先查私有键，再查对应物理页的共享键。
 * Context: Futex 或任务退出路径；可能触发用户缺页；
 * 调用者必须串行化等待桶和任务状态。
 * Return: 实际唤醒的任务数。
 */
int wake_futex(uint64_t address, uint32_t bitset, int maximum) {
    int woken = wake_futex_key((uint64_t)(uintptr_t)current->mm, address, bitset, maximum);
    if (woken < maximum) {
        uint64_t smm, saddr;
        futex_make_key(address, 0, &smm, &saddr);
        if (smm == 0) woken += wake_futex_key(0, saddr, bitset, maximum - woken);
    }
    return woken;
}

/**
 * requeue_futex() - 唤醒部分等待者并把余者移到目标键。
 * @address: 输入参数，源用户 Futex 地址。
 * @target: 输入参数，目标用户 Futex 地址。
 * @is_private: 输入参数，非零按 mm 与虚拟地址键控。
 * @wake_maximum: 输入参数，最多唤醒数，非负。
 * @move_maximum: 输入参数，最多移动数，非负。
 * Context: Futex 系统调用路径；调用者必须串行化两个桶和任务状态。
 * Return: 实际唤醒与移动任务数之和。
 */
static int requeue_futex(uint64_t address, uint64_t target, int is_private,
                         int wake_maximum, int move_maximum) {
    uint64_t src_mm, src_addr, dst_mm, dst_addr;
    futex_make_key(address, is_private, &src_mm, &src_addr);
    futex_make_key(target, is_private, &dst_mm, &dst_addr);
    int woken = wake_futex_key(src_mm, src_addr, UINT32_MAX, wake_maximum);
    int moved = 0;
    unsigned src_h = futex_bucket_idx((const struct mm *)(uintptr_t)src_mm, src_addr);
    unsigned dst_h = futex_bucket_idx((const struct mm *)(uintptr_t)dst_mm, dst_addr);
    struct task *task, *tmp;
    list_for_each_entry_safe(task, tmp, &futex_buckets[src_h], futex_node) {
        if (moved >= move_maximum) break;
        if (task->state != TASK_SLEEPING || task->wait_reason != WAIT_FUTEX ||
            task->wait.futex.key_mm != src_mm ||
            task->wait.futex.address != src_addr) continue;
        task->wait.futex.key_mm = dst_mm;
        task->wait.futex.address = dst_addr;
        if (dst_h != src_h) {
            list_del(&task->futex_node);
            list_add_tail(&task->futex_node, &futex_buckets[dst_h]);
        }
        moved++;
    }
    return woken + moved;
}

/**
 * sys_futex() - 等待、唤醒或重排 Futex 等待者。
 * @address: 输入参数，4 字节对齐的用户 Futex 地址。
 * @operation: 输入参数，WAIT、WAKE、REQUEUE 或位集变体及 PRIVATE 位。
 * @value: 输入参数，等待的比较值或最大唤醒数。
 * @timeout_address: 输入参数，等待时为可选 timespec 地址，重排时为移动上限。
 * @second: 输入参数，重排目标用户地址；其他操作时忽略。
 * @bitset: 输入参数，位集变体的非零筛选掩码或比较值。
 *
 * 共享 Futex 使用物理页地址组成键，私有 Futex 使用 mm 与用户地址。
 * WAIT 在登记前检查用户值；超时以硬件 ticks 表示。
 * Context: 系统调用上下文；可阻塞或触发缺页；
 * 调用者必须串行化 Futex 桶和目标任务状态。
 * Return: WAKE/REQUEUE 返回处理数，WAIT 成功登记返回 0；
 * 条件不符、超时、地址或操作无效返回负 errno。
 */
int64_t sys_futex(uint64_t address, unsigned operation, uint32_t value,
                         uint64_t timeout_address, uint64_t second, uint32_t bitset) {
    unsigned command = operation & 127U;
    int is_private = !!(operation & 128U);
    if ((address & 3U) || (operation & ~511U)) return -22;
    if (command != 0 && command != 1 && command != 3 && command != 4 &&
        command != 9 && command != 10) return -38;
    if ((operation & 256U) && command != 9 && command != 10) return -22;
    if ((command == 9 || command == 10) && !bitset) return -22;
    if (command == 1 || command == 10) {
        uint64_t kmm, kaddr;
        futex_make_key(address, is_private, &kmm, &kaddr);
        return wake_futex_key(kmm, kaddr, command == 10 ? bitset : UINT32_MAX,
                              value > 0x7fffffffU ? 0x7fffffff : (int)value);
    }
    if (command == 3 || command == 4) {
        if ((int32_t)value < 0 || (int32_t)timeout_address < 0 || (second & 3U)) return -EINVAL;
        if (!mm_user_access(current->mm, second, MM_READ)) return -EFAULT;
        if (command == 4) {
            uint32_t observed;
            if (copy_user_in(&observed, address, sizeof(observed))) return -14;
            if (observed != bitset) return -11;
        }
        return requeue_futex(address, second, is_private, (int)value, (int)timeout_address);
    }
    uint32_t observed;
    if (copy_user_in(&observed, address, sizeof(observed))) return -14;
    if (observed != value) return -11;
    uint64_t deadline = 0;
    if (timeout_address) {
        int64_t spec[2];
        if (copy_user_in(spec, timeout_address, sizeof(spec))) return -14;
        if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L) return -22;
        uint64_t freq = hal_timer_freq();
        if (!freq || (uint64_t)spec[0] > UINT64_MAX / freq) return -22;
        uint64_t ticks = (uint64_t)spec[0] * freq +
                         ((uint64_t)spec[1] * freq + 999999999UL) / 1000000000UL;
        uint64_t now = read_time_ticks();
        if (command == 9) {
            uint64_t clock_now = now;
            if (operation & 256U) {
                uint64_t ns = realtime_nanoseconds();
                uint64_t seconds = ns / 1000000000UL;
                if (seconds > UINT64_MAX / freq) return -22;
                clock_now = seconds * freq +
                            (ns % 1000000000UL) * freq / 1000000000UL;
            }
            if (ticks <= clock_now) return -110;
            ticks -= clock_now;
        }
        if (!ticks || ticks > UINT64_MAX - now) return -110;
        deadline = now + ticks;
    }
    uint64_t kmm, kaddr;
    futex_make_key(address, is_private, &kmm, &kaddr);
    current->wait.futex.key_mm = kmm;
    current->wait.futex.address = kaddr;
    current->wait.futex.bitset = command == 9 ? bitset : UINT32_MAX;
    unsigned h = futex_bucket_idx((const struct mm *)(uintptr_t)kmm, kaddr);
    list_add_tail(&current->futex_node, &futex_buckets[h]);
    task_sleep(current, WAIT_FUTEX, deadline);
    return 0;
}

/**
 * sys_set_robust_list() - 登记当前线程的 robust Futex 链表头。
 * @head: 输入参数，用户空间链表头地址；任务退出前须保持有效。
 * @length: 输入参数，头结构长度，必须为 24 字节。
 * Context: 当前线程的系统调用上下文；不休眠，不获取锁。
 * Return: 成功返回 0；长度无效返回 -EINVAL。
 */
int64_t sys_set_robust_list(uint64_t head, uint64_t length) {
    if (length != 24) return -EINVAL;
    current->robust_head = head;
    return 0;
}

/**
 * sys_get_robust_list() - 查询指定线程登记的 robust 链表头。
 * @pid: 输入参数，线程 ID；0 表示当前线程。
 * @head_address: 输出参数，用户空间头地址结果；不得为 NULL。
 * @length_address: 输出参数，用户空间长度结果；不得为 NULL。
 * Context: 系统调用上下文；访问目标任务及用户内存；
 * 调用者必须稳定目标任务生命周期。
 * Return: 成功返回 0；目标不存在或地址错误返回负 errno。
 */
int64_t sys_get_robust_list(int pid, uint64_t head_address,
                                   uint64_t length_address) {
    struct task *target = pid ? proc_task((uint32_t)pid) : current;
    if (!target) return -ESRCH;
    uint64_t head = target->robust_head, length = 24;
    if (copy_user_out(head_address, &head, sizeof(head)) ||
        copy_user_out(length_address, &length, sizeof(length))) return -EFAULT;
    return 0;
}


uint64_t to_clock_ticks(uint64_t ticks) {
    uint64_t freq = hal_timer_freq();
    if (!freq) return 0;
    return (ticks / freq) * 100 + ((ticks % freq) * 100) / freq;
}

/* Keep times(), getrusage(), wait4() and CPU clocks on one accounting
 * source. RUSAGE_SELF includes exited threads but excludes children. */
static void add_usage(struct resource_usage *to, struct resource_usage from) {
    to->user += from.user;
    to->system += from.system;
    if (to->peak_kib < from.peak_kib) to->peak_kib = from.peak_kib;
}

static struct resource_usage thread_usage(const struct task *t) {
    struct resource_usage usage = { .user = t->user_ticks, .system = t->kernel_ticks };
    if (t->mm) usage.peak_kib = t->mm->peak_resident_pages * (HAL_PAGE_SIZE >> 10);
    if (t->kernel_started) {
        uint64_t elapsed = read_time_ticks() - t->kernel_started;
        if (elapsed >= t->sleep_ticks) usage.system += elapsed - t->sleep_ticks;
    }
    return usage;
}

struct resource_usage task_usage(const struct task *t, int who) {
    if (who == 1 || !t->usage) return thread_usage(t);
    if (who == -1) return t->usage->children;
    struct resource_usage result = t->usage->retired;
    if (t->usage->refs == 1) {
        add_usage(&result, thread_usage(t));
    } else {
        for (unsigned i = 0; i < task_high_water; ++i) {
            const struct task *member = task_at(i);
            if (member->state != TASK_UNUSED && member->usage == t->usage)
                add_usage(&result, thread_usage(member));
        }
    }
    return result;
}

static int copy_rusage(struct mm *mm, uint64_t address, struct resource_usage usage) {
    uint64_t hz = hal_timer_freq();
    uint64_t ru[18] = {
        usage.user / hz, ((usage.user % hz) * 1000000UL) / hz,
        usage.system / hz, ((usage.system % hz) * 1000000UL) / hz,
        usage.peak_kib
    };
    return copy_mm_out(mm, address, ru, sizeof(ru)) ? -EFAULT : 0;
}

int64_t sys_getrusage(int who, uint64_t address) {
    if (who != -1 && who != 0 && who != 1) return -EINVAL;
    return copy_rusage(current->mm, address, task_usage(current, who));
}

int wait_child_usage(struct task *parent, struct task *child, uint64_t address, int consume) {
    if (!address && !consume) return 0;
    struct resource_usage sum = task_usage(child, 0);
    add_usage(&sum, task_usage(child, -1));
    if (address && copy_rusage(parent->mm, address, sum)) return -EFAULT;
    if (consume) add_usage(&parent->usage->children, sum);
    return 0;
}

/**
 * sys_times() - 读出当前任务的用户态与内核态 CPU 时间。
 * @address: 输出参数，可选的四项 tms 用户缓冲区；0 表示只查询总 ticks。
 *
 * 时间换算为每秒 100 个 clock ticks；睡眠时间从内核态计数扣除。
 * Context: 当前任务的系统调用上下文；可写用户内存，不获取锁。
 * Return: 成功返回自启动以来的 clock ticks；坏地址返回 -EFAULT。
 */
int64_t sys_times(uint64_t address) {
    uint64_t now = read_time_ticks();
    struct resource_usage self = task_usage(current, 0);
    struct resource_usage children = task_usage(current, -1);
    uint64_t fields[4] = {
        to_clock_ticks(self.user), to_clock_ticks(self.system),
        to_clock_ticks(children.user), to_clock_ticks(children.system)
    };
    if (address && copy_user_out(address, fields, sizeof(fields))) return -14;
    return (int64_t)to_clock_ticks(now);
}

/* A thread inherits a copy at clone; apply later process-wide changes to
 * every member before the next user return.  Keep the fd/stack fast paths
 * consistent with the generic prlimit view. */
static void set_group_limit(struct task *target, unsigned resource,
                            uint64_t soft, uint64_t hard) {
    for (unsigned i = 0; i < task_high_water; ++i) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->tgid != target->tgid) continue;
        t->rlimits[resource][0] = soft;
        t->rlimits[resource][1] = hard;
        if (resource == 3) { t->stack_cur = soft; t->stack_max = hard; }
        if (resource == 7) { t->nofile_cur = soft; t->nofile_max = hard; }
    }
}

/* Check at scheduling boundaries after charging the previous CPU interval.
 * Count all threads, including retired ones, but neither children nor sleep.
 * Compare seconds rather than multiplying a possibly infinite rlim_t. */
void enforce_cpu_limit(struct task *t) {
    uint64_t soft = t->rlimits[0][0], hard = t->rlimits[0][1];
    struct resource_usage usage = task_usage(t, 0);
    uint64_t used = (usage.user + usage.system) / hal_timer_freq();
    if (used < soft) return;
    int sig = 9; /* SIGKILL takes precedence if both thresholds were crossed. */
    if (used < hard) {
        sig = 24; /* SIGXCPU, then at most one per additional CPU second. */
        set_group_limit(t, 0, soft + 1, hard);
        uint64_t bit = 1UL << (sig - 1);
        if ((t->signal_mask & bit) && t->usage->refs > 1) {
            for (unsigned i = 0; i < task_high_water; ++i) {
                struct task *other = task_at(i);
                if (other->state == TASK_UNUSED || other->state >= TASK_ZOMBIE ||
                    other->tgid != t->tgid || (other->signal_mask & bit)) continue;
                t = other;
                break;
            }
        }
    }
    (void)deliver_signal_info(t, sig, (struct pending_siginfo){.code = 128}); /* SI_KERNEL */
}

/**
 * sys_prlimit() - 查询或修改任务资源限制。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @resource: 输入参数，资源编号，范围 0 至 15。
 * @new_address: 输入参数，可选新软硬限制用户地址。
 * @old_address: 输出参数，可选旧限制用户缓冲区。
 *
 * 提高硬限制需要特权；NOFILE 硬限制不得超过 FD_MAX。
 * Context: 系统调用上下文；访问用户内存和目标任务；
 * 调用者必须稳定目标任务生命周期。
 * Return: 成功返回 0；目标、权限、范围或地址错误返回负 errno。
 */
int64_t sys_prlimit(int pid, unsigned resource, uint64_t new_address,
                            uint64_t old_address) {
    struct task *target = pid ? proc_task((uint32_t)pid) : current;
    if (!target) return -ESRCH;
    if (resource >= 16) return -EINVAL;
    uint64_t old[2] = {target->rlimits[resource][0], target->rlimits[resource][1]};
    if (resource == 3) { old[0] = target->stack_cur; old[1] = target->stack_max; }
    else if (resource == 7) { old[0] = target->nofile_cur; old[1] = target->nofile_max; }
    uint64_t proposed[2];
    if (new_address) {
        if (copy_user_in(proposed, new_address, sizeof(proposed))) return -EFAULT;
        if (proposed[0] > proposed[1]) return -EINVAL;
        if (proposed[1] > old[1] && current->euid != 0) return -EPERM;
        if (resource == 7 && proposed[1] > FD_MAX) return -EPERM;
    }
    if (old_address && copy_user_out(old_address, old, sizeof(old))) return -EFAULT;
    if (new_address) set_group_limit(target, resource, proposed[0], proposed[1]);
    return 0;
}

/* 睡眠指定相对纳秒数或绝对时间点：支持 nanosleep 与 clock_nanosleep */
/**
 * sleep_until_spec() - 将 timespec 转为单调计时器截止时刻。
 * @clock: 输入参数，受支持的时钟编号。
 * @flags: 输入参数，0 为相对，1 为绝对时间。
 * @request: 输入参数，用户态 timespec 地址；不得为 NULL。
 * @remainder: 输出参数，可选信号中断剩余时间地址。
 *
 * 绝对时间先与选定时钟的当前值求差，再转换为硬件 ticks。
 * Context: 系统调用上下文；可登记睡眠，调用者不得持自旋锁。
 * Return: 已登记或期限已过返回 0；时钟、范围或地址错误返回负 errno。
 */
static int64_t sleep_until_spec(int clock, int flags, uint64_t request, uint64_t remainder) {
    if (clock == 3 || clock == 4 || clock == 5 || clock == 6) return -EOPNOTSUPP;
    if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9 && clock != 11) return -22;
    if (flags != 0 && flags != 1) return -22;
    int64_t spec[2];
    if (copy_user_in(spec, request, sizeof(spec))) return -14;
    if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L) return -22;
    uint64_t freq = hal_timer_freq();
    if (!freq) return -22;
    uint64_t now = read_time_ticks();
    uint64_t deadline;
    if (flags == 1) {
        /* TIMER_ABSTIME：计算绝对截止时刻对应的 tick */
        uint64_t target_ns = (uint64_t)spec[0] * 1000000000UL + (uint64_t)spec[1];
        uint64_t base_ns = (clock == 0 || clock == 8 || clock == 11) ? realtime_nanoseconds() :
                           ((now / freq) * 1000000000UL + ((now % freq) * 1000000000UL) / freq);
        if (target_ns <= base_ns) return 0;
        uint64_t delta_ns = target_ns - base_ns;
        uint64_t delta_ticks = (delta_ns / 1000000000UL) * freq +
                               ((delta_ns % 1000000000UL) * freq + 999999999UL) / 1000000000UL;
        if (now > UINT64_MAX - delta_ticks) return -22;
        deadline = now + delta_ticks;
    } else {
        if ((uint64_t)spec[0] > UINT64_MAX / freq) return -22;
        uint64_t ticks = (uint64_t)spec[0] * freq;
        uint64_t fraction = ((uint64_t)spec[1] * freq + 999999999UL) / 1000000000UL;
        if (ticks > UINT64_MAX - fraction) return -22;
        ticks += fraction;
        if (now > UINT64_MAX - ticks) return -22;
        deadline = now + ticks;
    }
    if (deadline == now) return 0;
    current->wait.sleep.rem_addr = remainder;
    current->wait.sleep.is_abstime = (flags == 1);
    task_sleep(current, WAIT_SLEEP, deadline);
    return 0;
}

/**
 * sys_nanosleep() - 按相对单调时间休眠。
 * @request: 输入参数，用户态 timespec 地址；不得为 NULL。
 * @remainder: 输出参数，可选信号中断后的剩余时间地址。
 * Context: 当前任务的系统调用上下文；会登记定时等待，不得持自旋锁。
 * Return: 成功登记或无需等待返回 0；时间或地址错误返回负 errno。
 */
int64_t sys_nanosleep(uint64_t request, uint64_t remainder) {
    return sleep_until_spec(1, 0, request, remainder);
}

/**
 * sys_clock_nanosleep() - 按指定时钟的相对或绝对时间休眠。
 * @clock: 输入参数，受支持的实时、单调或启动时钟编号。
 * @flags: 输入参数，0 为相对时间，1 为绝对截止时间。
 * @request: 输入参数，用户态 timespec 地址；不得为 NULL。
 * @remainder: 输出参数，可选相对休眠剩余时间地址。
 * Context: 当前任务的系统调用上下文；会登记定时等待，不得持自旋锁。
 * Return: 成功登记或期限已过返回 0；参数或地址错误返回负 errno。
 */
int64_t sys_clock_nanosleep(int clock, int flags, uint64_t request, uint64_t remainder) {
    return sleep_until_spec(clock, flags, request, remainder);
}

/* 以启动时 Goldfish RTC 为锚点、用硬件 rdtime 单调计数器插值实时挂钟（避免每次 MMIO 陷入） */
static int64_t realtime_adj_ns;
static int32_t sys_timezone[2]; /* minutes west and DST, initially UTC */

/**
 * realtime_nanoseconds() - 取得 RTC 锚点推算的实时挂钟。
 *
 * 首次读取 RTC 后以单调计时器插值，并叠加 clock_settime 的软件偏移。
 * Context: 时间系统调用路径；可能访问 RTC MMIO；不获取显式锁。
 * Return: 非负 Unix 时间，单位为纳秒。
 */
uint64_t realtime_nanoseconds(void) {
    static uint64_t boot_rtc_ns, boot_ticks;
    uint64_t freq = hal_timer_freq();
    uint64_t base;
    if (!freq) base = hal_rtc_nanoseconds();
    else if (!boot_rtc_ns) {
        boot_ticks = hal_timer_ticks();
        boot_rtc_ns = hal_rtc_nanoseconds();
        base = boot_rtc_ns;
    } else {
        uint64_t delta = hal_timer_ticks() - boot_ticks;
        base = boot_rtc_ns + (delta / freq) * 1000000000UL +
               ((delta % freq) * 1000000000UL) / freq;
    }
    int64_t res = (int64_t)base + realtime_adj_ns;
    return res < 0 ? 0 : (uint64_t)res;
}

static int set_realtime(int64_t sec, int64_t nsec) {
    if (sec < 0 || nsec < 0 || nsec >= 1000000000L ||
        sec > (INT64_MAX - nsec) / 1000000000L) return -EINVAL;
    if (current->euid || !(current->cap_eff & (1UL << 25))) return -EPERM; /* CAP_SYS_TIME */
    int64_t want = sec * 1000000000L + nsec;
    uint64_t now = read_time_ticks(), hz = hal_timer_freq();
    uint64_t uptime = (now / hz) * 1000000000UL + (now % hz) * 1000000000UL / hz;
    if ((uint64_t)want < uptime) return -EINVAL;
    realtime_adj_ns += want - (int64_t)realtime_nanoseconds();
    return 0;
}

int64_t sys_settimeofday(uint64_t tv, uint64_t tz) {
    int64_t value[2];
    int32_t zone[2];
    if (tv && copy_user_in(value, tv, sizeof(value))) return -EFAULT;
    if (tz && copy_user_in(zone, tz, sizeof(zone))) return -EFAULT;
    if (tv && (value[1] < 0 || value[1] >= 1000000L)) return -EINVAL;
    if (tz && (zone[0] < -900 || zone[0] > 900)) return -EINVAL;
    if (tv) {
        int error = set_realtime(value[0], value[1] * 1000L);
        if (error) return error;
    } else if (current->euid || !(current->cap_eff & (1UL << 25))) return -EPERM;
    if (tz) kmemcpy(sys_timezone, zone, sizeof(zone));
    return 0;
}

/**
 * sys_clock_settime() - 调整实时挂钟的软件偏移。
 * @clock: 输入参数，仅接受 CLOCK_REALTIME。
 * @address: 输入参数，用户态 timespec 地址；不得为 NULL。
 * Context: 特权任务的系统调用上下文；读取用户内存；
 * 调用者必须串行化实时偏移修改。
 * Return: 成功返回 0；时钟、权限、时间或地址错误返回负 errno。
 */
int64_t sys_clock_settime(int clock, uint64_t address) {
    if (clock != 0) return -EINVAL; /* 仅 CLOCK_REALTIME 可设置 */
    int64_t spec[2];
    if (copy_user_in(spec, address, sizeof(spec))) return -EFAULT;
    return set_realtime(spec[0], spec[1]);
}

/**
 * sys_getpriority() - 查询进程或当前任务的 nice 值。
 * @which: 输入参数，优先级选择类别，范围 0 至 2。
 * @who: 输入参数，目标 ID；0 表示当前任务。
 * Context: 系统调用上下文；读取目标任务；调用者必须稳定任务表。
 * Return: 成功返回 20 减 nice；类别或目标无效返回负 errno。
 */
int64_t sys_getpriority(int which, int who) {
    if (which < 0 || which > 2) return -EINVAL;
    if (who < 0) return -ESRCH;
    if (which == 0 && who == 1 && !proc_task(1)) return 20;
    struct task *target = (which == 0 && who) ? proc_task((uint32_t)who) : current;
    if (!target) return -ESRCH;
    return 20 - target->nice;
}

/**
 * sys_setpriority() - 更新目标任务的 nice 值。
 * @which: 输入参数，优先级选择类别，范围 0 至 2。
 * @who: 输入参数，目标 ID；0 表示当前任务。
 * @prio: 输入参数，期望 nice，裁剪到 -20 至 19。
 * Context: 系统调用上下文；修改目标任务状态；
 * 调用者必须稳定任务表和调度状态。
 * Return: 成功返回 0；类别、目标或权限错误返回负 errno。
 */
int64_t sys_setpriority(int which, int who, int prio) {
    if (which < 0 || which > 2) return -EINVAL;
    if (who < 0) return -ESRCH;
    if (which == 0 && who == 1 && !proc_task(1)) {
        if (current->euid != 0) return -EPERM;
        return 0;
    }
    struct task *target = (which == 0 && who) ? proc_task((uint32_t)who) : current;
    if (!target) return -ESRCH;
    if (current->euid != 0 && target->uid != current->euid && target->euid != current->euid)
        return -EPERM;
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    if (prio < target->nice && current->euid != 0) return -EACCES;
    target->nice = prio;
    return 0;
}

/**
 * sys_prctl() - 处理当前任务受支持的进程控制选项。
 * @option: 输入参数，PR_SET/GET_NAME、DUMPABLE、PDEATHSIG 等编号。
 * @arg2: 输入输出参数，依选项为整数值或用户空间缓冲区地址。
 * @arg3: 输入参数，NO_NEW_PRIVS 要求为 0；其他分支当前忽略。
 * @arg4: 输入参数，NO_NEW_PRIVS 要求为 0；其他分支当前忽略。
 * @arg5: 输入参数，NO_NEW_PRIVS 要求为 0；其他分支当前忽略。
 * Context: 当前任务的系统调用上下文；可能访问用户内存，不获取锁。
 * Return: 查询返回选项值，设置成功返回 0；无效选项、权限或地址返回负 errno。
 */
int64_t sys_prctl(int option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    switch (option) {
    case 1: /* PR_SET_PDEATHSIG */
        if (arg2 > 64) return -EINVAL;
        current->pdeath_sig = (uint32_t)arg2;
        return 0;
    case 2: /* PR_GET_PDEATHSIG */ {
        int32_t sig = (int32_t)current->pdeath_sig;
        return copy_user_out(arg2, &sig, sizeof(sig));
    }
    case 3: /* PR_GET_DUMPABLE */
        return current->dumpable;
    case 4: /* PR_SET_DUMPABLE */
        if (arg2 != 0 && arg2 != 1) return -EINVAL;
        current->dumpable = (uint8_t)arg2;
        return 0;
    case 7: /* PR_GET_KEEPCAPS */
        return !!(current->securebits & 16U);
    case 8: /* PR_SET_KEEPCAPS */
        if (arg2 > 1) return -EINVAL;
        if (current->securebits & 32U) return -EPERM;
        current->securebits = (current->securebits & ~16U) | (unsigned)(arg2 << 4);
        return 0;
    case 15: /* PR_SET_NAME */ {
        char name[16];
        if (copy_user_in(name, arg2, sizeof(name))) return -EFAULT;
        name[15] = 0;
        kmemcpy(current->comm, name, 16);
        return 0;
    }
    case 16: /* PR_GET_NAME */
        return copy_user_out(arg2, current->comm, 16);
    case 29: /* PR_SET_TIMERSLACK */
        current->timer_slack_ns = arg2 ? arg2 : current->default_timer_slack_ns;
        return 0;
    case 30: /* PR_GET_TIMERSLACK */
        return (int64_t)(current->timer_slack_ns ? current->timer_slack_ns : 50000UL);
    case 36: /* PR_SET_CHILD_SUBREAPER */
        for (unsigned i = 0; i < task_high_water; ++i) {
            struct task *t = task_at(i);
            if (t->state != TASK_UNUSED && t->tgid == current->tgid)
                t->child_subreaper = !!arg2;
        }
        return 0;
    case 37: { /* PR_GET_CHILD_SUBREAPER */
        int32_t value = current->child_subreaper;
        return copy_user_out(arg2, &value, sizeof(value));
    }
    case 38: /* PR_SET_NO_NEW_PRIVS */
        if (arg2 != 1 || arg3 || arg4 || arg5) return -EINVAL;
        current->no_new_privs = 1;
        return 0;
    case 39: /* PR_GET_NO_NEW_PRIVS */
        if (arg2 || arg3 || arg4 || arg5) return -EINVAL;
        return current->no_new_privs;
    case 23: /* PR_CAPBSET_READ */
        if (arg2 > 40) return -EINVAL;
        return (current->cap_bounding >> arg2) & 1;
    case 24: /* PR_CAPBSET_DROP */
        if (current->euid || !(current->cap_eff & (1UL << 8))) return -EPERM;
        if (arg2 > 40) return -EINVAL;
        current->cap_bounding &= ~(1UL << arg2);
        return 0;
    case 27: /* PR_GET_SECUREBITS */
        return current->securebits;
    case 28: /* PR_SET_SECUREBITS */
        if (current->euid || !(current->cap_eff & (1UL << 8))) return -EPERM;
        if (arg2 & ~0xc0UL) return -EOPNOTSUPP;
        if ((current->securebits & 0x80) && current->securebits != arg2) return -EPERM;
        current->securebits = (unsigned)arg2;
        return 0;
    case 47: { /* PR_CAP_AMBIENT */
        if (arg4 || arg5 || arg3 > 40) return -EINVAL;
        uint64_t bit = 1UL << arg3;
        switch (arg2) {
        case 1: return !!(current->cap_ambient & bit);
        case 2:
            if ((current->securebits & 0x40) || !(current->cap_prm & current->cap_inh & bit))
                return -EPERM;
            current->cap_ambient |= bit;
            return 0;
        case 3: current->cap_ambient &= ~bit; return 0;
        case 4:
            if (arg3) return -EINVAL;
            current->cap_ambient = 0;
            return 0;
        default: return -EINVAL;
        }
    }
    default:
        return -EINVAL;
    }
}

/**
 * sys_gettimeofday() - 返回真实挂钟的 timeval 与 UTC 时区。
 * @tv: 输出参数，可选的 timeval 用户缓冲区，微秒表示。
 * @tz: 输出参数，可选的时区用户缓冲区；当前为 UTC 零偏移。
 * Context: 系统调用上下文；可访问 RTC 与用户内存；不获取显式锁。
 * Return: 成功返回 0；用户地址无效返回 -EFAULT。
 */
int64_t sys_gettimeofday(uint64_t tv, uint64_t tz) {
    uint64_t ns = realtime_nanoseconds();
    uint64_t timeval[2] = {ns / 1000000000UL, (ns % 1000000000UL) / 1000};
    if (tv && copy_user_out(tv, timeval, sizeof(timeval))) return -14;
    if (tz && copy_user_out(tz, sys_timezone, sizeof(sys_timezone))) return -14;
    return 0;
}

/**
 * sys_clock_gettime() - 读取受支持时钟源的当前时间。
 * @clock: 输入参数，实时、单调、启动或 CPU 时间时钟编号。
 * @address: 输出参数，用户态 timespec 缓冲区；不得为 NULL。
 *
 * 实时挂钟由 RTC 锚点插值；CPU 时间从当前任务记账读取。
 * Context: 系统调用上下文；访问计时器和用户内存，不获取显式锁。
 * Return: 成功返回 0；时钟或地址无效返回负 errno。
 */
int64_t sys_clock_gettime(int clock, uint64_t address) {
    uint64_t ns;
    if (clock == 0 || clock == 5 || clock == 8 || clock == 11) ns = realtime_nanoseconds();
    else if (clock == 1 || clock == 4 || clock == 6 || clock == 7 || clock == 9) {
        uint64_t ticks = hal_timer_ticks(), freq = hal_timer_freq();
        if (!freq) return -22;
        ns = (ticks / freq) * 1000000000UL +
             ((ticks % freq) * 1000000000UL) / freq;
    } else if (clock == 2 || clock == 3) {
        struct resource_usage usage = task_usage(current, clock == 3);
        uint64_t ticks = usage.user + usage.system;
        uint64_t freq = hal_timer_freq();
        if (!freq) return -22;
        ns = (ticks / freq) * 1000000000UL +
             ((ticks % freq) * 1000000000UL) / freq;
    } else return -22;
    uint64_t spec[2] = {ns / 1000000000UL, ns % 1000000000UL};
    return copy_user_out(address, spec, sizeof(spec));
}

/**
 * sys_clock_getres() - 返回时钟的计时器分辨率。
 * @clock: 输入参数，受支持的时钟编号。
 * @address: 输出参数，可选用户态 timespec；0 表示只校验时钟。
 * Context: 系统调用上下文；读取计时器频率并可写用户内存。
 * Return: 成功返回 0；时钟、频率或地址错误返回负 errno。
 */
int64_t sys_clock_getres(int clock, uint64_t address) {
    if (clock < 0 || clock > 11 || clock == 10) return -22;
    if (!address) return 0;
    uint64_t freq = hal_timer_freq();
    if (!freq) return -22;
    uint64_t spec[2] = {0, (1000000000UL + freq - 1) / freq};
    return copy_user_out(address, spec, sizeof(spec));
}

/**
 * sys_getcpu() - 返回当前实现的 CPU 与 NUMA 节点编号。
 * @cpu_addr: 输出参数，可选 CPU 编号用户地址。
 * @node_addr: 输出参数，可选 NUMA 节点编号用户地址。
 * @tcache: 输入参数，兼容参数，当前忽略。
 *
 * 注意：当前两个输出固定为 0，尚未读取实际 hart 或 NUMA 拓扑。
 * Context: 系统调用上下文；访问用户内存，不获取锁。
 * Return: 成功返回 0；用户地址无效返回 -EFAULT。
 */
int64_t sys_getcpu(uint64_t cpu_addr, uint64_t node_addr, uint64_t tcache) {
    (void)tcache;
    uint32_t zero = 0;
    if (cpu_addr && copy_user_out(cpu_addr, &zero, sizeof(zero))) return -EFAULT;
    if (node_addr && copy_user_out(node_addr, &zero, sizeof(zero))) return -EFAULT;
    return 0;
}

static char uts_nodename[65] = "oscomp";
char uts_domainname[65] = "localdomain";

/**
 * sys_uname() - 返回当前内核的 utsname 字段。
 * @address: 输出参数，至少容纳六个 65 字节字段的用户缓冲区。
 * Context: 系统调用上下文；读取全局主机名并写用户内存；
 * 调用者必须串行化主机名修改。
 * Return: 成功返回 0；用户地址无效返回 -EFAULT。
 */
int64_t sys_uname(uint64_t address) {
    char fields[6][65];
    const char *values[6] = {
        "Linux", uts_nodename, HAL_LINUX_RELEASE, "#1 SMP", HAL_MACHINE_NAME, uts_domainname
    };
    kmemset(fields, 0, sizeof(fields));
    for (unsigned i = 0; i < 6; i++) kmemcpy(fields[i], values[i], kstrlen(values[i]));
    return copy_user_out(address, fields, sizeof(fields));
}

/**
 * sys_sethostname() - 设置全局主机名。
 * @name_addr: 输入参数，用户态字节序列；len 为 0 时可为 0。
 * @len: 输入参数，名称字节数，最多 64。
 * Context: 特权任务的系统调用上下文；读取用户内存；
 * 调用者必须串行化全局名称修改。
 * Return: 成功返回 0；权限、长度或地址错误返回负 errno。
 */
int64_t sys_sethostname(uint64_t name_addr, uint64_t len) {
    if (current->euid != 0) return -EPERM;
    if (len > 64) return -EINVAL;
    char buf[65];
    if (len && copy_user_in(buf, name_addr, (size_t)len)) return -EFAULT;
    buf[len] = 0;
    kmemcpy(uts_nodename, buf, len + 1);
    return 0;
}

/**
 * sys_setdomainname() - 设置全局域名。
 * @name_addr: 输入参数，用户态字节序列；len 为 0 时可为 0。
 * @len: 输入参数，名称字节数，最多 64。
 * Context: 特权任务的系统调用上下文；读取用户内存；
 * 调用者必须串行化全局名称修改。
 * Return: 成功返回 0；权限、长度或地址错误返回负 errno。
 */
int64_t sys_setdomainname(uint64_t name_addr, uint64_t len) {
    if (current->euid != 0) return -EPERM;
    if (len > 64) return -EINVAL;
    char buf[65];
    if (len && copy_user_in(buf, name_addr, (size_t)len)) return -EFAULT;
    buf[len] = 0;
    kmemcpy(uts_domainname, buf, len + 1);
    return 0;
}

/**
 * sys_personality() - 查询或更换当前任务的人格标志。
 * @persona: 输入参数，低 32 位为新值；0xffffffff 表示只查询。
 * Context: 当前任务的系统调用上下文；不休眠，不获取锁。
 * Return: 始终返回修改前的低 32 位标志。
 */
int64_t sys_personality(uint64_t persona) {
    uint32_t old = current->personality;
    if ((uint32_t)persona != 0xffffffffU)
        current->personality = (uint32_t)persona;
    return old;
}

static int sched_privileged(void) {
    return !current->euid && (current->cap_eff & (1UL << 23)); /* CAP_SYS_NICE */
}

static int sched_same_owner(const struct task *target) {
    return current->euid == target->uid || current->euid == target->euid;
}

/* Apply the permission checks before changing nice, policy or run queue.
 * An unprivileged owner may keep or lower an existing RT priority even
 * after its soft limit has been reduced. */
static int check_sched_change(const struct task *target, uint32_t policy,
                              uint32_t priority, int nice, int reset) {
    if (sched_privileged()) return 0;
    if (!sched_same_owner(target) || (target->sched_reset_on_fork && !reset))
        return -EPERM;
    if (target->sched_policy == 5 && policy != 5 &&
        (uint64_t)(20 - target->nice) > target->rlimits[13][0]) return -EPERM;
    if (policy == 1 || policy == 2) {
        uint64_t limit = target->rlimits[14][0];
        if (target->sched_policy != policy && !limit) return -EPERM;
        if (priority > target->sched_priority && priority > limit) return -EPERM;
    } else if (nice < target->nice && (uint64_t)(20 - nice) > target->rlimits[13][0]) {
        return -EPERM;
    }
    return 0;
}

/**
 * sys_sched_setscheduler() - 设置任务的调度策略和优先级。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @policy: 输入参数，受支持的策略编号，可带 RESET_ON_FORK 位。
 * @param_addr: 输入参数，用户态优先级值；不得为 NULL。
 *
 * 普通类要求优先级为 0，FIFO/RR 要求范围 1 至 99。
 * Context: 系统调用上下文；修改就绪队列；
 * 调用者必须串行化目标任务和调度器状态。
 * Return: 成功返回 0；策略、目标、优先级或地址错误返回负 errno。
 */
int64_t sys_sched_setscheduler(int pid, int policy, uint64_t param_addr) {
    if (pid < 0 || !param_addr) return -EINVAL;
    int base = policy & 0xff;
    if (policy & ~(0xff | 0x40000000)) return -EINVAL;
    if (base != 0 && base != 1 && base != 2 && base != 3 && base != 5) return -EINVAL;
    int32_t prio = 0;
    if (copy_user_in(&prio, param_addr, sizeof(prio))) return -EFAULT;
    if ((base == 0 || base == 3 || base == 5) && prio != 0) return -EINVAL;
    if ((base == 1 || base == 2) && (prio < 1 || prio > 99)) return -EINVAL;
    struct task *target = find_sched_task(pid);
    if (!target) return -ESRCH;
    int reset = !!(policy & 0x40000000);
    int check = check_sched_change(target, (uint32_t)base, (uint32_t)prio, target->nice, reset);
    if (check) return check;
    target->sched_reset_on_fork = reset;
    task_set_sched_param(target, (uint32_t)base, (uint32_t)prio);
    schedule_requested = 1;
    return 0;
}

/**
 * sys_sched_getscheduler() - 查询任务调度策略。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * Context: 系统调用上下文；读取调度状态；调用者必须稳定任务表。
 * Return: 成功返回策略编号；无效 ID 返回 -EINVAL 或 -ESRCH。
 */
int64_t sys_sched_getscheduler(int pid) {
    struct task *target = find_sched_task(pid);
    if (!target) return pid < 0 ? -22 : -3;
    return target->sched_policy | (target->sched_reset_on_fork ? 0x40000000U : 0U);
}

/**
 * sys_sched_getparam() - 读出任务调度优先级。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @param_addr: 输出参数，用户态优先级缓冲区；不得为 NULL。
 * Context: 系统调用上下文；读取调度状态并写用户内存；
 * 调用者必须稳定目标任务。
 * Return: 成功返回 0；ID 或地址无效返回负 errno。
 */
int64_t sys_sched_getparam(int pid, uint64_t param_addr) {
    if (!param_addr) return -EINVAL;
    struct task *target = find_sched_task(pid);
    if (!target) return pid < 0 ? -22 : -3;
    int32_t prio = (int32_t)target->sched_priority;
    return copy_user_out(param_addr, &prio, sizeof(prio));
}

/**
 * sys_sched_setparam() - 保持策略并更换任务优先级。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @param_addr: 输入参数，用户态优先级值；不得为 NULL。
 * Context: 系统调用上下文；沿用 sys_sched_setscheduler() 的队列同步要求。
 * Return: 成功返回 0；ID、优先级或地址无效返回负 errno。
 */
int64_t sys_sched_setparam(int pid, uint64_t param_addr) {
    if (pid < 0 || !param_addr) return -EINVAL;
    struct task *target = find_sched_task(pid);
    if (!target) return -ESRCH;
    int policy = (int)target->sched_policy | (target->sched_reset_on_fork ? 0x40000000 : 0);
    return sys_sched_setscheduler(pid, policy, param_addr);
}

/**
 * struct linux_sched_attr - Linux 调度属性的用户 ABI 镜像。
 * @size: 结构体字节数，至少为本结构大小。
 * @sched_policy: 调度策略编号。
 * @sched_flags: 策略位掩码，当前只保存 RESET_ON_FORK。
 * @sched_nice: 普通类 nice 值，范围 -20 至 19。
 * @sched_priority: 实时优先级，范围 1 至 99；普通类为 0。
 * @sched_runtime: deadline 运行预算，单位为纳秒。
 * @sched_deadline: deadline 相对截止时间，单位为纳秒。
 * @sched_period: deadline 周期，单位为纳秒。
 *
 * 此对象按值在用户态与内核态复制，不持有指针或资源。
 */
struct linux_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
};

/**
 * sys_sched_getattr() - 读出任务当前调度属性。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @attr_addr: 输出参数，用户态属性结构；不得为 NULL。
 * @size: 输入参数，用户缓冲区字节数，至少为结构体大小。
 * @flags: 输入参数，必须为 0。
 * Context: 系统调用上下文；读取目标状态并写用户内存；
 * 调用者必须稳定任务生命周期。
 * Return: 成功返回 0；目标、大小或地址错误返回负 errno。
 */
int64_t sys_sched_getattr(int pid, uint64_t attr_addr, unsigned size, unsigned flags) {
    if (pid < 0 || flags || size < sizeof(struct linux_sched_attr) || !attr_addr) return -EINVAL;
    struct task *target = find_sched_task(pid);
    if (!target) return -ESRCH;
    struct linux_sched_attr a;
    kmemset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.sched_policy = target->sched_policy;
    a.sched_flags = target->sched_reset_on_fork ? 1UL : 0UL;
    a.sched_nice = target->nice;
    a.sched_priority = target->sched_priority;
    return copy_user_out(attr_addr, &a, sizeof(a));
}

/**
 * sys_sched_setattr() - 验证并安装任务调度属性。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @attr_addr: 输入参数，用户态属性结构；不得为 NULL。
 * @flags: 输入参数，必须为 0。
 *
 * 普通与实时类分别校验优先级；未提供带宽预留的类别返回不支持。
 * Context: 系统调用上下文；读取用户内存并重排就绪队列；
 * 调用者必须串行化任务和调度状态。
 * Return: 成功返回 0；策略、值、目标或地址错误返回负 errno。
 */
int64_t sys_sched_setattr(int pid, uint64_t attr_addr, unsigned flags) {
    if (pid < 0 || flags || !attr_addr) return -EINVAL;
    struct task *target = find_sched_task(pid);
    if (!target) return -ESRCH;
    struct linux_sched_attr a;
    if (copy_user_in(&a, attr_addr, sizeof(a))) return -EFAULT;
    if (a.size < sizeof(a) || (a.sched_flags & ~7UL)) return -EINVAL;
    uint32_t p = a.sched_policy;
    int nice = target->nice;
    if (p == 0 || p == 3 || p == 5) {
        if (a.sched_priority != 0) return -EINVAL;
        if (a.sched_nice < -20 || a.sched_nice > 19) return -EINVAL;
        nice = a.sched_nice;
    } else if (p == 1 || p == 2) {
        if (a.sched_priority < 1 || a.sched_priority > 99) return -EINVAL;
    } else if (p == 6) {
        if (a.sched_priority || !a.sched_runtime || a.sched_deadline < a.sched_runtime ||
            (a.sched_period && a.sched_period < a.sched_deadline)) return -EINVAL;
        return sched_privileged() ? -EOPNOTSUPP : -EPERM;
    } else return -EINVAL;
    if (a.sched_flags & ~1UL) return -EOPNOTSUPP;
    int reset = !!(a.sched_flags & 1UL);
    int check = check_sched_change(target, p, a.sched_priority, nice, reset);
    if (check) return check;
    target->nice = nice;
    target->sched_reset_on_fork = reset;
    task_set_sched_param(target, p, a.sched_priority);
    schedule_requested = 1;
    return 0;
}

/* ==================== POSIX 进程定时器（timer_create/settime/gettime/delete） ==================== */
#define POSIX_TIMER_MAX 32U
/**
 * struct posix_timer - 固定池中的进程定时器。
 * @used: 槽位占用标志。
 * @tgid: 所属线程组 ID，定时器存活期内有效。
 * @clock: 时钟源编号。
 * @notify: 通知方式编号，当前支持的子集由 timer_create() 校验。
 * @signo: 到期投递的信号编号。
 * @deadline: 下次绝对到期时刻，单位为硬件 ticks；0 表示未启用。
 * @interval: 重复间隔，单位为硬件 ticks；0 表示一次性。
 * @overrun: 累积超限次数。
 *
 * 对象由静态池持有；调用者必须串行化计时器扫描和修改。
 */
struct posix_timer {
    int used;
    uint32_t tgid;
    int clock;
    int notify;
    int signo;
    uint32_t owner_tid, target_tid, pending;
    uint64_t value;
    uint64_t deadline;
    uint64_t interval;
    int overrun;
    int absolute_wall;
};
static struct posix_timer posix_timers[POSIX_TIMER_MAX];
static unsigned active_posix_timers;
static uint32_t timer_token;

void posix_timers_forget(uint32_t tgid) {
    if (!active_posix_timers) return;
    for (unsigned i = 0; i < POSIX_TIMER_MAX; ++i) {
        if (!posix_timers[i].used || posix_timers[i].tgid != tgid) continue;
        posix_timers[i].used = 0;
        --active_posix_timers;
    }
}

static uint64_t timer_ticks(uint64_t sec, uint64_t nsec) {
    uint64_t freq = hal_timer_freq();
    uint64_t part = (nsec * freq + 999999999UL) / 1000000000UL;
    if (sec > (UINT64_MAX - part) / freq) return UINT64_MAX;
    return sec * freq + part;
}

static uint64_t timer_add_ticks(uint64_t base, uint64_t ticks) {
    return ticks > UINT64_MAX - base ? UINT64_MAX : base + ticks;
}

/* Absolute realtime timers follow clock_settime(). Relative ones use
 * monotonic elapsed time. CPU clocks advance only while their owner runs. */
static uint64_t timer_clock_now(const struct posix_timer *t, uint64_t now) {
    if (t->absolute_wall) {
        uint64_t ns = realtime_nanoseconds(), freq = hal_timer_freq();
        return (ns / 1000000000UL) * freq + (ns % 1000000000UL) * freq / 1000000000UL;
    }
    if (t->clock == 2 || t->clock == 3) {
        struct task *owner = proc_task(t->clock == 2 ? t->tgid : t->owner_tid);
        if (!owner) return 0;
        struct resource_usage u = task_usage(owner, t->clock == 3);
        return u.user + u.system;
    }
    return now;
}

/* Forward by whole periods without multiplying an unbounded overrun
 * count by the period. Preserve phase even if several periods elapsed. */
static uint64_t timer_forward(struct posix_timer *t, uint64_t now) {
    if (!t->deadline || t->deadline > now) return 0;
    if (!t->interval) {
        t->deadline = 0;
        return 1;
    }
    uint64_t late = now - t->deadline;
    t->deadline = timer_add_ticks(now, t->interval - late % t->interval);
    return 1 + late / t->interval;
}

/* At most one queued signal per timer. Finish accounting when the signal
 * is consumed, including periods elapsed while it was masked. A generation
 * token keeps delayed signals from rearming a deleted or replaced timer. */
uint32_t posix_timer_overrun(const struct task *task, const struct pending_siginfo *info, int consume) {
    if (!info->timer_token || info->pid >= POSIX_TIMER_MAX) return info->uid;
    struct posix_timer *t = &posix_timers[info->pid];
    if (!t->used || t->tgid != task->tgid || t->pending != info->timer_token) return info->uid;
    struct posix_timer preview;
    if (!consume) { preview = *t; t = &preview; }
    uint64_t extra = timer_forward(t, timer_clock_now(t, read_time_ticks()));
    uint32_t missed = extra > INT32_MAX - info->uid ? INT32_MAX : info->uid + (uint32_t)extra;
    if (consume) {
        t->overrun = (int)missed;
        t->pending = 0;
    }
    return missed;
}

/**
 * posix_timers_reset_all() - 清空进程定时器固定池。
 * Context: 会话重置路径；调用者必须保证没有任务仍引用定时器；
 * 不休眠，未获取显式计时器锁。
 */
void posix_timers_reset_all(void) {
    if (!active_posix_timers) return;
    kmemset(posix_timers, 0, sizeof(posix_timers));
    active_posix_timers = 0;
}

/**
 * posix_timers_tick() - 投递到期通知并更新下一期限。
 * @now: 输入参数，当前单调硬件 ticks。
 * @earliest: 输入输出参数，目前最早期限；不得为 NULL。
 * Context: 调度计时器路径；可能投递信号；调用者必须串行化定时器池。
 */
void posix_timers_tick(uint64_t now, uint64_t *earliest) {
    if (!active_posix_timers) return;
    for (unsigned i = 0; i < POSIX_TIMER_MAX; i++) {
        struct posix_timer *t = &posix_timers[i];
        if (!t->used || !t->deadline || t->pending || t->notify == 1) continue;
        struct task *target = proc_task(t->target_tid);
        if (!target || target->state >= TASK_ZOMBIE || target->tgid != t->tgid) continue;
        uint64_t stamp = timer_clock_now(t, now);
        if (stamp < t->deadline) {
            /* A sleeping task cannot reach a CPU-time deadline by waiting. */
            if ((t->clock == 2 && (!current || current->tgid != t->tgid)) ||
                (t->clock == 3 && (!current || current->tid != t->owner_tid))) continue;
            uint64_t next = timer_add_ticks(now, t->deadline - stamp);
            if (next < *earliest) *earliest = next;
            continue;
        }
        uint64_t missed = timer_forward(t, stamp) - 1;
        unsigned signo = (unsigned)t->signo;
        uint64_t bit = 1UL << (signo - 1);
        if (signo < 32 && (target->signal_pending & bit)) continue;
        if (++timer_token == 0) ++timer_token;
        t->pending = timer_token;
        struct pending_siginfo info = {
            .code = -2, /* SI_TIMER: si_timerid and si_overrun use offsets 16 and 20 */
            .pid = i, .uid = missed > INT32_MAX ? INT32_MAX : (uint32_t)missed,
            .value = t->value, .timer_token = timer_token
        };
        int err = deliver_signal_info(target, (int)signo, info);
        if (err || !(target->signal_pending & bit)) t->pending = 0;
    }
}

static struct posix_timer *find_posix_timer(int timerid) {
    if (timerid < 0 || (unsigned)timerid >= POSIX_TIMER_MAX) return NULL;
    struct posix_timer *t = &posix_timers[timerid];
    if (!t->used || t->tgid != current->tgid) return NULL;
    return t;
}

/**
 * sys_timer_create() - 为当前线程组分配进程定时器。
 * @clockid: 输入参数，受支持的实时、单调或 CPU 时钟编号。
 * @sevp_addr: 输入参数，可选用户态通知配置；0 使用 SIGALRM。
 * @timerid_addr: 输出参数，用户态计时器 ID 缓冲区；不得为 NULL。
 * Context: 系统调用上下文；访问用户内存和固定池；未获取显式计时器锁。
 * Return: 成功返回 0；时钟、通知、地址或池容量错误返回负 errno。
 */
int64_t sys_timer_create(int clockid, uint64_t sevp_addr, uint64_t timerid_addr) {
    if (clockid != 0 && clockid != 1 && clockid != 2 && clockid != 3 &&
        clockid != 7 && clockid != 8 && clockid != 9 && clockid != 11)
        return -EINVAL;
    int notify = 0, signo = 14; /* SIGEV_SIGNAL, SIGALRM */
    uint32_t target_tid = current->tgid;
    uint64_t value = 0;
    if (sevp_addr) {
        struct { uint64_t sival; int32_t signo; int32_t notify; int32_t tid; } sev;
        if (copy_user_in(&sev, sevp_addr, sizeof(sev))) return -EFAULT;
        if (sev.notify != 0 && sev.notify != 1 && sev.notify != 4) return -EINVAL;
        if (sev.notify != 1 && (sev.signo <= 0 || sev.signo > 64)) return -EINVAL;
        if (sev.notify == 4) { /* SIGEV_THREAD_ID */
            struct task *target = proc_task((uint32_t)sev.tid);
            if (!target || target->tgid != current->tgid || target->state >= TASK_ZOMBIE)
                return -EINVAL;
            target_tid = target->tid;
        }
        notify = sev.notify;
        signo = sev.signo;
        value = sev.sival;
    }
    int slot = -1;
    for (unsigned i = 0; i < POSIX_TIMER_MAX; i++)
        if (!posix_timers[i].used) { slot = (int)i; break; }
    if (slot < 0) return -ENOMEM;
    int32_t id = slot;
    if (copy_user_out(timerid_addr, &id, sizeof(id))) return -EFAULT;
    posix_timers[slot] = (struct posix_timer){
        .used = 1, .tgid = current->tgid, .clock = clockid,
        .owner_tid = current->tid, .target_tid = target_tid,
        .value = sevp_addr ? value : (uint32_t)id,
        .notify = notify, .signo = signo
    };
    active_posix_timers++;
    return 0;
}

/**
 * sys_timer_gettime() - 读取定时器间隔与剩余时间。
 * @timerid: 输入参数，当前线程组的定时器 ID。
 * @curr_addr: 输出参数，用户态 itimerspec 缓冲区；不得为 NULL。
 * Context: 系统调用上下文；读取计时器并写用户内存；
 * 调用者必须串行化定时器池。
 * Return: 成功返回 0；ID 或地址无效返回负 errno。
 */
int64_t sys_timer_gettime(int timerid, uint64_t curr_addr) {
    struct posix_timer *t = find_posix_timer(timerid);
    if (!t) return -EINVAL;
    uint64_t freq = hal_timer_freq(), now = timer_clock_now(t, read_time_ticks());
    int64_t out[4] = {0, 0, 0, 0};
    if (freq && t->interval) {
        out[0] = (int64_t)(t->interval / freq);
        out[1] = (int64_t)(((t->interval % freq) * 1000000000UL) / freq);
    }
    if (freq && t->deadline) {
        uint64_t rem = t->deadline > now ? t->deadline - now : 0;
        if (!rem && t->interval) rem = t->interval - (now - t->deadline) % t->interval;
        out[2] = (int64_t)(rem / freq);
        out[3] = (int64_t)(((rem % freq) * 1000000000UL) / freq);
    }
    return copy_user_out(curr_addr, out, sizeof(out));
}

/**
 * sys_timer_getoverrun() - 读取定时器超限次数。
 * @timerid: 输入参数，当前线程组的定时器 ID。
 * Context: 系统调用上下文；读取固定池；调用者必须串行化定时器状态。
 * Return: 成功返回超限次数；ID 无效返回 -EINVAL。
 */
int64_t sys_timer_getoverrun(int timerid) {
    struct posix_timer *t = find_posix_timer(timerid);
    if (!t) return -EINVAL;
    return t->overrun;
}

/**
 * sys_timer_settime() - 安装、重设或撤销进程定时器。
 * @timerid: 输入参数，当前线程组的定时器 ID。
 * @flags: 输入参数，0 为相对期限，1 为 TIMER_ABSTIME。
 * @new_addr: 输入参数，用户态新 itimerspec；不得为 NULL。
 * @old_addr: 输出参数，可选旧 itimerspec 缓冲区。
 *
 * 期限换算为硬件 ticks；零值撤销，非零间隔形成周期定时器。
 * Context: 系统调用上下文；访问用户内存并修改计时器池；
 * 调用者必须串行化计时器扫描与更新。
 * Return: 成功返回 0；ID、时间、标志或地址错误返回负 errno。
 */
int64_t sys_timer_settime(int timerid, int flags, uint64_t new_addr, uint64_t old_addr) {
    if (flags & ~1) return -EINVAL;
    if (!new_addr) return -EINVAL;
    struct posix_timer *t = find_posix_timer(timerid);
    if (!t) return -EINVAL;
    int64_t nv[4];
    if (copy_user_in(nv, new_addr, sizeof(nv))) return -EFAULT;
    if (nv[0] < 0 || nv[1] < 0 || nv[1] >= 1000000000L ||
        nv[2] < 0 || nv[3] < 0 || nv[3] >= 1000000000L) return -EINVAL;
    if (old_addr) {
        int64_t r = sys_timer_gettime(timerid, old_addr);
        if (r) return r;
    }
    t->pending = 0;
    t->overrun = 0;
    t->absolute_wall = (flags & 1) && (t->clock == 0 || t->clock == 8 || t->clock == 11);
    t->interval = timer_ticks((uint64_t)nv[0], (uint64_t)nv[1]);
    uint64_t value = timer_ticks((uint64_t)nv[2], (uint64_t)nv[3]);
    t->deadline = value;
    if (value && !(flags & 1))
        t->deadline = timer_add_ticks(timer_clock_now(t, read_time_ticks()), value);
    return 0;
}

/**
 * sys_timer_delete() - 释放当前线程组的进程定时器槽位。
 * @timerid: 输入参数，当前线程组的定时器 ID。
 * Context: 系统调用上下文；不休眠；调用者必须串行化定时器池。
 * Return: 成功返回 0；ID 无效返回 -EINVAL。
 */
int64_t sys_timer_delete(int timerid) {
    struct posix_timer *t = find_posix_timer(timerid);
    if (!t) return -EINVAL;
    kmemset(t, 0, sizeof(*t));
    if (active_posix_timers) active_posix_timers--;
    return 0;
}

/* ==================== kcmp / ioprio / adjtimex ==================== */
static int64_t kcmp_order(uintptr_t a, uintptr_t b) {
    if (a == b) return 0;
    return a < b ? 1 : 2;
}

/* 两组 iovec 均位于调用者空间。在第一次写入前快照描述符，避免目标
 * 覆盖自身或另一组描述符。每组至多 1024 项，不把大数组压入内核栈。 */
struct vm_iovec { uint64_t base, len; };
#define VM_IOV_PER_PAGE (HAL_PAGE_SIZE / sizeof(struct vm_iovec))
struct vm_vectors {
    struct vm_iovec *pages[(1024 + VM_IOV_PER_PAGE - 1) / VM_IOV_PER_PAGE];
    unsigned count, index;
    uint64_t total;
};

static int vm_vectors_import(struct vm_vectors *v, uint64_t addr, uint64_t count) {
    if (count > 1024) return -EINVAL;
    if (count && (addr >= HAL_USER_TOP ||
        count * sizeof(struct vm_iovec) > HAL_USER_TOP - addr)) return -EFAULT;
    while (v->count < count) {
        unsigned nr = count - v->count;
        if (nr > VM_IOV_PER_PAGE) nr = VM_IOV_PER_PAGE;
        struct vm_iovec *page = frame_alloc();
        if (!page) return -ENOMEM;
        v->pages[v->count / VM_IOV_PER_PAGE] = page;
        size_t bytes = nr * sizeof(*page);
        if (copy_user_in(page, addr, bytes)) return -EFAULT;
        for (unsigned i = 0; i < nr; i++) {
            if (page[i].len > INT64_MAX - v->total) return -EINVAL;
            v->total += page[i].len;
        }
        v->count += nr;
        addr += bytes;
    }
    return 0;
}

static void vm_vectors_release(struct vm_vectors *v) {
    for (unsigned i = 0; i < sizeof(v->pages) / sizeof(v->pages[0]); i++)
        if (v->pages[i]) frame_release(v->pages[i]);
}

static struct vm_iovec *vm_vector_next(struct vm_vectors *v) {
    while (v->index < v->count) {
        struct vm_iovec *entry = &v->pages[v->index / VM_IOV_PER_PAGE][v->index % VM_IOV_PER_PAGE];
        if (entry->len) return entry;
        v->index++;
    }
    return NULL;
}

/* 当前内核只有一个用户命名空间。按真实凭据检查对方的三组身份、
 * dumpable 和 permitted 集合。特权路径还要求有效的 CAP_SYS_PTRACE。 */
int vm_access_permitted(const struct task *t) {
    if (current->tgid == t->tgid) return 1;
    if (!current->euid && (current->cap_eff & (1UL << 19))) return 1;
    return t->dumpable == 1 && !(t->cap_prm & ~current->cap_prm) &&
        current->uid == t->uid && current->uid == t->euid && current->uid == t->saved_uid &&
        current->gid == t->gid && current->gid == t->egid && current->gid == t->saved_gid;
}

/* 系统调用串行区内目标任务与 mm 生命周期稳定。每次只跨越两侧
 * 各一页，走常规缺页和写时复制。出错时保留并返回已完成的字节数。 */
int64_t sys_process_vm(int pid, uint64_t local, uint64_t lcnt, uint64_t remote,
                       uint64_t rcnt, uint64_t flags, int write) {
    if (flags) return -EINVAL;
    struct vm_vectors lv = {0}, rv = {0};
    int64_t done = 0;
    void *buf = NULL;
    int err = vm_vectors_import(&lv, local, lcnt);
    if (err || !lv.total) goto out;
    err = vm_vectors_import(&rv, remote, rcnt);
    if (err || !rv.total) goto out;
    struct task *t = pid > 0 ? proc_task((uint32_t)pid) : NULL;
    if (!t || t->state >= TASK_ZOMBIE || !t->mm) { err = -ESRCH; goto out; }
    if (!vm_access_permitted(t)) { err = -EPERM; goto out; }
    buf = frame_alloc();
    if (!buf) { err = -ENOMEM; goto out; }
    for (;;) {
        struct vm_iovec *l = vm_vector_next(&lv), *r = vm_vector_next(&rv);
        if (!l || !r) break;
        if (l->base >= HAL_USER_TOP || r->base >= HAL_USER_TOP) { err = -EFAULT; break; }
        size_t n = HAL_PAGE_SIZE - (l->base & (HAL_PAGE_SIZE - 1));
        size_t right = HAL_PAGE_SIZE - (r->base & (HAL_PAGE_SIZE - 1));
        if (n > right) n = right;
        if (n > l->len) n = l->len;
        if (n > r->len) n = r->len;
        if (copy_mm_in(write ? current->mm : t->mm, buf, write ? l->base : r->base, n) ||
            copy_mm_out(write ? t->mm : current->mm, write ? r->base : l->base, buf, n)) {
            err = -EFAULT;
            break;
        }
        done += n;
        l->base += n;
        l->len -= n;
        r->base += n;
        r->len -= n;
    }
out:
    if (buf) frame_release(buf);
    vm_vectors_release(&lv);
    vm_vectors_release(&rv);
    return done ? done : err;
}

/**
 * sys_kcmp() - 比较两个任务共享内核对象的身份。
 * @pid1: 输入参数，第一个正整数任务 ID。
 * @pid2: 输入参数，第二个正整数任务 ID。
 * @type: 输入参数，文件、mm、文件表、fs、信号或任务对象类别。
 * @idx1: 输入参数，文件类别下的第一个描述符；其他类别忽略。
 * @idx2: 输入参数，文件类别下的第二个描述符；其他类别忽略。
 * Context: 系统调用上下文；读取两个任务对象；调用者必须稳定其生命周期。
 * Return: 相同返回 0，不同返回 1 或 2；对象或参数错误返回负 errno。
 */
int64_t sys_kcmp(int pid1, int pid2, int type, uint64_t idx1, uint64_t idx2) {
    if (pid1 <= 0 || pid2 <= 0) return -ESRCH;
    struct task *t1 = proc_task((uint32_t)pid1);
    struct task *t2 = proc_task((uint32_t)pid2);
    if (!t1 || !t2 || t1->state >= TASK_ZOMBIE || t2->state >= TASK_ZOMBIE) return -ESRCH;
    switch (type) {
    case 0: { /* KCMP_FILE */
        struct open_file *f1 = fd_file_get(t1->fd_table, (int)idx1);
        struct open_file *f2 = fd_file_get(t2->fd_table, (int)idx2);
        if (!f1 || !f2) return -EBADF;
        return kcmp_order((uintptr_t)f1, (uintptr_t)f2);
    }
    case 1: return kcmp_order((uintptr_t)t1->mm, (uintptr_t)t2->mm);                 /* KCMP_VM */
    case 2: return kcmp_order((uintptr_t)t1->fd_table, (uintptr_t)t2->fd_table);     /* KCMP_FILES */
    case 3: return kcmp_order((uintptr_t)t1->fs, (uintptr_t)t2->fs);                 /* KCMP_FS */
    case 4: return kcmp_order((uintptr_t)t1->signal_ctx, (uintptr_t)t2->signal_ctx); /* KCMP_SIGHAND */
    case 5: return kcmp_order(t1->io_group, t2->io_group);                          /* KCMP_IO */
    case 6: return kcmp_order(t1->sem_undo ? (uintptr_t)t1->sem_undo : (uintptr_t)t1,
                              t2->sem_undo ? (uintptr_t)t2->sem_undo : (uintptr_t)t2); /* KCMP_SYSVSEM */
    default: return -EINVAL;
    }
}

/* CLONE_IO shares the priority context independent of the lifetime of
 * the task that created it. Keys are never recycled with a numeric PID. */
static void set_io_group_priority(struct task *t, uint32_t priority) {
    for (unsigned i = 0; i < task_high_water; ++i) {
        struct task *other = task_at(i);
        if (other->state != TASK_UNUSED && other->io_group == t->io_group)
            other->ioprio = priority;
    }
}

/**
 * sys_ioprio_set() - 按任务、进程组或用户设置 I/O 优先级。
 * @which: 输入参数，选择类别，范围 1 至 3。
 * @who: 输入参数，非负目标 ID；0 取当前任务对应类别。
 * @ioprio: 输入参数，类别与类内优先级编码。
 * Context: 系统调用上下文；遍历并修改任务表；调用者必须串行化任务状态。
 * Return: 成功返回 0；目标、权限或优先级无效返回负 errno。
 */
int64_t sys_ioprio_set(int which, int who, int ioprio) {
    if (which < 1 || which > 3 || who < 0) return -EINVAL;
    unsigned cls = ((unsigned)ioprio >> 13) & 7U;
    unsigned data = (unsigned)ioprio & 0x1fffU;
    if (cls > 3) return -EINVAL;
    if ((cls == 1 || cls == 2) && data >= 8) return -EINVAL;
    if (cls == 1 && current->euid != 0) return -EPERM; /* IOPRIO_CLASS_RT 需特权 */
    if (which == 1) {
        struct task *t = who ? proc_task((uint32_t)who) : current;
        if (!t) return -ESRCH;
        set_io_group_priority(t, (uint32_t)ioprio);
        return 0;
    }
    int found = 0;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE) continue;
        if ((which == 2 && (who ? t->pgid == (uint32_t)who : t->pgid == current->pgid)) ||
            (which == 3 && (who ? t->uid == (uint32_t)who : t->uid == current->uid))) {
            set_io_group_priority(t, (uint32_t)ioprio);
            found = 1;
        }
    }
    return found ? 0 : -ESRCH;
}

/**
 * sys_ioprio_get() - 查询任务、进程组或用户的 I/O 优先级。
 * @which: 输入参数，选择类别，范围 1 至 3。
 * @who: 输入参数，非负目标 ID；0 取当前任务对应类别。
 * Context: 系统调用上下文；读取任务表；调用者必须稳定任务对象。
 * Return: 成功返回优先级编码；目标或类别无效返回负 errno。
 */
int64_t sys_ioprio_get(int which, int who) {
    if (which < 1 || which > 3 || who < 0) return -EINVAL;
    if (which == 1) {
        struct task *t = who ? proc_task((uint32_t)who) : current;
        if (!t) return -ESRCH;
        return t->ioprio ? (int64_t)t->ioprio : (int64_t)((2U << 13) | 4U); /* BE prio 4 */
    }
    int best = -1;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE) continue;
        if ((which == 2 && (who ? t->pgid == (uint32_t)who : t->pgid == current->pgid)) ||
            (which == 3 && (who ? t->uid == (uint32_t)who : t->uid == current->uid))) {
            int p = t->ioprio ? (int)t->ioprio : (int)((2U << 13) | 4U);
            if (best < 0 || p < best) best = p;
        }
    }
    return best >= 0 ? best : -ESRCH;
}

static int64_t timex_offset, timex_freq, timex_maxerror = 500000, timex_esterror = 500000;
static int32_t timex_status = 64; /* STA_UNSYNC */
static int64_t timex_constant = 2, timex_tick = 10000;

/**
 * sys_adjtimex() - 查询或保存实时钟校准参数。
 * @tx_addr: 输入输出参数，用户态 timex 结构地址；不得为 NULL。
 *
 * 当前保存 offset、frequency 等控制字段并返回实时时刻；
 * 这些字段不参与 realtime_nanoseconds() 的插值速率。
 * Context: 系统调用上下文；访问用户内存和全局校准状态；
 * 调用者必须串行化修改。
 * Return: 成功返回 TIME_OK 值 0；权限、模式或地址错误返回负 errno。
 */
int64_t sys_adjtimex(uint64_t tx_addr) {
    if (!tx_addr) return -EFAULT;
    uint8_t tx[208];
    if (copy_user_in(tx, tx_addr, sizeof(tx))) return -EFAULT;
    uint32_t modes = *(uint32_t *)(tx + 0);
    if (modes && modes != 0xa001U && current->euid != 0) return -EPERM;
    if ((modes & 0x8000U) && modes != 0x8001U && modes != 0xa001U) return -EINVAL;
    if (modes & 0x0001U) { /* ADJ_OFFSET */
        int64_t off = *(int64_t *)(tx + 8);
        if (off > 512000L || off < -512000L) return -EINVAL;
        timex_offset = off;
    }
    if (modes & 0x0002U) { /* ADJ_FREQUENCY */
        int64_t f = *(int64_t *)(tx + 16);
        if (f > 32768000L || f < -32768000L) return -EINVAL;
        timex_freq = f;
    }
    if (modes & 0x0004U) {
        int64_t me = *(int64_t *)(tx + 24);
        if (me < 0 || me >= 16000000L) return -EINVAL;
        timex_maxerror = me;
    }
    if (modes & 0x0008U) {
        int64_t ee = *(int64_t *)(tx + 32);
        if (ee < 0 || ee >= 16000000L) return -EINVAL;
        timex_esterror = ee;
    }
    if (modes & 0x0010U) timex_status = *(int32_t *)(tx + 40);
    if (modes & 0x0020U) {
        int64_t c = *(int64_t *)(tx + 48);
        if (c < 0) return -EINVAL;
        timex_constant = c;
    }
    if (modes & 0x4000U) { /* ADJ_TICK (LP64 offset 88) */
        int64_t tick = *(int64_t *)(tx + 88);
        if (tick < 9000L || tick > 11000L) return -EINVAL;
        timex_tick = tick;
    }
    uint64_t ns = realtime_nanoseconds();
    *(int64_t *)(tx + 8) = timex_offset;
    *(int64_t *)(tx + 16) = timex_freq;
    *(int64_t *)(tx + 24) = timex_maxerror;
    *(int64_t *)(tx + 32) = timex_esterror;
    *(int32_t *)(tx + 40) = timex_status;
    *(int64_t *)(tx + 48) = timex_constant;
    *(int64_t *)(tx + 72) = (int64_t)(ns / 1000000000UL);
    *(int64_t *)(tx + 80) = (int64_t)((ns % 1000000000UL) / 1000UL);
    *(int64_t *)(tx + 88) = timex_tick;
    if (copy_user_out(tx_addr, tx, sizeof(tx))) return -EFAULT;
    return 0; /* TIME_OK */
}

/**
 * sys_clock_adjtime() - 对实时时钟执行 timex 查询或设置。
 * @clockid: 输入参数，仅接受 CLOCK_REALTIME。
 * @tx_addr: 输入输出参数，用户态 timex 结构地址；不得为 NULL。
 * Context: 系统调用上下文；沿用 sys_adjtimex() 的全局状态同步要求。
 * Return: 成功返回 0；时钟或 timex 参数错误返回负 errno。
 */
int64_t sys_clock_adjtime(int clockid, uint64_t tx_addr) {
    if (clockid != 0) return -EINVAL;
    return sys_adjtimex(tx_addr);
}

/**
 * sys_reboot() - 校验特权重启请求。
 * @magic1: 输入参数，必须为 Linux reboot 第一魔数。
 * @magic2: 输入参数，必须为受支持的第二魔数之一。
 * @cmd: 输入参数，当前只接受 CAD_ON 或 CAD_OFF。
 * @arg: 输入参数，当前忽略。
 *
 * 注意：当前接受的命令只返回成功，不实际重启或关机。
 * Context: 当前任务的系统调用上下文；不休眠，不获取锁。
 * Return: 校验通过返回 0；权限、魔数或命令错误返回负 errno。
 */
int64_t sys_reboot(int magic1, int magic2, unsigned cmd, uint64_t arg) {
    (void)arg;
    if (current->euid != 0) return -EPERM;
    if ((uint32_t)magic1 != 0xfee1deadU) return -EINVAL;
    if ((uint32_t)magic2 != 0x28121969U && (uint32_t)magic2 != 0x05121996U &&
        (uint32_t)magic2 != 0x16041998U && (uint32_t)magic2 != 0x20112000U)
        return -EINVAL;
    if (cmd == 0x89abcdefU || cmd == 0x00000000U) return 0; /* CAD_ON / CAD_OFF */
    return -EINVAL;
}

/**
 * sys_ptrace() - 处理受限的调试请求。
 * @request: 输入参数，当前仅 PTRACE_TRACEME 返回成功。
 * @pid: 输入参数，其他请求的目标任务 ID。
 * @addr: 输入参数，当前忽略。
 * @data: 输入输出参数，当前忽略。
 *
 * 注意：其他调试请求当前均拒绝，不提供跟踪功能。
 * Context: 系统调用上下文；查询任务表；调用者必须稳定目标生命周期。
 * Return: PTRACE_TRACEME 返回 0；其他请求返回 -ESRCH 或 -EPERM。
 */
int64_t sys_ptrace(int64_t request, int pid, uint64_t addr, uint64_t data) {
    (void)addr; (void)data;
    if (request == 0) return 0; /* PTRACE_TRACEME */
    if (pid <= 0) return -ESRCH;
    struct task *t = proc_task((uint32_t)pid);
    if (!t) return -ESRCH;
    if (current->euid != 0 && (t->uid != current->euid || t->euid != current->euid))
        return -EPERM;
    if (t == current) return -EPERM;
    return -EPERM;
}

/**
 * sys_sched_setaffinity() - 记录目标任务的有效 CPU 掩码。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @size: 输入参数，用户掩码字节数，必须非零。
 * @mask_addr: 输入参数，用户态 CPU 位掩码；不得为 NULL。
 *
 * 注意：当前仅接受包含 bit 0 的掩码，实际只保存 bit 0。
 * Context: 系统调用上下文；读取用户内存并修改任务状态；
 * 调用者必须稳定目标任务。
 * Return: 成功返回 0；目标、大小、掩码或地址错误返回负 errno。
 */
int64_t sys_sched_setaffinity(int pid, uint64_t size, uint64_t mask_addr) {
    struct task *target = find_sched_task(pid);
    if (!target) return pid < 0 ? -22 : -3;
    if (!size) return -22;
    uint64_t mask = 0;
    size_t take = size < sizeof(mask) ? (size_t)size : sizeof(mask);
    if (copy_user_in(&mask, mask_addr, take)) return -EFAULT;
    if (!sched_same_owner(target) && !sched_privileged()) return -EPERM;
    if (!(mask & 1UL)) return -EINVAL; /* 当前单核调度器仅 hart 0 在线 */
    target->cpu_affinity = mask & 1UL;
    return 0;
}

/**
 * sys_sched_getaffinity() - 读出当前任务的有效 CPU 亲和掩码。
 * @pid: 输入参数，任务 ID；0 表示当前任务。
 * @size: 输入参数，用户缓冲区字节数，须为 8 的倍数且至少 8。
 * @mask_addr: 输出参数，用户态掩码缓冲区；不得为 NULL。
 *
 * 当前调度器仅报告 bit 0 有效。
 * Context: 系统调用上下文；访问任务表及用户内存；调用者须稳定目标。
 * Return: 成功返回 8；目标、大小或地址错误返回负 errno。
 */
int64_t sys_sched_getaffinity(int pid, uint64_t size, uint64_t mask_addr) {
    struct task *target = find_sched_task(pid);
    if (!target) return pid < 0 ? -22 : -3;
    if (size < sizeof(uint64_t) || (size & (sizeof(uint64_t) - 1))) return -22;
    uint8_t zero[128];
    kmemset(zero, 0, sizeof(zero));
    uint64_t mask = target->cpu_affinity ? target->cpu_affinity : 1UL;
    kmemcpy(zero, &mask, sizeof(mask));
    size_t out = size < sizeof(zero) ? (size_t)size : sizeof(zero);
    if (copy_user_out(mask_addr, zero, out)) return -14;
    return (int64_t)sizeof(uint64_t);
}

/**
 * sys_getrandom() - 向用户缓冲区填写当前伪随机字节流。
 * @buf_addr: 输出参数，用户态缓冲区；非零长度时不得为 NULL。
 * @count: 输入参数，请求字节数。
 * @flags: 输入参数，仅接受低三位。
 *
 * 当前以计时器与 RTC 混合 xorshift 状态；不保证密码学安全。
 * Context: 系统调用上下文；可访问 RTC 和用户内存；全局状态未加锁。
 * Return: 成功返回已写字节数，允许部分结果；错误返回负 errno。
 */
int64_t sys_getrandom(uint64_t buf_addr, uint64_t count, unsigned flags) {
    if (flags & ~7U) return -22;
    static uint64_t state = 0x9e3779b97f4a7c15UL;
    state ^= hal_timer_ticks() ^ hal_rtc_nanoseconds();
    uint64_t done = 0;
    uint8_t chunk[64];
    while (done < count) {
        size_t n = count - done > sizeof(chunk) ? sizeof(chunk) : (size_t)(count - done);
        for (size_t i = 0; i < n; i++) {
            state ^= state >> 12;
            state ^= state << 25;
            state ^= state >> 27;
            chunk[i] = (uint8_t)((state * 0x2545f4914f6cdd1dUL) >> 56);
        }
        if (copy_user_out(buf_addr + done, chunk, n)) return done ? (int64_t)done : -14;
        done += n;
    }
    return (int64_t)done;
}

/**
 * sys_setpgid() - 设置当前或子进程的进程组 ID。
 * @pid: 输入参数，目标进程 ID；0 表示当前进程。
 * @pgid: 输入参数，新组 ID；0 使用目标进程 ID。
 *
 * 同一线程组的成员共享进程组 ID；会话首进程不得更换组。
 * Context: 系统调用上下文；遍历并修改任务表；
 * 调用者必须串行化会话和进程组状态。
 * Return: 成功返回 0；参数、目标或会话约束错误返回负 errno。
 */
int64_t sys_setpgid(int pid, int pgid) {
    if (pid < 0 || pgid < 0) return -22;
    uint32_t target_pid = pid ? (uint32_t)pid : current->tgid;
    uint32_t new_pgid = pgid ? (uint32_t)pgid : target_pid;
    struct task *target = proc_task(target_pid);
    if (!target) return -3;
    if (target->tgid != current->tgid && target->parent_tgid != current->tgid) return -3;
    if (target->is_thread) return -EINVAL;
    if (target->sid == target->tgid || target->sid != current->sid) return -EPERM;
    if (target->tgid != current->tgid && target->execed) return -EACCES;
    if (new_pgid != target_pid) {
        unsigned i;
        for (i = 0; i < task_high_water; ++i) {
            struct task *member = task_at(i);
            if (member->state != TASK_UNUSED && member->state != TASK_DEAD &&
                member->pgid == new_pgid && member->sid == target->sid) break;
        }
        if (i == task_high_water) return -EPERM;
    }
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state != TASK_UNUSED && t->tgid == target_pid) t->pgid = new_pgid;
    }
    return 0;
}

/**
 * sys_getpgid() - 查询进程组 ID。
 * @pid: 输入参数，目标进程 ID；0 表示当前进程。
 * Context: 系统调用上下文；读取任务表；调用者必须稳定目标。
 * Return: 成功返回组 ID；目标不存在返回 -ESRCH。
 */
int64_t sys_getpgid(int pid) {
    if (pid < 0) return -ESRCH;
    if (!pid) return current->pgid;
    struct task *target = proc_task((uint32_t)pid);
    if (target) return (int64_t)target->pgid;
    if (pid == 1) return 1;
    return -ESRCH;
}

/**
 * sys_getsid() - 查询进程所属会话 ID。
 * @pid: 输入参数，目标进程 ID；0 表示当前进程。
 * Context: 系统调用上下文；读取任务表；调用者必须稳定目标。
 * Return: 成功返回会话 ID；目标不存在返回 -ESRCH。
 */
int64_t sys_getsid(int pid) {
    if (pid < 0) return -ESRCH;
    if (!pid) return current->sid;
    struct task *target = proc_task((uint32_t)pid);
    if (target) return (int64_t)target->sid;
    if (pid == 1) return 1;
    return -ESRCH;
}

/**
 * sys_setsid() - 创建会话并使当前进程成为会话和进程组首进程。
 *
 * 同一线程组所有任务同步更新 sid 与 pgid。
 * Context: 系统调用上下文；遍历任务表；
 * 调用者必须串行化进程组和会话状态。
 * Return: 成功返回新会话 ID；已是进程组首进程返回 -EPERM。
 */
int64_t sys_setsid(void) {
    if (current->pgid == current->tgid) return -EPERM; /* 已是进程组首进程，返回 -EPERM */
    uint32_t new_id = current->tgid;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state != TASK_UNUSED && t->tgid == new_id) {
            t->sid = new_id;
            t->pgid = new_id;
        }
    }
    return new_id;
}

static int64_t clone_task(struct trap_frame *frame, struct clone_args args, uint64_t pidfd_address);

/**
 * sys_clone() - 按归一化 RV64 参数创建进程或共享资源的线程。
 * @frame: 输入输出；当前任务陷入帧，不可为 NULL；子任务取得独立副本。
 *
 * 子任务在用户 tid 写回和资源引用建立后发布为可运行状态。
 * Context: 系统调用上下文；不可休眠；调用者必须串行化任务池与共享对象访问。
 * Return: 父任务取得子 tid；失败返回负 errno，子任务恢复时得到 0。
 */
int64_t sys_clone(struct trap_frame *frame) {
    struct clone_args args;
    hal_extract_clone_args(frame, &args);
    /* Some clone wrappers pass a sign-extended int when CLONE_IO is set. */
    if ((args.flags >> 32) == UINT32_MAX && (args.flags & 0x80000000U))
        args.flags = (uint32_t)args.flags;
    if ((args.flags & 0x1000U) && (args.flags & 0x100000U)) return -EINVAL;
    return clone_task(frame, args, args.parent_tid);
}

/* The versioned clone3 structure uses fixed-width aligned u64 fields.
 * Reject unknown nonzero tails without reading beyond the supplied size. */
int64_t sys_clone3(struct trap_frame *frame) {
    uint64_t address = hal_tf_syscall_arg(frame, 0);
    uint64_t size = hal_tf_syscall_arg(frame, 1);
    struct {
        uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
        uint64_t set_tid, set_tid_size, cgroup;
    } input = {0};
    _Static_assert(sizeof(input) == 88, "clone_args version 2 ABI");
    if (size < 64) return -EINVAL;
    if (size > HAL_PAGE_SIZE) return -E2BIG;
    if (address + size < address) return -EFAULT;
    if (copy_user_in(&input, address, size < sizeof(input) ? size : sizeof(input))) return -EFAULT;
    for (uint64_t off = sizeof(input); off < size;) {
        uint8_t extra[64];
        size_t chunk = size - off < sizeof(extra) ? size - off : sizeof(extra);
        if (copy_user_in(extra, address + off, chunk)) return -EFAULT;
        for (size_t i = 0; i < chunk; ++i) if (extra[i]) return -E2BIG;
        off += chunk;
    }
    if ((input.flags & (0xffU | 0x400000U)) || input.exit_signal > 64 ||
        (input.exit_signal && (input.flags & (0x8000U | 0x10000U)))) return -EINVAL;
    if (input.set_tid_size > 32 || (!!input.set_tid_size != !!input.set_tid)) return -EINVAL;
    if (input.set_tid_size) return -EOPNOTSUPP;
    if (!!input.stack != !!input.stack_size || input.stack >= HAL_USER_TOP ||
        input.stack_size > HAL_USER_TOP - input.stack) return -EINVAL;
    struct clone_args args = {
        .flags = input.flags | input.exit_signal, .stack = input.stack + input.stack_size,
        .parent_tid = input.parent_tid, .tls = input.tls, .child_tid = input.child_tid
    };
    return clone_task(frame, args, input.pidfd);
}

static int64_t clone_task(struct trap_frame *frame, struct clone_args args, uint64_t pidfd_address) {
    static uint64_t birth_counter = 2;
#ifdef M3_TRACE_CLONE
    if (args.flags & 0x10000UL) {
        log_text("M3 clone flags="); log_hex(args.flags);
        log_text(" stack="); log_hex(args.stack);
        log_text(" tls="); log_hex(args.tls); log_text("\n"); log_flush();
    }
#endif
    const uint64_t supported = 0xffUL | 0x100UL | 0x200UL | 0x400UL | 0x800UL |
                               0x1000UL | 0x4000UL | 0x8000UL | 0x10000UL | 0x20000UL |
                               0x40000UL | 0x100000UL | 0x200000UL | 0x400000UL |
                               0x80000UL | 0x1000000UL | 0x80000000UL | 0x100000000UL;
    if (args.flags & ~supported) {
#ifdef M3_TRACE_CLONE
        log_text("M3 clone unsupported flags\n"); log_flush();
#endif
        return -22;
    }
    if ((args.flags & 0xffU) > 64) return -EINVAL;
    if ((args.flags & 0x10000UL) && !(args.flags & 0x800UL)) return -EINVAL;
    if ((args.flags & 0x1000UL) && (args.flags & (0x10000UL | 0x400000UL))) return -EINVAL;
    if ((args.flags & 0x100000000UL) && (args.flags & 0x800UL)) return -EINVAL;
    if (args.flags & 0x20000UL) { /* CLONE_NEWNS */
        if (args.flags & 0x200UL) return -EINVAL;
        if (current->euid) return -EPERM;
    }
    if ((args.flags & 0x800UL) && !(args.flags & 0x100UL)) return -22;
    unsigned slot;
    for (slot = 1; slot < task_high_water; slot++) if (task_at(slot)->state == TASK_UNUSED) break;
    if (slot == task_high_water) {
        if (task_high_water >= TASK_MAX) {
#ifdef M3_TRACE_CLONE
            log_text("M3 clone slots exhausted\n"); log_flush();
#endif
            return -EAGAIN;
        }
        task_high_water++;
    }
    struct task *child = task_at(slot);
    kmemset(child, 0, sizeof(*child));
    child->slot = slot;
    child->tid = next_tid++;
    child->tgid = (args.flags & 0x10000UL) ? current->tgid : child->tid;
    child->is_thread = !!(args.flags & 0x10000UL);
    child->birth = ++birth_counter;
    child->io_group = (args.flags & 0x80000000UL) ? current->io_group : child->birth;
    child->ioprio = current->ioprio;
    child->child_subreaper = child->is_thread && current->child_subreaper;
    if (args.flags & (0x8000U | 0x10000U)) { /* CLONE_PARENT or CLONE_THREAD */
        child->parent_tgid = current->parent_tgid;
        child->parent_tid = current->parent_tid;
        child->notify_signal = current->notify_signal;
    } else {
        child->parent_tgid = current->tgid;
        child->parent_tid = current->tid;
        child->notify_signal = args.flags & 0xffU;
    }
    child->pgid = current->pgid;
    child->sid = current->sid;
    if (!child->is_thread && current->sched_reset_on_fork) {
        child->sched_policy = 0;
        child->sched_priority = 0;
        child->sched_reset_on_fork = 0;
    } else {
        child->sched_policy = current->sched_policy;
        child->sched_priority = current->sched_priority;
        child->sched_reset_on_fork = current->sched_reset_on_fork;
    }
    child->cpu_affinity = current->cpu_affinity ? current->cpu_affinity : 1UL;
    child->uid = current->uid; child->euid = current->euid; child->saved_uid = current->saved_uid;
    child->gid = current->gid; child->egid = current->egid; child->saved_gid = current->saved_gid;
    child->fsuid = current->fsuid;
    child->fsgid = current->fsgid;
    child->cap_eff = current->cap_eff; child->cap_prm = current->cap_prm; child->cap_inh = current->cap_inh;
    child->cap_ambient = current->cap_ambient;
    child->cap_bounding = current->cap_bounding;
    child->securebits = current->securebits;
    child->timer_slack_ns = child->default_timer_slack_ns = current->timer_slack_ns;
    kmemcpy(child->comm, current->comm, sizeof(child->comm));
    kmemcpy(child->exe_path, current->exe_path, sizeof(child->exe_path));
    child->nice = (!child->is_thread && current->sched_reset_on_fork && current->nice < 0)
                  ? 0 : current->nice;
    child->personality = current->personality;
    child->dumpable = current->dumpable; child->no_new_privs = current->no_new_privs;
    child->nofile_cur = current->nofile_cur; child->nofile_max = current->nofile_max;
    child->stack_cur = current->stack_cur; child->stack_max = current->stack_max;
    kmemcpy(child->rlimits, current->rlimits, sizeof(child->rlimits));
    child->signal_mask = current->signal_mask;
    child->clear_tid_address = (args.flags & 0x200000UL) ? args.child_tid : 0;
    child->vfork_parent_tid = (args.flags & 0x4000UL) ? current->tid : 0;
    if (args.flags & 0x100UL) child->mm = current->mm;
    else {
        child->mm = &child_mms[slot - 1];
        if (mm_clone_copy(current->mm, child->mm)) { child->state = TASK_UNUSED; return -ENOMEM; }
        child->owns_mm = 1;
    }
    child->frame = hal_tf_on_kernel_stack(task_stacks[slot] + TASK_STACK_SIZE);
    task_fp_sync(current);
    hal_tf_clone(child->frame, frame);
#ifdef HAL_LAZY_FP
    hal_tf_fp_set_off(child->frame);
#endif
    hal_tf_set_ret(child->frame, 0);
    if (args.stack) hal_tf_set_sp(child->frame, args.stack);
    if (args.flags & 0x80000UL) hal_tf_set_tls(child->frame, args.tls);
    if (args.flags & 0x800UL) {
        child->signal_ctx = current->signal_ctx;
        child->signal_ctx->refs++;
    } else {
        child->signal_ctx = &task_signal_contexts[slot];
        kmemcpy(child->signal_ctx, current->signal_ctx, sizeof(*child->signal_ctx));
        child->signal_ctx->refs = 1;
    }
    child->signal_actions = child->signal_ctx->actions;
    if (args.flags & 0x100000000UL) { /* CLONE_CLEAR_SIGHAND */
        for (unsigned i = 0; i < 64; ++i)
            if (child->signal_actions[i][0] != 1)
                kmemset(child->signal_actions[i], 0, sizeof(child->signal_actions[i]));
    }
    if (args.flags & 0x200UL) {
        child->fs = current->fs;
        child->fs->refs++;
    } else {
        child->fs = &task_fs_contexts[slot];
        kmemcpy(child->fs, current->fs, sizeof(*child->fs));
        child->fs->dynamic = 0;
        child->fs->refs = 1;
    }
    child->root_prefix = child->fs->root_prefix;
    child->cwd = child->fs->cwd;
    if (args.flags & 0x400UL) {
        child->fd_table = current->fd_table;
        child->fd_table->refs++;
    } else {
        child->fd_table = fd_table_clone(current->fd_table);
        if (!child->fd_table) {
            if (child->fs) child->fs->refs--;
            if (child->signal_ctx) child->signal_ctx->refs--;
            child->fs = NULL;
            child->signal_ctx = NULL;
            release_task_mm(child);
            return -ENOMEM;
        }
    }
    if (args.flags & 0x20000UL) {
        int ns = mount_ns_copy(current->mount_ns);
        if (ns < 0) {
            release_task_handles(child);
            release_task_mm(child);
            return ns;
        }
        child->mount_ns = (unsigned)ns;
    } else {
        child->mount_ns = current->mount_ns;
        mount_ns_get(child->mount_ns);
    }
    if ((args.flags & 0x100000UL) && args.parent_tid) {
        uint32_t tid = child->tid;
        if (copy_user_out(args.parent_tid, &tid, sizeof(tid))) {
            release_task_handles(child);
            release_task_mm(child);
            return -14;
        }
    }
    if ((args.flags & 0x1000000UL) && args.child_tid) {
        uint32_t tid = child->tid;
        if (copy_mm_out(child->mm, args.child_tid, &tid, sizeof(tid))) {
            release_task_handles(child);
            release_task_mm(child);
            return -14;
        }
    }
    if (args.flags & 0x1000U) { /* CLONE_PIDFD */
        int fd = install_pidfd(child, 0);
        if (fd < 0 || copy_user_out(pidfd_address, &fd, sizeof(fd))) {
            if (fd >= 0) sys_close(fd);
            release_task_handles(child);
            release_task_mm(child);
            return fd < 0 ? fd : -EFAULT;
        }
    }
    child->groups = current->groups;
    group_set_get(child->groups);
    if (args.flags & 0x40000UL) sem_share_undo(child); /* CLONE_SYSVSEM */
    task_make_runnable(child, child->is_thread ? 1 : 0);
    if (args.flags & 0x4000UL) {
        task_sleep(current, WAIT_VFORK, 0);
    } else if (child->is_thread) {
        schedule_requested = 1;
    }
    return child->tid;
}

/**
 * wait_matches() - 判定子进程是否符合父进程的等待筛选条件。
 * @parent: 输入参数，有效父任务；不得为 NULL。
 * @pid: 输入参数，-1 为全部，正值为进程，0 或负值为进程组。
 * @child: 输入参数，候选子任务；不得为 NULL。
 * Context: 父子任务表遍历路径；不休眠；调用者必须稳定对象生命周期。
 * Return: 匹配返回 1，否则返回 0。
 */
int wait_matches(const struct task *parent, int pid, const struct task *child, unsigned options) {
    if (child->is_thread || child->parent_tgid != parent->tgid) return 0;
    if ((options & 0x20000000U) && child->parent_tid != parent->tid) return 0; /* __WNOTHREAD */
    if (!(options & 0x40000000U) && /* __WALL */
        (!!(options & 0x80000000U) != (child->notify_signal != 17))) return 0; /* __WCLONE */
    if (pid == -1) return 1;
    if (pid > 0) return child->tgid == (uint32_t)pid;
    return child->pgid == (pid ? (uint32_t)-(int64_t)pid : parent->pgid);
}

/**
 * sys_waitid() - 按进程、进程组或全部子进程等待状态变化。
 * @idtype: 输入参数，等待目标类别。
 * @id: 输入参数，进程或进程组 ID；依 @idtype 解释。
 * @infop_addr: 输出参数，可选用户态 siginfo 缓冲区。
 * @options: 输入参数，退出、停止、继续、非阻塞等等待位掩码。
 * @rusage_addr: 输出参数，可选的子进程资源用量地址。
 *
 * 没有可报告状态时可登记 WAIT_CHILD；WNOWAIT 保留子进程状态。
 * Context: 当前任务的系统调用上下文；可阻塞并访问用户内存；
 * 调用者必须串行化父子关系与任务状态。
 * Return: 成功返回 0；无子进程、选项或地址错误返回负 errno。
 */
int64_t sys_waitid(int idtype, uint32_t id, uint64_t infop_addr, unsigned options, uint64_t rusage_addr) {
    if (idtype < 0 || idtype > 3) return -EINVAL;
    if (!(options & (4U | 2U | 8U)) || (options & ~(1U | 2U | 4U | 8U | 0x01000000U | 0xe0000000U))) return -EINVAL;
    int pid = 0;
    int pidfd_nonblock = 0;
    if (idtype == 3) { /* P_PIDFD */
        struct open_file *pf = fd_file_get(current->fd_table, (int)id);
        if (!pf) return -EBADF;
        if (pf->kind != FILE_PIDFD) return -EINVAL;
        pid = (int)pf->inode.inode;
        pidfd_nonblock = !!(pf->flags & 04000U);
    } else {
        if (idtype == 1 && (int)id <= 0) return -EINVAL;
        if (idtype == 2 && (int)id < 0) return -EINVAL;
        pid = idtype == 0 ? -1 : idtype == 1 ? (int)id : -(int)id;
    }
    int have_child = 0;
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *child = task_at(i);
        if (child->state == TASK_UNUSED || child->state == TASK_DEAD ||
            !wait_matches(current, pid, child, options)) continue;
        if (child->state == TASK_ZOMBIE && !(options & 4U)) continue;
        have_child = 1;
        if (child->state != TASK_ZOMBIE && child->job_status) {
            int is_cont = (child->job_status == 0xffffU);
            if (options & (is_cont ? 8U : 2U)) {
                uint8_t si[128];
                kmemset(si, 0, sizeof(si));
                *(int32_t *)(si + 0) = 17; /* SIGCHLD */
                *(int32_t *)(si + 8) = is_cont ? 6 : 5; /* CLD_CONTINUED / CLD_STOPPED */
                *(int32_t *)(si + 16) = (int32_t)child->tgid;
                *(uint32_t *)(si + 20) = child->uid;
                *(int32_t *)(si + 24) = is_cont ? 18 : (int32_t)((child->job_status >> 8) & 0xffU);
                if (infop_addr && copy_user_out(infop_addr, si, sizeof(si))) return -EFAULT;
                if (wait_child_usage(current, child, rusage_addr, 0)) return -EFAULT;
                if (!(options & 0x01000000U)) child->job_status = 0;
                return 0;
            }
        }
        if (child->state == TASK_ZOMBIE && (options & 4U)) {
            if (copy_child_exit_info(current->mm, infop_addr, child)) return -EFAULT;
            if (wait_child_usage(current, child, rusage_addr, !(options & 0x01000000U))) return -EFAULT;
            if (!(options & 0x01000000U)) release_task_mm(child); /* WNOWAIT */
            return 0;
        }
    }
    if (!have_child) return -ECHILD;
    if (pidfd_nonblock && !(options & 1U)) return -EAGAIN;
    if (options & 1U) { /* WNOHANG */
        if (infop_addr) {
            uint8_t zero[128];
            kmemset(zero, 0, sizeof(zero));
            if (copy_user_out(infop_addr, zero, sizeof(zero))) return -EFAULT;
        }
        return 0;
    }
    current->wait.child.pid = pid;
    current->wait.child.options = options;
    current->wait.child.status_address = infop_addr;
    current->wait.child.rusage_address = rusage_addr;
    current->wait.child.is_waitid = 1;
    task_sleep(current, WAIT_CHILD, 0);
    return 0;
}

/**
 * sys_capget() - 读取任务的有效、允许和继承 capability 集。
 * @hdr_addr: 输入输出参数，用户态版本及目标任务头；不得为 NULL。
 * @data_addr: 输出参数，可选 capability 数组；0 时只协商版本。
 *
 * 旧版本写出一组 32 位值，较新版本写出两组。
 * Context: 系统调用上下文；访问任务表和用户内存；调用者须稳定目标。
 * Return: 成功返回 0；版本、任务或地址无效返回负 errno。
 */
int64_t sys_capget(uint64_t hdr_addr, uint64_t data_addr) {
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_user_in(&hdr, hdr_addr, sizeof(hdr))) return -EFAULT;
    int u32s = hdr.version == 0x19980330U ? 1 :
               (hdr.version == 0x20071026U || hdr.version == 0x20080522U) ? 2 : 0;
    if (!u32s) {
        hdr.version = 0x20080522U;
        (void)copy_user_out(hdr_addr, &hdr, sizeof(hdr));
        return data_addr ? -EINVAL : 0;
    }
    if (!data_addr) return 0;
    if (hdr.pid < 0) return -EINVAL;
    struct task *target = hdr.pid ? proc_task((uint32_t)hdr.pid) : current;
    if (!target) return -ESRCH;
    struct { uint32_t eff, prm, inh; } d[2];
    d[0].eff = (uint32_t)target->cap_eff;
    d[0].prm = (uint32_t)target->cap_prm;
    d[0].inh = (uint32_t)target->cap_inh;
    d[1].eff = (uint32_t)(target->cap_eff >> 32);
    d[1].prm = (uint32_t)(target->cap_prm >> 32);
    d[1].inh = (uint32_t)(target->cap_inh >> 32);
    return copy_user_out(data_addr, d, (size_t)u32s * sizeof(d[0]));
}

/**
 * sys_capset() - 收缩当前任务的 capability 集。
 * @hdr_addr: 输入输出参数，用户态版本和目标线程头；不得为 NULL。
 * @data_addr: 输入参数，用户态 capability 数组；不得为 NULL。
 *
 * 新允许集不得添加原来没有的位，有效集必须是允许集子集。
 * Context: 当前任务的系统调用上下文；访问用户内存，不获取锁。
 * Return: 成功返回 0；版本、权限或地址无效返回负 errno。
 */
int64_t sys_capset(uint64_t hdr_addr, uint64_t data_addr) {
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_user_in(&hdr, hdr_addr, sizeof(hdr))) return -EFAULT;
    int u32s = hdr.version == 0x19980330U ? 1 :
               (hdr.version == 0x20071026U || hdr.version == 0x20080522U) ? 2 : 0;
    if (!u32s) {
        hdr.version = 0x20080522U;
        (void)copy_user_out(hdr_addr, &hdr, sizeof(hdr));
        return -EINVAL;
    }
    if (hdr.pid && (uint32_t)hdr.pid != current->tid) return -EPERM;
    struct { uint32_t eff, prm, inh; } d[2];
    kmemset(d, 0, sizeof(d));
    if (copy_user_in(d, data_addr, (size_t)u32s * sizeof(d[0]))) return -EFAULT;
    uint64_t neff = (uint64_t)d[0].eff | ((uint64_t)d[1].eff << 32);
    uint64_t nprm = (uint64_t)d[0].prm | ((uint64_t)d[1].prm << 32);
    uint64_t ninh = (uint64_t)d[0].inh | ((uint64_t)d[1].inh << 32);
    if ((nprm & ~current->cap_prm) || (neff & ~nprm)) return -EPERM;
    if ((ninh & ~(current->cap_inh | current->cap_prm)) &&
        !(current->cap_eff & (1UL << 8))) return -EPERM; /* CAP_SETPCAP */
    if (ninh & ~(current->cap_inh | current->cap_bounding)) return -EPERM;
    current->cap_ambient &= nprm & ninh;
    current->cap_eff = neff;
    current->cap_prm = nprm;
    current->cap_inh = ninh;
    return 0;
}

/**
 * sys_mincore() - 返回用户映射各页的当前驻留位。
 * @addr: 输入参数，页对齐的用户虚拟起点。
 * @length: 输入参数，查询字节数；0 表示空查询。
 * @vec_addr: 输出参数，每页一个字节的用户缓冲区；非零长度时不得为 NULL。
 *
 * 缺少 VMA 的页导致整次查询失败；驻留位不触发缺页分配。
 * Context: 系统调用上下文；遍历当前 mm 并写用户内存；
 * 调用者必须稳定 VMA 与页表。
 * Return: 成功返回 0；对齐、范围、映射或地址错误返回负 errno。
 */
int64_t sys_mincore(uint64_t addr, uint64_t length, uint64_t vec_addr) {
    if (addr & (HAL_PAGE_SIZE - 1)) return -EINVAL;
    if (!length) return 0;
    if (length > UINT64_MAX - (HAL_PAGE_SIZE - 1)) return -ENOMEM;
    uint64_t size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    if (addr >= HAL_USER_TOP || size > HAL_USER_TOP - addr) return -ENOMEM;
    uint64_t npages = size >> HAL_PAGE_SHIFT;
    for (uint64_t i = 0; i < npages; i++) {
        uint64_t va = addr + (i << HAL_PAGE_SHIFT);
        if (!mm_has_vma(current->mm, va)) return -ENOMEM;
        uint8_t bit = mm_lookup_user(current->mm, va) ? 1 : 0;
        if (copy_user_out(vec_addr + i, &bit, 1)) return -EFAULT;
    }
    return 0;
}

/**
 * sys_mremap() - 调整或迁移当前地址空间中的映射。
 * @old_addr: 输入参数，原映射起始用户虚拟地址。
 * @old_size: 输入参数，原映射长度，单位为字节。
 * @new_size: 输入参数，目标长度，单位为字节。
 * @flags: 输入参数，移动或固定目标等标志，由 mm_mremap() 验证。
 * @new_addr: 输入参数，指定固定目标时的用户虚拟地址；否则忽略。
 * Context: 系统调用上下文；可能分配或释放页表；
 * 调用者必须串行化当前 mm 的 VMA 修改。
 * Return: 成功返回新起始地址；失败返回 mm_mremap() 的负 errno。
 */
int64_t sys_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                   unsigned flags, uint64_t new_addr) {
    uint64_t out = 0;
    int r = mm_mremap(current->mm, old_addr, old_size, new_size, flags, new_addr,
                      task_memlock_limit(), &out);
    return r ? r : (int64_t)out;
}

/**
 * sys_wait4() - 等待并回收符合条件的子进程状态。
 * @frame: 输入输出参数，当前任务陷入帧，含 pid、状态地址及选项。
 *
 * 匹配的僵尸进程在状态复制成功后回收；无结果且未指定 WNOHANG
 * 时登记 WAIT_CHILD，由子进程退出路径唤醒。
 * Context: 系统调用上下文；可阻塞，调用者必须串行化父子关系。
 * Return: 成功返回子进程 ID，WNOHANG 无结果返回 0；
 * 无子进程或用户地址错误返回负 errno。
 */
int64_t sys_wait4(struct trap_frame *frame) {
    int pid = (int32_t)hal_tf_syscall_arg(frame, 0);
    uint64_t status_address = hal_tf_syscall_arg(frame, 1);
    uint64_t rusage_addr = hal_tf_syscall_arg(frame, 3);
    unsigned options = (unsigned)hal_tf_syscall_arg(frame, 2);
    if (options & ~(1U | 2U | 8U | 0xe0000000U)) return -EINVAL;
    if (pid == INT32_MIN) return -ESRCH;
    int have_child = 0;
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *child = task_at(i);
        if (child->state == TASK_UNUSED || child->state == TASK_DEAD ||
            !wait_matches(current, pid, child, options)) continue;
        have_child = 1;
        if (child->state != TASK_ZOMBIE) {
            uint32_t reported = child->job_status;
            if (!reported || !(options & (reported == 0xffff ? 8U : 2U))) continue;
            if (status_address && copy_user_out(status_address, &reported, sizeof(reported)))
                return -EFAULT;
            if (wait_child_usage(current, child, rusage_addr, 0)) return -EFAULT;
            child->job_status = 0;
            return child->tgid;
        }
        uint32_t status = child->exit_signal ? child->exit_signal & 0xffU :
                          ((uint32_t)child->exit_status & 255U) << 8;
        if (status_address && copy_user_out(status_address, &status, sizeof(status))) return -EFAULT;
        if (wait_child_usage(current, child, rusage_addr, 1)) return -EFAULT;
        int tid = child->tid;
        release_task_mm(child);
        return tid;
    }
    if (!have_child) return -ECHILD;
    if (options & 1U) return 0;
    current->wait.child.pid = pid;
    current->wait.child.options = options;
    current->wait.child.status_address = status_address;
    current->wait.child.rusage_address = rusage_addr;
    current->wait.child.is_waitid = 0;
    task_sleep(current, WAIT_CHILD, 0);
    return 0;
}

/**
 * sys_syslog() - 读取、清除或查询内核日志缓冲区。
 * @action: 输入参数，支持的日志操作编号，范围 0 至 10。
 * @out: 输出参数，读取操作的用户缓冲区；无读取时可为 0。
 * @length: 输入参数，缓冲区容量或控制参数，单位为字节。
 * Context: 系统调用上下文；可复制用户数据；
 * 调用者必须遵循日志缓冲区的串行化要求。
 * Return: 读取返回字节数，控制命令返回 0 或容量；
 * 权限、参数及地址错误返回负 errno。
 */
int64_t sys_syslog(int action, uint64_t out, int length) {
    if (action < 0 || action > 10) return -EINVAL;
    if (current->euid != 0 && action != 3 && action != 10) return -EPERM;
    if (action == 10) return sizeof(syslog_buffer);
    if (action == 8) {
        if (length < 1 || length > 8) return -EINVAL;
        return 0;
    }
    if (action == 5) { log_copy(0, 0, 1); return 0; }
    if (action == 0 || action == 1 || action == 6 || action == 7) return 0;
    if (action == 9) return (int64_t)log_copy(syslog_buffer, sizeof(syslog_buffer), 0);
    if (length < 0) return -EINVAL;
    if (length > 0 && !out) return -EINVAL;
    size_t n = log_copy(syslog_buffer, (size_t)length < sizeof(syslog_buffer) ?
                       (size_t)length : sizeof(syslog_buffer), action == 2 || action == 4);
    if (n && copy_user_out(out, syslog_buffer, n)) return -EFAULT;
    return (int64_t)n;
}

/**
 * sys_sysinfo() - 返回真实运行时长与当前内存统计。
 * @address: 输出参数，用户态 sysinfo 缓冲区；不得为 NULL。
 * Context: 系统调用上下文；读取计时器和内存计数并写用户内存。
 * Return: 成功返回 0；用户地址无效返回 -EFAULT。
 */
int64_t sys_sysinfo(uint64_t address) {
    uint8_t result[112];
    kmemset(result, 0, sizeof(result));
    uint64_t total, free;
    vm_memory_kib(&total, &free);
    *(uint64_t *)(result + 0) = hal_timer_ticks() / hal_timer_freq();
    *(uint64_t *)(result + 32) = total * 1024;
    *(uint64_t *)(result + 40) = free * 1024;
    unsigned processes = 0;
    for (unsigned i = 0; i < task_high_water; i++) if (task_at(i)->state != TASK_UNUSED) processes++;
    *(uint16_t *)(result + 80) = (uint16_t)processes;
    *(uint32_t *)(result + 104) = 1;
    return copy_user_out(address, result, sizeof(result));
}

/**
 * sys_mmap() - 验证映射参数并在当前地址空间登记 VMA。
 * @address: 输入只读；建议或固定用户虚拟地址，单位为字节。
 * @length: 输入只读；映射长度，单位为字节。
 * @prot: 输入只读；PROT_* 访问权限位掩码。
 * @flags: 输入只读；MAP_* 映射类型与选项位掩码。
 * @fd: 输入只读；文件映射的描述符；匿名映射时忽略。
 * @offset: 输入只读；文件偏移，单位为字节，文件映射时须页对齐。
 *
 * 匿名与文件页由缺页路径按需驻留。
 * Context: 系统调用上下文；可能分配页表或访问文件元数据；
 * 调用者必须串行化当前地址空间修改。
 * Return: 成功返回映射起始地址；失败返回负 errno。
 */
int64_t sys_mmap(uint64_t address, uint64_t length, uint64_t prot,
                        uint64_t flags, int fd, uint64_t offset) {
    /* 接受 Linux 标准匿名/文件映射及建议标志位（POPULATE/NORESERVE/NONBLOCK/LOCKED/STACK 等） */
    const uint64_t allowed = 0x1UL | 0x2UL | 0x10UL | 0x20UL | 0x100UL | 0x800UL |
                             0x1000UL | 0x2000UL | 0x4000UL | 0x8000UL |
                             0x10000UL | 0x20000UL | 0x100000UL;
    if (!(flags & 0x20) && (offset & (HAL_PAGE_SIZE - 1))) return -EINVAL;
    struct open_file *file = NULL;
    if (!(flags & 0x20)) {
        file = fd_io_file(current->fd_table, fd);
        if (!file) return -EBADF;
    }
    if (!length || (prot & ~7UL)) return -EINVAL;
    if ((flags & 3) == 3) { /* MAP_SHARED_VALIDATE */
        if (flags & 0x20) return -EINVAL;
        if (flags & ~allowed) return -EOPNOTSUPP;
        flags &= ~2UL;
    }
    if ((flags & ~allowed) || !(flags & 3)) return -EINVAL;
    if (flags & 0x100000UL) { /* MAP_FIXED_NOREPLACE, including nonresident VMAs */
        if (address & (HAL_PAGE_SIZE - 1)) return -EINVAL;
        if (address >= HAL_USER_TOP || length > HAL_USER_TOP - address) return -ENOMEM;
        for (unsigned i = 0; i < current->mm->vma_count; i++) {
            const struct vma *v = &current->mm->vmas[i];
            if (v->start < address + length && v->end > address) return -EEXIST;
        }
        flags |= 0x10UL;
    }
    uint64_t vprot = 0;
    if (prot & 1) vprot |= MM_READ;
    if (prot & 2) vprot |= MM_READ | MM_WRITE;
    if (prot & 4) vprot |= MM_EXEC;
    unsigned lock = flags & 0x2000UL ? 1 : current->mm->lock_future;
    if (lock) {
        uint64_t limit = task_memlock_limit();
        if (!limit) return -EPERM;
        if (length > HAL_USER_TOP ||
            ((length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1)) +
                current->mm->locked_bytes > limit) return -EAGAIN;
    }
    uint64_t mapped;
    int shared = ((flags & 3) == 1);
    int shared_no_write = 0;
    if ((flags & 0x20) || file->kind == FILE_DEV_ZERO) {
        if (file && (file->flags & 3U) == 1U) return -EACCES;
        if (shared) {
            /* Keep even unfaulted pages coherent across fork. The VMA
             * owns an unnamed tmpfs inode indexed by mapping offset. */
            shared_no_write = file && !(file->flags & 3U);
            if (shared_no_write && (vprot & MM_WRITE)) return -EACCES;
            if (length > HAL_USER_TOP) return -ENOMEM;
            struct vfs_inode *shmem = tmpfs_create_anon();
            if (!shmem) return -ENOMEM;
            shmem->size = (length + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
            mapped = address;
            int result = flags & 0x10
                ? mm_reserve_fixed_vnode(current->mm, address, length, vprot, shmem, 0, 1)
                : mm_reserve_vnode(current->mm, length, vprot, shmem, 0, 1, &mapped);
            vfs_inode_put(shmem);
            if (result) return flags & 0x10 ? result : -ENOMEM;
        } else if (flags & 0x10) {
            int result = mm_reserve_fixed(current->mm, address, length, vprot, 0, 0, 0);
            if (result) return result;
            mapped = address;
        } else if (mm_reserve_anon(current->mm, length, vprot, &mapped)) return -ENOMEM;
    } else {
        if (file->kind == FILE_IO_RING)
            return io_ring_mmap(file, address, length, vprot, flags, offset);
        if ((file->kind != FILE_EXT4 && file->kind != FILE_TMPFS) || (file->flags & 3U) == 1 ||
            ((flags & 3) == 1 && (prot & 2) && (file->flags & 3U) == 0)) return -13;
        shared_no_write = shared && !(file->flags & 3U);
        if (file->kind == FILE_TMPFS && file->vnode) {
            if (shared) {
                if ((file->flags & 3U) && (file->vnode->inode_flags & VFS_PROTECTED))
                    return -EACCES;
                shared_no_write = !(file->flags & 3U) || (file->vnode->seals & VFS_WRITE_SEALS);
                if (shared_no_write && (prot & 2U)) return -EPERM;
            }
            struct vfs_mount *mnt = vfs_mount_by_id(file->vnode->mount_id);
            if (mnt && (mnt->attrs & 8) && (prot & 4)) return -EPERM;
            if (flags & 0x10) {
                int result = mm_reserve_fixed_vnode(current->mm, address, length, vprot,
                                                    file->vnode, offset, (flags & 3) == 1);
                if (result) return result;
                mapped = address;
            } else if (mm_reserve_vnode(current->mm, length, vprot, file->vnode, offset,
                                        (flags & 3) == 1, &mapped)) return -12;
        } else {
            if (file->vnode) {
                file->inode = file->vnode->ext4;
                file->inode.size = file->vnode->size;
            } else if (ext4_stat_inode(file->inode.inode, &file->inode)) return -5;
            if (flags & 0x10) {
                int result = mm_reserve_fixed(current->mm, address, length, vprot,
                                              &file->inode, offset, (flags & 3) == 1);
                if (result) return result;
                mapped = address;
            } else if (mm_reserve_file(current->mm, length, vprot, &file->inode, offset,
                                       (flags & 3) == 1, &mapped)) return -12;
        }
    }
    if (lock) {
        int err = mm_mlock(current->mm, mapped, length, lock, task_memlock_limit());
        if (err) {
            (void)mm_unmap(current->mm, mapped, length);
            return err;
        }
    }
    {
        for (unsigned i = 0; i < current->mm->vma_count; i++) {
            if (current->mm->vmas[i].start == mapped) {
                current->mm->vmas[i].shared_no_write = shared_no_write;
                current->mm->vmas[i].user_prot = (uint8_t)(prot & 7UL) | 0x80U;
                break;
            }
        }
    }
    return (int64_t)mapped;
}

/**
 * sys_munmap() - 解除当前地址空间中的用户映射。
 * @address: 输入参数，用户虚拟起点，须满足页对齐要求。
 * @length: 输入参数，解除映射的字节数，必须非零。
 * Context: 系统调用上下文；可能释放页帧并刷新 TLB；
 * 调用者必须串行化当前 mm 修改。
 * Return: 成功返回 0；失败返回 mm_unmap() 的负 errno。
 */
int64_t sys_munmap(uint64_t address, uint64_t length) {
    return mm_unmap(current->mm, address, length);
}

/* All live opens are serialized with exec. Compare inodes, so hard links
 * and writable descriptors inherited over fork give the same result. */
static int exec_inode_access(const struct vfs_inode *node) {
    if ((node->mode & 0170000U) != 0100000U) return -EACCES;
    int err = check_inode_access(node->mode, node->uid, node->gid, 1, 1);
    if (err) return err;
    struct open_file *f;
    list_for_each_entry(f, &active_files_list, active_node) {
        if (f->vnode != node || !f->refs || (f->flags & O_PATH)) continue;
        if ((f->flags & 3U) == 1 || (f->flags & 3U) == 2) return -ETXTBSY;
    }
    return 0;
}

/* Follow a tmpfs leaf relative to its containing directory. Resolve the
 * new absolute name from the process root, including after chroot. */
static int exec_follow_link(struct vfs_inode *link, char *logical, char *physical) {
    char name[256], target[256];
    if (link->size >= sizeof(target)) return -ENAMETOOLONG;
    int n = tmpfs_read(link, 0, target, sizeof(target) - 1);
    if (n <= 0) return n ? n : -ENOENT;
    target[n] = 0;
    if (target[0] == '/') return resolve_path(-100, target, logical, physical);
    size_t prefix = kstrlen(current->fs->jail);
    if (prefix && (kmemcmp(logical, current->fs->jail, prefix) || logical[prefix] != '/'))
        return -EACCES;
    const char *base = logical + prefix;
    size_t dir = kstrlen(base);
    while (dir && base[dir - 1] != '/') --dir;
    if (dir + (size_t)n >= sizeof(name)) return -ENAMETOOLONG;
    kmemcpy(name, base, dir);
    kmemcpy(name + dir, target, (size_t)n + 1);
    return resolve_path(-100, name, logical, physical);
}

/**
 * do_execve() - 解析执行参数并准备替换当前进程镜像。
 * @frame: 输入输出参数，当前任务陷入帧；不得为 NULL。
 * @dirfd: 输入参数，路径解析基准描述符；-100 表示当前目录。
 * @path_addr: 输入参数，用户态可执行路径；不得为 NULL。
 * @argv_address: 输入参数，可选用户态参数指针数组。
 * @env_address: 输入参数，可选用户态环境指针数组。
 * @flags: 输入参数，支持 SYMLINK_NOFOLLOW 和 EMPTY_PATH 位。
 *
 * 新镜像与参数准备成功后替换旧地址空间，失败保留旧镜像。
 * Context: 系统调用上下文；可读文件、分配页并修改当前 mm；
 * 调用者必须串行化线程组和地址空间。
 * Return: 成功进入新镜像；参数、文件或内存失败返回负 errno。
 */
static int64_t do_execve(struct trap_frame *frame, int dirfd, uint64_t path_addr,
                         uint64_t argv_address, uint64_t env_address, unsigned flags) {
    if (flags & ~(0x100U | 0x1000U)) return -EINVAL;
    char path[256], logical[256], physical[288];
    int result = copy_user_string(path_addr, path, sizeof(path));
    if (result) return result;
    if (!path[0] && (flags & 0x1000U)) { /* AT_EMPTY_PATH */
        struct open_file *f = fd_file_get(current->fd_table, dirfd);
        if (!f) return -EBADF;
        if (!f->path[0]) return -ENOENT;
        result = resolve_path(-100, f->path, logical, physical);
    } else {
        result = resolve_path(dirfd, path, logical, physical);
    }
    if (result) return result;
    if (flags & 0x100U) { /* AT_SYMLINK_NOFOLLOW: inspect the last component itself. */
        if (!kstrcmp(logical, "/proc/self/exe")) return -ELOOP;
        struct vfs_inode *leaf;
        uint32_t mount;
        result = lookup_fh_target(dirfd, path_addr, FH_EXT4 | FH_EMPTY, &leaf, &mount);
        if (result) return result;
        if ((leaf->mode & 0170000U) == 0120000U) return -ELOOP;
    }
    if (kstrcmp(logical, "/proc/self/exe") == 0 && current->exe_path[0]) {
        result = resolve_path(-100, current->exe_path, logical, physical);
        if (result) return result;
    }
    if (busybox_applet_alias(logical)) {
        char alias_logical[256];
        result = resolve_path(-100, "/busybox", alias_logical, physical);
        if (result) return result;
    }
    const char *argv[32], *envp[32];
    unsigned argc = 0, envc = 0;
    if (argv_address) {
        for (; argc < 32; argc++) {
            uint64_t address;
            if (copy_user_in(&address, argv_address + argc * 8, 8)) return -14;
            if (!address) break;
            result = copy_user_string(address, exec_strings[argc], sizeof(exec_strings[argc]));
            if (result) return result == -ENAMETOOLONG ? -E2BIG : result;
            argv[argc] = exec_strings[argc];
        }
        if (argc == 32) return -7;
    }
    /* Keep argv[0] distinct from the environment even for an empty
     * vector. A script interpreter will replace it with its own name. */
    if (!argc) argv[argc++] = "";
    if (env_address) {
        for (; envc < 32; envc++) {
            uint64_t address;
            if (copy_user_in(&address, env_address + envc * 8, 8)) return -14;
            if (!address) break;
            result = copy_user_string(address, exec_strings[32 + envc], sizeof(exec_strings[0]));
            if (result) return result == -ENAMETOOLONG ? -E2BIG : result;
            envp[envc] = exec_strings[32 + envc];
        }
        if (envc == 32) return -7;
    }
    char shebang[128], interpreter[128], optional[64], interpreter_physical[288];
    const char *executable = physical;
    char tmp_rel[256];
    struct vfs_mount *exec_mnt;
    struct vfs_inode *tv = NULL;
    for (unsigned hop = 0; ; ++hop) {
        exec_mnt = vfs_find_mount(logical, tmp_rel, sizeof(tmp_rel));
        if (!exec_mnt || exec_mnt->fs_type != VFS_FS_TMPFS) break;
        result = tmpfs_lookup(exec_mnt, tmp_rel, &tv);
        if (result) return result;
        if ((tv->mode & 0170000U) != 0120000U) break;
        if (hop == 40 || (exec_mnt->attrs & VFS_NOSYMFOLLOW)) return -ELOOP;
        result = exec_follow_link(tv, logical, physical);
        if (result) return result;
    }
    int bytes = -1;
    if (exec_mnt && exec_mnt->fs_type == VFS_FS_TMPFS) {
        if (exec_mnt->attrs & 8) return -EACCES;
        result = exec_inode_access(tv);
        if (result) return result;
        result = fanotify_permission(tv, exec_mnt->id, logical,
                                     FAN_OPEN_PERM | FAN_OPEN_EXEC_PERM, 0);
        if (result) return result;
        notify_path_event(tv, exec_mnt->id, logical, 0x1020U); /* FAN_OPEN | FAN_OPEN_EXEC */
        bytes = tmpfs_read(tv, 0, shebang, sizeof(shebang) - 1);
        executable = logical;
    } else {
        struct vfs_inode *ev = NULL;
        result = vfs_ext4_lookup_path(physical, &ev);
        if (result) return result;
        result = exec_inode_access(ev);
        if (result) return result;
        bytes = vfs_ext4_read(ev, 0, shebang, sizeof(shebang) - 1);
    }
    if (bytes < 0) return -5;
    shebang[bytes] = 0;
    if (bytes >= 2 && shebang[0] == '#' && shebang[1] == '!') {
        const char *p = shebang + 2;
        while (*p == ' ' || *p == '\t') p++;
        size_t n = 0;
        while (p[n] && p[n] != ' ' && p[n] != '\t' && p[n] != '\r' && p[n] != '\n') n++;
        if (!n || n >= sizeof(interpreter)) return -8;
        kmemcpy(interpreter, p, n); interpreter[n] = 0;
        p += n;
        while (*p == ' ' || *p == '\t') p++;
        size_t option_len = 0;
        while (p[option_len] && p[option_len] != '\r' && p[option_len] != '\n') option_len++;
        if (option_len >= sizeof(optional)) return -8;
        kmemcpy(optional, p, option_len); optional[option_len] = 0;
        if (interpreter[0] != '/' || argc + (optional[0] ? 2U : 1U) >= 32) return -8;
        result = resolve_path(-100, interpreter, logical, interpreter_physical);
        if (result) return result;
        struct vfs_inode *interpreter_file;
        result = vfs_ext4_lookup_path(interpreter_physical, &interpreter_file);
        if (result == -ENOENT &&
            (kstrcmp(interpreter, "/bin/busybox") == 0 || busybox_applet_alias(interpreter))) {
            /* The supplied suite keeps BusyBox at the suite root. */
            result = resolve_path(-100, "/busybox", logical, interpreter_physical);
            if (result) return result;
            result = vfs_ext4_lookup_path(interpreter_physical, &interpreter_file);
        }
        if (result) return result;
        result = exec_inode_access(interpreter_file);
        if (result) return result;
        unsigned inserted = optional[0] ? 2U : 1U;
        for (unsigned i = argc; i > 1; i--) argv[i + inserted - 1] = argv[i - 1];
        argv[0] = interpreter;
        if (optional[0]) argv[1] = optional;
        argv[inserted] = path;
        argc += inserted;
        executable = interpreter_physical;
    }
    if (exec_prepare_args(executable, current->root_prefix, argv, argc, envp, envc, &prepared_exec)) return -8;
    user_set_comm(logical);
    int shared = 0;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *other = task_at(i);
        if (other != current && other->state != TASK_UNUSED && other->mm == current->mm) shared = 1;
    }
    if (shared && !current->slot) {
        mm_destroy(&prepared_exec.mm);
        return -16;
    }
    if (shared && current->mm == &child_mms[current->slot - 1]) {
        mm_destroy(&prepared_exec.mm);
        return -16;
    }
    if (current->fd_table->refs > 1) {
        struct fd_table *private_table = fd_table_clone(current->fd_table);
        if (!private_table) {
            mm_destroy(&prepared_exec.mm);
            return -ENOMEM;
        }
        current->fd_table->refs--;
        current->fd_table = private_table;
    }
    if (current->signal_ctx->refs > 1) {
        struct signal_context *private_signals = &task_signal_contexts[current->slot];
        kmemcpy(private_signals, current->signal_ctx, sizeof(*private_signals));
        private_signals->refs = 1;
        current->signal_ctx->refs--;
        current->signal_ctx = private_signals;
        current->signal_actions = private_signals->actions;
    }
    for (unsigned i = 0; i < 64; i++)
        if (current->signal_actions[i][0] != 1)
            kmemset(current->signal_actions[i], 0, sizeof(current->signal_actions[i]));
    for (unsigned c = 0; c < FD_CHUNKS; c++) {
        if (!current->fd_table->chunks[c]) continue;
        for (unsigned k = 0; k < FD_CHUNK_ENTRIES; k++) {
            struct fd_entry *e = &current->fd_table->chunks[c][k];
            if (e->file && e->flags) sys_close((int)((c << FD_CHUNK_SHIFT) + k));
        }
    }
    current->execed = 1;
    current->securebits &= ~16U; /* KEEP_CAPS is cleared by exec */
    current->fsuid = current->euid;
    current->fsgid = current->egid;
    current->notify_signal = 17;
    posix_timers_forget(current->tgid);
    /* exec replaces the mapped pages but preserves process peak RSS. */
    uint64_t peak_kib = current->mm->peak_resident_pages * (HAL_PAGE_SIZE >> 10);
    if (peak_kib > current->usage->retired.peak_kib)
        current->usage->retired.peak_kib = peak_kib;
    hal_pt_deactivate();
    if (shared) {
        current->mm = &child_mms[current->slot - 1];
        *current->mm = prepared_exec.mm;
    } else {
        mm_destroy(current->mm);
        *current->mm = prepared_exec.mm;
    }
    mm_activate(current->mm);
    user_set_comm(logical);
    hal_tf_set_pc(frame, prepared_exec.entry);
    hal_tf_set_sp(frame, prepared_exec.stack);
    hal_tf_set_tls(frame, 0);
    task_fp_drop(current);
    hal_tf_reset_fp(frame);
    if (current->vfork_parent_tid) {
        struct task *parent = proc_task(current->vfork_parent_tid);
        if (parent && parent->state == TASK_SLEEPING) task_wake(parent);
        current->vfork_parent_tid = 0;
    }
    return 0;
}

/**
 * sys_execve() - 从陷入帧读取路径和参数并执行新镜像。
 * @frame: 输入输出参数，包含路径、argv、envp 的当前任务陷入帧。
 * Context: 系统调用上下文；沿用 do_execve() 的文件和 mm 同步要求。
 * Return: 成功进入新镜像；失败返回负 errno。
 */
int64_t sys_execve(struct trap_frame *frame) {
    return do_execve(frame, -100, hal_tf_syscall_arg(frame, 0),
                     hal_tf_syscall_arg(frame, 1), hal_tf_syscall_arg(frame, 2), 0);
}

/**
 * sys_execveat() - 相对指定目录描述符执行新镜像。
 * @frame: 输入输出参数，含 dirfd、路径、argv、envp、flags 的陷入帧。
 * Context: 系统调用上下文；沿用 do_execve() 的文件和 mm 同步要求。
 * Return: 成功进入新镜像；失败返回负 errno。
 */
int64_t sys_execveat(struct trap_frame *frame) {
    return do_execve(frame, (int32_t)hal_tf_syscall_arg(frame, 0),
                     hal_tf_syscall_arg(frame, 1), hal_tf_syscall_arg(frame, 2),
                     hal_tf_syscall_arg(frame, 3), (unsigned)hal_tf_syscall_arg(frame, 4));
}

