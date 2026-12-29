/*
 * 信号投递、信号帧恢复和线程组退出。对外入口是系统调用实现、
 * prepare_user_return() 及任务退出辅助函数。
 * 信号掩码和动作属于任务；任务表遍历依赖调用路径串行化，
 * 此文件本身没有独立的信号锁。
 */
#include "syscall_internal.h"

/* Standard signals coalesce. The first instance of each realtime signal is
 * held inline, subsequent ones are kept in FIFO order until dequeued. */
struct queued_signal {
    struct pending_siginfo info;
    struct queued_signal *next;
    unsigned index;
};
static struct slab_cache queued_signals;

void release_queued_signals(struct task *task) {
    while (task->signal_head) {
        struct queued_signal *p = task->signal_head;
        task->signal_head = p->next;
        slab_free(p);
    }
    task->signal_tail = NULL;
    task->signal_extra = 0;
}

static int signal_limit_reached(const struct task *target) {
    uint64_t limit = target->rlimits[11][0]; /* RLIMIT_SIGPENDING */
    if (limit == UINT64_MAX) return 0;
    uint64_t count = 0;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE || t->uid != target->uid) continue;
        count += t->signal_extra;
        for (uint64_t mask = t->signal_pending; mask; mask &= mask - 1) count++;
        if (count >= limit) return 1;
    }
    return 0;
}

static int add_pending_signal(struct task *t, unsigned sig, struct pending_siginfo info) {
    unsigned index = sig - 1;
    uint64_t bit = 1UL << index;
    /* kill(2) must still be able to deliver one signal without a queue slot. */
    int full = sig >= 32 && signal_limit_reached(t);
    if (full && (info.code < 0 || info.sigio)) return -EAGAIN;
    if (!(t->signal_pending & bit)) {
        t->signal_info[index] = info;
        t->signal_pending |= bit;
    } else if (sig >= 32 && !full) {
        if (!queued_signals.obj_size) slab_init(&queued_signals, sizeof(struct queued_signal));
        struct queued_signal *p = slab_alloc(&queued_signals);
        if (!p) return info.code < 0 || info.sigio ? -EAGAIN : 0;
        p->index = index;
        p->info = info;
        if (t->signal_tail) t->signal_tail->next = p;
        else t->signal_head = p;
        t->signal_tail = p;
        t->signal_extra++;
    }
    return 0;
}

static struct pending_siginfo pop_pending_signal(struct task *t, unsigned index) {
    struct pending_siginfo info = t->signal_info[index];
    if (info.timer_token) info.uid = posix_timer_overrun(t, &info, 1);
    if (index >= 31 && t->signal_head) {
        struct queued_signal *prev = NULL;
        for (struct queued_signal *p = t->signal_head; p; prev = p, p = p->next) {
            if (p->index != index) continue;
            if (prev) prev->next = p->next;
            else t->signal_head = p->next;
            if (t->signal_tail == p) t->signal_tail = prev;
            t->signal_info[index] = p->info;
            t->signal_extra--;
            slab_free(p);
            return info;
        }
    }
    t->signal_pending &= ~(1UL << index);
    return info;
}

/* Instant and deferred sigtimedwait both copy to the waiter's address space. */
static int take_waited_signal(struct task *task, uint64_t available, uint64_t address) {
    unsigned index = (unsigned)__builtin_ctzll(available);
    struct pending_siginfo sender = pop_pending_signal(task, index);
    if (address) {
        int32_t info[32] = {0};
        info[0] = (int32_t)index + 1;
        info[1] = sender.error;
        info[2] = sender.code;
        info[4] = (int32_t)sender.pid;
        info[5] = (int32_t)sender.uid;
        kmemcpy(&info[6], &sender.value, sizeof(sender.value));
        if (info[0] == 17 && sender.code > 0) info[6] = task->pending_child_status;
        if (copy_mm_out(task->mm, address, info, sizeof(info))) return -EFAULT;
    }
    return (int)index + 1;
}

static int waiting_for_signal(const struct task *task, uint64_t mask) {
    return task->state == TASK_SLEEPING && task->wait_reason == WAIT_SIGNAL &&
           (task->wait.sig.wait_set & mask);
}

/* 和 sigtimedwait、常规投递共用任务的待决集合。描述符只保存选取掩码。 */
static void wake_signal_reader(struct task *task) {
    if (task->state != TASK_SLEEPING) return;
    if (waiting_for_signal(task, task->signal_pending)) {
        uint64_t available = task->wait.sig.wait_set & task->signal_pending;
        int result = take_waited_signal(task, available, task->wait.sig.wait_info);
        task->sleep_ticks += read_time_ticks() - task->sleep_started;
        hal_tf_set_ret(task->frame, (uint64_t)result);
        task_wake(task);
    } else if (task->wait_reason == WAIT_SIGNAL) {
        /* SIGCHLD from exit and job control is posted directly. A caught,
         * unmasked signal interrupts sigsuspend or a wait for another
         * signal. Leave it pending for the handler and mask restoration. */
        uint64_t pending = task->signal_pending & ~task->signal_mask;
        while (pending) {
            uint64_t handler = task->signal_actions[__builtin_ctzll(pending)][0];
            if (handler > 1 && handler < HAL_USER_TOP) {
                hal_tf_set_ret(task->frame, (uint64_t)-EINTR);
                task_wake(task);
                break;
            }
            pending &= pending - 1;
        }
    } else if (task->wait_reason == WAIT_SIGNALFD) {
        struct open_file *file = fd_file_get(task->fd_table, task->wait.signalfd);
        if (!file || file->kind != FILE_SIGNALFD || (file->signalfd_mask & task->signal_pending))
            task_wake(task);
    } else if (task->wait_reason == WAIT_POLL || task->wait_reason == WAIT_SELECT ||
               task->wait_reason == WAIT_EPOLL) {
        wake_pollers();
    }
}

/**
 * sys_signalfd4() - 创建信号描述符或更新共享打开对象的信号集。
 * @fd: -1 申请新描述符，否则指定已有的 signalfd。
 * @address: 用户信号集地址。
 * @size: 内核信号集大小，固定 8 字节。
 * @flags: 创建时可指定 NONBLOCK 和 CLOEXEC。
 * Context: 串行化 fd 表与任务等待状态，更新后重新检查读者和 poll。
 * Return: 返回描述符或负 errno。
 */
