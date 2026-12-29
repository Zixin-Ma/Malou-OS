/*
 * 系统调用核心状态、就绪/等待队列、时钟记账和用户态拷贝。
 * 实时任务按优先级队列与位图选取，普通任务使用独立队列；任务高水位
 * 限制批量初始化和遍历范围。共享任务状态的修改由调度上下文串行化。
 */
#include "syscall_internal.h"

const char proc_mounts[] = "rootfs / ext4 rw 0 0\n";
const size_t proc_mounts_len = sizeof("rootfs / ext4 rw 0 0\n") - 1;

struct task initial_task;
static uint64_t scheduler_timer_deadline;
static int reap_orphans_pending;
static uint64_t scheduler_quantum;
struct task init_task;
struct task child_tasks[TASK_MAX - 1];
static struct group_usage group_usage_pool[TASK_MAX];
struct fs_context task_fs_contexts[TASK_MAX];
struct signal_context task_signal_contexts[TASK_MAX];
struct mm child_mms[TASK_MAX - 1];
uint8_t task_stacks[TASK_MAX][TASK_STACK_SIZE] __attribute__((aligned(16)));
struct task *current;
unsigned next_tid = 3;
unsigned task_high_water = 1;
int64_t root_exit_status;
int schedule_requested;
int yield_current;

/**
 * struct runqueue - 调度器的实时与普通就绪任务集合。
 * @rt_queues: 1..99 优先级对应的 FIFO 链表；任务的 rq_node 随入队/出队改变。
 * @rt_bitmap: 非空实时队列位图，单位为优先级位；必须与 @rt_queues 同步更新。
 * @other_queue: 非实时任务链表，使用与任务相同的 rq_node 生命周期。
 * @rt_consecutive: 连续调度实时任务的计数，用于带宽节流。
 *
 * 全局唯一对象；调度路径必须串行化链表、位图及任务状态更新。
 */
struct runqueue {
    struct list_head rt_queues[100];
    uint64_t rt_bitmap[2];
    struct list_head other_queue;
    unsigned rt_consecutive;
};

static struct runqueue rq;
static struct list_head sleep_list;
/* One bit per task with at least one armed interval timer. Delivery can
 * terminate several threads at once, so avoid keeping a pointer to the next
 * thread's node across delivery. Fork starts disarmed, exec preserves timers. */
static uint64_t itimer_slots[(TASK_MAX + 63U) / 64U];
static inline void itimer_unlink(const struct task *t) {
    itimer_slots[t->slot >> 6] &= ~(1UL << (t->slot & 63U));
}
static struct list_head pid_hash[64];
struct list_head futex_buckets[64];

/**
 * rq_init() - 初始化所有就绪、睡眠、定时及查找队列。
 * Context: 调度器首次使用前的启动路径；不休眠，不获取锁。
 */
static void rq_init(void) {
    for (unsigned i = 0; i < 100; i++) list_init(&rq.rt_queues[i]);
    rq.rt_bitmap[0] = rq.rt_bitmap[1] = 0;
    list_init(&rq.other_queue);
    rq.rt_consecutive = 0;
    list_init(&sleep_list);
    kmemset(itimer_slots, 0, sizeof(itimer_slots));
    for (unsigned i = 0; i < 64; i++) {
        list_init(&pid_hash[i]);
        list_init(&futex_buckets[i]);
    }
}

static inline void rq_set_bit(uint32_t prio) {
    rq.rt_bitmap[prio >> 6] |= 1UL << (prio & 63U);
}

static inline void rq_clear_bit(uint32_t prio) {
    rq.rt_bitmap[prio >> 6] &= ~(1UL << (prio & 63U));
}

/**
 * rq_highest_rt() - 从非空位图选择最高实时优先级。
 * Context: 调度器串行化的就绪队列访问路径；不休眠，不获取锁。
 * Return: 有实时任务时返回 1..99；位图为空返回 0。
 */
static inline int rq_highest_rt(void) {
    if (rq.rt_bitmap[1]) return 64 + (63 - __builtin_clzll(rq.rt_bitmap[1]));
    if (rq.rt_bitmap[0]) return 63 - __builtin_clzll(rq.rt_bitmap[0]);
    return 0;
}

/**
 * rq_enqueue_tail() - 按调度类别将任务放到就绪队列尾部。
 * @t: 输入输出；有效、尚未入队的任务，不可为 NULL。
 * Context: 调用者必须串行化任务状态与队列位图；不休眠，不获取锁。
 */
static void rq_enqueue_tail(struct task *t) {
    KASSERT(!list_linked(&t->rq_node));
    if (t->sched_priority >= 1 && t->sched_priority <= 99) {
        list_add_tail(&t->rq_node, &rq.rt_queues[t->sched_priority]);
        rq_set_bit(t->sched_priority);
    } else {
        list_add_tail(&t->rq_node, &rq.other_queue);
    }
}

/**
 * rq_enqueue_head() - 将被唤醒任务放到对应就绪队列前端。
 * @t: 输入输出；有效、尚未入队的任务，不可为 NULL。
 * Context: 调用者必须串行化任务状态与队列位图；不休眠，不获取锁。
 */
static void rq_enqueue_head(struct task *t) {
    KASSERT(!list_linked(&t->rq_node));
    if (t->sched_priority >= 1 && t->sched_priority <= 99) {
        list_add(&t->rq_node, &rq.rt_queues[t->sched_priority]);
        rq_set_bit(t->sched_priority);
    } else {
        list_add(&t->rq_node, &rq.other_queue);
    }
}

/**
 * rq_dequeue() - 移除任务并在优先级队列变空时清除位图位。
 * @t: 输入输出；有效任务；未入队时无操作，不可为 NULL。
 * Context: 调用者必须串行化任务状态与队列位图；不休眠，不获取锁。
 */
static void rq_dequeue(struct task *t) {
    if (!list_linked(&t->rq_node)) return;
    list_del(&t->rq_node);
    if (t->sched_priority >= 1 && t->sched_priority <= 99 &&
        list_empty(&rq.rt_queues[t->sched_priority])) {
        rq_clear_bit(t->sched_priority);
    }
}

/**
 * sleep_list_add() - 按绝对唤醒期限插入任务等待链。
 * @t: 输入输出；尚未入睡眠链的有效任务，不可为 NULL。
 * Context: 调度器串行化路径；不可休眠；调用者须保证任务状态稳定。
 */
static void sleep_list_add(struct task *t) {
    KASSERT(!list_linked(&t->sleep_node));
    struct task *pos;
    list_for_each_entry(pos, &sleep_list, sleep_node) {
        if (t->sleep_deadline < pos->sleep_deadline) {
            list_add_before(&t->sleep_node, &pos->sleep_node);
            return;
        }
    }
    list_add_tail(&t->sleep_node, &sleep_list);
}

/**
 * sleep_list_del() - 在任务唤醒或销毁时移出睡眠链。
 * @t: 输入输出；有效任务，未入链时不执行删除，不可为 NULL。
 * Context: 调度器串行化路径；不可休眠；调用者须保证任务状态稳定。
 */
static void sleep_list_del(struct task *t) {
    if (list_linked(&t->sleep_node)) list_del(&t->sleep_node);
}

static void pid_hash_add(struct task *t) {
    if (!list_linked(&t->pid_node))
        list_add(&t->pid_node, &pid_hash[t->tid & 63U]);
}

static void pid_hash_del(struct task *t) {
    if (list_linked(&t->pid_node)) list_del(&t->pid_node);
}

/**
 * futex_bucket_idx() - 计算地址空间与 futex 地址的等待桶索引。
 * @mm: 输入参数，地址空间标识；不得为 NULL。
 * @addr: 输入参数，用户虚拟地址，单位为字节。
 * Context: 纯计算，不休眠；调用者负责保证 @mm 生命周期。
 * Return: 0 至 63 的桶索引。
 */
unsigned futex_bucket_idx(const struct mm *mm, uint64_t addr) {
    return (unsigned)((((uintptr_t)mm >> 6) ^ (addr >> 2)) & 63U);
}

