/*
 * LoongArch64 异常帧、系统调用参数、信号帧与陷入分类 HAL。
 * 汇编与 C 共享 trap_frame 布局；处理程序须在有效内核栈上维护帧生命周期。
 */
#include "kernel.h"
#include "private.h"
#include "asm-layout.h"

extern char la_exception[], la_refill[];
static void (*fatal_handler)(uint64_t, uint64_t);
_Static_assert(sizeof(struct trap_frame) == LA_FRAME_SIZE, "assembly frame");
_Static_assert(offsetof(struct trap_frame, f) == 288, "FP offset");

/**
 * hal_trap_init() - 安装普通异常与 TLB refill 入口。
 * @fatal: 输入只读；内核故障回调，可为 NULL；须在内核生命周期内有效。
 * Context: 启动阶段；调用者必须排除并发陷入配置；不休眠。
 */
void hal_trap_init(void (*fatal)(uint64_t, uint64_t)) {
    fatal_handler = fatal;
    csr_write(0xc, (uintptr_t)la_exception);
    csr_write(0x88, HAL_DMA_ADDRESS(la_refill));
    csr_write(0x1e, 12); /* STLBPS */
}
/**
 * la_kernel_fault() - 将内核异常交给故障回调并请求停机。
 * Context: 异常上下文；不可休眠；不返回。
 */
void la_kernel_fault(void) {
    if (fatal_handler) fatal_handler(csr_read(5), csr_read(6));
    hal_shutdown(1);
}
/**
 * hal_trap_set_user_handler() - 保留统一异常入口的用户陷入配置接口。
 * Context: 启动或用户任务切换路径；当前 LoongArch 入口无需单独设置。
 */
void hal_trap_set_user_handler(void) {}
/**
 * hal_trap_set_timer_handler() - 保留统一异常入口的时钟配置接口。
 * Context: 定时器初始化路径；当前 LoongArch 入口无需单独设置。
 */
void hal_trap_set_timer_handler(void) {}
/**
 * hal_trap_fault_state() - 读取当前异常的原因、PC 与坏地址。
 * @cause: 输出；可为 NULL；非空时接收 CSR 异常状态。
 * @pc: 输出；可为 NULL；非空时接收异常指令地址。
 * @addr: 输出；可为 NULL；非空时接收故障虚拟地址。
 * Context: 异常诊断路径；不休眠。
 */
void hal_trap_fault_state(uint64_t *cause, uint64_t *pc, uint64_t *addr) {
    if (cause) *cause = csr_read(5);
    if (pc) *pc = csr_read(6);
    if (addr) *addr = csr_read(7);
}
/**
 * hal_tf_kind() - 将 LoongArch 异常编码归一化为 HAL 陷入种类。
 * @tf: 输入只读；仍有效的陷入帧，不可为 NULL。
 * Context: 陷入分发路径；不休眠。
 * Return: HAL_TRAP_TIMER/PAGE_READ/PAGE_WRITE/PAGE_EXEC/SYSCALL 或 OTHER。
 */
enum hal_trap_kind hal_tf_kind(const struct trap_frame *tf) {
    switch ((tf->estat >> 16) & 63) {
    case 0: return tf->estat & (1U << 11) ? HAL_TRAP_TIMER : HAL_TRAP_OTHER;
    case 1: case 5: return HAL_TRAP_PAGE_READ;
    case 2: case 4: return HAL_TRAP_PAGE_WRITE;
    case 3: case 6: return HAL_TRAP_PAGE_EXEC;
    case 11: return HAL_TRAP_SYSCALL;
    default: return HAL_TRAP_OTHER;
    }
}
/**
 * hal_tf_raw_cause() - 读取未归一化的异常状态。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * Context: 陷入诊断路径；不休眠。
 * Return: 原始 ESTAT 位值。
 */
uint64_t hal_tf_raw_cause(const struct trap_frame *tf) { return tf->estat; }
/**
 * hal_tf_fault_address() - 读取异常访问地址。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * Context: 缺页或异常诊断路径；不休眠。
 * Return: BADV 中的故障虚拟地址。
 */