int64_t sys_signalfd4(int fd, uint64_t address, uint64_t size, unsigned flags) {
    uint64_t mask;
    if (size != sizeof(mask) || (flags & ~(04000U | 02000000U))) return -EINVAL;
    if (copy_user_in(&mask, address, sizeof(mask))) return -EFAULT;
    mask &= ~((1UL << (9 - 1)) | (1UL << (19 - 1)));
    if (fd != -1) {
        struct open_file *file = fd_io_file(current->fd_table, fd);
        if (!file) return -EBADF;
        if (file->kind != FILE_SIGNALFD) return -EINVAL;
        file->signalfd_mask = mask;
        for (unsigned i = 0; i < task_high_water; i++) {
            struct task *t = task_at(i);
            if (t->state == TASK_SLEEPING && t->wait_reason == WAIT_SIGNALFD &&
                fd_file_get(t->fd_table, t->wait.signalfd) == file)
                wake_signal_reader(t);
        }
        wake_pollers();
        return fd;
    }
    fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) return fd;
    struct open_file *file = file_alloc();
    if (!file) return -ENFILE;
    file_set_kind(file, FILE_SIGNALFD);
    file->refs = 1;
    file->flags = (flags & 04000U) | 2U;
    file->signalfd_mask = mask;
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    entry->file = file;
    entry->flags = !!(flags & 02000000U);
    return fd;
}

struct signalfd_record {
    uint32_t signo;
    int32_t error, code;
    uint32_t pid, uid;
    uint32_t fd, tid, band, overrun, trapno;
    int32_t status, value_int;
    uint64_t value_ptr;
    uint8_t reserved[72];
};
_Static_assert(sizeof(struct signalfd_record) == 128, "signalfd_siginfo ABI");

static int64_t signalfd_read(struct open_file *file, int fd, uint64_t address, uint64_t count) {
    if (count < sizeof(struct signalfd_record)) return -EINVAL;
    uint64_t available = current->signal_pending & file->signalfd_mask;
    if (!available) {
        if (file->flags & 04000U) return -EAGAIN;
        if (current->signal_pending & ~current->signal_mask) return -EINTR;
        current->wait.signalfd = fd;
        hal_tf_set_pc(current->frame, hal_tf_get_pc(current->frame) - 4);
        task_sleep(current, WAIT_SIGNALFD, 0);
        return (int64_t)hal_tf_syscall_arg(current->frame, 0);
    }
    int64_t done = 0;
    while (available && count >= sizeof(struct signalfd_record)) {
        unsigned index = (unsigned)__builtin_ctzll(available);
        struct pending_siginfo *info = &current->signal_info[index];
        struct signalfd_record record = {
            .signo = index + 1, .code = info->code, .error = info->error,
            .pid = info->pid, .uid = info->uid,
            .value_int = (int32_t)info->value, .value_ptr = info->value,
        };
        if (info->sigio) {
            record.band = info->pid;
            record.fd = (uint32_t)info->value;
            record.pid = record.uid = 0;
            record.value_int = record.value_ptr = 0;
        } else if (info->timer_token) {
            record.pid = record.uid = 0;
            record.tid = info->pid;
            record.overrun = posix_timer_overrun(current, info, 0);
        }
        if (record.signo == 17 && info->code > 0) record.status = current->pending_child_status;
        if (copy_user_out(address + done, &record, sizeof(record))) return done ? done : -EFAULT;
        (void)pop_pending_signal(current, index);
        available = current->signal_pending & file->signalfd_mask;
        done += sizeof(record);
        count -= sizeof(record);
    }
    return done;
}

const struct file_ops signalfd_file_ops = { .read = signalfd_read };

/**
 * sys_rt_sigpending() - 读取当前任务已屏蔽的待决信号。
 * @address: 用户输出地址。
 * @size: 要复制的字节数，最多 8。
 * Context: 当前任务的系统调用路径，可触发用户缺页。
 * Return: 成功返回 0，长度或地址无效返回负 errno。
 */
int64_t sys_rt_sigpending(uint64_t address, uint64_t size) {
    uint64_t pending = current->signal_pending & current->signal_mask;
    if (size > sizeof(pending)) return -EINVAL;
    return copy_user_out(address, &pending, size);
}

/* Both an already exited child and an asynchronous wake report the same
 * siginfo_t.  The core flag belongs in si_code, never in si_status. */
int copy_child_exit_info(struct mm *mm, uint64_t address, const struct task *child) {
    if (!address) return 0;
    int32_t si[32] = {0};
    si[0] = 17;
    si[2] = child->exit_signal ? (child->exit_signal & 0x80U ? 3 : 2) : 1;
    si[4] = (int32_t)child->tgid;
    si[5] = (int32_t)child->uid;
    si[6] = child->exit_signal ? (int32_t)(child->exit_signal & 0x7fU) :
                                 (int32_t)(child->exit_status & 255);
    return copy_mm_out(mm, address, si, sizeof(si));
}

static int retrying_io(const struct task *task) {
    return task->wait_reason == WAIT_SOCK || task->wait_reason == WAIT_PIPE ||
#ifdef MALOU_SHELL
           task->wait_reason == WAIT_TERMINAL ||
#endif
           task->wait_reason == WAIT_EVENTFD || task->wait_reason == WAIT_TIMERFD ||
           task->wait_reason == WAIT_SIGNALFD || task->wait_reason == WAIT_FANOTIFY ||
           task->wait_reason == WAIT_MQUEUE || task->wait_reason == WAIT_RECORD_LOCK ||
           task->wait_reason == WAIT_UFFD_READ;
}

/**
 * task_finish() - 完成当前线程退出并通知等待者。
 * @status: 输入参数，退出值；向 wait4 的编码由等待路径完成。
 *
 * 清理 robust futex 与 clear_tid 后释放任务句柄，按线程或进程
 * 分别进入 DEAD 或 ZOMBIE，并唤醒 vfork、信号及子进程等待者。
 * Context: 当前任务的退出路径；可访问用户内存并释放资源；
 * 调用者必须保证 current 有效且不持有禁止调度的锁。
 */