/**
 * task_make_runnable() - 初始化任务链表节点并加入就绪队列。
 * @t: 输入输出参数，尚未入队且生命周期有效的任务。
 * @at_head: 输入参数，非零表示插入队首，否则插入队尾。
 * Context: 调度器串行化路径；不休眠；调用者必须防止并发修改任务状态。
 */
void task_make_runnable(struct task *t, int at_head) {
    if (t->is_thread) {
        t->usage = current->usage;
    } else {
        /* At most one group per live slot. A former leader's slot may
         * already be free while other members still share its context. */
        unsigned n = t->slot;
        while (group_usage_pool[n].refs) n = (n + 1U) % TASK_MAX;
        t->usage = &group_usage_pool[n];
        kmemset(t->usage, 0, sizeof(*t->usage));
    }
    ++t->usage->refs;
    list_init(&t->rq_node);
    list_init(&t->sleep_node);
    itimer_unlink(t);
    list_init(&t->pid_node);
    list_init(&t->futex_node);
    t->state = TASK_RUNNABLE;
    pid_hash_add(t);
    if (at_head) rq_enqueue_head(t);
    else rq_enqueue_tail(t);
    if (current && t != current && t->sched_priority > current->sched_priority)
        schedule_requested = 1;
}

/* 新增休眠或进程计时器只能提前下一次中断。调度器统一重算到期时间。 */
/**
 * advance_scheduler_timer() - 仅在新期限更早时重编程硬件定时器。
 * @deadline: 输入只读；绝对硬件 tick 截止时间。
 * Context: 调度器计时路径；不可休眠；调用者须串行化全局截止时间。
 */
void advance_scheduler_timer(uint64_t deadline) {
    if (deadline >= scheduler_timer_deadline) return;
    scheduler_timer_deadline = deadline;
    hal_timer_set_next(deadline);
}

/**
 * task_sleep() - 将可运行任务从队列移到睡眠状态。
 * @t: 输入输出参数，状态必须为 TASK_RUNNABLE 的任务。
 * @reason: 输入参数，非 WAIT_NONE 的等待原因。
 * @deadline: 输入参数，绝对计时器 ticks；0 表示无期限。
 *
 * 有期限的任务按到期时间排序，只有更早期限才重编程计时器。
 * Context: 调度器串行化路径；不直接阻塞执行；调用者不得持有与调度冲突的锁。
 */
void task_sleep(struct task *t, enum wait_reason reason, uint64_t deadline) {
    KASSERT(t->state == TASK_RUNNABLE);
    rq_dequeue(t);
    KASSERT(!list_linked(&t->rq_node));
    t->wait_reason = reason;
    t->state = TASK_SLEEPING;
    t->sleep_started = read_time_ticks();
    t->sleep_deadline = deadline;
    if (deadline) {
        sleep_list_add(t);
        struct task *first = list_first_entry(&sleep_list, struct task, sleep_node);
        advance_scheduler_timer(first->sleep_deadline);
    }
    if (t == current) schedule_requested = 1;
}

/**
 * task_wake() - 从等待结构摘除任务并重新安排运行。
 * @t: 输入输出参数，生命周期有效的任务；非睡眠状态无操作。
 *
 * 已停止的任务只更新状态，不重新加入就绪队列。
 * Context: 调度器串行化路径；不休眠；调用者必须保证等待队列与任务状态同步。
 */
void task_wake(struct task *t) {
    if (t->state != TASK_SLEEPING) return;
    sleep_list_del(t);
    wq_remove(&t->wq_entry);
    if (list_linked(&t->futex_node)) list_del(&t->futex_node);
    t->sleep_deadline = 0;
    t->wait_reason = WAIT_NONE;
    t->state = TASK_RUNNABLE;
    if (t->stopped) return;
    /* A caught signal interrupting a long wait should not have to wait
     * another full tour of the normal queue before its handler runs.
     * Do not promote ignored notifications or reorder realtime peers. */
    uint64_t pending = t->signal_pending & ~t->signal_mask;
    if (!t->sched_priority && pending && read_time_ticks() - t->sleep_started >= scheduler_quantum) {
        while (pending) {
            if (t->signal_actions[__builtin_ctzll(pending)][0] > 1) {
                t->slice_start = t->user_ticks + t->kernel_ticks;
                rq_enqueue_head(t);
                if (current && !current->sched_priority) schedule_requested = 1;
                return;
            }
            pending &= pending - 1;
        }
    }
    rq_enqueue_tail(t);
    if (current && t->sched_priority > current->sched_priority)
        schedule_requested = 1;
}

/**
 * task_set_stopped() - 改变任务的作业控制停止状态。
 * @t: 输入输出参数，生命周期有效的任务。
 * @stopped: 输入参数，0 为继续，非零为停止。
 * Context: 信号和调度路径；不休眠；调用者必须串行化就绪队列修改。
 */
void task_set_stopped(struct task *t, unsigned stopped) {
    if (t->stopped == stopped) return;
    t->stopped = stopped;
    if (t->state == TASK_RUNNABLE) {
        if (stopped) rq_dequeue(t);
        else rq_enqueue_tail(t);
    }
    schedule_requested = 1;
}

static struct task *fp_owner;

/**
 * task_fp_sync() - 将当前硬件浮点状态保存到任务陷入帧。
 * @t: 输入输出参数，目标任务；NULL 不操作。
 *
 * RISC-V 懒 FP 仅在目标仍拥有硬件寄存器时保存；其他架构已由陷入帧处理。
 * Context: 调度或信号帧准备路径；不休眠；必须串行化 FP 所有者切换。
 */
void task_fp_sync(struct task *t) {
#ifdef HAL_LAZY_FP
    if (t && fp_owner == t && t->frame) hal_fp_save(t->frame);
#else
    /* LoongArch 已在陷入帧中保存用户浮点状态。 */
    (void)t;
#endif
}

/**
 * task_fp_drop() - 放弃任务对硬件浮点状态的所有权。
 * @t: 输入输出参数，目标任务；NULL 清空当前所有者。
 * Context: 调度或信号恢复路径；不休眠；必须串行化 FP 所有者状态。
 */
void task_fp_drop(struct task *t) {
    if (!t || fp_owner == t) fp_owner = NULL;
#ifdef HAL_LAZY_FP
    if (t && t->frame) hal_tf_fp_set_off(t->frame);
#endif
}

/**
 * task_fp_handle_trap() - 在懒 FP 陷入后切换硬件浮点寄存器所有者。
 * @frame: 输入输出参数，当前任务陷入帧；不得为 NULL。
 *
 * 切换前保存旧所有者并将其帧标为 FP off，防止旧任务误用寄存器。
 * Context: 用户态 FP 陷入路径；不休眠；必须串行化 FP 所有者。
 * Return: 成功处理返回 0；当前架构不支持或陷入不匹配返回 -1。
 */
int task_fp_handle_trap(struct trap_frame *frame) {
#ifdef HAL_LAZY_FP
    if (!hal_tf_fp_is_off(frame)) return -1;
    if (fp_owner && fp_owner != current && fp_owner->frame) {
        hal_fp_save(fp_owner->frame);
        hal_tf_fp_set_off(fp_owner->frame);
    }
    hal_fp_restore(frame);
    fp_owner = current;
    hal_tf_fp_set_clean(frame);
    return 0;
#else
    (void)frame;
    return -1;
#endif
}

/* The task selected at trap return need not be the one that entered
 * the kernel. End its CPU interval before a context switch or idle wait. */
static void stop_kernel_clock(struct task *task, uint64_t now) {
    if (!task->kernel_started) return;
    uint64_t elapsed = now - task->kernel_started;
    if (elapsed >= task->sleep_ticks) task->kernel_ticks += elapsed - task->sleep_ticks;
    task->kernel_started = 0;
    task->sleep_ticks = 0;
}

/**
 * task_set_inactive() - 从运行及等待结构移除退出任务。
 * @t: 输入输出参数，生命周期有效的任务。
 * @new_state: 输入参数，仅允许 TASK_ZOMBIE 或 TASK_DEAD。
 * Context: 任务退出路径；不休眠；调用者必须串行化各任务队列。
 */
