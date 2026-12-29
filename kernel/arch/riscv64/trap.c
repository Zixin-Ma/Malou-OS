/*
 * RISC-V64 陷入（Trap）上下文与信号帧管理模块
 * 负责 stvec 切换、陷入原因解码、系统调用参数/返回值读写以及 rt_sigframe 构造与恢复。
 */
#include <hal/hal.h>
#include "private.h"

/* 编译期校验 trap_frame 大小与 user.S 汇编偏移完全一致 */
_Static_assert(sizeof(struct trap_frame) == 560, "RV64 trap save size");
_Static_assert(offsetof(struct trap_frame, sepc) == 256, "RV64 PC save slot");
_Static_assert(offsetof(struct trap_frame, f) == 288, "RV64 FP save slot");
_Static_assert(offsetof(struct trap_frame, fcsr) == 544, "RV64 FCSR save slot");

extern void user_trap_entry(void);
extern void supervisor_timer_entry(void);
extern void hal_fp_save_raw(uint64_t *buf);
extern void hal_fp_restore_raw(const uint64_t *buf);
static void (*fatal_trap)(uint64_t, uint64_t);

static void boot_trap(void) __attribute__((interrupt("supervisor"), aligned(4)));
/**
 * boot_trap() - 将启动期无法恢复的陷入交给故障回调并关机。
 *
 * Context: S-mode 陷入上下文；不可休眠；不获取锁。回调必须可在陷入上下文运行。
 */
static void boot_trap(void) {
    uint64_t cause, pc, address;
    hal_trap_fault_state(&cause, &pc, &address);
    (void)address;
    if (fatal_trap) fatal_trap(cause, pc);
    hal_shutdown(1);
}

/**
 * hal_trap_init() - 注册启动期致命陷入回调并将 stvec 指向 boot_trap。
 * @fatal: 输入只读；内核未捕获异常时调用的回调，可为 NULL（为 NULL 时直接关机）。
 *
 * 注意：实现直接写入全局静态变量 fatal_trap 且无锁保护，仅可在启动单核初始化阶段调用。
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_trap_init(void (*fatal)(uint64_t, uint64_t)) {
    fatal_trap = fatal;
    __asm__ volatile("csrw stvec, %0" :: "r"(boot_trap));
}
/**
 * hal_trap_set_user_handler() - 将 stvec 切换为用户态陷入统一入口 user_trap_entry。
 *
 * Context: 进程/调度上下文（进入用户态前，关中断）；不可休眠；不获取锁。
 */
void hal_trap_set_user_handler(void) {
    __asm__ volatile("csrw stvec, %0" :: "r"(user_trap_entry) : "memory");
}
/**
 * hal_trap_set_timer_handler() - 将 stvec 切换为内核态定时器等待入口 supervisor_timer_entry。
 *
 * 仅配合 hal_timer_wait_until() 在内核态 WFI 期间捕获 S-mode 定时器中断。
 * Context: 调度空闲等待上下文（关中断）；不可休眠；不获取锁。
 */
void hal_trap_set_timer_handler(void) {
    __asm__ volatile("csrw stvec, %0" :: "r"(supervisor_timer_entry) : "memory");
}
/**
 * hal_trap_fault_state() - 读取当前硬件陷入控制状态寄存器（scause/sepc/stval）。
 * @cause: 输出，可为 NULL；非 NULL 时写入 scause 原始值。
 * @pc: 输出，可为 NULL；非 NULL 时写入 sepc 陷入指令地址。
 * @address: 输出，可为 NULL；非 NULL 时写入 stval 故障地址或非法指令编码。
 *
 * Context: 陷入/异常处理上下文；不可休眠，中断安全；不获取锁。
 */
void hal_trap_fault_state(uint64_t *cause, uint64_t *pc, uint64_t *address) {
    if (cause) __asm__ volatile("csrr %0, scause" : "=r"(*cause));
    if (pc) __asm__ volatile("csrr %0, sepc" : "=r"(*pc));
    if (address) __asm__ volatile("csrr %0, stval" : "=r"(*address));
}
/**
 * hal_tf_kind() - 将 trap_frame 中的原始 scause 解码为架构无关陷入类别。
 * @tf: 输入只读；指向当前任务内核栈上的有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应的 enum hal_trap_kind 枚举值。
 */