void task_finish(int64_t status) {
    perf_task_exit(current);
    /* 必须先公布 robust 锁的 OWNER_DIED，再清除 TID 并唤醒等待者。 */
    if (current->robust_head) {
        uint64_t head[3];
        if (!copy_user_in(head, current->robust_head, sizeof(head))) {
            uint64_t entry = head[0];
            for (unsigned walked = 0; walked < 2048 &&
                 entry && entry != current->robust_head; walked++) {
                uint64_t next;
                if (copy_user_in(&next, entry, sizeof(next))) break;
                uint64_t address = entry + (int64_t)head[1];
                uint32_t word;
                if (!copy_user_in(&word, address, sizeof(word)) &&
                    (word & 0x3fffffffU) == current->tid) {
                    uint32_t updated = (word & 0x80000000U) | 0x40000000U;
                    if (!copy_user_out(address, &updated, sizeof(updated)) &&
                        (word & 0x80000000U))
                        (void)wake_futex(address, UINT32_MAX, 1);
                }
                entry = next;
            }
            if (head[2] && head[2] != current->robust_head) {
                uint64_t address = head[2] + (int64_t)head[1];
                uint32_t word;
                if (!copy_user_in(&word, address, sizeof(word)) &&
                    (word & 0x3fffffffU) == current->tid) {
                    uint32_t updated = (word & 0x80000000U) | 0x40000000U;
                    if (!copy_user_out(address, &updated, sizeof(updated)) &&
                        (word & 0x80000000U))
                        (void)wake_futex(address, UINT32_MAX, 1);
                }
            }
        }
    }
    if (current->clear_tid_address) {
        uint32_t zero = 0;
        (void)copy_user_out(current->clear_tid_address, &zero, sizeof(zero));
        (void)wake_futex(current->clear_tid_address, UINT32_MAX, 1);
    }
    release_task_handles(current);
    current->exit_status = status;
    task_set_inactive(current, current->is_thread ? TASK_DEAD : TASK_ZOMBIE);
    task_reparent_on_exit(current);
    if (!current->slot) root_exit_status = status;
    if (current->vfork_parent_tid) {
        struct task *parent = proc_task(current->vfork_parent_tid);
        if (parent && parent->state == TASK_SLEEPING) task_wake(parent);
    }
    if (current->is_thread) { schedule_requested = 1; return; }
    int auto_reap = 0;
    for (unsigned i = 0; current->notify_signal == 17 && i < task_high_water; i++) {
        struct task *parent = task_at(i);
        if (parent->state == TASK_UNUSED || parent->state >= TASK_ZOMBIE ||
            parent->tgid != current->parent_tgid) continue;
        const uint64_t *action = parent->signal_actions[17 - 1];
        /* SIG_DFL also ignores SIGCHLD by default, but only an explicit
         * SIG_IGN or SA_NOCLDWAIT suppresses creation of a zombie. */
        if (action[0] == 1 || (action[1] & 2U)) auto_reap = 1;
        if (action[0] == 1) continue;
        uint64_t chld = 1UL << (17 - 1);
        parent->signal_pending |= chld;
        parent->signal_info[17 - 1] = (struct pending_siginfo){
            .pid = current->tgid, .uid = current->uid,
            .code = current->exit_signal ? (current->exit_signal & 0x80 ? 3 : 2) : 1
        };
        parent->pending_child_status = current->exit_signal ? (int32_t)(current->exit_signal & 0x7f) : (int32_t)status;
        wake_signal_reader(parent);
        if (parent->state == TASK_SLEEPING && parent->wait_reason == WAIT_FANOTIFY &&
            !parent->fan_wait &&
            !(parent->signal_mask & chld) && parent->signal_actions[16][0] > 1) {
            if (!(parent->signal_actions[16][1] & 0x10000000UL)) {
                hal_tf_advance_syscall_pc(parent->frame);
                hal_tf_set_ret(parent->frame, (uint64_t)-EINTR);
            }
            task_wake(parent);
        }
    }
    if (auto_reap) task_set_inactive(current, TASK_DEAD);
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *parent = task_at(i);
        if (parent->state != TASK_SLEEPING || parent->wait_reason != WAIT_CHILD ||
            !wait_matches(parent, parent->wait.child.pid, current, parent->wait.child.options)) continue;
        if (auto_reap) {
            unsigned j;
            for (j = 1; j < task_high_water; ++j) {
                const struct task *other = task_at(j);
                if (other->state != TASK_UNUSED && other->state != TASK_DEAD &&
                    wait_matches(parent, parent->wait.child.pid, other, parent->wait.child.options)) break;
            }
            if (j < task_high_water) continue;
            hal_tf_set_ret(parent->frame, (uint64_t)-ECHILD);
            task_wake(parent);
            continue;
        }
        if (parent->wait.child.is_waitid) {
            if (!(parent->wait.child.options & 4U)) {
                /* WSTOPPED/WCONTINUED alone may still match a live sibling. */
                unsigned j;
                for (j = 1; j < task_high_water; j++) {
                    const struct task *other = task_at(j);
                    if (other->state != TASK_UNUSED && other->state < TASK_ZOMBIE &&
                        wait_matches(parent, parent->wait.child.pid, other, parent->wait.child.options)) break;
                }
                if (j < task_high_water) continue;
                hal_tf_set_ret(parent->frame, (uint64_t)-ECHILD);
            } else if (!copy_child_exit_info(parent->mm, parent->wait.child.status_address, current) &&
                       !wait_child_usage(parent, current, parent->wait.child.rusage_address,
                                         !(parent->wait.child.options & 0x01000000U))) {
                hal_tf_set_ret(parent->frame, 0);
                if (!(parent->wait.child.options & 0x01000000U))
                    task_set_inactive(current, TASK_DEAD);
            } else hal_tf_set_ret(parent->frame, (uint64_t)-EFAULT);
        } else {
            uint32_t wait_status = current->exit_signal ? current->exit_signal & 0xffU :
                                   ((uint32_t)status & 255U) << 8;
            if ((!parent->wait.child.status_address ||
                 !copy_mm_out(parent->mm, parent->wait.child.status_address,
                              &wait_status, sizeof(wait_status))) &&
                !wait_child_usage(parent, current, parent->wait.child.rusage_address, 1)) {
                hal_tf_set_ret(parent->frame, current->tid);
                task_set_inactive(current, TASK_DEAD);
            } else hal_tf_set_ret(parent->frame, (uint64_t)-EFAULT);
        }
        task_wake(parent);
        break;
    }
    /* Complete a matching __WALL/__WCLONE wait before posting its
     * termination signal, so that a handler cannot interrupt that wait. */
    if (current->notify_signal && current->notify_signal != 17) {
        struct task *parent = proc_task(current->parent_tgid);
        if (parent && parent->state < TASK_ZOMBIE)
            (void)deliver_signal_info(parent, (int)current->notify_signal,
                (struct pending_siginfo){ .pid = current->tid, .uid = current->uid,
                    .code = current->exit_signal ? 2 : 1,
                    .value = current->exit_signal ? current->exit_signal & 0x7fU : (uint32_t)status });
    }
    wake_pollers();
    schedule_requested = 1;
}