void task_set_inactive(struct task *t, enum task_state new_state) {
    KASSERT(new_state == TASK_ZOMBIE || new_state == TASK_DEAD);
    if (fp_owner == t) fp_owner = NULL;
    if (t->kernel_started) stop_kernel_clock(t, read_time_ticks());
    rq_dequeue(t);
    KASSERT(!list_linked(&t->rq_node));
    sleep_list_del(t);
    wq_remove(&t->wq_entry);
    if (list_linked(&t->futex_node)) list_del(&t->futex_node);
    itimer_unlink(t);
    t->wait_reason = WAIT_NONE;
    t->sleep_deadline = 0;
    kmemset(t->itimer_deadline, 0, sizeof(t->itimer_deadline));
    t->state = new_state;
    if (t->sem_undo) sem_exit(t);
}

/**
 * task_set_sched_param() - 更新任务策略及优先级并重排就绪队列。
 * @t: 输入输出参数，生命周期有效的任务。
 * @policy: 输入参数，调度策略编号，由上层验证。
 * @prio: 输入参数，实时优先级 1 至 99；其他类使用 0。
 * Context: 调度参数变更路径；不休眠；调用者必须串行化就绪队列。
 */
void task_set_sched_param(struct task *t, uint32_t policy, uint32_t prio) {
    int was_runnable = t->state == TASK_RUNNABLE && !t->stopped;
    if (was_runnable) rq_dequeue(t);
    if (t->sched_policy != policy) t->slice_start = t->user_ticks + t->kernel_ticks;
    t->sched_policy = policy;
    t->sched_priority = prio;
    if (was_runnable) rq_enqueue_tail(t);
    if (current && t->sched_priority > current->sched_priority)
        schedule_requested = 1;
}

/**
 * task_set_itimer() - 安装或撤销任务的周期计时器。
 * @t: 输入输出参数，生命周期有效的任务。
 * @which: 实时、虚拟或统计计时器索引 0..2。
 * @deadline: 输入参数，绝对计时器 ticks；0 表示撤销。
 * @interval: 输入参数，重复间隔，单位为 ticks；0 表示一次性。
 * Context: 计时器配置路径；不休眠；调用者必须串行化计时器位图。
 */
void task_set_itimer(struct task *t, unsigned which, uint64_t deadline, uint64_t interval) {
    t->itimer_deadline[which] = deadline;
    t->itimer_interval[which] = interval;
    if (deadline) {
        itimer_slots[t->slot >> 6] |= 1UL << (t->slot & 63U);
        advance_scheduler_timer(deadline);
    } else if (!(t->itimer_deadline[0] | t->itimer_deadline[1] | t->itimer_deadline[2])) {
        itimer_unlink(t);
    }
}

struct open_file console_in = { .kind = FILE_CONSOLE_IN, .refs = 1 };
struct open_file console_out = { .kind = FILE_CONSOLE_OUT, .refs = 1 };
struct open_file console_err = { .kind = FILE_CONSOLE_OUT, .refs = 1 };
struct list_head active_files_list = LIST_HEAD_INIT(active_files_list);
struct list_head active_sockets_list = LIST_HEAD_INIT(active_sockets_list);
static struct slab_cache fd_table_cache;
static struct slab_cache file_cache;
static struct slab_cache pipe_cache;
static struct slab_cache socket_cache;
static int pools_initialized;
uint16_t next_loop_port = 49152;
struct exec_state prepared_exec;
char exec_strings[64][256];
char syslog_buffer[8192];
char meminfo_buffer[256];
char proc_buffer[32768];
uint8_t signal_frame_buffer[1088] __attribute__((aligned(16)));

/**
 * kernel_fault() - 记录无法恢复的内核陷入并关机。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 */
void kernel_fault(void) {
    uint64_t cause, epc, value;
    hal_trap_fault_state(&cause, &epc, &value);
    log_text("M1 kernel fault cause="); log_hex(cause);
    log_text(" epc="); log_hex(epc);
    log_text(" value="); log_hex(value); log_text("\n");
    shutdown(1);
}

/**
 * pools_reset() - 清理上一测试组遗留对象并复位动态对象池。
 *
 * 已初始化时先释放任务句柄、套接字和打开文件，再重建 slab 链表。
 * Context: 测试组切换的独占路径；不可休眠；调用者须保证没有任务并发访问对象池。
 */
static void pools_reset(void) {
    record_locks_reset();
    if (!pools_initialized) {
        fp_owner = NULL;
        poll_wq_reset();
        slab_init(&fd_table_cache, sizeof(struct fd_table));
        slab_init(&file_cache, sizeof(struct open_file));
        slab_init(&pipe_cache, sizeof(struct pipe_buffer));
        slab_init(&socket_cache, sizeof(struct loop_socket));
        list_init(&active_files_list);
        list_init(&active_sockets_list);
        pools_initialized = 1;
        return;
    }
    /* 释放任何未关闭的残留任务句柄及套接字/管道页帧 */
    fp_owner = NULL;
    poll_wq_reset();
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->fd_table) release_task_handles(t);
    }
    struct loop_socket *s, *stmp;
    list_for_each_entry_safe(s, stmp, &active_sockets_list, active_node) {
        loop_socket_free_raw(s);
    }
    struct open_file *f, *ftmp;
    list_for_each_entry_safe(f, ftmp, &active_files_list, active_node) {
        list_del(&f->active_node);
        slab_free(f);
    }
    slab_reset(&fd_table_cache);
    slab_reset(&file_cache);
    slab_reset(&pipe_cache);
    slab_reset(&socket_cache);
    list_init(&active_files_list);
    list_init(&active_sockets_list);
}

/**
 * fd_table_alloc() - 分配带首个描述符块的表。
 * Context: 任务创建路径；可分配 slab 对象和页帧；
 * 调用者必须串行化文件描述符表引用。
 * Return: 成功返回引用数为 1 的表；内存不足返回 NULL。
 */
struct fd_table *fd_table_alloc(void) {
    struct fd_table *tbl = slab_alloc(&fd_table_cache);
    if (!tbl) return NULL;
    tbl->chunks[0] = frame_alloc();
    if (!tbl->chunks[0]) {
        slab_free(tbl);
        return NULL;
    }
    tbl->refs = 1;
    return tbl;
}

/**
 * fd_table_clone() - 复制描述符槽位并共享打开文件对象。
 * @src: 输入参数，生命周期稳定的源表；不得为 NULL。
 *
 * 每个非空槽位增加打开文件引用，失败时释放已分配的表块。
 * Context: fork 路径；可分配页帧；调用者必须稳定源表及其文件引用。
 * Return: 成功返回引用数为 1 的新表；内存不足返回 NULL。
 */
struct fd_table *fd_table_clone(const struct fd_table *src) {
    struct fd_table *dst = slab_alloc(&fd_table_cache);
    if (!dst) return NULL;
    dst->refs = 1;
    for (unsigned c = 0; c < FD_CHUNKS; c++) {
        if (!src->chunks[c]) continue;
        /* An earlier high-numbered dup can leave an entirely empty page.
         * Do not propagate such pages across fork or unshare. */
        if (c) {
            unsigned k = 0;
            while (k < FD_CHUNK_ENTRIES && !src->chunks[c][k].file) k++;
            if (k == FD_CHUNK_ENTRIES) continue;
        }
        dst->chunks[c] = frame_alloc();
        if (!dst->chunks[c]) {
            fd_table_free(dst);
            return NULL;
        }
    }
    for (unsigned c = 0; c < FD_CHUNKS; c++) {
        if (!dst->chunks[c]) continue;
        kmemcpy(dst->chunks[c], src->chunks[c], HAL_PAGE_SIZE);
        for (unsigned k = 0; k < FD_CHUNK_ENTRIES; k++) {
            if (dst->chunks[c][k].file) file_ref(dst->chunks[c][k].file);
        }
    }
    return dst;
}

/**
 * fd_table_free() - 释放描述符表的存储块。
 * @tbl: 输入输出参数，已分离的描述符表；NULL 无操作。
 *
 * 本函数不关闭槽位中的打开文件；调用者必须先处理其引用。
 * Context: 任务句柄清理路径；可释放页帧；调用者必须保证没有并发访问。
 */