enum hal_trap_kind hal_tf_kind(const struct trap_frame *tf) {
    switch (tf->scause) {
    case (1UL << 63) | 5UL: return HAL_TRAP_TIMER;
    case (1UL << 63) | 9UL: return HAL_TRAP_EXT_IRQ;
    case 2: return HAL_TRAP_ILLEGAL;
    case 8: return HAL_TRAP_SYSCALL;
    case 12: return HAL_TRAP_PAGE_EXEC;
    case 13: return HAL_TRAP_PAGE_READ;
    case 15: return HAL_TRAP_PAGE_WRITE;
    default: return HAL_TRAP_OTHER;
    }
}
/**
 * hal_tf_fault_address() - 读取 trap_frame 保存的缺页/故障虚拟地址（stval）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 原始 stval 寄存器的 64 位值。
 */
uint64_t hal_tf_fault_address(const struct trap_frame *tf) { return tf->stval; }
/**
 * hal_tf_raw_cause() - 读取 trap_frame 保存的原始陷入原因寄存器（scause）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 原始 scause 寄存器的 64 位值。
 */
uint64_t hal_tf_raw_cause(const struct trap_frame *tf) { return tf->scause; }
/**
 * hal_tf_syscall_nr() - 提取系统调用号（RV64 a7/x17）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 系统调用陷入上下文；不可休眠，中断安全；不获取锁。
 * Return: 用户态传入的系统调用号。
 */
uint64_t hal_tf_syscall_nr(const struct trap_frame *tf) { return tf->x[17]; }
/**
 * hal_tf_syscall_arg() - 提取第 idx 个系统调用参数（RV64 a0-a5）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 * @idx: 输入只读；参数序号，有效范围 0..5，超出范围时返回 0。
 *
 * Context: 系统调用陷入上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应参数寄存器的 64 位原始值；idx >= 6 时返回 0。
 */
uint64_t hal_tf_syscall_arg(const struct trap_frame *tf, unsigned idx) {
    return idx < 6 ? tf->x[10 + idx] : 0;
}
/**
 * hal_tf_set_ret() - 写入系统调用返回值寄存器（RV64 a0/x10）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @value: 输入只读；返回值或负 errno 的无符号表示。
 *
 * Context: 系统调用或唤醒上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_ret(struct trap_frame *tf, uint64_t value) { tf->x[10] = value; }
/**
 * hal_tf_get_pc() - 读取用户态返回程序计数器（sepc）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入或调度上下文；不可休眠，中断安全；不获取锁。
 * Return: 保存的 sepc 地址。
 */
uint64_t hal_tf_get_pc(const struct trap_frame *tf) { return tf->sepc; }
/**
 * hal_tf_set_pc() - 修改用户态返回程序计数器（sepc）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @pc: 输入只读；目标用户态虚拟指令地址。
 *
 * Context: 陷入、信号投递或阻塞回退上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_pc(struct trap_frame *tf, uint64_t pc) { tf->sepc = pc; }
/**
 * hal_tf_get_sp() - 读取用户态栈指针寄存器（RV64 sp/x2）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入或信号处理上下文；不可休眠，中断安全；不获取锁。
 * Return: 用户态栈指针地址。
 */
uint64_t hal_tf_get_sp(const struct trap_frame *tf) { return tf->x[2]; }
/**
 * hal_tf_set_sp() - 设置用户态栈指针寄存器（RV64 sp/x2）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @sp: 输入只读；目标用户态栈地址（ABI 要求 16 字节对齐）。
 *
 * Context: clone/execve/信号帧构造上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_sp(struct trap_frame *tf, uint64_t sp) { tf->x[2] = sp; }
/**
 * hal_tf_set_tls() - 设置用户态线程局部存储指针（RV64 tp/x4）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @tls: 输入只读；CLONE_SETTLS 指定的用户态 TLS 基址。
 *
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_tls(struct trap_frame *tf, uint64_t tls) { tf->x[4] = tls; }
/**
 * hal_tf_advance_syscall_pc() - 将 sepc 前进一条 ecall 指令长度（4 bytes）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 系统调用分发或超时/信号唤醒上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_advance_syscall_pc(struct trap_frame *tf) { tf->sepc += 4; }
/**
 * struct rv64_signal_frame - RISC-V64 用户态 rt_sigframe 的固定布局。
 * @info: 128 字节 siginfo_t 镜像；由内核填充并复制至用户栈。
 * @uc: ucontext 镜像，包含信号掩码、通用与浮点寄存器；信号返回时从用户栈读取。
 *
 * 本结构仅在信号投递或恢复期间有效；调用者必须先验证用户缓冲区。
 */