/**
 * finish_task_group() - 终止目标线程组的全部存活任务。
 * @target: 输入输出参数，目标组中的任务；不得为 NULL。
 * @status: 输入参数，所有成员的退出值。
 * @exit_signal: 输入参数，记录到任务的终止信号编号；0 表示正常退出。
 *
 * 逐个切换 current 以复用 task_finish() 的当前任务清理流程。
 * Context: 退出或信号处理路径；可能释放地址空间并请求调度；
 * 调用者必须保证任务表遍历期间对象稳定。
 */
void finish_task_group(struct task *target, int64_t status,
                              unsigned exit_signal) {
    struct task *saved = current;
    uint32_t tgid = target->tgid;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *task = task_at(i);
        if (task == target || task->state == TASK_UNUSED ||
            task->state >= TASK_ZOMBIE || task->tgid != tgid)
            continue;
        current = task;
        task->exit_signal = exit_signal;
        task_finish(status);
        if (task->state == TASK_DEAD) release_task_mm(task);
    }
    current = target;
    target->exit_signal = exit_signal;
    task_finish(status);
    current = saved;
}

/* 更新运行队列，保留任务正在进行的其他阻塞等待。 */
/**
 * change_job_state() - 同步线程组停止状态并向等待父任务报告作业事件。
 * @target: 输入输出；目标线程组内的有效任务，不可为 NULL。
 * @stopped: 输入只读；非零停止，零继续。
 * @signal: 输入只读；触发停止的信号编号。
 *
 * 清除与新状态相反的挂起信号；状态变化时设置 SIGCHLD 元数据并唤醒匹配的 wait/waitid。
 * Context: 信号处理及陷入返回路径；可能写父任务用户地址；调用者须串行化任务表和等待状态。
 */
static void change_job_state(struct task *target, unsigned stopped, int signal) {
    struct task *leader = proc_task(target->tgid);
    if (!leader || leader->state >= TASK_ZOMBIE || leader->usage->fatal_status) return;
    int changed = leader->stopped != stopped;
    uint64_t opposite = stopped ? 1UL << (18 - 1) : 15UL << (19 - 1);
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE || t->tgid != target->tgid)
            continue;
        t->signal_pending &= ~opposite;
        task_set_stopped(t, stopped);
    }
    if (!changed) return;
    leader->job_status = stopped ? ((unsigned)signal << 8) | 0x7fU : 0xffffU;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *p = task_at(i);
        if (p->state == TASK_UNUSED || p->state >= TASK_ZOMBIE || p->tgid != leader->parent_tgid)
            continue;
        if (!(p->signal_actions[17 - 1][1] & 1U)) {
            p->signal_pending |= 1UL << (17 - 1);
            p->signal_info[17 - 1] = (struct pending_siginfo){.pid = leader->tgid, .uid = leader->uid, .code = stopped ? 5 : 6};
            p->pending_child_status = stopped ? signal : 18;
            wake_signal_reader(p);
        }
        if (!leader->job_status || p->state != TASK_SLEEPING || p->wait_reason != WAIT_CHILD ||
            !(p->wait.child.options & (stopped ? 2U : 8U)) ||
            !wait_matches(p, p->wait.child.pid, leader, p->wait.child.options)) continue;
        if (p->wait.child.is_waitid) {
            uint8_t si[128];
            kmemset(si, 0, sizeof(si));
            *(int32_t *)(si + 0) = 17; /* SIGCHLD */
            *(int32_t *)(si + 8) = stopped ? 5 : 6; /* CLD_STOPPED / CLD_CONTINUED */
            *(int32_t *)(si + 16) = (int32_t)leader->tgid;
            *(uint32_t *)(si + 20) = leader->uid;
            *(int32_t *)(si + 24) = stopped ? signal : 18;
            int error = p->wait.child.status_address &&
                copy_mm_out(p->mm, p->wait.child.status_address, si, sizeof(si));
            if (!error && !(p->wait.child.options & 0x01000000U)) leader->job_status = 0;
            hal_tf_set_ret(p->frame, error ? (uint64_t)-EFAULT : 0);
        } else {
            int error = p->wait.child.status_address &&
                copy_mm_out(p->mm, p->wait.child.status_address, &leader->job_status, sizeof(leader->job_status));
            if (!error) leader->job_status = 0;
            hal_tf_set_ret(p->frame, error ? (uint64_t)-EFAULT : leader->tgid);
        }
        task_wake(p);
    }
}

static int stop_signal(int signal) { return signal >= 19 && signal <= 22; }

static int is_core_signal(unsigned sig) {
    return sig == 3 || sig == 4 || sig == 5 || sig == 6 || sig == 7 ||
           sig == 8 || sig == 11 || sig == 24 || sig == 25 || sig == 31;
}

static unsigned term_wait_status(const struct task *t, unsigned sig) {
    if (is_core_signal(sig) && t->rlimits[4][0] > 0 && t->dumpable)
        return sig | 0x80U;
    return sig;
}

/* A fatal signal to another process wakes a recipient. Let that process
 * run its exit path in its own address space on its next dispatch. Running
 * cleanup inside the sender would charge the wrong task for the work and
 * can retain dead slots when a blocked parent consumes the exit status. */
static void post_fatal_signal(struct task *target, unsigned sig) {
    unsigned status = term_wait_status(target, sig);
    if (target->tgid == current->tgid) {
        finish_task_group(current, 128 + sig, status);
        return;
    }
    if (!target->usage || target->usage->fatal_status) return;
    target->usage->fatal_status = status;
    if (target->stopped) task_set_stopped(target, 0);
    if (target->state == TASK_SLEEPING) task_wake(target);
}

/* Synchronous faults must either run a handler at the original PC or
 * terminate the group. An ignored/blocked signal cannot repair the fault. */