void fd_table_free(struct fd_table *tbl) {
    if (!tbl) return;
    for (unsigned c = 0; c < FD_CHUNKS; c++) {
        if (tbl->chunks[c]) {
            frame_release(tbl->chunks[c]);
            tbl->chunks[c] = NULL;
        }
    }
    slab_free(tbl);
}

/**
 * fd_entry_ensure() - 取得槽位并按需分配其所在的块。
 * @tbl: 输入输出参数，有效描述符表；不得为 NULL。
 * @fd: 输入参数，范围为 0 至 FD_MAX 减 1。
 * Context: 描述符安装路径；可分配页帧；调用者必须串行化表修改。
 * Return: 成功返回表内槽位指针；参数无效或分配失败返回 NULL。
 */
struct fd_entry *fd_entry_ensure(struct fd_table *tbl, int fd) {
    if (!tbl || fd < 0 || fd >= FD_MAX) return NULL;
    unsigned c = (unsigned)fd >> FD_CHUNK_SHIFT;
    if (!tbl->chunks[c]) {
        tbl->chunks[c] = frame_alloc();
        if (!tbl->chunks[c]) return NULL;
    }
    return &tbl->chunks[c][(unsigned)fd & (FD_CHUNK_ENTRIES - 1)];
}

/**
 * fd_alloc_slot() - 查找不小于下限的空描述符槽位。
 * @tbl: 输入输出参数，有效描述符表；不得为 NULL。
 * @min_fd: 输入参数，非负最小描述符。
 * @limit: 输入参数，排他上限，最多 FD_MAX。
 *
 * 仅选择空位；调用者随后必须安装打开文件对象。
 * Context: 描述符分配路径；可分配槽位页；调用者必须串行化表访问。
 * Return: 成功返回非负描述符；坏参数返回 -EBADF，
 * 页分配失败返回 -ENOMEM，表满返回 -EMFILE。
 */
int fd_alloc_slot(struct fd_table *tbl, int min_fd, int limit) {
    if (!tbl || min_fd < 0) return -EBADF;
    if (limit > FD_MAX) limit = FD_MAX;
    for (int fd = min_fd; fd < limit; fd++) {
        unsigned c = (unsigned)fd >> FD_CHUNK_SHIFT;
        if (!tbl->chunks[c]) {
            tbl->chunks[c] = frame_alloc();
            if (!tbl->chunks[c]) return -ENOMEM;
            return fd;
        }
        if (!tbl->chunks[c][(unsigned)fd & (FD_CHUNK_ENTRIES - 1)].file) return fd;
    }
    return -EMFILE;
}

/**
 * file_alloc() - 分配并登记一个打开文件对象。
 * Context: 文件创建或打开路径；可分配 slab 对象；
 * 调用者必须串行化活动文件链表。
 * Return: 成功返回新对象；分配失败返回 NULL。
 */
struct open_file *file_alloc(void) {
    struct open_file *file = slab_alloc(&file_cache);
    if (!file) return NULL;
    list_init(&file->active_node);
    list_add_tail(&file->active_node, &active_files_list);
    return file;
}

/**
 * file_free() - 从活动链表摘除并释放打开文件对象。
 * @file: 输入输出参数，待释放对象；NULL 或静态控制台对象无操作。
 * Context: 最后引用释放路径；调用者必须先释放对象关联资源，
 * 并串行化活动文件链表；可释放内存。
 */
void file_free(struct open_file *file) {
    if (!file || file == &console_in || file == &console_out || file == &console_err) return;
    if (list_linked(&file->active_node)) list_del(&file->active_node);
    slab_free(file);
}

/**
 * pipe_alloc() - 分配带读写等待队列的管道状态。
 * Context: 管道创建路径；可分配 slab 对象；调用者负责后续引用和释放。
 * Return: 成功返回新状态；分配失败返回 NULL。
 */
struct pipe_buffer *pipe_alloc(void) {
    struct pipe_buffer *p = slab_alloc(&pipe_cache);
    if (p) {
        p->pages = p->inline_pages;
        p->pipe_sz = PIPE_DEFAULT_SIZE;
        wq_init(&p->read_wq);
        wq_init(&p->write_wq);
    }
    return p;
}

/**
 * pipe_free() - 释放管道持有的数据页与状态对象。
 * @pipe: 输入输出参数，最后一个引用持有的管道；NULL 无操作。
 * Context: 管道关闭或创建失败路径；可释放页帧；
 * 调用者必须保证没有读写者仍在访问。
 */
void pipe_free(struct pipe_buffer *pipe) {
    if (!pipe) return;
    for (unsigned i = 0; i < pipe->pipe_sz / HAL_PAGE_SIZE; i++) {
        if (pipe->pages[i]) {
            frame_release(pipe->pages[i]);
            pipe->pages[i] = NULL;
        }
    }
    if (pipe->pages != pipe->inline_pages) frame_release(pipe->pages);
    slab_free(pipe);
}

/**
 * loop_socket_alloc() - 分配并登记回环套接字控制块。
 * @type: 输入参数，受支持的流或数据报类型编号。
 * Context: socket 创建或连接路径；可分配内存；
 * 调用者必须串行化活动套接字链表。
 * Return: 成功返回控制块；分配失败返回 NULL。
 */
struct loop_socket *loop_socket_alloc(unsigned type) {
    struct loop_socket *s = slab_alloc(&socket_cache);
    if (!s) return NULL;
    list_init(&s->active_node);
    list_add_tail(&s->active_node, &active_sockets_list);
    s->type = type;
    s->sndbuf = LOOP_SOCK_BUF;
    s->rcvbuf = LOOP_SOCK_BUF;
    s->multicast_loop = 1;
    s->mss = 1460;
    wq_init(&s->wq);
    return s;
}

/**
 * loop_socket_free_raw() - 释放回环套接字的缓冲页和控制块。
 * @s: 输入输出参数，已断开关联的套接字；NULL 无操作。
 *
 * 本函数不通知对端；正常关闭应先由 loop_socket_close() 处理连接。
 * Context: 最后引用释放或整体重置路径；可释放页帧；
 * 调用者必须保证没有并发用户。
 */
void loop_socket_free_raw(struct loop_socket *s) {
    if (!s) return;
    if (list_linked(&s->active_node)) list_del(&s->active_node);
    for (unsigned i = 0; i < LOOP_SOCK_PAGES; i++) {
        if (s->rx_pages[i]) {
            frame_release(s->rx_pages[i]);
            s->rx_pages[i] = NULL;
        }
    }
    if (s->dgram_cork) frame_release(s->dgram_cork);
    for (unsigned i = 0; i < LOOP_UNIX_NAME_PAGES; i++) {
        if (s->unix_sources[i]) frame_release(s->unix_sources[i]);
    }
    if (s->records) {
        frame_release(s->records);
        s->records = NULL;
    }
    for (unsigned i = 0; i < LOOP_UDP_PAGES; i++) {
        if (s->udp_pages[i]) {
            frame_release(s->udp_pages[i]);
            s->udp_pages[i] = NULL;
        }
    }
    slab_free(s);
}

/**
 * user_set_mm() - 为顶层用户程序重建初始任务状态。
 * @mm: 输入输出；已创建并激活的地址空间，不可为 NULL；任务运行期间必须有效。
 *
 * Context: 启动或组驱动上下文；调用者必须串行化任务、页表及共享对象状态。
 * Return: 0 表示会话已就绪，-ENOMEM 表示无法分配初始文件描述符表。
 */