uint64_t hal_tf_fault_address(const struct trap_frame *tf) { return tf->badv; }
/**
 * hal_tf_syscall_nr() - 读取用户态系统调用编号。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * Context: 系统调用分发路径；不休眠。
 * Return: a7 寄存器值。
 */
uint64_t hal_tf_syscall_nr(const struct trap_frame *tf) { return tf->r[11]; }
/**
 * hal_tf_syscall_arg() - 读取指定系统调用参数寄存器。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * @i: 输入只读；参数序号 0..5，越界时返回零。
 * Context: 系统调用分发路径；不休眠。
 * Return: 对应 a0..a5 原始值，或越界零值。
 */
uint64_t hal_tf_syscall_arg(const struct trap_frame *tf, unsigned i) { return i < 6 ? tf->r[4+i] : 0; }
/**
 * hal_tf_set_ret() - 将系统调用结果写回 a0。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * @v: 输入只读；成功值或负 errno 的原始位模式。
 * Context: 系统调用返回路径；不休眠。
 */
void hal_tf_set_ret(struct trap_frame *tf, uint64_t v) { tf->r[4] = v; }
/**
 * hal_tf_get_pc() - 读取用户返回 PC。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * Context: 陷入或信号处理路径；不休眠。
 * Return: 当前用户指令地址。
 */
uint64_t hal_tf_get_pc(const struct trap_frame *tf) { return tf->pc; }
/**
 * hal_tf_set_pc() - 设置用户返回 PC。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * @v: 输入只读；目标用户指令地址，单位为字节。
 * Context: exec、信号或陷入返回路径；不休眠。
 */
void hal_tf_set_pc(struct trap_frame *tf, uint64_t v) { tf->pc = v; }
/**
 * hal_tf_get_sp() - 读取用户栈指针。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * Context: 陷入或 clone 路径；不休眠。
 * Return: 用户栈地址，单位为字节。
 */
uint64_t hal_tf_get_sp(const struct trap_frame *tf) { return tf->r[3]; }
/**
 * hal_tf_set_sp() - 设置用户栈指针。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * @v: 输入只读；目标用户栈地址，单位为字节。
 * Context: exec 或 clone 路径；不休眠。
 */
void hal_tf_set_sp(struct trap_frame *tf, uint64_t v) { tf->r[3] = v; }
/**
 * hal_tf_set_tls() - 设置线程本地存储基址。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * @v: 输入只读；用户 TLS 地址，单位为字节。
 * Context: clone 或 exec 路径；不休眠。
 */
void hal_tf_set_tls(struct trap_frame *tf, uint64_t v) { tf->r[2] = v; }
/**
 * hal_tf_advance_syscall_pc() - 越过已处理的 syscall 指令。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * Context: 系统调用返回路径；不休眠。
 */
void hal_tf_advance_syscall_pc(struct trap_frame *tf) { tf->pc += 4; }
/**
 * hal_extract_clone_args() - 按 LoongArch 参数顺序归一化 clone 实参。
 * @tf: 输入只读；有效陷入帧，不可为 NULL。
 * @out: 输出；调用者持有的 clone_args，不可为 NULL。
 *
 * 本架构的 child_tid 与 tls 所在寄存器顺序由 HAL 统一给公共进程层。
 * Context: clone 系统调用路径；不休眠。
 */
void hal_extract_clone_args(const struct trap_frame *tf, struct clone_args *out) {
    out->flags = tf->r[4];
    out->stack = tf->r[5];
    out->parent_tid = tf->r[6];
    out->child_tid = tf->r[7];
    out->tls = tf->r[8];
}
/**
 * hal_tf_on_kernel_stack() - 在内核栈顶预留一个陷入帧。
 * @top: 输入只读；调用者持有的有效内核栈排他上界，不可为 NULL。
 * Context: 任务创建路径；不休眠。
 * Return: 栈内陷入帧位置，由任务内核栈维持生命周期。
 */