struct rv64_signal_frame {
    uint8_t info[128];
    struct {
        uint64_t flags, link;
        uint64_t stack[3];
        uint64_t mask;
        uint8_t unused[128];
        struct {
            uint64_t regs[32];
            union {
                struct { uint64_t f[32]; uint32_t fcsr; } d;
                uint8_t reserved[528];
            } fp;
        } context;
    } uc;
};
_Static_assert(sizeof(struct rv64_signal_frame) == 1088, "RV64 rt signal frame size");
_Static_assert(offsetof(struct rv64_signal_frame, uc.context) == 304,
               "RV64 signal context offset");

/**
 * hal_signal_frame_size() - 查询架构实时信号帧（rt_sigframe）占用字节数。
 *
 * Context: 信号投递与 rt_sigreturn 上下文；不可休眠，中断安全；不获取锁。
 * Return: 信号帧大小（单位 bytes，RV64 固定为 1088）。
 */
size_t hal_signal_frame_size(void) { return sizeof(struct rv64_signal_frame); }
/**
 * hal_signal_trampoline() - 生成用户态信号返回跳板机器码（li a7,139; ecall）。
 * @instructions: 输出；2 个 uint32_t 指令槽，不可为 NULL。
 *
 * 调用者写入用户可执行页后必须调用 hal_icache_sync()。
 * Context: prepare_user_return 首次构造跳板页时；不可休眠；不获取锁。
 */
void hal_signal_trampoline(uint32_t instructions[2]) {
    instructions[0] = (139U << 20) | (17U << 7) | 0x13U;
    instructions[1] = 0x00000073U;
}
/* 构造 RISC-V64 rt_sigframe：填充 siginfo（含 si_code/si_pid/si_uid）与 ucontext，并切换控制流到信号处理函数 */
/**
 * hal_tf_setup_signal() - 构造用户态实时信号帧并将控制流切换至信号处理函数。
 * @tf: 输入输出；当前任务 trap_frame，不可为 NULL；将被改写为 handler 入口与参数寄存器。
 * @frame_buffer: 输出；内核临时信号帧缓冲，大小必须不小于 hal_signal_frame_size()，不可为 NULL。
 * @user_frame: 输入只读；16 字节对齐的用户态目标信号帧基址。
 * @handler: 输入只读；用户态信号处理函数入口地址。
 * @restorer: 输入只读；信号返回跳板地址（写入 ra/x1，触发 rt_sigreturn）。
 * @signal: 输入只读；待投递信号编号，有效范围 1..64。
 * @saved_mask: 输入只读；投递前的 64 位信号屏蔽位掩码。
 * @sender_pid: 输入只读；发送方进程 tgid，写入 siginfo_t 的 si_pid。
 * @sender_uid: 输入只读；发送方用户 uid，写入 siginfo_t 的 si_uid。
 * @si_code: 输入只读；siginfo_t 的 si_code（如 SI_TKILL=-6、SI_USER=0）。
 *
 * 调用者必须在返回后将 frame_buffer 拷贝至 user_frame。
 * Context: prepare_user_return 上下文（关中断）；不可休眠；不获取锁。
 */