int user_set_mm(struct mm *mm) {
    scheduler_timer_deadline = UINT64_MAX;
    scheduler_quantum = hal_timer_freq() / 100;
    if (!scheduler_quantum) scheduler_quantum = 1;
    reap_orphans_pending = 0;
    pools_reset();
    kmemset(group_usage_pool, 0, sizeof(group_usage_pool));
    rq_init();
    kmemset(&initial_task, 0, sizeof(initial_task));
    kmemset(&init_task, 0, sizeof(init_task));
    init_task.tid = 1;
    init_task.tgid = 1;
    init_task.pgid = 1;
    init_task.sid = 1;
    initial_task.tid = 2;
    initial_task.birth = initial_task.io_group = 2;
    initial_task.parent_tid = init_task.tid;
    initial_task.notify_signal = 17;
    initial_task.tgid = 2;
    initial_task.pgid = 2;
    initial_task.sid = 2;
    initial_task.cpu_affinity = 1UL;
    initial_task.parent_tgid = init_task.tgid;
    initial_task.mm = mm;
    initial_task.nofile_cur = initial_task.nofile_max = FD_MAX;
    initial_task.stack_cur = initial_task.stack_max = 8UL * 1024 * 1024;
    initial_task.cap_eff = initial_task.cap_prm = 0x1ffffffffffUL;
    initial_task.cap_bounding = initial_task.cap_prm;
    initial_task.default_timer_slack_ns = initial_task.timer_slack_ns = 50000;
    initial_task.cap_inh = 0;
    initial_task.dumpable = 1;
    for (unsigned r = 0; r < 16; r++) {
        initial_task.rlimits[r][0] = UINT64_MAX;
        initial_task.rlimits[r][1] = UINT64_MAX;
    }
    initial_task.rlimits[3][0] = initial_task.rlimits[3][1] = initial_task.stack_cur;
    initial_task.rlimits[4][0] = UINT64_MAX; /* RLIMIT_CORE soft=RLIM_INFINITY, hard=RLIM_INFINITY */
    initial_task.rlimits[6][0] = initial_task.rlimits[6][1] = TASK_MAX;
    initial_task.rlimits[7][0] = initial_task.rlimits[7][1] = FD_MAX;
    initial_task.rlimits[8][0] = initial_task.rlimits[8][1] = 64UL * 1024 * 1024;
    /* Unprivileged nice and RT promotions require an explicit allowance.
     * CAP_SYS_NICE bypasses these ceilings. */
    initial_task.rlimits[13][0] = initial_task.rlimits[13][1] = 0; /* RLIMIT_NICE */
    initial_task.rlimits[14][0] = initial_task.rlimits[14][1] = 0; /* RLIMIT_RTPRIO */
    initial_task.user_started = read_time_ticks();
    kmemset(&task_fs_contexts[0], 0, sizeof(task_fs_contexts[0]));
    kmemset(&task_signal_contexts[0], 0, sizeof(task_signal_contexts[0]));
    initial_task.fd_table = fd_table_alloc();
    if (!initial_task.fd_table) return -ENOMEM;
    initial_task.fs = &task_fs_contexts[0];
    initial_task.fs->refs = 1;
    initial_task.fs->umask = 022;
    initial_task.root_prefix = initial_task.fs->root_prefix;
    initial_task.cwd = initial_task.fs->cwd;
    initial_task.signal_ctx = &task_signal_contexts[0];
    initial_task.signal_ctx->refs = 1;
    initial_task.signal_actions = initial_task.signal_ctx->actions;
    initial_task.cwd[0] = '/';
    kmemcpy(initial_task.comm, "user", sizeof("user"));
    fd_entry_get(initial_task.fd_table, 0)->file = &console_in;
    fd_entry_get(initial_task.fd_table, 1)->file = &console_out;
    fd_entry_get(initial_task.fd_table, 2)->file = &console_err;
    console_in.refs = console_out.refs = console_err.refs = 1;
    current = &initial_task;
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *t = task_at(i);
        t->state = TASK_UNUSED;
        t->fd_table = NULL;
        t->mm = NULL;
    }
    task_high_water = 1;
    task_make_runnable(&initial_task, 0);
    shm_reset_all();
    mqueue_reset_all();
    posix_timers_reset_all();
    next_loop_port = 49152;
    next_tid = 3;
    root_exit_status = 0;
    schedule_requested = 0;
    yield_current = 0;
    hal_trap_set_user_handler();
    /* The first user task bypasses schedule_next(). It can fork and
     * keep running without ever making a blocking system call. */
    advance_scheduler_timer(read_time_ticks() + scheduler_quantum);
    return 0;
}

/**
 * user_kernel_stack_top() - 返回顶层任务内核栈的排他上界。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 * Return: 顶层任务内核栈顶地址。
 */
void *user_kernel_stack_top(void) { return task_stacks[0] + TASK_STACK_SIZE; }

/**
 * task_at() - 将任务槽位索引转为静态任务对象地址。
 * @slot: 输入参数，范围为 0 至 TASK_MAX 减 1；0 为顶层任务。
 * Context: 任务表访问路径；不休眠；调用者必须稳定返回对象的生命周期。
 * Return: 对应槽位的任务指针，不增加引用。
 */
struct task *task_at(unsigned slot) {
    return slot ? &child_tasks[slot - 1] : &initial_task;
}

/**
 * fd_limit() - 取得当前任务允许的描述符排他上限。
 * Context: 当前任务的系统调用上下文；不休眠，不获取锁。
 * Return: nofile_cur 与 FD_MAX 中较小者。
 */
int fd_limit(void) {
    return current->nofile_cur < FD_MAX ? (int)current->nofile_cur : FD_MAX;
}

/* O(1) 检查有序 sleep_list 队头并唤醒到期任务，同时检查活跃 itimer_list */
static uint64_t session_deadline_ticks;
static uint64_t session_idle_left;
static uint32_t session_etc_id;
static uint32_t session_modules_id;

/**
 * user_set_deadline_ticks() - 设置当前用户会话的初始截止时刻。
 * @deadline: 输入参数，计时器 ticks；0 表示取消会话期限。
 * 允许额外等待至多一个初始预算。只补偿所有任务都阻塞且实际完成的定时等待。
 * Context: 会话启动路径；不休眠；调用者必须串行化调度计时器状态。
 */
void user_set_deadline_ticks(uint64_t deadline) {
    session_deadline_ticks = deadline;
    uint64_t now = deadline ? read_time_ticks() : 0;
    session_idle_left = deadline > now ? deadline - now : 0;
    if (session_idle_left > UINT64_MAX - deadline) session_idle_left = UINT64_MAX - deadline;
    if (deadline) advance_scheduler_timer(deadline);
}

/* 没有可运行任务时只按全局空闲区间计一次，绝不累加并发任务的休眠。
 * 看门狗本身、无限等待、迟到的中断和用户态自旋都不延长期限。
 * 只更新会话看门狗，不改时钟、系统调用超时或进程记账。 */
static void wait_session_idle(uint64_t deadline) {
    uint64_t start = 0;
    if (session_idle_left && deadline < session_deadline_ticks && !list_empty(&sleep_list)) {
        const struct task *first = list_first_entry(&sleep_list, struct task, sleep_node);
        if (first->sleep_deadline == deadline) start = read_time_ticks();
    }
    hal_timer_wait_until(deadline);
    /* The idle path disarms the hardware before returning. */
    scheduler_timer_deadline = UINT64_MAX;
    if (start && start < deadline && read_time_ticks() >= deadline) {
        uint64_t extra = deadline - start;
        if (extra > session_idle_left) extra = session_idle_left;
        session_idle_left -= extra;
        session_deadline_ticks += extra;
    }
}

/**
 * wake_sleepers() - 处理到期等待和计时器，计算最近的到期时间。
 *
 * 先取有序睡眠队列头，再扫描活动计时器；超时返回值按等待原因
 * 写入目标陷入帧。选定任务后再合并其剩余时间片和等待期限。
 * Context: 调度器串行化路径；可投递信号或唤醒任务；
 * 调用者必须稳定任务表与等待队列。
 * Return: 返回最早未到期绝对 ticks；没有期限时返回 UINT64_MAX。
 */