struct trap_frame *hal_tf_on_kernel_stack(void *top) { return (struct trap_frame *)top - 1; }
/**
 * hal_tf_clone() - 复制任务整数与 FP 的完整陷入帧。
 * @dst: 输出；有效目标帧，不可为 NULL。
 * @src: 输入只读；有效源帧，不可为 NULL。
 * Context: clone 任务构造路径；不休眠。
 */
void hal_tf_clone(struct trap_frame *dst, const struct trap_frame *src) { kmemcpy(dst, src, sizeof(*dst)); }
/**
 * hal_tf_copy_fp() - 仅复制陷入帧中的浮点状态。
 * @dst: 输出；有效目标帧，不可为 NULL。
 * @src: 输入只读；有效源帧，不可为 NULL。
 * Context: 任务切换或 clone 路径；不休眠。
 */
void hal_tf_copy_fp(struct trap_frame *dst, const struct trap_frame *src) {
    kmemcpy(dst->f, src->f, sizeof(dst->f));
    dst->fcc = src->fcc;
    dst->fcsr = src->fcsr;
}
/**
 * hal_tf_reset_fp() - 将新用户任务的浮点寄存器与控制状态置零。
 * @tf: 输入输出；有效陷入帧，不可为 NULL。
 * Context: exec 或任务初始化路径；不休眠。
 */
void hal_tf_reset_fp(struct trap_frame *tf) {
    kmemset(tf->f, 0, sizeof(tf->f));
    tf->fcc = tf->fcsr = 0;
}
/**
 * hal_debug_break() - 触发同步断点异常供陷入诊断使用。
 * Context: 调试路径；立即陷入，不休眠。
 */
void hal_debug_break(void) { __asm__ volatile("break 0"); }

/**
 * struct context_header - 信号扩展状态块的头部。
 * @magic: 扩展种类标记。
 * @size: 此扩展块总长度，单位为字节。
 * @padding: ABI 对齐保留值。
 */
struct context_header { uint32_t magic, size; uint64_t padding; };
/**
 * struct la_signal_frame - 用户态信号返回时恢复的 LoongArch 帧。
 * @info: 传给 SA_SIGINFO 处理器的信号编号、来源及 ABI 保留字节。
 * @uc: 用户上下文、信号掩码与通用寄存器快照。
 * @fp_info: 浮点扩展块的魔数和长度，由恢复路径校验。
 * @fp: 32 个浮点寄存器的原始位模式。
 * @fcc: 浮点条件码寄存器值。
 * @fcsr: 浮点状态与控制寄存器值。
 * @pad: ABI 对齐保留字段，初始化为零。
 * @end: 扩展链结束标记，magic 为零。
 *
 * 帧由内核构造后复制到用户栈；信号返回时重新读入并校验，
 * 调用者必须把用户缓冲视作可被修改的非可信输入。
 */
struct la_signal_frame {
    struct { int32_t signo, error, code, pad, pid; uint32_t uid; char rest[104]; } info;
    struct {
        uint64_t flags, link, stack[3], mask, unused[15];
        struct {
            uint64_t pc, regs[32];
            uint32_t flags, pad;
        } __attribute__((aligned(16))) machine;
    } uc;
    struct context_header fp_info;
    uint64_t fp[32], fcc;
    uint32_t fcsr, pad;
    struct context_header end;
};
_Static_assert(offsetof(struct la_signal_frame, uc.machine) == 304, "Linux LA sigcontext");
_Static_assert(offsetof(struct la_signal_frame, fp_info) == 576, "first extension");
/**
 * hal_signal_frame_size() - 查询本架构信号帧所需空间。
 * Context: 信号投递路径；不休眠。
 * Return: 帧大小，单位为字节。
 */