void signal_page_fault(uint64_t address, uint64_t access) {
    unsigned sig = 11;
    int code = 1; /* SEGV_MAPERR */
    struct mm *mm = current->mm;
    for (unsigned i = 0; i < mm->vma_count; i++) {
        const struct vma *v = mm->vmas + i;
        if (address < v->start || address >= v->end) continue;
        code = 2; /* SEGV_ACCERR */
        if (v->kind == VMA_FILE && v->vnode && (v->prot & access) == access) {
            uint64_t off = v->file_offset + ((address & ~(HAL_PAGE_SIZE - 1)) - v->start);
            if (off < v->file_offset || off >= v->vnode->size) sig = 7; /* BUS_ADRERR */
        }
        break;
    }
    uint64_t bit = 1UL << (sig - 1);
    uint64_t handler = current->signal_actions[sig - 1][0];
    if (handler <= 1 || handler >= HAL_USER_TOP || (current->signal_mask & bit)) {
        finish_task_group(current, 128 + sig, term_wait_status(current, sig));
        return;
    }
    /* On little-endian RV64 si_addr overlays si_pid and si_uid at offset 16. */
    current->signal_info[sig - 1] = (struct pending_siginfo){
        .pid = (uint32_t)address, .uid = (uint32_t)(address >> 32), .code = code
    };
    current->signal_pending |= bit;
}

/**
 * write_sleep_remainder() - 在相对睡眠被信号打断时回写剩余时间。
 * @target: 输入输出；持有睡眠等待状态的任务，不可为 NULL。
 *
 * 将绝对 tick 截止时间转换为秒与纳秒；跨用户页逐段复制，绝对睡眠无需回写。
 * Return: 成功为零；输出缓冲无效时由中断路径返回 EFAULT。
 * Context: 信号唤醒路径；用户访问可能触发缺页；调用者须保持任务 mm 与等待状态有效。
 */
static int write_sleep_remainder(struct task *target) {
    if (!target->mm || !target->wait.sleep.rem_addr || target->wait.sleep.is_abstime) return 0;
    uint64_t freq = hal_timer_freq();
    if (!freq) return 0;
    uint64_t now = read_time_ticks();
    int64_t rem[2] = {0, 0};
    if (target->sleep_deadline > now) {
        uint64_t diff = target->sleep_deadline - now;
        rem[0] = (int64_t)(diff / freq);
        rem[1] = (int64_t)(((diff % freq) * 1000000000UL) / freq);
    }
    return copy_mm_out(target->mm, target->wait.sleep.rem_addr, rem, sizeof(rem));
}

/* 在返回用户态前检查未屏蔽的挂起信号，必要时构造信号帧跳转到用户处理函数 */
/**
 * prepare_user_return() - 在返回用户态前处理未屏蔽信号。
 * @frame: 输入输出参数，当前任务的陷入帧；不得为 NULL。
 *
 * 用户处理函数需要信号 trampoline 和用户信号帧；构造失败时
 * 以 SIGSEGV 结束线程组。默认停止动作可切换到其他任务。
 * Context: 陷入返回路径；可分配用户映射、复制用户内存并调度；
 * 调用者必须保证 current、mm 与陷入帧有效。
 * Return: 返回用于恢复用户态的陷入帧，可能来自下一任务。
 */
struct trap_frame *prepare_user_return(struct trap_frame *frame) {
    uint64_t available = current->signal_pending & ~current->signal_mask;
    uint64_t old_mask = current->signal_mask;
    if (current->restore_sigmask) {
        /* 用临时掩码选择中断等待的信号，信号帧保存调用前的掩码。 */
        old_mask = current->saved_signal_mask;
        current->restore_sigmask = 0;
        if (!available) {
            current->signal_mask = old_mask;
            available = current->signal_pending & ~old_mask;
        }
    }
    if (!available) return frame;
    unsigned signal = (unsigned)__builtin_ctzll(available) + 1;
    struct pending_siginfo si = pop_pending_signal(current, signal - 1);
    uint64_t *action = current->signal_actions[signal - 1];
    if (action[0] == 1 || (!action[0] && (signal == 17 || signal == 18))) {
        current->signal_mask = old_mask;
        return frame;
    }
    if (!action[0] && stop_signal((int)signal)) {
        current->signal_mask = old_mask;
        change_job_state(current, 1, (int)signal);
        return schedule_next();
    }
    if (!action[0] || action[0] >= HAL_USER_TOP) {
        finish_task_group(current, 128 + signal, term_wait_status(current, signal));
        return schedule_next();
    }
    /* 权限等待只被致命信号打断。用户处理器推迟至原调用消费权限应答后执行。 */
    if (current->fan_wait) {
        current->signal_pending |= 1UL << (signal - 1);
        current->signal_mask = old_mask;
        return frame;
    }
    if (!current->mm->signal_trampoline) {
        uint64_t trampoline;
        if (mm_reserve_anon(current->mm, HAL_PAGE_SIZE,
                            MM_READ | MM_WRITE | MM_EXEC, &trampoline)) goto bad_frame;
        uint32_t code[2];
        hal_signal_trampoline(code);
        void *target = mm_user_access(current->mm, trampoline, MM_WRITE);
        if (!target) goto bad_frame;
        kmemcpy(target, code, sizeof(code));
        /* trampoline 刚写入用户页，执行前同步指令缓存。 */
        hal_icache_sync();
        if (mm_protect(current->mm, trampoline, HAL_PAGE_SIZE,
                       MM_READ | MM_EXEC)) goto bad_frame;
        current->mm->signal_trampoline = trampoline;
    }
    size_t size = hal_signal_frame_size();
    uint64_t sp = hal_tf_get_sp(frame);
    if (size > sizeof(signal_frame_buffer) || sp < size) goto bad_frame;
    uint64_t user_frame = (sp - size) & ~15UL;
    task_fp_sync(current);
    hal_tf_setup_signal(frame, signal_frame_buffer, user_frame, action[0],
                        current->mm->signal_trampoline, signal, old_mask,
                        si.pid, si.uid, si.code);
    /* Both supported 64-bit rt_sigframes start with the ABI siginfo_t. */
    if (signal == 17 && si.code > 0) si.value = (uint32_t)current->pending_child_status;
    kmemcpy(signal_frame_buffer + 4, &si.error, sizeof(si.error));
    kmemcpy(signal_frame_buffer + 24, &si.value, sizeof(si.value));
    if (copy_user_out(user_frame, signal_frame_buffer, size)) goto bad_frame;
    current->signal_mask |= action[3];
    if (!(action[1] & 0x40000000UL)) current->signal_mask |= 1UL << (signal - 1);
    return frame;
bad_frame:
    finish_task_group(current, 128 + 11, 11);
    return schedule_next();
}

