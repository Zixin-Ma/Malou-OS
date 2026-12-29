/*
 * xv6 风格函数指针系统调用分发表与陷入分发入口（table.c）。
 * 所属子系统：kernel/syscall。
 * 对外接口：dispatch_trap()。
 * 设计说明：使用 C99 指定初始化器构建 O(1) 稀疏函数指针表 syscall_table[SYS_TABLE_SIZE]，
 * 彻底取代串联 if-else 链；对修改/恢复完整寄存器帧的特殊入口（exit/exit_group/rt_sigreturn）
 * 保持不覆盖返回值寄存器 a0 的原有语义。
 */
#include "syscall_internal.h"

/**
 * ARG() - 读取陷入帧中的一个系统调用 ABI 参数。
 * @f: 输入参数，当前任务陷入帧；不得为 NULL。
 * @n: 输入参数，参数序号，范围 0 至 5。
 * Context: 系统调用分发路径；不休眠，不获取锁。
 * Return: 原始 64 位参数值；有符号窄参数由包装函数显式转换。
 */
#define ARG(f, n) hal_tf_syscall_arg((f), (n))

/* ---- 文件系统与 I/O 适配入口 ---- */
static int64_t wrap_setxattr(struct trap_frame *f) { return sys_setxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), (int32_t)ARG(f, 4), 1); }
static int64_t wrap_lsetxattr(struct trap_frame *f) { return sys_setxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), (int32_t)ARG(f, 4), 0); }
static int64_t wrap_fsetxattr(struct trap_frame *f) { return sys_fsetxattr((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), (int32_t)ARG(f, 4)); }
static int64_t wrap_getxattr(struct trap_frame *f) { return sys_getxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), 1); }
static int64_t wrap_lgetxattr(struct trap_frame *f) { return sys_getxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), 0); }
static int64_t wrap_fgetxattr(struct trap_frame *f) { return sys_fgetxattr((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_listxattr(struct trap_frame *f) { return sys_listxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), 1); }
static int64_t wrap_llistxattr(struct trap_frame *f) { return sys_listxattr(ARG(f, 0), ARG(f, 1), ARG(f, 2), 0); }
static int64_t wrap_flistxattr(struct trap_frame *f) { return sys_flistxattr((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_removexattr(struct trap_frame *f) { return sys_removexattr(ARG(f, 0), ARG(f, 1), 1); }
static int64_t wrap_lremovexattr(struct trap_frame *f) { return sys_removexattr(ARG(f, 0), ARG(f, 1), 0); }
static int64_t wrap_fremovexattr(struct trap_frame *f) { return sys_fremovexattr((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_chroot(struct trap_frame *f) { return sys_chroot(ARG(f, 0)); }
static int64_t wrap_vmsplice(struct trap_frame *f) { return sys_vmsplice((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_reboot(struct trap_frame *f) { return sys_reboot((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_ptrace(struct trap_frame *f) { return sys_ptrace((int64_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_openat2(struct trap_frame *f) { return sys_openat2((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_splice(struct trap_frame *f) { return sys_splice((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), ARG(f, 4), (unsigned)ARG(f, 5)); }
static int64_t wrap_tee(struct trap_frame *f) { return sys_tee((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_timerfd_create(struct trap_frame *f) { return sys_timerfd_create((int32_t)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_timerfd_settime(struct trap_frame *f) { return sys_timerfd_settime((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_timerfd_gettime(struct trap_frame *f) { return sys_timerfd_gettime((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_capget(struct trap_frame *f) { return sys_capget(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_capset(struct trap_frame *f) { return sys_capset(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_mremap(struct trap_frame *f) { return sys_mremap(ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_mincore(struct trap_frame *f) { return sys_mincore(ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_getcwd(struct trap_frame *f) { return sys_getcwd(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_eventfd2(struct trap_frame *f) { return sys_eventfd2((uint32_t)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_epoll_create1(struct trap_frame *f) { return sys_epoll_create1((unsigned)ARG(f, 0)); }
static int64_t wrap_epoll_ctl(struct trap_frame *f) { return sys_epoll_ctl((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_epoll_pwait(struct trap_frame *f) { return sys_epoll_pwait((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int32_t)ARG(f, 3), ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_dup(struct trap_frame *f) { return sys_dup((int32_t)ARG(f, 0)); }
static int64_t wrap_dup3(struct trap_frame *f) { return sys_dup3((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (uint32_t)ARG(f, 2)); }
static int64_t wrap_fcntl(struct trap_frame *f) { return sys_fcntl((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_ioctl(struct trap_frame *f) { return sys_ioctl((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_flock(struct trap_frame *f) { return sys_flock((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_mknodat(struct trap_frame *f) { return sys_mknodat((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_mkdirat(struct trap_frame *f) { return sys_mkdirat((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2)); }
static int64_t wrap_unlinkat(struct trap_frame *f) { return sys_unlinkat((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2)); }
static int64_t wrap_symlinkat(struct trap_frame *f) { return sys_symlinkat(ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_linkat(struct trap_frame *f) { return sys_linkat((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_renameat(struct trap_frame *f) { return sys_renameat((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), 0); }
static int64_t wrap_renameat2(struct trap_frame *f) { return sys_renameat((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_umount2(struct trap_frame *f) { return sys_umount2(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_mount(struct trap_frame *f) { return sys_mount(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_statfs(struct trap_frame *f) { return sys_statfs(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_fstatfs(struct trap_frame *f) { return sys_fstatfs((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_truncate(struct trap_frame *f) { return sys_truncate(ARG(f, 0), (int64_t)ARG(f, 1)); }
static int64_t wrap_fallocate(struct trap_frame *f) { return sys_fallocate((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int64_t)ARG(f, 2), (int64_t)ARG(f, 3)); }
static int64_t wrap_faccessat(struct trap_frame *f) { return sys_faccessat((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_faccessat2(struct trap_frame *f) { return sys_faccessat2((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int32_t)ARG(f, 3)); }
static int64_t wrap_close_range(struct trap_frame *f) { return sys_close_range((unsigned)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_name_to_handle_at(struct trap_frame *f) { return sys_name_to_handle_at((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_open_by_handle_at(struct trap_frame *f) { return sys_open_by_handle_at((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_io_uring_setup(struct trap_frame *f) { return sys_io_uring_setup((unsigned)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_io_uring_enter(struct trap_frame *f) { return sys_io_uring_enter((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_io_uring_register(struct trap_frame *f) { return sys_io_uring_register((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_pidfd_getfd(struct trap_frame *f) { return sys_pidfd_getfd((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_pidfd_open(struct trap_frame *f) { return sys_pidfd_open((int32_t)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_pidfd_send_signal(struct trap_frame *f) { return sys_pidfd_send_signal((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_sigaltstack(struct trap_frame *f) { return sys_sigaltstack(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_sched_setattr(struct trap_frame *f) { return sys_sched_setattr((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_sched_getattr(struct trap_frame *f) { return sys_sched_getattr((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_timer_create(struct trap_frame *f) { return sys_timer_create((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_timer_gettime(struct trap_frame *f) { return sys_timer_gettime((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_timer_getoverrun(struct trap_frame *f) { return sys_timer_getoverrun((int32_t)ARG(f, 0)); }
static int64_t wrap_timer_settime(struct trap_frame *f) { return sys_timer_settime((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_timer_delete(struct trap_frame *f) { return sys_timer_delete((int32_t)ARG(f, 0)); }
static int64_t wrap_getcpu(struct trap_frame *f) { return sys_getcpu(ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_chdir(struct trap_frame *f) { return sys_chdir(ARG(f, 0)); }
static int64_t wrap_fchdir(struct trap_frame *f) { return sys_fchdir((int32_t)ARG(f, 0)); }
static int64_t wrap_fchmod(struct trap_frame *f) { return sys_fchmod((int32_t)ARG(f, 0), (uint32_t)ARG(f, 1)); }
static int64_t wrap_fchmodat(struct trap_frame *f) { return sys_fchmodat((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_fchownat(struct trap_frame *f) { return sys_fchownat((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2), (uint32_t)ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_fchown(struct trap_frame *f) { return sys_fchown((int32_t)ARG(f, 0), (uint32_t)ARG(f, 1), (uint32_t)ARG(f, 2)); }
static int64_t wrap_openat(struct trap_frame *f) { return sys_openat((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2), (uint32_t)ARG(f, 3)); }
static int64_t wrap_mount_setattr(struct trap_frame *f) { return sys_mount_setattr((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_open_tree(struct trap_frame *f) { return sys_open_tree((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_unshare(struct trap_frame *f) { return sys_unshare((unsigned)ARG(f, 0)); }
static int64_t wrap_setns(struct trap_frame *f) { return sys_setns((int32_t)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_fanotify_init(struct trap_frame *f) { return sys_fanotify_init((unsigned)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_fanotify_mark(struct trap_frame *f) { return sys_fanotify_mark((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), ARG(f, 2), (int32_t)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_perf_event_open(struct trap_frame *f) { return sys_perf_event_open(ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2), (int32_t)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_userfaultfd(struct trap_frame *f) { return sys_userfaultfd((unsigned)ARG(f, 0)); }
static int64_t wrap_bpf(struct trap_frame *f) { return sys_bpf((unsigned)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_move_mount(struct trap_frame *f) { return sys_move_mount((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_fsopen(struct trap_frame *f) { return sys_fsopen(ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_fsconfig(struct trap_frame *f) { return sys_fsconfig((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), ARG(f, 2), ARG(f, 3), (int32_t)ARG(f, 4)); }
static int64_t wrap_fsmount(struct trap_frame *f) { return sys_fsmount((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_fspick(struct trap_frame *f) { return sys_fspick((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_close(struct trap_frame *f) { return sys_close((int32_t)ARG(f, 0)); }
static int64_t wrap_pipe2(struct trap_frame *f) { return sys_pipe2(ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_getdents64(struct trap_frame *f) { return sys_getdents64((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_lseek(struct trap_frame *f) { return sys_lseek((int32_t)ARG(f, 0), (int64_t)ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_read(struct trap_frame *f) { return sys_read((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_write(struct trap_frame *f) { return sys_write((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_readv(struct trap_frame *f) { return sys_iov((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), 0); }
static int64_t wrap_writev(struct trap_frame *f) { return sys_iov((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), 1); }
static int64_t wrap_pread64(struct trap_frame *f) { return sys_pread((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (int64_t)ARG(f, 3)); }
static int64_t wrap_pwrite64(struct trap_frame *f) { return sys_pwrite((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (int64_t)ARG(f, 3)); }
static int64_t wrap_preadv(struct trap_frame *f) { return sys_preadv_pwritev((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int64_t)ARG(f, 3), 0); }
static int64_t wrap_pwritev(struct trap_frame *f) { return sys_preadv_pwritev((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int64_t)ARG(f, 3), 1); }
static int64_t wrap_preadv2(struct trap_frame *f) { return sys_preadv2_pwritev2((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int64_t)ARG(f, 3), (unsigned)ARG(f, 5), 0); }
static int64_t wrap_pwritev2(struct trap_frame *f) { return sys_preadv2_pwritev2((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), (int64_t)ARG(f, 3), (unsigned)ARG(f, 5), 1); }
static int64_t wrap_epoll_pwait2(struct trap_frame *f) { return sys_epoll_pwait2((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_inotify_init1(struct trap_frame *f) { return sys_inotify_init1((unsigned)ARG(f, 0)); }
static int64_t wrap_inotify_add_watch(struct trap_frame *f) { return sys_inotify_add_watch((int32_t)ARG(f, 0), ARG(f, 1), (uint32_t)ARG(f, 2)); }
static int64_t wrap_inotify_rm_watch(struct trap_frame *f) { return sys_inotify_rm_watch((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_ioprio_set(struct trap_frame *f) { return sys_ioprio_set((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_ioprio_get(struct trap_frame *f) { return sys_ioprio_get((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_adjtimex(struct trap_frame *f) { return sys_adjtimex(ARG(f, 0)); }
static int64_t wrap_clock_adjtime(struct trap_frame *f) { return sys_clock_adjtime((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_process_vm_readv(struct trap_frame *f) {
    return sys_process_vm((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4), ARG(f, 5), 0);
}
static int64_t wrap_process_vm_writev(struct trap_frame *f) {
    return sys_process_vm((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4), ARG(f, 5), 1);
}
static int64_t wrap_kcmp(struct trap_frame *f) { return sys_kcmp((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_mlock2(struct trap_frame *f) {
    unsigned flags = (unsigned)ARG(f, 2);
    if (flags & ~1U) return -EINVAL;
    return mm_mlock(current->mm, ARG(f, 0), ARG(f, 1), (flags & 1U) ? 2 : 1, task_memlock_limit());
}
static int64_t wrap_mq_open(struct trap_frame *f) { return sys_mq_open(ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_mq_unlink(struct trap_frame *f) { return sys_mq_unlink(ARG(f, 0)); }
static int64_t wrap_mq_timedsend(struct trap_frame *f) { return sys_mq_timedsend((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_mq_timedreceive(struct trap_frame *f) { return sys_mq_timedreceive((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_mq_notify(struct trap_frame *f) { return sys_mq_notify((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_mq_getsetattr(struct trap_frame *f) { return sys_mq_getsetattr((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_sendfile(struct trap_frame *f) { return sys_sendfile((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_pselect6(struct trap_frame *f) { return sys_pselect6((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_ppoll(struct trap_frame *f) { return sys_ppoll(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_signalfd4(struct trap_frame *f) { return sys_signalfd4((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_readlinkat(struct trap_frame *f) { return sys_readlinkat((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
#ifdef HAL_STATX
static int64_t wrap_statx(struct trap_frame *f) {
    return sys_statx((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4));
}
#endif
static int64_t wrap_fstatat(struct trap_frame *f) { return sys_fstatat((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_fstat(struct trap_frame *f) { return sys_fstat((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_utimensat(struct trap_frame *f) { return sys_utimensat((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }

/**
 * wrap_ftruncate() - 按文件后端执行截断或零填充扩展。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL。
 *
 * tmpfs 经 vnode 截断；无 vnode 的 EXT4 文件扩展按块写零，收缩仅支持归零。
 * Context: 当前任务 syscall 分发路径；EXT4 操作可同步读写设备；调用者须保持 fd 和 inode 有效。
 * Return: 成功返回 0；坏 fd、只读、格式或 I/O 错误返回负 errno。
 */
static int64_t wrap_ftruncate(struct trap_frame *f) {
    int fd = (int32_t)ARG(f, 0);
    int64_t len = (int64_t)ARG(f, 1);
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (len < 0) return -22;
    if (!(file->flags & 3U)) return -EINVAL;
    if (file->kind == FILE_TMPFS && file->vnode) {
        struct vfs_mount *mnt = vfs_mount_by_id(file->vnode->mount_id);
        if (mnt && mnt->readonly) return -EROFS;
        int r = tmpfs_truncate(file->vnode, (uint64_t)len);
        if (!r) notify_file_event(file, FS_MODIFY);
        return r;
    }
    if (file->kind != FILE_EXT4) return -22;
    if (file->vnode) {
        int r = vfs_ext4_truncate(file->vnode, (uint64_t)len);
        if (!r) { file->inode = file->vnode->ext4; file->inode.size = file->vnode->size; }
        return r;
    }
    if (len == 0) return ext4_truncate_file(&file->inode) ? -5 : 0;
    if ((uint64_t)len == file->inode.size) return 0;
    if ((uint64_t)len > file->inode.size) {
        static uint8_t zero_chunk[4096];
        struct ext4_file *ef = &file->inode;
        uint64_t pos = ef->size;
        while (pos < (uint64_t)len) {
            size_t n = (uint64_t)len - pos > sizeof(zero_chunk) ? sizeof(zero_chunk) : (size_t)((uint64_t)len - pos);
            if (ext4_write_file(ef, pos, zero_chunk, n) != (int)n) return -5;
            pos += n;
        }
        return 0;
    }
    return -22;
}

static int64_t wrap_sync(struct trap_frame *f) {
    (void)f;
    if (vfs_sync_images()) return -EIO;
    if (pagecache_writeback_all()) return -5;
    return ext4_flush() ? -5 : 0;
}

/* 267 针对 fd 所属卷，绑定挂载取底层 inode 的拥有者。tmpfs 没有独立写回。 */
static int64_t wrap_syncfs(struct trap_frame *f) {
    struct open_file *file = fd_file_get(current->fd_table, (int32_t)ARG(f, 0));
    if (!file) return -EBADF;
    if (file->kind == FILE_TMPFS && file->vnode)
        return vfs_sync_image(vfs_mount_by_id(file->vnode->mount_id));
    if (file->kind == FILE_EXT4) {
        if (pagecache_writeback_all()) return -EIO;
        return ext4_flush() ? -EIO : 0;
    }
    return -EOPNOTSUPP;
}

/**
 * wrap_fsync() - 同步指定文件 inode 与 EXT4 块缓存。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL。
 *
 * tmpfs 无持久化动作；管道及套接字不支持此操作。
 * Context: 当前任务 syscall 分发路径；可等待块设备完成；调用者须保持 fd 引用有效。
 * Return: 成功返回 0；坏 fd、非法类别或写回失败返回负 errno。
 */
static int64_t wrap_fsync(struct trap_frame *f) {
    int fd = (int32_t)ARG(f, 0);
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -9;
    if (file->kind == FILE_PIPE_READ ||
        file->kind == FILE_PIPE_WRITE ||
        file->kind == FILE_SOCKET) return -22;
    if (file->kind == FILE_TMPFS && file->vnode)
        return vfs_sync_image(vfs_mount_by_id(file->vnode->mount_id));
    if (file->kind == FILE_EXT4 && file->vnode) {
        if (vfs_ext4_sync_inode(file->vnode)) return -5;
    }
    return ext4_flush() ? -5 : 0;
}

static int64_t wrap_umask(struct trap_frame *f) {
    unsigned old = current->fs->umask;
    current->fs->umask = (unsigned)ARG(f, 0) & 0777U;
    return (int64_t)old;
}

/* ---- 进程、线程、凭据、调度与时间适配入口 ---- */
static int64_t wrap_getpid(struct trap_frame *f) { (void)f; return current->tgid; }
static int64_t wrap_getppid(struct trap_frame *f) { (void)f; return current->parent_tgid; }
static int64_t wrap_gettid(struct trap_frame *f) { (void)f; return current->tid; }
static int64_t wrap_getuid(struct trap_frame *f) { (void)f; return current->uid; }
static int64_t wrap_geteuid(struct trap_frame *f) { (void)f; return current->euid; }
static int64_t wrap_getgid(struct trap_frame *f) { (void)f; return current->gid; }
static int64_t wrap_getegid(struct trap_frame *f) { (void)f; return current->egid; }

/* Credentials become visible as one transition after all IDs are validated.
 * SECBIT_NO_SETUID_FIXUP disables capability fixups, KEEP_CAPS only retains
 * the permitted set when dropping the last root ID. */
static void commit_uids(uint32_t real, uint32_t effective, uint32_t saved) {
    if (!(current->securebits & 4U)) {
        if ((!current->uid || !current->euid || !current->saved_uid) &&
            real && effective && saved && !(current->securebits & 16U)) {
            current->cap_eff = current->cap_prm = current->cap_ambient = 0;
        }
        if (!current->euid && effective) current->cap_eff = 0;
        if (current->euid && !effective) current->cap_eff = current->cap_prm;
    }
    current->uid = real;
    current->euid = current->fsuid = effective;
    current->saved_uid = saved;
}

static int64_t wrap_setgid(struct trap_frame *f) {
    uint32_t value = (uint32_t)ARG(f, 0);
    if (value == UINT32_MAX) return -EINVAL;
    if (current->cap_eff & (1UL << 6)) current->gid = current->saved_gid = value;
    else if (value != current->gid && value != current->saved_gid) return -EPERM;
    current->egid = current->fsgid = value;
    return 0;
}

static int64_t wrap_getpriority(struct trap_frame *f) { return sys_getpriority((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_setpriority(struct trap_frame *f) { return sys_setpriority((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_prctl(struct trap_frame *f) { return sys_prctl((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_fadvise64(struct trap_frame *f) { return sys_fadvise64((int32_t)ARG(f, 0), (int64_t)ARG(f, 1), (int64_t)ARG(f, 2), (int32_t)ARG(f, 3)); }
static int64_t wrap_readahead(struct trap_frame *f) { return sys_readahead((int32_t)ARG(f, 0), (int64_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_memfd_create(struct trap_frame *f) { return sys_memfd_create(ARG(f, 0), (unsigned)ARG(f, 1)); }
/**
 * wrap_setregid() - 按权限规则更新真实、有效及保存的组 ID。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL；参数 -1 表示保留对应 ID。
 * Context: 当前任务 syscall 分发路径；不可休眠；调用者须串行化凭据修改。
 * Return: 成功返回 0；无权限返回 -EPERM。
 */
static int64_t wrap_setregid(struct trap_frame *f) {
    uint32_t rgid = (uint32_t)ARG(f, 0), egid = (uint32_t)ARG(f, 1);
    if (!(current->cap_eff & (1UL << 6))) {
        if (rgid != (uint32_t)-1 && rgid != current->gid && rgid != current->egid) return -EPERM;
        if (egid != (uint32_t)-1 && egid != current->gid && egid != current->egid && egid != current->saved_gid) return -EPERM;
    }
    uint32_t old_gid = current->gid;
    if (rgid != (uint32_t)-1) current->gid = rgid;
    if (egid != (uint32_t)-1) current->egid = egid;
    current->fsgid = current->egid;
    if (rgid != (uint32_t)-1 || (egid != (uint32_t)-1 && egid != old_gid))
        current->saved_gid = current->egid;
    return 0;
}

/**
 * wrap_setreuid() - 按权限规则更新真实、有效及保存的用户 ID。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL；参数 -1 表示保留对应 ID。
 * Context: 当前任务 syscall 分发路径；不可休眠；调用者须串行化凭据修改。
 * Return: 成功返回 0；无权限返回 -EPERM。
 */
static int64_t wrap_setreuid(struct trap_frame *f) {
    uint32_t ruid = (uint32_t)ARG(f, 0), euid = (uint32_t)ARG(f, 1);
    if (!(current->cap_eff & (1UL << 7))) {
        if (ruid != (uint32_t)-1 && ruid != current->uid && ruid != current->euid) return -EPERM;
        if (euid != (uint32_t)-1 && euid != current->uid && euid != current->euid && euid != current->saved_uid) return -EPERM;
    }
    uint32_t real = ruid == UINT32_MAX ? current->uid : ruid;
    uint32_t effective = euid == UINT32_MAX ? current->euid : euid;
    int save = ruid != UINT32_MAX || (euid != UINT32_MAX && euid != current->uid);
    commit_uids(real, effective, save ? effective : current->saved_uid);
    return 0;
}

/**
 * wrap_setresuid() - 分别更新真实、有效及保存的用户 ID。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL；每个参数的 -1 表示不修改。
 * Context: 当前任务 syscall 分发路径；不可休眠；调用者须串行化凭据修改。
 * Return: 成功返回 0；非特权任务请求不允许的身份返回 -EPERM。
 */
static int64_t wrap_setresuid(struct trap_frame *f) {
    uint32_t r = (uint32_t)ARG(f, 0), e = (uint32_t)ARG(f, 1), s = (uint32_t)ARG(f, 2);
    if (!(current->cap_eff & (1UL << 7))) {
        if (r != (uint32_t)-1 && r != current->uid && r != current->euid && r != current->saved_uid) return -EPERM;
        if (e != (uint32_t)-1 && e != current->uid && e != current->euid && e != current->saved_uid) return -EPERM;
        if (s != (uint32_t)-1 && s != current->uid && s != current->euid && s != current->saved_uid) return -EPERM;
    }
    commit_uids(r == UINT32_MAX ? current->uid : r,
                e == UINT32_MAX ? current->euid : e,
                s == UINT32_MAX ? current->saved_uid : s);
    return 0;
}

static int64_t wrap_getresuid(struct trap_frame *f) {
    if (copy_user_out(ARG(f, 0), &current->uid, sizeof(uint32_t)) ||
        copy_user_out(ARG(f, 1), &current->euid, sizeof(uint32_t)) ||
        copy_user_out(ARG(f, 2), &current->saved_uid, sizeof(uint32_t))) return -EFAULT;
    return 0;
}

/**
 * wrap_setresgid() - 分别更新真实、有效及保存的组 ID。
 * @f: 输入只读；当前系统调用陷入帧，不可为 NULL；每个参数的 -1 表示不修改。
 * Context: 当前任务 syscall 分发路径；不可休眠；调用者须串行化凭据修改。
 * Return: 成功返回 0；非特权任务请求不允许的身份返回 -EPERM。
 */
static int64_t wrap_setresgid(struct trap_frame *f) {
    uint32_t r = (uint32_t)ARG(f, 0), e = (uint32_t)ARG(f, 1), s = (uint32_t)ARG(f, 2);
    if (!(current->cap_eff & (1UL << 6))) {
        if (r != (uint32_t)-1 && r != current->gid && r != current->egid && r != current->saved_gid) return -EPERM;
        if (e != (uint32_t)-1 && e != current->gid && e != current->egid && e != current->saved_gid) return -EPERM;
        if (s != (uint32_t)-1 && s != current->gid && s != current->egid && s != current->saved_gid) return -EPERM;
    }
    if (r != (uint32_t)-1) current->gid = r;
    if (e != (uint32_t)-1) current->egid = e;
    current->fsgid = current->egid;
    if (s != (uint32_t)-1) current->saved_gid = s;
    return 0;
}

static int64_t wrap_getresgid(struct trap_frame *f) {
    if (copy_user_out(ARG(f, 0), &current->gid, sizeof(uint32_t)) ||
        copy_user_out(ARG(f, 1), &current->egid, sizeof(uint32_t)) ||
        copy_user_out(ARG(f, 2), &current->saved_gid, sizeof(uint32_t))) return -EFAULT;
    return 0;
}

static int64_t wrap_setfsuid(struct trap_frame *f) {
    uint32_t old = current->fsuid, val = (uint32_t)ARG(f, 0);
    if (val != UINT32_MAX && ((current->cap_eff & (1UL << 7)) || val == current->uid ||
        val == current->euid || val == current->saved_uid || val == old)) {
        const uint64_t fs_caps = 31UL | (1UL << 9) | (1UL << 27) | (1UL << 32);
        if (!(current->securebits & 4U)) {
            if (!old && val) current->cap_eff &= ~fs_caps;
            if (old && !val) current->cap_eff |= current->cap_prm & fs_caps;
        }
        current->fsuid = val;
    }
    return old;
}

static int64_t wrap_setfsgid(struct trap_frame *f) {
    uint32_t old = current->fsgid, val = (uint32_t)ARG(f, 0);
    if (val != UINT32_MAX && ((current->cap_eff & (1UL << 6)) || val == current->gid ||
        val == current->egid || val == current->saved_gid || val == old))
        current->fsgid = val;
    return old;
}

/* Groups are immutable after publication. The task and any forked children
 * share one vector. Faulting user copies cannot change the current list. */
enum { GIDS_PER_PAGE = HAL_PAGE_SIZE / sizeof(uint32_t), MAX_GROUPS = 65536 };
struct group_set {
    unsigned refs, count, pages;
    uint32_t *ids[MAX_GROUPS / GIDS_PER_PAGE];
};
_Static_assert(sizeof(struct group_set) <= HAL_PAGE_SIZE, "group index exceeds one page");

static uint32_t *group_slot(struct group_set *set, unsigned i) {
    return &set->ids[i / GIDS_PER_PAGE][i % GIDS_PER_PAGE];
}

void group_set_get(struct group_set *set) {
    if (set) set->refs++;
}

void group_set_put(struct group_set *set) {
    if (!set || --set->refs) return;
    while (set->pages) frame_release(set->ids[--set->pages]);
    frame_release(set);
}

static void sift_group(struct group_set *set, unsigned pos, unsigned end) {
    uint32_t value = *group_slot(set, pos);
    for (unsigned i = pos * 2 + 1; i < end; i = i * 2 + 1) {
        if (i + 1 < end && *group_slot(set, i + 1) > *group_slot(set, i)) i++;
        if (*group_slot(set, i) <= value) break;
        *group_slot(set, pos) = *group_slot(set, i);
        pos = i;
    }
    *group_slot(set, pos) = value;
}

int supplementary_member(uint32_t gid) {
    struct group_set *set = current->groups;
    if (!set) return 0;
    unsigned lo = 0, hi = set->count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        uint32_t value = *group_slot(set, mid);
        if (gid == value) return 1;
        if (gid < value) hi = mid;
        else lo = mid + 1;
    }
    return 0;
}

static int64_t wrap_getgroups(struct trap_frame *f) {
    int size = (int32_t)ARG(f, 0);
    if (size < 0) return -EINVAL;
    struct group_set *set = current->groups;
    if (!set) return 0;
    if (!size) return set->count;
    if ((unsigned)size < set->count) return -EINVAL;
    uint64_t addr = ARG(f, 1);
    for (unsigned i = 0; i < set->pages; i++) {
        unsigned count = set->count - i * GIDS_PER_PAGE;
        if (count > GIDS_PER_PAGE) count = GIDS_PER_PAGE;
        if (copy_user_out(addr, set->ids[i], count * sizeof(uint32_t))) return -EFAULT;
        addr += HAL_PAGE_SIZE;
    }
    return set->count;
}

static int64_t wrap_setgroups(struct trap_frame *f) {
    unsigned size = (uint32_t)ARG(f, 0);
    if (!(current->cap_eff & (1UL << 6))) return -EPERM;
    if (size > MAX_GROUPS) return -EINVAL;
    uint64_t addr = ARG(f, 1);
    struct group_set *set = NULL;
    if (size) {
        set = frame_alloc();
        if (!set) return -ENOMEM;
        set->refs = 1;
        set->count = size;
        set->pages = 0;
        for (unsigned i = 0; i < size; i += GIDS_PER_PAGE) {
            uint32_t *ids = frame_alloc();
            if (!ids) { group_set_put(set); return -ENOMEM; }
            set->ids[set->pages++] = ids;
            unsigned n = size - i < GIDS_PER_PAGE ? size - i : GIDS_PER_PAGE;
            if (copy_user_in(ids, addr, n * sizeof(uint32_t))) {
                group_set_put(set);
                return -EFAULT;
            }
            addr += HAL_PAGE_SIZE;
            for (unsigned k = 0; k < n; k++) {
                if (ids[k] == UINT32_MAX) { group_set_put(set); return -EINVAL; }
            }
        }
        for (unsigned i = size / 2; i; i--) sift_group(set, i - 1, size);
        for (unsigned i = size - 1; i; i--) {
            uint32_t tmp = *group_slot(set, i);
            *group_slot(set, i) = *group_slot(set, 0);
            *group_slot(set, 0) = tmp;
            sift_group(set, 0, i);
        }
    }
    struct group_set *old = current->groups;
    current->groups = set;
    group_set_put(old);
    return 0;
}

static int64_t wrap_setuid(struct trap_frame *f) {
    uint32_t value = (uint32_t)ARG(f, 0);
    if (value == UINT32_MAX) return -EINVAL;
    if (current->cap_eff & (1UL << 7)) commit_uids(value, value, value);
    else if (value == current->uid || value == current->saved_uid)
        commit_uids(current->uid, value, current->saved_uid);
    else return -EPERM;
    return 0;
}

static int64_t wrap_set_tid_address(struct trap_frame *f) {
    current->clear_tid_address = ARG(f, 0);
    return current->tid;
}

static int64_t wrap_setpgid(struct trap_frame *f) { return sys_setpgid((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_getpgid(struct trap_frame *f) { return sys_getpgid((int32_t)ARG(f, 0)); }
static int64_t wrap_getsid(struct trap_frame *f) { return sys_getsid((int32_t)ARG(f, 0)); }
static int64_t wrap_setsid(struct trap_frame *f) { (void)f; return sys_setsid(); }
static int64_t wrap_futex(struct trap_frame *f) { return sys_futex(ARG(f, 0), (unsigned)ARG(f, 1), (uint32_t)ARG(f, 2), ARG(f, 3), ARG(f, 4), (uint32_t)ARG(f, 5)); }
static int64_t wrap_set_robust_list(struct trap_frame *f) { return sys_set_robust_list(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_get_robust_list(struct trap_frame *f) { return sys_get_robust_list((int)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_nanosleep(struct trap_frame *f) { return sys_nanosleep(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_clock_nanosleep(struct trap_frame *f) { return sys_clock_nanosleep((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_settimeofday(struct trap_frame *f) { return sys_settimeofday(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_gettimeofday(struct trap_frame *f) { return sys_gettimeofday(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_clock_settime(struct trap_frame *f) { return sys_clock_settime((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_clock_gettime(struct trap_frame *f) { return sys_clock_gettime((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_clock_getres(struct trap_frame *f) { return sys_clock_getres((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_times(struct trap_frame *f) { return sys_times(ARG(f, 0)); }
static int64_t wrap_personality(struct trap_frame *f) { return sys_personality(ARG(f, 0)); }
static int64_t wrap_waitid(struct trap_frame *f) { return sys_waitid((int32_t)ARG(f, 0), (uint32_t)ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_sethostname(struct trap_frame *f) { return sys_sethostname(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_setdomainname(struct trap_frame *f) { return sys_setdomainname(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_msgget(struct trap_frame *f) { return sys_msgget((int32_t)ARG(f, 0), (unsigned)ARG(f, 1)); }
static int64_t wrap_msgctl(struct trap_frame *f) { return sys_msgctl((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_msgsnd(struct trap_frame *f) { return sys_msgsnd((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_msgrcv(struct trap_frame *f) { return sys_msgrcv((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (int64_t)ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_semget(struct trap_frame *f) { return sys_semget((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_semctl(struct trap_frame *f) { return sys_semctl((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_semtimedop(struct trap_frame *f) { return sys_semtimedop((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_semop(struct trap_frame *f) { return sys_semtimedop((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), 0); }
static int64_t wrap_uname(struct trap_frame *f) { return sys_uname(ARG(f, 0)); }
static int64_t wrap_syslog(struct trap_frame *f) { return sys_syslog((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_sysinfo(struct trap_frame *f) { return sys_sysinfo(ARG(f, 0)); }
static int64_t wrap_getrandom(struct trap_frame *f) { return sys_getrandom(ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_copy_file_range(struct trap_frame *f) {
    return sys_copy_file_range((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2),
                               ARG(f, 3), ARG(f, 4), (unsigned)ARG(f, 5));
}
static int64_t wrap_getrlimit(struct trap_frame *f) { return sys_prlimit(0, (unsigned)ARG(f, 0), 0, ARG(f, 1)); }
static int64_t wrap_setrlimit(struct trap_frame *f) { return sys_prlimit(0, (unsigned)ARG(f, 0), ARG(f, 1), 0); }
static int64_t wrap_prlimit64(struct trap_frame *f) { return sys_prlimit((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_sched_setparam(struct trap_frame *f) { return sys_sched_setparam((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_sched_setscheduler(struct trap_frame *f) { return sys_sched_setscheduler((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_sched_getscheduler(struct trap_frame *f) { return sys_sched_getscheduler((int32_t)ARG(f, 0)); }
static int64_t wrap_sched_getparam(struct trap_frame *f) { return sys_sched_getparam((int32_t)ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_sched_setaffinity(struct trap_frame *f) { return sys_sched_setaffinity((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_sched_getaffinity(struct trap_frame *f) { return sys_sched_getaffinity((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
/**
 * wrap_sched_yield() - 请求调度器将当前任务移至队尾。
 * @f: 输入参数，当前陷入帧；此入口不读取参数。
 * Context: 系统调用分发路径；不直接睡眠，不获取锁。
 * Return: 始终返回 0。
 */
static int64_t wrap_sched_yield(struct trap_frame *f) { (void)f; yield_current = 1; schedule_requested = 1; return 0; }

/**
 * wrap_sched_prio_max() - 返回策略允许的最大优先级。
 * @f: 输入参数，首个 ABI 参数为调度策略编号。
 * Context: 系统调用分发路径；不休眠，不获取锁。
 * Return: 普通类返回 0，FIFO/RR 返回 99，无效策略返回 -EINVAL。
 */
static int64_t wrap_sched_prio_max(struct trap_frame *f) {
    int policy = (int32_t)ARG(f, 0);
    if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
    return (policy == 1 || policy == 2) ? 99 : -22;
}

/**
 * wrap_sched_prio_min() - 返回策略允许的最小优先级。
 * @f: 输入参数，首个 ABI 参数为调度策略编号。
 * Context: 系统调用分发路径；不休眠，不获取锁。
 * Return: 普通类返回 0，FIFO/RR 返回 1，无效策略返回 -EINVAL。
 */
static int64_t wrap_sched_prio_min(struct trap_frame *f) {
    int policy = (int32_t)ARG(f, 0);
    if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
    return (policy == 1 || policy == 2) ? 1 : -22;
}

/**
 * wrap_sched_rr_interval() - 返回任务的 RR 调度间隔。
 * @f: 输入参数，包含目标 ID 和用户态 timespec 地址的陷入帧。
 *
 * 当前对所有有效目标报告固定的 10 ms 间隔。
 * Context: 系统调用分发路径；访问任务表及用户内存。
 * Return: 成功返回 0；目标不存在或地址错误返回负 errno。
 */
static int64_t wrap_sched_rr_interval(struct trap_frame *f) {
    if ((int32_t)ARG(f, 0) < 0) return -EINVAL;
    struct task *target = find_sched_task((int32_t)ARG(f, 0));
    if (!target) return -ESRCH;
    /* FIFO has no time slice. RR rotates at the scheduler's 100 Hz tick. */
    uint64_t interval[2] = {0, target->sched_policy == 1 ? 0 : 10000000UL};
    return copy_user_out(ARG(f, 1), interval, sizeof(interval));
}

/**
 * do_itimer() - 查询或配置三类进程间隔计时器。
 * @which: 输入参数，0 为实时，1 为虚拟，2 为统计计时器。
 * @new_addr: 输入参数，可选用户态新 itimerval。
 * @old_addr: 输出参数，可选旧 itimerval。
 * @is_set: 输入参数，非零才应用 @new_addr。
 *
 * timeval 以微秒表示，内部转换为硬件 ticks。
 * Context: 系统调用分发路径；访问用户内存并修改当前任务计时器。
 * Return: 成功返回 0；时钟、值或地址错误返回负 errno。
 */
static int64_t do_itimer(int which, uint64_t new_addr, uint64_t old_addr, int is_set) {
    if (which < 0 || which > 2) return -22;
    uint64_t freq = hal_timer_freq(), now = read_time_ticks();
    uint64_t cur_dl = current->itimer_deadline[which];
    uint64_t cur_iv = current->itimer_interval[which];
    if (old_addr) {
        int64_t old_val[4] = {0, 0, 0, 0};
        if (freq && cur_iv) {
            old_val[0] = (int64_t)(cur_iv / freq);
            old_val[1] = (int64_t)(((cur_iv % freq) * 1000000UL) / freq);
        }
        if (freq && cur_dl > now) {
            uint64_t rem = cur_dl - now;
            old_val[2] = (int64_t)(rem / freq);
            old_val[3] = (int64_t)(((rem % freq) * 1000000UL) / freq);
        }
        if (copy_user_out(old_addr, old_val, sizeof(old_val))) return -14;
    }
    if (is_set) {
        /* Linux treats setitimer(which, NULL, old) as disarm. */
        int64_t nv[4] = {0};
        if (new_addr && copy_user_in(nv, new_addr, sizeof(nv))) return -14;
        if (nv[0] < 0 || nv[1] < 0 || nv[1] >= 1000000 ||
            nv[2] < 0 || nv[3] < 0 || nv[3] >= 1000000) return -22;
        uint64_t new_dl = 0, new_iv = 0;
        if (nv[2] || nv[3]) {
            uint64_t val_t = (uint64_t)nv[2] * freq + ((uint64_t)nv[3] * freq + 999999UL) / 1000000UL;
            new_iv = (uint64_t)nv[0] * freq + ((uint64_t)nv[1] * freq + 999999UL) / 1000000UL;
            new_dl = now + (val_t ? val_t : 1);
        }
        task_set_itimer(current, (unsigned)which, new_dl, new_iv);
    }
    return 0;
}

static int64_t wrap_getitimer(struct trap_frame *f) { return do_itimer((int32_t)ARG(f, 0), 0, ARG(f, 1), 0); }
static int64_t wrap_setitimer(struct trap_frame *f) { return do_itimer((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), 1); }

/**
 * wrap_getrusage() - 返回当前任务已结算的 CPU 用量。
 * @f: 输入参数，包含 who 和用户态 rusage 地址的陷入帧。
 *
 * 返回用户态与内核态 timeval 及峰值 RSS。
 * Context: 系统调用分发路径；读取任务记账并写用户内存。
 * Return: 成功返回 0；who 或地址无效返回负 errno。
 */
static int64_t wrap_getrusage(struct trap_frame *f) {
    return sys_getrusage((int32_t)ARG(f, 0), ARG(f, 1));
}

/* ---- 信号、内存、网络与 IPC 适配入口 ---- */
static int64_t wrap_kill(struct trap_frame *f) { return sys_kill((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_tkill(struct trap_frame *f) { return sys_tkill((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }
static int64_t wrap_tgkill(struct trap_frame *f) { return sys_tgkill((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_rt_sigaction(struct trap_frame *f) { return sys_rt_sigaction((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_rt_sigprocmask(struct trap_frame *f) { return sys_rt_sigprocmask((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_rt_sigpending(struct trap_frame *f) { return sys_rt_sigpending(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_rt_sigsuspend(struct trap_frame *f) { return sys_rt_sigsuspend(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_rt_sigqueueinfo(struct trap_frame *f) { return queue_user_signal((int32_t)ARG(f, 0), 0, (int32_t)ARG(f, 1), ARG(f, 2), 0); }
static int64_t wrap_rt_tgsigqueueinfo(struct trap_frame *f) {
    int tgid = (int32_t)ARG(f, 0);
    return tgid <= 0 ? -EINVAL : queue_user_signal((int32_t)ARG(f, 1), tgid, (int32_t)ARG(f, 2), ARG(f, 3), 0);
}
static int64_t wrap_rt_sigtimedwait(struct trap_frame *f) { return sys_rt_sigtimedwait(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3)); }

static int64_t wrap_brk(struct trap_frame *f) { return (int64_t)mm_brk(current->mm, ARG(f, 0), task_memlock_limit()); }
static int64_t wrap_munmap(struct trap_frame *f) { return sys_munmap(ARG(f, 0), ARG(f, 1)); }
static int64_t wrap_mmap(struct trap_frame *f) { return sys_mmap(ARG(f, 0), ARG(f, 1), ARG(f, 2), ARG(f, 3), (int32_t)ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_mprotect(struct trap_frame *f) { return mm_protect(current->mm, ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_msync(struct trap_frame *f) { return mm_msync(current->mm, ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_mlock(struct trap_frame *f) {
    return mm_mlock(current->mm, ARG(f, 0), ARG(f, 1), 1, task_memlock_limit());
}
static int64_t wrap_munlock(struct trap_frame *f) {
    return mm_mlock(current->mm, ARG(f, 0), ARG(f, 1), 0, 0);
}
static int64_t wrap_mlockall(struct trap_frame *f) {
    unsigned flags = (unsigned)ARG(f, 0);
    if (!(flags & 3U) || (flags & ~7U)) return -EINVAL;
    return mm_lock_all(current->mm, flags, task_memlock_limit());
}

static int64_t wrap_munlockall(struct trap_frame *f) {
    (void)f;
    return mm_lock_all(current->mm, 0, 0);
}

static int64_t wrap_madvise(struct trap_frame *f) {
    return mm_advise(current->mm, ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2));
}

static int64_t wrap_shmget(struct trap_frame *f) { return sys_shmget((int32_t)ARG(f, 0), (size_t)ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_shmctl(struct trap_frame *f) { return sys_shmctl((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_shmat(struct trap_frame *f) { return sys_shmat((int32_t)ARG(f, 0), ARG(f, 1), (int32_t)ARG(f, 2)); }
static int64_t wrap_shmdt(struct trap_frame *f) { return sys_shmdt(ARG(f, 0)); }

static int64_t wrap_socket(struct trap_frame *f) { return sys_socket((unsigned)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_socketpair(struct trap_frame *f) { return sys_socketpair((int32_t)ARG(f, 0), (int32_t)ARG(f, 1), (int32_t)ARG(f, 2), ARG(f, 3)); }
static int64_t wrap_bind(struct trap_frame *f) { return sys_bind((int)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_listen(struct trap_frame *f) { return sys_listen((int)ARG(f, 0), (int)ARG(f, 1)); }
static int64_t wrap_accept(struct trap_frame *f) { return sys_accept((int)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_accept4(struct trap_frame *f) { return sys_accept4((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_sendmsg(struct trap_frame *f) { return sys_sendmsg((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_recvmsg(struct trap_frame *f) { return sys_recvmsg((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_sendmmsg(struct trap_frame *f) { return sys_sendmmsg((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), (unsigned)ARG(f, 3)); }
static int64_t wrap_recvmmsg(struct trap_frame *f) { return sys_recvmmsg((int32_t)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_connect(struct trap_frame *f) { return sys_connect((int)ARG(f, 0), ARG(f, 1), (unsigned)ARG(f, 2)); }
static int64_t wrap_getsockname(struct trap_frame *f) { return sys_getsockname((int)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_getpeername(struct trap_frame *f) { return sys_getpeername((int32_t)ARG(f, 0), ARG(f, 1), ARG(f, 2)); }
static int64_t wrap_sendto(struct trap_frame *f) { return sys_sendto((int)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4), (unsigned)ARG(f, 5)); }
static int64_t wrap_recvfrom(struct trap_frame *f) { return sys_recvfrom((int)ARG(f, 0), ARG(f, 1), ARG(f, 2), (unsigned)ARG(f, 3), ARG(f, 4), ARG(f, 5)); }
static int64_t wrap_setsockopt(struct trap_frame *f) { return sys_setsockopt((int)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3), (unsigned)ARG(f, 4)); }
static int64_t wrap_getsockopt(struct trap_frame *f) { return sys_getsockopt((int32_t)ARG(f, 0), (unsigned)ARG(f, 1), (unsigned)ARG(f, 2), ARG(f, 3), ARG(f, 4)); }
static int64_t wrap_shutdown(struct trap_frame *f) { return sys_shutdown((int32_t)ARG(f, 0), (int32_t)ARG(f, 1)); }

/*
 * xv6 风格系统调用函数指针分发表（O(1) 查表，4KiB .rodata）。
 * 未注册项自动为 NULL，在 dispatch_trap() 中返回 -ENOSYS (-38)。
 */
static const syscall_fn syscall_table[SYS_TABLE_SIZE] = {
    [SYS_setxattr]               = wrap_setxattr,
    [SYS_lsetxattr]              = wrap_lsetxattr,
    [SYS_fsetxattr]              = wrap_fsetxattr,
    [SYS_getxattr]               = wrap_getxattr,
    [SYS_lgetxattr]              = wrap_lgetxattr,
    [SYS_fgetxattr]              = wrap_fgetxattr,
    [SYS_listxattr]              = wrap_listxattr,
    [SYS_llistxattr]             = wrap_llistxattr,
    [SYS_flistxattr]             = wrap_flistxattr,
    [SYS_removexattr]            = wrap_removexattr,
    [SYS_lremovexattr]           = wrap_lremovexattr,
    [SYS_fremovexattr]           = wrap_fremovexattr,
    [SYS_getcwd]                 = wrap_getcwd,
    [SYS_eventfd2]               = wrap_eventfd2,
    [SYS_epoll_create1]          = wrap_epoll_create1,
    [SYS_epoll_ctl]              = wrap_epoll_ctl,
    [SYS_epoll_pwait]            = wrap_epoll_pwait,
    [SYS_dup]                    = wrap_dup,
    [SYS_dup3]                   = wrap_dup3,
    [SYS_fcntl]                  = wrap_fcntl,
    [SYS_inotify_init1]          = wrap_inotify_init1,
    [SYS_inotify_add_watch]      = wrap_inotify_add_watch,
    [SYS_inotify_rm_watch]       = wrap_inotify_rm_watch,
    [SYS_ioctl]                  = wrap_ioctl,
    [SYS_ioprio_set]             = wrap_ioprio_set,
    [SYS_ioprio_get]             = wrap_ioprio_get,
    [SYS_flock]                  = wrap_flock,
    [SYS_mknodat]                = wrap_mknodat,
    [SYS_mkdirat]                = wrap_mkdirat,
    [SYS_unlinkat]               = wrap_unlinkat,
    [SYS_symlinkat]              = wrap_symlinkat,
    [SYS_linkat]                 = wrap_linkat,
    [SYS_renameat]               = wrap_renameat,
    [SYS_umount2]                = wrap_umount2,
    [SYS_mount]                  = wrap_mount,
    [SYS_statfs]                 = wrap_statfs,
    [SYS_fstatfs]                = wrap_fstatfs,
    [SYS_truncate]               = wrap_truncate,
    [SYS_ftruncate]              = wrap_ftruncate,
    [SYS_fallocate]              = wrap_fallocate,
    [SYS_faccessat]              = wrap_faccessat,
    [SYS_chdir]                  = wrap_chdir,
    [SYS_fchdir]                 = wrap_fchdir,
    [SYS_chroot]                 = wrap_chroot,
    [SYS_fchmod]                 = wrap_fchmod,
    [SYS_fchmodat]               = wrap_fchmodat,
    [SYS_fchownat]               = wrap_fchownat,
    [SYS_fchown]                 = wrap_fchown,
    [SYS_openat]                 = wrap_openat,
    [SYS_close]                  = wrap_close,
    [SYS_pipe2]                  = wrap_pipe2,
    [SYS_getdents64]             = wrap_getdents64,
    [SYS_lseek]                  = wrap_lseek,
    [SYS_read]                   = wrap_read,
    [SYS_write]                  = wrap_write,
    [SYS_readv]                  = wrap_readv,
    [SYS_writev]                 = wrap_writev,
    [SYS_pread64]                = wrap_pread64,
    [SYS_pwrite64]               = wrap_pwrite64,
    [SYS_preadv]                 = wrap_preadv,
    [SYS_pwritev]                = wrap_pwritev,
    [SYS_sendfile]               = wrap_sendfile,
    [SYS_pselect6]               = wrap_pselect6,
    [SYS_ppoll]                  = wrap_ppoll,
    [SYS_signalfd4]              = wrap_signalfd4,
    [SYS_vmsplice]               = wrap_vmsplice,
    [SYS_splice]                 = wrap_splice,
    [SYS_tee]                    = wrap_tee,
    [SYS_readlinkat]             = wrap_readlinkat,
    [SYS_fstatat]                = wrap_fstatat,
    [SYS_fstat]                  = wrap_fstat,
    [SYS_sync]                   = wrap_sync,
    [SYS_fsync]                  = wrap_fsync,
    [SYS_fdatasync]              = wrap_fsync,
    [SYS_timerfd_create]         = wrap_timerfd_create,
    [SYS_timerfd_settime]        = wrap_timerfd_settime,
    [SYS_timerfd_gettime]        = wrap_timerfd_gettime,
    [SYS_utimensat]              = wrap_utimensat,
    [SYS_capget]                 = wrap_capget,
    [SYS_capset]                 = wrap_capset,
    [SYS_personality]            = wrap_personality,
    [SYS_waitid]                 = wrap_waitid,
    [SYS_set_tid_address]        = wrap_set_tid_address,
    [SYS_unshare]                = wrap_unshare,
    [SYS_setns]                  = wrap_setns,
    [SYS_futex]                  = wrap_futex,
    [SYS_set_robust_list]        = wrap_set_robust_list,
    [SYS_get_robust_list]        = wrap_get_robust_list,
    [SYS_nanosleep]              = wrap_nanosleep,
    [SYS_getitimer]              = wrap_getitimer,
    [SYS_setitimer]              = wrap_setitimer,
    [SYS_timer_create]           = wrap_timer_create,
    [SYS_timer_gettime]          = wrap_timer_gettime,
    [SYS_timer_getoverrun]       = wrap_timer_getoverrun,
    [SYS_timer_settime]          = wrap_timer_settime,
    [SYS_timer_delete]           = wrap_timer_delete,
    [SYS_clock_settime]          = wrap_clock_settime,
    [SYS_clock_gettime]          = wrap_clock_gettime,
    [SYS_clock_getres]           = wrap_clock_getres,
    [SYS_clock_nanosleep]        = wrap_clock_nanosleep,
    [SYS_syslog]                 = wrap_syslog,
    [SYS_ptrace]                 = wrap_ptrace,
    [SYS_sched_setparam]         = wrap_sched_setparam,
    [SYS_sched_setscheduler]     = wrap_sched_setscheduler,
    [SYS_sched_getscheduler]     = wrap_sched_getscheduler,
    [SYS_sched_getparam]         = wrap_sched_getparam,
    [SYS_sched_setaffinity]      = wrap_sched_setaffinity,
    [SYS_sched_getaffinity]      = wrap_sched_getaffinity,
    [SYS_sched_yield]            = wrap_sched_yield,
    [SYS_sched_get_priority_max] = wrap_sched_prio_max,
    [SYS_sched_get_priority_min] = wrap_sched_prio_min,
    [SYS_sched_rr_get_interval]  = wrap_sched_rr_interval,
    [SYS_kill]                   = wrap_kill,
    [SYS_tkill]                  = wrap_tkill,
    [SYS_tgkill]                 = wrap_tgkill,
    [SYS_sigaltstack]            = wrap_sigaltstack,
    [SYS_rt_sigaction]           = wrap_rt_sigaction,
    [SYS_rt_sigsuspend]          = wrap_rt_sigsuspend,
    [SYS_rt_sigprocmask]         = wrap_rt_sigprocmask,
    [SYS_rt_sigpending]          = wrap_rt_sigpending,
    [SYS_rt_sigtimedwait]        = wrap_rt_sigtimedwait,
    [SYS_rt_sigqueueinfo]        = wrap_rt_sigqueueinfo,
    [SYS_rt_tgsigqueueinfo]      = wrap_rt_tgsigqueueinfo,
    [SYS_getpriority]            = wrap_getpriority,
    [SYS_setpriority]            = wrap_setpriority,
    [SYS_reboot]                 = wrap_reboot,
    [SYS_setregid]               = wrap_setregid,
    [SYS_setgid]                 = wrap_setgid,
    [SYS_setreuid]               = wrap_setreuid,
    [SYS_setuid]                 = wrap_setuid,
    [SYS_setresuid]              = wrap_setresuid,
    [SYS_getresuid]              = wrap_getresuid,
    [SYS_setresgid]              = wrap_setresgid,
    [SYS_getresgid]              = wrap_getresgid,
    [SYS_setfsuid]               = wrap_setfsuid,
    [SYS_setfsgid]               = wrap_setfsgid,
    [SYS_times]                  = wrap_times,
    [SYS_setpgid]                = wrap_setpgid,
    [SYS_getpgid]                = wrap_getpgid,
    [SYS_getsid]                 = wrap_getsid,
    [SYS_setsid]                 = wrap_setsid,
    [SYS_getgroups]              = wrap_getgroups,
    [SYS_setgroups]              = wrap_setgroups,
    [SYS_uname]                  = wrap_uname,
    [SYS_sethostname]            = wrap_sethostname,
    [SYS_setdomainname]          = wrap_setdomainname,
    [SYS_getrlimit]              = wrap_getrlimit,
    [SYS_setrlimit]              = wrap_setrlimit,
    [SYS_getrusage]              = wrap_getrusage,
    [SYS_umask]                  = wrap_umask,
    [SYS_prctl]                  = wrap_prctl,
    [SYS_getcpu]                 = wrap_getcpu,
    [SYS_gettimeofday]           = wrap_gettimeofday,
    [SYS_settimeofday]           = wrap_settimeofday,
    [SYS_adjtimex]               = wrap_adjtimex,
    [SYS_getpid]                 = wrap_getpid,
    [SYS_getppid]                = wrap_getppid,
    [SYS_getuid]                 = wrap_getuid,
    [SYS_geteuid]                = wrap_geteuid,
    [SYS_getgid]                 = wrap_getgid,
    [SYS_getegid]                = wrap_getegid,
    [SYS_gettid]                 = wrap_gettid,
    [SYS_sysinfo]                = wrap_sysinfo,
    [SYS_mq_open]                = wrap_mq_open,
    [SYS_mq_unlink]              = wrap_mq_unlink,
    [SYS_mq_timedsend]           = wrap_mq_timedsend,
    [SYS_mq_timedreceive]        = wrap_mq_timedreceive,
    [SYS_mq_notify]              = wrap_mq_notify,
    [SYS_mq_getsetattr]          = wrap_mq_getsetattr,
    [SYS_msgget]                 = wrap_msgget,
    [SYS_msgctl]                 = wrap_msgctl,
    [SYS_msgrcv]                 = wrap_msgrcv,
    [SYS_msgsnd]                 = wrap_msgsnd,
    [SYS_semget]                 = wrap_semget,
    [SYS_semctl]                 = wrap_semctl,
    [SYS_semtimedop]             = wrap_semtimedop,
    [SYS_semop]                  = wrap_semop,
    [SYS_shmget]                 = wrap_shmget,
    [SYS_shmctl]                 = wrap_shmctl,
    [SYS_shmat]                  = wrap_shmat,
    [SYS_shmdt]                  = wrap_shmdt,
    [SYS_socket]                 = wrap_socket,
    [SYS_socketpair]             = wrap_socketpair,
    [SYS_bind]                   = wrap_bind,
    [SYS_listen]                 = wrap_listen,
    [SYS_accept]                 = wrap_accept,
    [SYS_connect]                = wrap_connect,
    [SYS_getsockname]            = wrap_getsockname,
    [SYS_getpeername]            = wrap_getpeername,
    [SYS_sendto]                 = wrap_sendto,
    [SYS_recvfrom]               = wrap_recvfrom,
    [SYS_setsockopt]             = wrap_setsockopt,
    [SYS_getsockopt]             = wrap_getsockopt,
    [SYS_shutdown]               = wrap_shutdown,
    [SYS_sendmsg]                = wrap_sendmsg,
    [SYS_recvmsg]                = wrap_recvmsg,
    [SYS_readahead]              = wrap_readahead,
    [SYS_recvmmsg]               = wrap_recvmmsg,
    [SYS_sendmmsg]               = wrap_sendmmsg,
    [SYS_brk]                    = wrap_brk,
    [SYS_munmap]                 = wrap_munmap,
    [SYS_mremap]                 = wrap_mremap,
    [SYS_clone]                  = sys_clone,
    [SYS_clone3]                 = sys_clone3,
    [SYS_execve]                 = sys_execve,
    [SYS_mmap]                   = wrap_mmap,
    [SYS_fadvise64]              = wrap_fadvise64,
    [SYS_mprotect]               = wrap_mprotect,
    [SYS_msync]                  = wrap_msync,
    [SYS_mlock]                  = wrap_mlock,
    [SYS_munlock]                = wrap_munlock,
    [SYS_mlockall]               = wrap_mlockall,
    [SYS_munlockall]             = wrap_munlockall,
    [SYS_mincore]                = wrap_mincore,
    [SYS_madvise]                = wrap_madvise,
    [SYS_perf_event_open]        = wrap_perf_event_open,
    [SYS_accept4]                = wrap_accept4,
    [SYS_wait4]                  = sys_wait4,
    [SYS_prlimit64]              = wrap_prlimit64,
    [SYS_fanotify_init]          = wrap_fanotify_init,
    [SYS_fanotify_mark]          = wrap_fanotify_mark,
    [SYS_name_to_handle_at]      = wrap_name_to_handle_at,
    [SYS_open_by_handle_at]      = wrap_open_by_handle_at,
    [SYS_clock_adjtime]          = wrap_clock_adjtime,
    [SYS_syncfs]                 = wrap_syncfs,
    [SYS_process_vm_readv]       = wrap_process_vm_readv,
    [SYS_process_vm_writev]      = wrap_process_vm_writev,
    [SYS_kcmp]                   = wrap_kcmp,
    [SYS_sched_setattr]          = wrap_sched_setattr,
    [SYS_sched_getattr]          = wrap_sched_getattr,
    [SYS_renameat2]              = wrap_renameat2,
    [SYS_getrandom]              = wrap_getrandom,
    [SYS_memfd_create]           = wrap_memfd_create,
    [SYS_bpf]                    = wrap_bpf,
    [SYS_execveat]               = sys_execveat,
    [SYS_userfaultfd]            = wrap_userfaultfd,
    [SYS_mlock2]                 = wrap_mlock2,
    [SYS_copy_file_range]        = wrap_copy_file_range,
    [SYS_preadv2]                = wrap_preadv2,
    [SYS_pwritev2]               = wrap_pwritev2,
#ifdef HAL_STATX
    [SYS_statx]                  = wrap_statx,
#endif
    [SYS_pidfd_send_signal]      = wrap_pidfd_send_signal,
    [SYS_io_uring_setup]         = wrap_io_uring_setup,
    [SYS_io_uring_enter]         = wrap_io_uring_enter,
    [SYS_io_uring_register]      = wrap_io_uring_register,
    [SYS_open_tree]              = wrap_open_tree,
    [SYS_mount_setattr]          = wrap_mount_setattr,
    [SYS_move_mount]             = wrap_move_mount,
    [SYS_fsopen]                 = wrap_fsopen,
    [SYS_fsconfig]               = wrap_fsconfig,
    [SYS_fsmount]                = wrap_fsmount,
    [SYS_fspick]                 = wrap_fspick,
    [SYS_pidfd_open]             = wrap_pidfd_open,
    [SYS_pidfd_getfd]            = wrap_pidfd_getfd,
    [SYS_close_range]            = wrap_close_range,
    [SYS_openat2]                = wrap_openat2,
    [SYS_faccessat2]             = wrap_faccessat2,
    [SYS_epoll_pwait2]           = wrap_epoll_pwait2,
};

/* Malou 没有 Linux 构建树。仅导出本次构建实际注册的接口组，供用户态
 * 以 Kconfig 文本格式查询。未声明的功能不作推断。 */
size_t syscall_config_text(char *dst, size_t capacity) {
    static const struct {
        const char *line;
        unsigned nr[3];
    } features[] = {
        {"CONFIG_EVENTFD=y\n", {SYS_eventfd2}},
        {"CONFIG_TIMERFD=y\n", {SYS_timerfd_create, SYS_timerfd_settime, SYS_timerfd_gettime}},
        {"CONFIG_SIGNALFD=y\n", {SYS_signalfd4}},
        {"CONFIG_EPOLL=y\n", {SYS_epoll_create1, SYS_epoll_ctl, SYS_epoll_pwait}},
        {"CONFIG_INOTIFY_USER=y\n", {SYS_inotify_init1, SYS_inotify_add_watch, SYS_inotify_rm_watch}},
        {"CONFIG_DNOTIFY=y\n", {SYS_fcntl, SYS_rt_sigaction}},
        {"CONFIG_FUTEX=y\n", {SYS_futex}},
        {"CONFIG_POSIX_MQUEUE=y\n", {SYS_mq_open, SYS_mq_timedsend, SYS_mq_timedreceive}},
    };
    size_t used = 0;
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); i++) {
        int enabled = 1;
        for (unsigned j = 0; j < 3 && features[i].nr[j]; j++)
            if (!syscall_table[features[i].nr[j]]) enabled = 0;
        if (!enabled) continue;
        size_t n = kstrlen(features[i].line);
        if (n > capacity - used) break;
        kmemcpy(dst + used, features[i].line, n);
        used += n;
    }
    return used;
}

/**
 * dispatch_trap() - 将用户陷入分派为定时器、缺页或 O(1) 函数指针表系统调用。
 * @frame: 输入输出；当前任务的寄存器帧，不可为 NULL。
 *
 * exit/exit_group 与 rt_sigreturn 直接修改任务状态或恢复完整寄存器帧，
 * 单独拦截以避免外层覆盖返回值寄存器 a0。
 * Context: 用户陷入上下文；分发的系统调用可能登记阻塞等待；
 * 调用者必须保证 current、陷入帧及调度状态一致。
 */
void dispatch_trap(struct trap_frame *frame) {
    enum hal_trap_kind kind = hal_tf_kind(frame);
    if (kind == HAL_TRAP_TIMER) {
        /* A timer may just wake a sleeper. Only the scheduler knows if
         * this task has exhausted its own CPU time slice. */
        schedule_requested = 1;
        return;
    }
#ifdef HAL_PLIC
    if (kind == HAL_TRAP_EXT_IRQ) {
        uint32_t irq = hal_plic_claim();
        if (irq) {
            if (irq >= 1 && irq <= 8) block_handle_irq();
            hal_plic_complete(irq);
        }
        return;
    }
#endif
    if (kind == HAL_TRAP_ILLEGAL) {
        if (!task_fp_handle_trap(frame)) return;
    }
    if (kind == HAL_TRAP_PAGE_EXEC || kind == HAL_TRAP_PAGE_READ || kind == HAL_TRAP_PAGE_WRITE) {
        uint64_t access = kind == HAL_TRAP_PAGE_EXEC ? MM_EXEC : kind == HAL_TRAP_PAGE_READ ? MM_READ : MM_WRITE;
        if (current->mm->uffds && uffd_handle_fault(hal_tf_fault_address(frame), access)) return;
        if (!mm_fault(current->mm, hal_tf_fault_address(frame), access)) return;
        signal_page_fault(hal_tf_fault_address(frame), access);
        return;
    }
    if (kind != HAL_TRAP_SYSCALL) {
        log_text("M1 user fault cause="); log_hex(hal_tf_raw_cause(frame));
        log_text(" pc="); log_hex(hal_tf_get_pc(frame));
        log_text(" address="); log_hex(hal_tf_fault_address(frame)); log_text("\n");
        task_finish(-1);
        return;
    }
    hal_tf_advance_syscall_pc(frame);
    uint64_t number = hal_tf_syscall_nr(frame);
#ifdef M1_BASIC_TEST
    log_text("M1 syscall nr="); log_dec(number);
    log_text(" a0="); log_hex(hal_tf_syscall_arg(frame, 0));
    log_text(" a1="); log_hex(hal_tf_syscall_arg(frame, 1)); log_text("\n");
#endif
    if (number == SYS_exit || number == SYS_exit_group) {
        int64_t status = (int32_t)(uint32_t)hal_tf_syscall_arg(frame, 0);
#ifdef M1_BASIC_TEST
        log_text("M1 user exit code="); log_dec((uint32_t)status); log_text("\n");
#endif
        if (number == SYS_exit_group) finish_task_group(current, status, 0);
        else task_finish(status);
        return;
    }
    if (number == SYS_rt_sigreturn) {
        if (sys_rt_sigreturn(frame)) finish_task_group(current, 128 + 11, 11);
        return;
    }
    if (number < SYS_TABLE_SIZE && syscall_table[number]) {
        int64_t result = syscall_table[number](frame);
        if (current->fan_wait) {
            /* 等待权限应答的原调用保留参数。重试完毕（包括路径失效）再放掉引用。 */
            if (current->state == TASK_SLEEPING && current->wait_reason == WAIT_FANOTIFY)
                return;
            fanotify_cancel(current);
        }
        hal_tf_set_ret(frame, (uint64_t)result);
        return;
    }
#if defined(M3_PTHREAD_PROBE) || defined(M4_TRACE_ENOSYS)
    log_text("ENOSYS nr="); log_dec(number); log_text(" a0="); log_hex(hal_tf_syscall_arg(frame, 0));
    log_text("\n"); log_flush();
#endif
    hal_tf_set_ret(frame, (uint64_t)-38); /* ENOSYS */
}