void hal_tf_setup_signal(struct trap_frame *tf, void *frame_buffer,
                         uint64_t user_frame, uint64_t handler,
                         uint64_t restorer, unsigned signal,
                         uint64_t saved_mask, uint32_t sender_pid,
                         uint32_t sender_uid, int32_t si_code) {
    struct rv64_signal_frame *frame = frame_buffer;
    uint8_t *bytes = frame_buffer;
    for (size_t i = 0; i < sizeof(*frame); i++) bytes[i] = 0;
    /* siginfo_t 标准偏移：0=si_signo, 4=si_errno, 8=si_code, 16=si_pid, 20=si_uid */
    *(int32_t *)frame->info = (int32_t)signal;
    *(int32_t *)(frame->info + 8) = si_code;
    *(int32_t *)(frame->info + 16) = (int32_t)sender_pid;
    *(uint32_t *)(frame->info + 20) = sender_uid;
    frame->uc.mask = saved_mask;
    frame->uc.context.regs[0] = tf->sepc;
    for (unsigned i = 1; i < 32; i++) frame->uc.context.regs[i] = tf->x[i];
    for (unsigned i = 0; i < 32; i++) frame->uc.context.fp.d.f[i] = tf->f[i];
    frame->uc.context.fp.d.fcsr = (uint32_t)tf->fcsr;
    tf->sepc = handler;
    tf->x[1] = restorer;
    tf->x[2] = user_frame;
    tf->x[10] = signal;
    tf->x[11] = user_frame;
    tf->x[12] = user_frame + offsetof(struct rv64_signal_frame, uc);
}
/* 从用户态信号帧恢复被中断的寄存器上下文（通用寄存器、PC、浮点寄存器与信号掩码） */
/**
 * hal_tf_restore_signal() - 从用户态拷贝入的信号帧恢复寄存器上下文与信号掩码。
 * @tf: 输出；待恢复的当前任务 trap_frame，不可为 NULL。
 * @frame_buffer: 输入只读；已通过 copy_user_in 读入的信号帧缓冲，不可为 NULL。
 * @saved_mask: 输出；接收恢复后的 64 位信号屏蔽掩码，不可为 NULL。
 *
 * 会校验恢复后的 pc 与 sp 均低于 HAL_USER_TOP，防止伪造信号帧跳转到内核地址。
 * Context: sys_rt_sigreturn 上下文；不可休眠；不获取锁。
 * Return: 0 表示恢复成功；-1 表示信号帧中的 pc 或 sp 超出用户地址空间。
 */
int hal_tf_restore_signal(struct trap_frame *tf, const void *frame_buffer,
                           uint64_t *saved_mask) {
    const struct rv64_signal_frame *frame = frame_buffer;
    uint64_t pc = frame->uc.context.regs[0];
    uint64_t sp = frame->uc.context.regs[2];
    if (pc >= HAL_USER_TOP || sp >= HAL_USER_TOP) return -1;
    *saved_mask = frame->uc.mask;
    tf->sepc = pc;
    for (unsigned i = 1; i < 32; i++) tf->x[i] = frame->uc.context.regs[i];
    for (unsigned i = 0; i < 32; i++) tf->f[i] = frame->uc.context.fp.d.f[i];
    tf->fcsr = frame->uc.context.fp.d.fcsr;
    return 0;
}
/* 按 RISC-V64 Linux ABI 提取 clone(220) 参数：a0=flags, a1=stack, a2=ptid, a3=tls, a4=ctid */
/**
 * hal_extract_clone_args() - 按目标架构 ABI 从 trap_frame 提取归一化 clone 参数。
 * @tf: 输入只读；当前任务 trap_frame，不可为 NULL。
 * @out: 输出；接收归一化参数的结构体，不可为 NULL。
 *
 * RV64 参数顺序为 flags(a0), stack(a1), ptid(a2), tls(a3), ctid(a4)。
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_extract_clone_args(const struct trap_frame *tf, struct clone_args *out) {
    out->flags = tf->x[10]; out->stack = tf->x[11];
    out->parent_tid = tf->x[12]; out->tls = tf->x[13]; out->child_tid = tf->x[14];
}
/**
 * hal_tf_copy_fp() - 复制浮点寄存器组与控制状态。
 * @dst: 输出；有效的目标陷入帧，不可为 NULL。
 * @src: 输入只读；有效的源陷入帧，不可为 NULL。
 *
 * Context: 任务上下文复制；不可休眠；不获取锁。调用者必须串行化两帧的访问。
 */
void hal_tf_copy_fp(struct trap_frame *dst, const struct trap_frame *src) {
    for (unsigned i = 0; i < 32; i++) dst->f[i] = src->f[i];
    dst->fcsr = src->fcsr;
}
/**
 * hal_tf_on_kernel_stack() - 计算任务内核栈顶对应的 trap_frame 存放地址。
 * @stack_top: 输入只读；16 字节对齐的任务内核栈顶地址，不可为 NULL。
 *
 * Context: 任务初始化与 clone 上下文；不可休眠，中断安全；不获取锁。
 * Return: 位于 stack_top 下方 sizeof(struct trap_frame) 处的指针。
 */