static int may_signal(const struct task *target, int sig) {
    return target->tgid == current->tgid ||
           current->uid == target->uid || current->uid == target->saved_uid ||
           current->euid == target->uid || current->euid == target->saved_uid ||
           (!current->euid && (current->cap_eff & (1UL << 5))) || /* CAP_KILL */
           (sig == 18 && current->sid == target->sid);
}

/**
 * sys_tgkill() - 向指定线程组中的线程发送信号。
 * @tgid: 输入参数，正整数线程组 ID。
 * @tid: 输入参数，正整数线程 ID。
 * @signal: 输入参数，范围 0 至 64；0 仅检查目标存在。
 * Context: 系统调用上下文；可能终止任务或唤醒等待者；
 * 调用者必须保证任务表访问已串行化。
 * Return: 成功返回 0；参数无效返回 -EINVAL，目标不存在返回 -ESRCH。
 */
int64_t sys_tgkill(int tgid, int tid, int signal) {
    if (tgid <= 0 || tid <= 0 || signal < 0 || signal > 64) return -EINVAL;
    struct task *target = proc_task((uint32_t)tid);
    if (!target || target->state >= TASK_ZOMBIE || target->tgid != (uint32_t)tgid)
        return -ESRCH;
    if (!may_signal(target, signal)) return -EPERM;
    if (!signal) return 0;
    if (signal == 9) { post_fatal_signal(target, 9); return 0; }
    if (signal == 18 || (stop_signal(signal) && !target->signal_actions[signal - 1][0])) {
        deliver_process_signal(target, signal);
        return 0;
    }
    /* 记录发送方 tgid/uid 与 SI_TKILL(-6)，供 glibc sigcancel_handler 校验 si_pid */
    int err = add_pending_signal(target, signal, (struct pending_siginfo){
        .pid = current->tgid, .uid = current->uid, .code = -6
    });
    if (err) return err;
    uint64_t bit = 1UL << (signal - 1);
    if ((target->signal_mask & bit) || waiting_for_signal(target, bit)) {
        wake_signal_reader(target);
        return 0;
    }
    if (target->state == TASK_SLEEPING) {
        if (target->fan_wait && target->signal_actions[signal - 1][0]) return 0;
        if (retrying_io(target) || target->wait_reason == WAIT_SYSV_MSG)
            hal_tf_advance_syscall_pc(target->frame);
        if (target->wait_reason != WAIT_UFFD_FAULT)
            hal_tf_set_ret(target->frame, (uint64_t)-EINTR);
        task_wake(target);
    }
    schedule_requested = 1;
    return 0;
}

/**
 * sys_tkill() - 按线程 ID 投递信号。
 * @tid: 输入参数，正整数线程 ID。
 * @signal: 输入参数，范围 0 至 64；0 仅检查目标存在。
 * Context: 系统调用上下文；沿用 sys_tgkill() 的任务表与唤醒要求。
 * Return: 成功返回 0；无效 ID 返回 -EINVAL，不存在返回 -ESRCH。
 */
int64_t sys_tkill(int tid, int signal) {
    if (tid <= 0) return -EINVAL;
    struct task *task = proc_task((uint32_t)tid);
    if (task && task->state < TASK_ZOMBIE)
        return sys_tgkill((int)task->tgid, tid, signal);
    return -ESRCH;
}

/**
 * sys_rt_sigreturn() - 从用户信号帧恢复寄存器与信号掩码。
 * @frame: 输入输出参数，当前任务的陷入帧；不得为 NULL。
 *
 * 恢复后丢弃旧 FP 缓存，让用户寄存器状态按恢复帧重新装载。
 * Context: 信号处理函数返回的系统调用上下文；读取用户栈；
 * 调用者必须保证当前任务拥有该信号帧。
 * Return: 成功返回 0；帧无效或复制失败返回 -EFAULT。
 */
int64_t sys_rt_sigreturn(struct trap_frame *frame) {
    size_t size = hal_signal_frame_size();
    if (size > sizeof(signal_frame_buffer) ||
        copy_user_in(signal_frame_buffer, hal_tf_get_sp(frame), size)) return -14;
    uint64_t mask;
    if (hal_tf_restore_signal(frame, signal_frame_buffer, &mask)) return -14;
    task_fp_drop(current);
    current->signal_mask = mask;
    return 0;
}

/* The delivery path runs under the same serialization as task_sleep().
 * Only the sender metadata differs for kill, sigqueue and pidfd. */
int deliver_signal_info(struct task *target, int signal, struct pending_siginfo info) {
    if (!signal) return 0;
    /* post_fatal_signal exits the caller's group synchronously. A VFS
     * notification must not tear down files that it is still walking.
     * For another stopped group, only SIGKILL may force termination
     * before SIGCONT. Other I/O signals must remain pending. */
    int defer_exit = info.sigio && (target->tgid == current->tgid ||
                                   (target->stopped && signal != 9));
    if (signal == 9 && !defer_exit) {
        post_fatal_signal(target, 9);
        return 0;
    }
    uint64_t handler = target->signal_actions[signal - 1][0];
    if (signal == 18) change_job_state(target, 0, signal);
    uint64_t bit = 1UL << (signal - 1);
    if (signal != 19 && ((target->signal_mask & bit) || waiting_for_signal(target, bit))) {
        int err = add_pending_signal(target, signal, info);
        if (!err) wake_signal_reader(target);
        return err;
    }
    if (handler == 1 || ((signal == 17 || signal == 18) && !handler)) return 0;
    if (stop_signal(signal) && !handler) {
        change_job_state(target, 1, signal);
        return 0;
    }
    if ((handler && handler < HAL_USER_TOP) || defer_exit) {
        int err = add_pending_signal(target, signal, info);
        if (err) return err;
        if (target->state == TASK_SLEEPING) {
            if (target->fan_wait && handler) return 0;
            uint64_t sa_flags = target->signal_actions[signal - 1][1];
            if (target->wait_reason == WAIT_UFFD_FAULT) {
                /* 补页等待没有执行 ecall，保留全部用户寄存器并重试原指令。 */
            } else if ((sa_flags & 0x10000000UL) && target->wait_reason == WAIT_CHILD) {
                /* SA_RESTART：恢复 wait4 原始参数 a0 并回退 sepc，信号返回后自动重启 wait4 */
                hal_tf_set_ret(target->frame, (uint64_t)(int64_t)target->wait.child.pid);
                hal_tf_set_pc(target->frame, hal_tf_get_pc(target->frame) - 4);
            } else if ((sa_flags & 0x10000000UL) && retrying_io(target)) {
                /* 可重启 I/O 已回退 sepc 并保留原始 a0。 */
            } else {
                int fault = target->wait_reason == WAIT_SLEEP && write_sleep_remainder(target);
                if (retrying_io(target) || target->wait_reason == WAIT_SYSV_MSG)
                    hal_tf_advance_syscall_pc(target->frame);
                hal_tf_set_ret(target->frame, (uint64_t)(fault ? -EFAULT : -EINTR));
            }
            task_wake(target);
        }
        if (target != current) schedule_requested = 1;
        return 0;
    }
    post_fatal_signal(target, (unsigned)signal);
    return 0;
}