uint64_t wake_sleepers(void) {
    uint64_t now = read_time_ticks();
    uint64_t earliest = timerfd_tick(now);
#ifdef MALOU_SHELL
    uint64_t tty_next = terminal_tick(now);
    if (tty_next < earliest) earliest = tty_next;
#endif
    uint64_t sock_next = loop_socket_tick(now);
    if (sock_next < earliest) earliest = sock_next;
    while (!list_empty(&sleep_list)) {
        struct task *task = list_first_entry(&sleep_list, struct task, sleep_node);
        if (now < task->sleep_deadline) {
            if (task->sleep_deadline < earliest) earliest = task->sleep_deadline;
            break;
        }
        task->sleep_ticks += now - task->sleep_started;
        enum wait_reason reason = task->wait_reason;
        task_wake(task);
        if (reason == WAIT_SYSV_SEM) {
            hal_tf_set_ret(task->frame, (uint64_t)-EAGAIN);
        } else if (reason == WAIT_MQUEUE) {
            hal_tf_advance_syscall_pc(task->frame);
            hal_tf_set_ret(task->frame, (uint64_t)-ETIMEDOUT);
        } else if (reason == WAIT_SOCK) {
            hal_tf_advance_syscall_pc(task->frame);
            hal_tf_set_ret(task->frame, (uint64_t)-EAGAIN); /* SO_RCVTIMEO 超时返回 -EAGAIN */
        } else {
            if (reason == WAIT_SELECT) {
                size_t bytes = (size_t)((task->wait.select.nfds + 63) / 64) * 8;
                if (bytes > 128) bytes = 128;
                uint8_t zero[128];
                kmemset(zero, 0, bytes);
                if (bytes) {
                    if (task->wait.select.r) (void)copy_mm_out(task->mm, task->wait.select.r, zero, bytes);
                    if (task->wait.select.w) (void)copy_mm_out(task->mm, task->wait.select.w, zero, bytes);
                    if (task->wait.select.e) (void)copy_mm_out(task->mm, task->wait.select.e, zero, bytes);
                }
            }
            hal_tf_set_ret(task->frame, reason == WAIT_FUTEX ? (uint64_t)-ETIMEDOUT :
                           reason == WAIT_SIGNAL ? (uint64_t)-EAGAIN : 0);
        }
    }
    static const unsigned timer_signal[3] = {14, 26, 27};
    for (unsigned base = 0; base < task_high_water; base += 64) {
        uint64_t slots = itimer_slots[base >> 6];
        while (slots) {
            unsigned slot = base + (unsigned)__builtin_ctzll(slots);
            slots &= slots - 1;
            struct task *t = task_at(slot);
            if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE) continue;
            for (unsigned k = 0; k < 3; ++k) {
                uint64_t dl = t->itimer_deadline[k];
                if (!dl) continue;
                if (now >= dl) {
                    uint64_t iv = t->itimer_interval[k];
                    dl = t->itimer_deadline[k] = iv ? now + iv : 0;
                    deliver_process_signal(t, (int)timer_signal[k]);
                    if (t->state == TASK_UNUSED || t->state >= TASK_ZOMBIE) break;
                }
                if (dl && dl < earliest) earliest = dl;
            }
            if (!(t->itimer_deadline[0] | t->itimer_deadline[1] | t->itimer_deadline[2]))
                itimer_unlink(t);
        }
    }
    posix_timers_tick(now, &earliest);
    if (session_deadline_ticks) {
        if (now >= session_deadline_ticks) {
            root_exit_status = 124;
            if (initial_task.state < TASK_ZOMBIE) task_set_inactive(&initial_task, TASK_DEAD);
            schedule_requested = 1;
        } else if (session_deadline_ticks < earliest) {
            earliest = session_deadline_ticks;
        }
    }
    if (scheduler_timer_deadline <= now) scheduler_timer_deadline = UINT64_MAX;
    return earliest;
}

/**
 * release_task_mm() - 回收任务槽位及最后一个地址空间引用。
 * @task: 输入输出参数，已退出且生命周期有效的任务。
 *
 * 先从所有调度和等待索引摘除；只有无其他任务使用该 mm 时才销毁。
 * Context: 调度器退出回收路径；可释放页帧；不得在该 mm 激活且仍被使用时调用。
 */
void release_task_mm(struct task *task) {
    struct mm *mm = task->mm;
    if (task->usage) {
        struct resource_usage *r = &task->usage->retired;
        r->user += task->user_ticks;
        r->system += task->kernel_ticks;
        uint64_t peak = mm ? mm->peak_resident_pages * (HAL_PAGE_SIZE >> 10) : 0;
        if (peak > r->peak_kib) r->peak_kib = peak;
        --task->usage->refs;
        task->usage = NULL;
    }
    rq_dequeue(task);
    sleep_list_del(task);
    if (list_linked(&task->futex_node)) list_del(&task->futex_node);
    itimer_unlink(task);
    pid_hash_del(task);
    task->state = TASK_UNUSED;
    if (!mm || mm == initial_task.mm) return;
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *other = task_at(i);
        if (other->state != TASK_UNUSED && other->mm == mm) return;
    }
    mm_destroy(mm);
}

/**
 * task_reparent_on_exit() - 将退出进程留下的子进程转交 init 任务。
 * @exiting: 输入输出参数，正在退出的任务；不得为 NULL。
 *
 * 等到线程组没有活动成员才迁移子进程；无父任务回收的僵尸会
 * 标为 DEAD，实际地址空间由调度器在切换页表后释放。
 * Context: 退出路径；不休眠；调用者必须串行化任务表与父子关系。
 */
void task_reparent_on_exit(struct task *exiting) {
    if (!exiting->slot) return;
    if (exiting->state == TASK_ZOMBIE && exiting->parent_tgid == init_task.tgid) {
        task_set_inactive(exiting, TASK_DEAD);
        reap_orphans_pending = 1;
    }

    struct task *leader = proc_task(exiting->tgid);
    if (leader && leader->state < TASK_ZOMBIE) return;
    /* 只有线程组最后一个活动成员退出后，才改变子进程的父进程。 */
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *task = task_at(i);
        if (task->state != TASK_UNUSED && task->state < TASK_ZOMBIE &&
            task->tgid == exiting->tgid) return;
    }
    posix_timers_forget(exiting->tgid);
    /* Reparent to the nearest living subreaper, falling back to init. */
    struct task *reaper = &init_task;
    uint32_t ancestor = exiting->parent_tgid;
    for (unsigned n = 0; n < task_high_water && ancestor > 1; ++n) {
        struct task *candidate = proc_task(ancestor);
        if (!candidate) break;
        if (candidate->child_subreaper && candidate->state < TASK_ZOMBIE) {
            reaper = candidate;
            break;
        }
        ancestor = candidate->parent_tgid;
    }
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *child = task_at(i);
        if (child->state == TASK_UNUSED || child->is_thread ||
            child->parent_tgid != exiting->tgid) continue;
        child->parent_tgid = reaper->tgid;
        child->parent_tid = reaper->tid;
        child->notify_signal = 17;
        if (child->state != TASK_ZOMBIE) continue;
        if (reaper != &init_task && reaper->signal_actions[16][0] != 1 &&
            !(reaper->signal_actions[16][1] & 2U)) {
            (void)deliver_signal_info(reaper, 17, (struct pending_siginfo){
                .pid = child->tid, .uid = child->uid,
                .code = child->exit_signal ? (child->exit_signal & 0x80U ? 3 : 2) : 1
            });
            continue;
        }
        task_set_inactive(child, TASK_DEAD);
        reap_orphans_pending = 1;
    }
}

/**
 * schedule_next() - 选择实时或普通就绪任务并切换地址空间。
 *
 * 实时队列按优先级位图选取；连续服务过多时给普通队列机会。
 * 无可运行任务但有期限时等待计时器，顶层任务退出后结束会话。
 * Context: 用户陷入返回路径；可能等待计时器；调用者必须串行化
 * 任务队列、地址空间和页表状态，不得持有禁止等待的锁。
 * Return: 下一可运行任务的陷入帧；顶层任务退出时不返回。
 */