struct trap_frame *hal_tf_on_kernel_stack(void *stack_top) {
    return (struct trap_frame *)((uintptr_t)stack_top - sizeof(struct trap_frame));
}
/**
 * hal_tf_clone() - 完整复制整数、浮点与控制状态 trap_frame。
 * @dst: 输出；目标 trap_frame，不可为 NULL。
 * @src: 输入只读；源 trap_frame，不可为 NULL。
 *
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_clone(struct trap_frame *dst, const struct trap_frame *src) {
    uint64_t *out = (uint64_t *)dst;
    const uint64_t *in = (const uint64_t *)src;
    for (unsigned i = 0; i < sizeof(*dst) / sizeof(uint64_t); i++) out[i] = in[i];
}
/**
 * hal_tf_reset_fp() - 将 trap_frame 中的浮点寄存器组与 fcsr 清零。
 * @tf: 输入输出；execve 替换镜像后的 trap_frame，不可为 NULL。
 *
 * Context: sys_execve 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_reset_fp(struct trap_frame *tf) {
    for (unsigned i = 0; i < 32; i++) tf->f[i] = 0;
    tf->fcsr = 0;
}
/**
 * hal_fp_save() - 将当前 hart 的浮点寄存器保存到陷入帧。
 * @tf: 输出参数，目标陷入帧；NULL 无操作。
 * Context: 懒 FP 所有者切换路径；不休眠；
 * 调用者必须保证当前硬件寄存器属于此任务。
 */
void hal_fp_save(struct trap_frame *tf) {
    if (tf) hal_fp_save_raw(tf->f);
}
/**
 * hal_fp_restore() - 从陷入帧恢复当前 hart 的浮点寄存器。
 * @tf: 输入参数，来源陷入帧；NULL 无操作。
 * Context: 懒 FP 陷入路径；不休眠；调用者必须串行化 FP 所有者。
 */
void hal_fp_restore(const struct trap_frame *tf) {
    if (tf) hal_fp_restore_raw(tf->f);
}
/**
 * hal_tf_fp_is_off() - 检查陷入帧的 FS 状态是否关闭。
 * @tf: 输入参数，陷入帧；NULL 视为关闭。
 * Context: 陷入处理路径；不休眠，不获取锁。
 * Return: FS 为 Off 或帧为空返回 1，否则返回 0。
 */
int hal_tf_fp_is_off(const struct trap_frame *tf) {
    return !tf || (tf->sstatus & 0x6000UL) == 0;
}
/**
 * hal_tf_fp_set_off() - 标记任务下次使用 FP 时应触发陷入。
 * @tf: 输入输出参数，目标陷入帧；NULL 无操作。
 * Context: 懒 FP 所有者切换路径；不休眠；调用者须独占该帧。
 */
void hal_tf_fp_set_off(struct trap_frame *tf) {
    if (tf) tf->sstatus &= ~0x6000UL;
}
/**
 * hal_tf_fp_set_clean() - 标记陷入帧的 FP 状态已装入且干净。
 * @tf: 输入输出参数，目标陷入帧；NULL 无操作。
 * Context: FP 状态恢复后；不休眠；调用者须独占该帧。
 */
void hal_tf_fp_set_clean(struct trap_frame *tf) {
    if (tf) tf->sstatus = (tf->sstatus & ~0x6000UL) | 0x4000UL;
}

/**
 * struct ex_table_entry - 可恢复访存指令与修复入口的映射。
 * @pc: 可能触发用户访存故障的内核指令地址。
 * @fixup: 故障不可修复时跳转的内核指令地址。
 *
 * 链接器构建只读异常表，陷入处理期间不修改。
 */
struct ex_table_entry {
    uint64_t pc;
    uint64_t fixup;
};

extern const struct ex_table_entry __ex_table_start[], __ex_table_end[];

/**
 * hal_ex_table_find() - 查找可恢复内核故障的修复入口。
 * @pc: 输入参数，故障指令地址。
 * Context: supervisor 陷入路径；不休眠；异常表为只读静态数据。
 * Return: 命中返回修复指令地址；未命中返回 0。
 */
uint64_t hal_ex_table_find(uint64_t pc) {
    for (const struct ex_table_entry *e = __ex_table_start; e < __ex_table_end; e++) {
        if (e->pc == pc) return e->fixup;
    }
    return 0;
}
/**
 * hal_debug_break() - 触发一条架构调试断点指令（RV64 ebreak），用于 M0 陷入自检。
 *
 * Context: 诊断测试上下文；不可休眠；不获取锁。
 */
void hal_debug_break(void) { __asm__ volatile("ebreak"); }