void deliver_process_signal(struct task *target, int signal) {
    (void)deliver_signal_info(target, signal, (struct pending_siginfo){
        .pid = current->tgid, .uid = current->uid
    });
}

/* LP64 siginfo_t starts with the 12-byte common header, aligned union at
 * 16, then pid, uid and the 8-byte sigval at offset 24. */
int64_t queue_user_signal(int pid, int tgid, int sig, uint64_t info_addr, int pidfd) {
    if (sig < 0 || sig > 64 || (tgid && pid <= 0)) return -EINVAL;
    struct pending_siginfo info = { .pid = current->tgid, .uid = current->uid };
    if (!pidfd || info_addr) {
        int32_t raw[32];
        if (copy_user_in(raw, info_addr, sizeof(raw))) return -EFAULT;
        if (pidfd && raw[0] != sig) return -EINVAL;
        if ((raw[2] >= 0 || raw[2] == -6) && (uint32_t)pid != current->tid)
            return -EPERM;
        info.error = raw[1];
        info.code = raw[2];
        info.pid = (uint32_t)raw[4];
        info.uid = (uint32_t)raw[5];
        kmemcpy(&info.value, &raw[6], sizeof(info.value));
    }
    struct task *target = proc_task((uint32_t)pid);
    if (!target && (uint32_t)pid == init_task.tgid) {
        if (!may_signal(&init_task, sig)) return -EPERM;
        /* The kernel reaper has no userspace signal handlers. */
        return sig ? -EPERM : 0;
    }
    if (!target || target->state >= TASK_ZOMBIE || (tgid && target->tgid != (uint32_t)tgid))
        return -ESRCH;
    if (!may_signal(target, sig)) return -EPERM;
    return deliver_signal_info(target, sig, info);
}

/**
 * sys_kill() - 向进程或进程组投递信号。
 * @pid: 输入参数，正值为进程 ID，0 为当前进程组，负值为目标进程组。
 * @signal: 输入参数，范围 0 至 64；0 用于存在性检查。
 *
 * 注意：pid 为 -1 的广播路径当前返回 -ENOSYS。
 * Context: 系统调用上下文；可能结束目标或唤醒任务；
 * 调用者必须保证任务表访问稳定。
 * Return: 成功返回 0；参数、权限、目标或未实现路径返回负 errno。
 */
int64_t sys_kill(int pid, int signal) {
    if (signal < 0 || signal > 64) return -EINVAL;
    if (pid == INT32_MIN) return -ESRCH;
    if (pid == 0 || pid < -1) {
        /* 进程组信号投递：pid==0 发给当前进程组，pid<-1 发给 pgid==-pid */
        uint32_t target_pgid = pid == 0 ? current->pgid : (uint32_t)(-pid);
        int delivered = 0, denied = 0;
        for (unsigned i = 0; i < task_high_water; i++) {
            struct task *t = task_at(i);
            if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE ||
                t->is_thread || t->pgid != target_pgid) continue;
            if (!may_signal(t, signal)) { denied = 1; continue; }
            deliver_process_signal(t, signal);
            delivered = 1;
        }
        return delivered ? 0 : denied ? -EPERM : -ESRCH;
    }
    if (pid == -1) return -ENOSYS;
    struct task *target = proc_task((uint32_t)pid);
    if (!target) return -ESRCH;
    if (!may_signal(target, signal)) return -EPERM;
    if (target->state < TASK_ZOMBIE) deliver_process_signal(target, signal);
    return 0;
}

/**
 * sys_rt_sigaction() - 读出或设置一个信号的处理动作。
 * @signal: 输入参数，范围 1 至 64；SIGKILL 与 SIGSTOP 不可修改。
 * @new_action: 输入参数，可选用户态新动作；0 表示只查询。
 * @old_action: 输出参数，可选旧动作缓冲区。
 * @size: 输入参数，信号集字节数，必须为 8。
 * Context: 系统调用上下文；访问当前任务动作表及用户内存；
 * 调用者必须串行化同一任务动作修改。
 * Return: 成功返回 0；编号、大小或地址无效返回负 errno。
 */
int64_t sys_rt_sigaction(int signal, uint64_t new_action,
                                uint64_t old_action, uint64_t size) {
    if (size != 8 || signal < 1 || signal > 64) return -22;
    if (old_action && copy_user_out(old_action, current->signal_actions[signal - 1], 32)) return -14;
    if (new_action) {
        if (signal == 9 || signal == 19) return -22;
        uint64_t incoming[4];
        if (copy_user_in(incoming, new_action, sizeof(incoming))) return -14;
#ifdef M3_TRACE_SIGNAL
        if (signal >= 32 && signal <= 34) {
            log_text("M3 sig handler number="); log_dec(signal);
            log_text(" value="); log_hex(incoming[0]);
            log_text(" flags="); log_hex(incoming[1]);
            log_text(" restorer="); log_hex(incoming[2]); log_text("\n"); log_flush();
        }
#endif
        kmemcpy(current->signal_actions[signal - 1], incoming, sizeof(incoming));
    }
    return 0;
}