struct trap_frame *schedule_next(void) {
    struct task *previous = current;
    if (previous->kernel_started) stop_kernel_clock(previous, read_time_ticks());
    if (previous->state != TASK_UNUSED && previous->state < TASK_ZOMBIE &&
        previous->rlimits[0][0] != UINT64_MAX) enforce_cpu_limit(previous);
    if (initial_task.state >= TASK_ZOMBIE) {
    exit_session:
        /* 顶层测试脚本/进程（slot 0）已退出或看门狗超时：清理全部残留任务并结束本组执行 */
        hal_pt_deactivate();
        if (initial_task.fd_table) release_task_handles(&initial_task);
        for (unsigned i = 1; i < task_high_water; i++) {
            struct task *task = task_at(i);
            if (task->state == TASK_UNUSED) continue;
            if (task->state < TASK_ZOMBIE) release_task_handles(task);
            release_task_mm(task);
        }
        if (session_etc_id) {
            struct vfs_mount *m = vfs_find_mount("/etc", NULL, 0);
            if (m && m->id == session_etc_id) (void)vfs_umount("/etc", 0);
            session_etc_id = 0;
        }
        if (session_modules_id) {
            struct vfs_mount *m = vfs_find_mount("/lib/modules", NULL, 0);
            if (m && m->id == session_modules_id) (void)vfs_umount("/lib/modules", 0);
            session_modules_id = 0;
        }
        hal_leave_user(root_exit_status);
    }
    /* A high-resolution sleeper or an unrelated timeout must not push a
     * preempted task to the back of its queue. Account only its own running
     * time, so repeated short preemptions still exhaust the same slice. */
    uint64_t consumed = previous->user_ticks + previous->kernel_ticks;
    if (yield_current || (previous->sched_policy != 1 &&
                          consumed - previous->slice_start >= scheduler_quantum)) {
        previous->slice_start = consumed;
        if (previous->state == TASK_RUNNABLE && !previous->stopped) {
            rq_dequeue(previous);
            rq_enqueue_tail(previous);
        }
    }
    yield_current = 0;
    for (;;) {
        uint64_t deadline = wake_sleepers();
        if (initial_task.state >= TASK_ZOMBIE) goto exit_session;
        int top_rt = rq_highest_rt();
        int has_other = !list_empty(&rq.other_queue);
        struct task *best = NULL;
        if (top_rt && (!has_other || rq.rt_consecutive < 64)) {
            best = list_first_entry(&rq.rt_queues[top_rt], struct task, rq_node);
            rq.rt_consecutive++;
        } else if (has_other) {
            best = list_first_entry(&rq.other_queue, struct task, rq_node);
            rq.rt_consecutive = 0;
        } else if (top_rt) {
            best = list_first_entry(&rq.rt_queues[top_rt], struct task, rq_node);
            rq.rt_consecutive = 0;
        }
        if (best) {
            KASSERT(best->state == TASK_RUNNABLE);
            uint64_t slice = scheduler_quantum;
            if (best->sched_policy != 1) {
                uint64_t used = best->user_ticks + best->kernel_ticks - best->slice_start;
                if (used < slice) slice -= used;
            }
            uint64_t now = read_time_ticks();
            uint64_t next = now > UINT64_MAX - slice ? UINT64_MAX : now + slice;
            advance_scheduler_timer(deadline < next ? deadline : next);
            current = best;
            mm_activate(current->mm);
            if (previous != current && previous->state == TASK_DEAD) release_task_mm(previous);
            if (reap_orphans_pending) {
                reap_orphans_pending = 0;
                for (unsigned i = 1; i < task_high_water; i++) {
                    struct task *task = task_at(i);
                    if (task->state == TASK_DEAD) release_task_mm(task);
                }
            }
            /* Drain pending fatal group exits iteratively. Do not recurse
             * through prepare_user_return() when many victims are queued. */
            if (current->usage->fatal_status) {
                unsigned status = current->usage->fatal_status;
                current->kernel_started = read_time_ticks();
                current->sleep_ticks = 0;
                finish_task_group(current, 128 + (status & 0x7fU), status);
                previous = current;
                continue;
            }
#ifdef HAL_LAZY_FP
            if (current != fp_owner && current->frame) hal_tf_fp_set_off(current->frame);
#endif
            schedule_requested = 0;
            return prepare_user_return(current->frame);
        }
        if (deadline != UINT64_MAX) {
            wait_session_idle(deadline);
            continue;
        }
        break;
    }
    hal_pt_deactivate();
    for (unsigned i = 1; i < task_high_water; i++) {
        struct task *task = task_at(i);
        if (task->state != TASK_UNUSED) release_task_mm(task);
    }
    hal_leave_user(root_exit_status);
}

/**
 * copy_mm_out() - 按页验证并向指定地址空间写入用户缓冲。
 * @mm: 输入输出；目标任务的有效地址空间，不可为 NULL。
 * @address: 输入只读；目标用户地址，单位为字节。
 * @src: 输入只读；至少包含 @count 字节，不可为 NULL。
 * @count: 输入只读；复制长度，单位为字节。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 * Return: 成功返回 0；用户地址或缺页处理失败返回负值。
 */
int copy_mm_out(struct mm *mm, uint64_t address, const void *src, size_t count) {
    if (address + count < address) return -14;
    const uint8_t *in = src;
    while (count) {
        uint8_t *dst = mm_user_access(mm, address, MM_WRITE);
        if (!dst) return -14;
        size_t n = HAL_PAGE_SIZE - (size_t)(address & (HAL_PAGE_SIZE - 1));
        if (n > count) n = count;
        kmemcpy(dst, in, n);
        address += n; in += n; count -= n;
    }
    return 0;
}

#ifdef HAL_USER_COPY_FAST
/**
 * supervisor_trap_handle() - 处理快速用户拷贝中的可恢复页故障。
 * @scause: 输入参数，硬件异常原因码。
 * @sepc: 输入参数，故障指令地址。
 * @stval: 输入参数，故障用户虚拟地址。
 * @sepc_out: 输出参数，失败时写入异常表修复地址；不得为 NULL。
 *
 * 对用户页先尝试缺页处理；无法修复时跳到异常表位置返回错误。
 * Context: 内核陷入路径；可能分配页帧；调用者必须保证当前页表有效。
 * Return: 已处理返回 1；异常表无匹配项返回 0。
 */
int supervisor_trap_handle(uint64_t scause, uint64_t sepc, uint64_t stval, uint64_t *sepc_out) {
    uint64_t fixup = hal_ex_table_find(sepc);
    if (!fixup) return 0;
    if ((scause == 13 || scause == 15) && stval < HAL_USER_TOP && current && current->mm) {
        uint64_t access = (scause == 15) ? MM_WRITE : MM_READ;
        if (!mm_fault(current->mm, stval, access)) return 1;
    }
    *sepc_out = fixup;
    return 1;
}

/**
 * user_range_sum_safe() - 检查地址是否适合直接用户态拷贝。
 * @address: 输入参数，用户虚拟起始地址。
 * @count: 输入参数，复制字节数。
 *
 * 要求当前 SATP 指向任务页表，并排除与保留映射重叠的范围。
 * Context: 当前任务的内核态拷贝路径；不休眠，不获取锁。
 * Return: 满足快速路径条件返回 1，否则返回 0。
 */
static inline int user_range_sum_safe(uint64_t address, size_t count) {
    if (!current || !current->mm || !current->mm->pt.root) return 0;
    uint64_t satp;
    __asm__ volatile("csrr %0, satp" : "=r"(satp));
    if (((satp & 0xfffffffffffUL) << HAL_PAGE_SHIFT) != (uintptr_t)current->mm->pt.root)
        return 0;
    if (address >= HAL_USER_TOP || count > HAL_USER_TOP - address) return 0;
    uint64_t end = address + count;
    if (address < 0x0c400000UL && end > 0x0c000000UL) return 0;
    if (address < 0x10200000UL && end > 0x10000000UL) return 0;
    if (address < 0xc0000000UL && end > 0x80000000UL) return 0;
    return 1;
}
#endif

/**
 * copy_user_out() - 向当前任务的用户缓冲区复制数据。
 * @address: 输出参数，目标用户虚拟地址，单位为字节。
 * @src: 输入参数，至少包含 @count 字节；非零长度时不得为 NULL。
 * @count: 输入参数，复制字节数。
 *
 * 快速路径条件不满足时回退到逐页授权及缺页处理。
 * Context: 系统调用或陷入路径；可能分配缺页；调用者必须稳定当前 mm。
 * Return: 成功返回 0；无效用户地址返回 -EFAULT。
 */