size_t hal_signal_frame_size(void) { return sizeof(struct la_signal_frame); }
/**
 * hal_signal_trampoline() - 写出调用 rt_sigreturn 的两条用户指令。
 * @code: 输出；调用者拥有且至少容纳两个 32 位指令字的缓冲区。
 * Context: 信号投递路径；不休眠；调用者负责使用户取指看到新指令。
 */
void hal_signal_trampoline(uint32_t code[2]) {
    code[0] = 0x0380000b | (139 << 10); /* ori a7, zero, __NR_rt_sigreturn */
    code[1] = 0x002b0000;                /* syscall 0 */
}
/**
 * hal_tf_setup_signal() - 生成用户信号帧并切换处理器入口寄存器。
 * @tf: 输入输出；当前任务的有效陷入帧。
 * @buf: 输出；调用者持有的完整 la_signal_frame 缓冲区。
 * @user: 输入只读；用户栈中此帧的虚拟地址，单位为字节。
 * @handler: 输入只读；用户信号处理器入口地址。
 * @restorer: 输入只读；用户返回跳板地址。
 * @sig: 输入只读；待投递信号编号。
 * @mask: 输入只读；投递前信号掩码位图。
 * @pid: 输入只读；信号来源进程编号。
 * @uid: 输入只读；信号来源用户编号。
 * @si_code: 输入只读；信号来源代码。
 * Context: 信号投递路径；调用者必须串行化任务 trap frame 与信号状态。
 */
void hal_tf_setup_signal(struct trap_frame *tf, void *buf, uint64_t user, uint64_t handler,
                         uint64_t restorer, unsigned sig, uint64_t mask, uint32_t pid,
                         uint32_t uid, int32_t si_code) {
    struct la_signal_frame *s = buf;
    kmemset(s, 0, sizeof(*s));
    s->info.signo = sig; s->info.code = si_code; s->info.pid = pid; s->info.uid = uid;
    s->uc.mask = mask;
    s->uc.machine.pc = tf->pc;
    s->uc.machine.flags = 1;
    kmemcpy(s->uc.machine.regs, tf->r, sizeof(tf->r));
    s->fp_info.magic = 0x46505501;
    s->fp_info.size = offsetof(struct la_signal_frame, end) - offsetof(struct la_signal_frame, fp_info);
    kmemcpy(s->fp, tf->f, sizeof(tf->f));
    s->fcc = tf->fcc; s->fcsr = tf->fcsr;
    tf->pc = handler;
    tf->r[1] = restorer;
    tf->r[3] = user;
    tf->r[4] = sig; tf->r[5] = user; tf->r[6] = user + offsetof(struct la_signal_frame, uc);
}
/**
 * hal_tf_restore_signal() - 验证并恢复用户提交的信号上下文。
 * @tf: 输出；当前任务有效陷入帧。
 * @buf: 输入只读；已从用户空间复制的完整信号帧，不可为 NULL。
 * @mask: 输出；恢复后的信号掩码，不可为 NULL。
 *
 * 先校验用户 PC、栈范围和浮点扩展头，再覆盖执行现场。
 * Context: rt_sigreturn 系统调用路径；调用者必须串行化任务状态。
 * Return: 帧合法返回 0；地址或扩展格式无效返回 -1。
 */
int hal_tf_restore_signal(struct trap_frame *tf, const void *buf, uint64_t *mask) {
    const struct la_signal_frame *s = buf;
    if (s->uc.machine.pc >= HAL_USER_TOP || (s->uc.machine.pc & 3) ||
        s->uc.machine.regs[3] >= HAL_USER_TOP || s->fp_info.magic != 0x46505501 ||
        s->fp_info.size != offsetof(struct la_signal_frame, end) - offsetof(struct la_signal_frame, fp_info) ||
        s->end.magic != 0) return -1;
    tf->pc = s->uc.machine.pc;
    kmemcpy(tf->r, s->uc.machine.regs, sizeof(tf->r));
    kmemcpy(tf->f, s->fp, sizeof(tf->f));
    tf->fcc = s->fcc; tf->fcsr = s->fcsr; *mask = s->uc.mask;
    return 0;
}