/**
 * sys_rt_sigprocmask() - 查询或修改当前任务的信号屏蔽集。
 * @how: 输入参数，0 为阻塞，1 为解除，2 为替换；set 为 0 时忽略。
 * @set: 输入参数，可选新信号集用户地址。
 * @old: 输出参数，可选旧信号集用户地址。
 * @size: 输入参数，信号集字节数，必须为 8。
 *
 * SIGKILL 和 SIGSTOP 位始终从新掩码中清除。
 * Context: 当前任务的系统调用上下文；访问用户内存，不获取锁。
 * Return: 成功返回 0；参数或地址无效返回负 errno。
 */
int64_t sys_rt_sigprocmask(int how, uint64_t set, uint64_t old,
                                  uint64_t size) {
    if (size != 8) return -22;
    if (old && copy_user_out(old, &current->signal_mask, sizeof(current->signal_mask))) return -14;
    if (!set) return 0;
    uint64_t incoming;
    if (copy_user_in(&incoming, set, sizeof(incoming))) return -14;
    incoming &= ~(1UL << (9 - 1) | 1UL << (19 - 1));
    if (how == 0) current->signal_mask |= incoming;
    else if (how == 1) current->signal_mask &= ~incoming;
    else if (how == 2) current->signal_mask = incoming;
    else return -22;
    return 0;
}

/**
 * sys_rt_sigtimedwait() - 消耗指定集合中的一个待处理信号。
 * @set_address: 输入参数，用户态等待信号集；不得为 NULL。
 * @info_address: 输出参数，可选 siginfo 缓冲区。
 * @timeout_address: 输入参数，可选相对 timespec；0 表示无限等待。
 * @size: 输入参数，信号集字节数，必须为 8。
 *
 * 无待处理信号时登记 WAIT_SIGNAL，超时换算为硬件计时器 ticks。
 * Context: 系统调用上下文；可阻塞，调用者不得持有禁止睡眠的锁。
 * Return: 成功返回信号编号；无信号且零超时返回 -EAGAIN；
 * 参数或用户地址无效返回负 errno。
 */
int64_t sys_rt_sigtimedwait(uint64_t set_address, uint64_t info_address,
                                   uint64_t timeout_address, uint64_t size) {
    if (size != 8) return -22;
    uint64_t set;
    if (copy_user_in(&set, set_address, sizeof(set))) return -14;
    set &= ~((1UL << (9 - 1)) | (1UL << (19 - 1)));
    uint64_t available = set & current->signal_pending;
    if (available) return take_waited_signal(current, available, info_address);
    uint64_t deadline = 0;
    if (timeout_address) {
        int64_t spec[2];
        if (copy_user_in(spec, timeout_address, sizeof(spec))) return -14;
        if (spec[0] < 0 || spec[1] < 0 || spec[1] >= 1000000000L) return -22;
        if (!spec[0] && !spec[1]) return -11;
        uint64_t freq = hal_timer_freq();
        if (!freq || (uint64_t)spec[0] > UINT64_MAX / freq) return -22;
        uint64_t ticks = (uint64_t)spec[0] * freq +
                         ((uint64_t)spec[1] * freq + 999999999UL) / 1000000000UL;
        uint64_t now = read_time_ticks();
        if (ticks > UINT64_MAX - now) return -22;
        deadline = now + ticks;
    }
    current->wait.sig.wait_set = set;
    current->wait.sig.wait_info = info_address;
    task_sleep(current, WAIT_SIGNAL, deadline);
    return 0;
}

/* 与待决检查、登记睡眠在同一内核临界区。原掩码独立于各等待队列参数。 */
void install_wait_sigmask(uint64_t mask) {
    current->saved_signal_mask = current->signal_mask;
    current->restore_sigmask = 1;
    current->signal_mask = mask & ~((1UL << (9 - 1)) | (1UL << (19 - 1)));
}

/**
 * sys_rt_sigsuspend() - 暂用指定掩码等待信号。
 * @mask_addr: 输入参数，用户态信号掩码；不得为 NULL。
 * @sigsetsize: 输入参数，必须为 8 字节。
 *
 * 临时掩码在等待期间生效，信号帧保存原掩码供 sigreturn 恢复。
 * Context: 系统调用上下文；可阻塞，调用者不得持有禁止睡眠的锁。
 * Return: 被信号打断返回 -EINTR；参数或地址错误返回负 errno。
 */
int64_t sys_rt_sigsuspend(uint64_t mask_addr, uint64_t sigsetsize) {
    if (sigsetsize != 8) return -EINVAL;
    uint64_t mask = 0;
    if (copy_user_in(&mask, mask_addr, 8)) return -EFAULT;
    install_wait_sigmask(mask);
    if (current->signal_pending & ~current->signal_mask) return -EINTR;
    /* sigsuspend 由处理函数中断，不像 sigtimedwait 那样消费信号。 */
    current->wait.sig.wait_set = 0;
    current->wait.sig.wait_info = 0;
    task_sleep(current, WAIT_SIGNAL, 0);
    return -EINTR;
}

/**
 * sys_sigaltstack() - 查询或设置当前任务的备用信号栈。
 * @ss_addr: 输入参数，可选用户态新栈描述；0 表示只查询。
 * @old_ss_addr: 输出参数，可选旧栈描述缓冲区。
 *
 * 禁用标志清空栈配置；新栈长度至少 2048 字节。
 * Context: 当前任务的系统调用上下文；访问用户内存，不获取锁。
 * Return: 成功返回 0；地址、标志或长度无效返回负 errno。
 */
int64_t sys_sigaltstack(uint64_t ss_addr, uint64_t old_ss_addr) {
    if (old_ss_addr) {
        struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } old = {
            current->altstack_sp,
            current->altstack_size ? current->altstack_flags : 2, /* SS_DISABLE */
            0,
            current->altstack_size
        };
        if (copy_user_out(old_ss_addr, &old, sizeof(old))) return -EFAULT;
    }
    if (ss_addr) {
        struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } ss;
        if (copy_user_in(&ss, ss_addr, sizeof(ss))) return -EFAULT;
        uint32_t fl = (uint32_t)ss.flags & ~0x80000000U; /* SS_AUTODISARM */
        if (fl & ~(1U | 2U)) return -EINVAL;
        if (fl & 2U) { /* SS_DISABLE */
            current->altstack_sp = 0;
            current->altstack_size = 0;
            current->altstack_flags = 2;
        } else {
            if (ss.size < 2048UL) return -ENOMEM; /* MINSIGSTKSZ */
            current->altstack_sp = ss.sp;
            current->altstack_size = ss.size;
            current->altstack_flags = (int32_t)fl;
        }
    }
    return 0;
}