int copy_user_out(uint64_t address, const void *src, size_t count) {
    if (!count) return 0;
#ifdef HAL_USER_COPY_FAST
    if (user_range_sum_safe(address, count))
        return hal_copy_user_raw((void *)(uintptr_t)address, src, count);
#endif
    return copy_mm_out(current->mm, address, src, count);
}

/**
 * copy_mm_in() - 按页验证并读取指定地址空间的用户缓冲。
 * @mm: 输入输出；来源任务的有效地址空间，不可为 NULL。
 * @dst: 输出；至少容纳 @count 字节，不可为 NULL。
 * @address: 输入只读；来源用户地址，单位为字节。
 * @count: 输入只读；复制长度，单位为字节。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 * Return: 成功返回 0；无效用户地址返回负值。
 */
int copy_mm_in(struct mm *mm, void *dst, uint64_t address, size_t count) {
    if (address + count < address) return -14;
    uint8_t *out = dst;
    while (count) {
        const uint8_t *src = mm_user_access(mm, address, MM_READ);
        if (!src) return -14;
        size_t n = HAL_PAGE_SIZE - (size_t)(address & (HAL_PAGE_SIZE - 1));
        if (n > count) n = count;
        kmemcpy(out, src, n);
        address += n; out += n; count -= n;
    }
    return 0;
}
/**
 * copy_user_in() - 从当前任务的用户缓冲区复制数据。
 * @dst: 输出；至少容纳 @count 字节，不可为 NULL。
 * @address: 输入只读；来源用户地址，单位为字节。
 * @count: 输入只读；复制长度，单位为字节。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 * Return: 成功返回 0；无效用户地址返回负值。
 */
int copy_user_in(void *dst, uint64_t address, size_t count) {
    if (!count) return 0;
#ifdef HAL_USER_COPY_FAST
    if (user_range_sum_safe(address, count))
        return hal_copy_user_raw(dst, (const void *)(uintptr_t)address, count);
#endif
    return copy_mm_in(current->mm, dst, address, count);
}

/**
 * read_time_ticks() - 读取硬件单调计时器。
 * Context: 计时与调度路径；不休眠，不获取锁。
 * Return: 当前计时器 ticks，频率由 hal_timer_freq() 给出。
 */
uint64_t read_time_ticks(void) {
    return hal_timer_ticks();
}

/**
 * task_enter_kernel() - 开始记录当前任务的内核态运行时间。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 */
void task_enter_kernel(void) {
    uint64_t now = read_time_ticks();
    current->user_ticks += now - current->user_started;
    current->kernel_started = now;
    current->sleep_ticks = 0;
}

/**
 * task_leave_kernel() - 结束当前任务的内核态运行时间。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 */
void task_leave_kernel(void) {
    uint64_t now = read_time_ticks();
    stop_kernel_clock(current, now);
    current->user_started = now;
}


/**
 * user_set_root() - 设置当前任务的路径解析根前缀。
 * @root: 输入参数，NUL 结尾物理路径；不得为 NULL，长度须适合固定缓冲区。
 * Context: 当前任务的启动或文件系统配置路径；不休眠；
 * 调用者必须串行化共享 fs_context 修改。
 */
void user_set_root(const char *root) {
    size_t len = kstrlen(root);
    if (len >= sizeof(current->fs->root_prefix)) shutdown(1);
    kmemcpy(current->root_prefix, root, len + 1);
    session_etc_id = fs_prepare_etc(root);
    session_modules_id = fs_prepare_modules(root);
}

/**
 * user_set_cwd() - 设置顶层任务当前工作目录。
 * @cwd: 输入只读；NUL 结尾的逻辑目录路径，不可为 NULL；内容复制到任务上下文。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 */
void user_set_cwd(const char *cwd) {
    size_t len = kstrlen(cwd);
    if (!len || cwd[0] != '/' || len >= sizeof(current->fs->cwd)) shutdown(1);
    kmemcpy(current->cwd, cwd, len + 1);
}
/**
 * user_set_comm() - 设置当前任务的短名称。
 * @name: 输入只读；NUL 结尾名称，不可为 NULL；内容截断复制到任务。
 *
 * Context: 系统调用或用户陷入处理上下文；不可休眠；调用者必须串行化任务、页表及共享对象状态。
 */
void user_set_comm(const char *name) {
    const char *base = name;
    for (const char *p = name; *p; p++) if (*p == '/') base = p + 1;
    size_t length = kstrlen(base);
    if (length >= sizeof(current->comm)) length = sizeof(current->comm) - 1;
    kmemcpy(current->comm, base, length);
    current->comm[length] = 0;
    size_t plen = kstrlen(name);
    if (name[0] == '/' && plen < sizeof(current->exe_path)) {
        kmemcpy(current->exe_path, name, plen + 1);
    } else if (plen + 1 < sizeof(current->exe_path)) {
        current->exe_path[0] = '/';
        kmemcpy(current->exe_path + 1, name, plen + 1);
    }
}

/**
 * copy_user_string() - 从当前用户地址复制 NUL 结尾字符串。
 * @address: 输入参数，用户虚拟地址；不得为 NULL。
 * @out: 输出参数，容量至少为 @capacity 的内核缓冲区。
 * @capacity: 输入参数，含终止 NUL 的最大字节数，必须非零。
 *
 * 快速拷贝不可用时逐字节验证地址，遇到 NUL 即停止。
 * Context: 系统调用路径；缺页时可能分配页帧；调用者必须稳定当前 mm。
 * Return: 成功返回 0；地址无效返回 -EFAULT，容量不足返回 -ENAMETOOLONG。
 */
int copy_user_string(uint64_t address, char *out, size_t capacity) {
    if (!capacity) return -ENAMETOOLONG;
#ifdef HAL_USER_COPY_FAST
    if (user_range_sum_safe(address, capacity))
        return hal_strncpy_from_user_raw(out, (const char *)(uintptr_t)address, capacity);
#endif
    for (size_t i = 0; i < capacity; i++) {
        const char *p = mm_user_access(current->mm, address + i, MM_READ);
        if (!p) return -EFAULT;
        out[i] = *p;
        if (!out[i]) return 0;
    }
    return -ENAMETOOLONG;
}

/**
 * proc_task() - 按线程 ID 在哈希桶中查找任务。
 * @pid: 输入参数，线程 ID。
 * Context: 任务表查询路径；不休眠；调用者必须稳定任务哈希表。
 * Return: 找到返回任务指针；不存在返回 NULL。返回指针不增加引用。
 */
struct task *proc_task(uint32_t pid) {
    struct task *t;
    list_for_each_entry(t, &pid_hash[pid & 63U], pid_node) {
        if (t->state != TASK_UNUSED && t->tid == pid) return t;
    }
    return 0;
}

/* 按 pid O(1) 哈希查找活跃任务（pid==0 返回 current，支持线程 tid 与进程 tgid） */
/**
 * find_sched_task() - 查找可调度的指定任务。
 * @pid: 输入参数，非负任务 ID；0 表示 current。
 * Context: 调度参数系统调用路径；不休眠；调用者必须稳定任务哈希表。
 * Return: 找到返回任务指针，不增加引用；无效或已退出返回 NULL。
 */
struct task *find_sched_task(int pid) {
    if (pid < 0) return 0;
    if (!pid) return current;
    struct task *t = proc_task((uint32_t)pid);
    return (t && t->state < TASK_ZOMBIE) ? t : 0;
}

/**
 * user_trap() - 分发用户陷入并选择返回用户态的任务帧。
 * @frame: 输入输出参数，当前任务陷入帧；不得为 NULL。
 *
 * 分发后根据调度请求或退出状态选择下一任务，再处理待投递信号。
 * Context: 用户陷入入口；可执行系统调用、缺页和调度；
 * 调用者必须保证 current 与陷入帧对应。
 * Return: 返回当前或下一任务用于恢复的陷入帧。
 */
struct trap_frame *user_trap(struct trap_frame *frame) {
    current->frame = frame;
    dispatch_trap(frame);
    if (schedule_requested || current->state != TASK_RUNNABLE) return schedule_next();
    return prepare_user_return(frame);
}

