/*
 * 硬件抽象层（HAL）公共接口定义。
 * 所属子系统：kernel/include/hal（架构无关层与 arch/riscv64 实现之间的唯一契约边界）。
 * 对外接口：中断与 CPU 控制、内存屏障、MMIO 访问、陷入/trap_frame 与信号帧操作、
 * Sv39 页表与 TLB/ICache 维护、定时器/RTC/平台外设基址查询与关机。
 * 全局锁纪律与架构假设：启动 hart 负责早期初始化，SMP 路径通过原子引用、
 * per-CPU 状态与跨核 TLB shootdown 协调；HAL 页表与设备接口不统一持有内部锁。
 * 涉及全局状态或共享页表时，调用者必须按对应接口的锁要求串行化或关中断。
 */
#ifndef HAL_HAL_H
#define HAL_HAL_H

#include <stdint.h>
#include <stddef.h>
#include <hal/target.h>

struct trap_frame;

/**
 * struct clone_args - 架构归一化后的 clone(220) 系统调用参数。
 * @flags: 克隆标志位掩码（如 CLONE_VM/CLONE_FS/CLONE_FILES/CLONE_SIGHAND/CLONE_THREAD 等），
 *         低 8 位为退出信号；无单位；由调用者在栈上分配，仅在 sys_clone 期间有效，无需加锁。
 * @stack: 子任务用户态栈顶虚拟地址（单位 bytes），0 表示沿用父任务当前栈指针；
 *         由用户态传入，内核只读。
 * @parent_tid: 父进程 tid 写回用户态虚拟地址，允许为 0（仅 CLONE_PARENT_SETTID 时使用）；
 *              调用方必须经 copy_user_out 校验后访问。
 * @tls: 子任务线程局部存储基址（RV64 写入 tp/x4），仅 CLONE_SETTLS 时有效，0 合法；
 *       无所有权转移。
 * @child_tid: 子任务 tid 写回与退出清零的用户态虚拟地址，允许为 0（CLONE_CHILD_SETTID/CLEARTID 使用）；
 *             生命周期随子任务 clear_tid_address。
 */
struct clone_args {
    uint64_t flags, stack, parent_tid, tls, child_tid;
};

/**
 * enum hal_trap_kind - 架构无关的陷入原因分类。
 * @HAL_TRAP_SYSCALL: 用户态系统调用陷入（RV64 scause=8）。
 * @HAL_TRAP_PAGE_EXEC: 取指缺页异常（RV64 scause=12）。
 * @HAL_TRAP_PAGE_READ: 读数据缺页异常（RV64 scause=13）。
 * @HAL_TRAP_PAGE_WRITE: 写数据缺页异常（RV64 scause=15，含 COW 写保护触发）。
 * @HAL_TRAP_TIMER: S-mode 定时器中断（RV64 scause=(1<<63)|5）。
 * @HAL_TRAP_OTHER: 其余未归类的异常或中断。
 */
enum hal_trap_kind {
    HAL_TRAP_SYSCALL,
    HAL_TRAP_PAGE_EXEC,
    HAL_TRAP_PAGE_READ,
    HAL_TRAP_PAGE_WRITE,
    HAL_TRAP_TIMER,
    HAL_TRAP_EXT_IRQ,
    HAL_TRAP_ILLEGAL,
    HAL_TRAP_OTHER
};

/**
 * typedef hal_irq_state - 保存与恢复中断使能状态的不透明句柄。
 * 语义：编码保存前 S-mode 中断使能位（RV64 为 sstatus.SIE，有效值 0 或 2）。
 * 生命周期：由 hal_irq_save() 返回并仅在当前核同一调用栈帧内传给 hal_irq_restore()；
 * 本类型按值传递，无共享状态，无需加锁。
 */
/* Interrupt state is an opaque value returned by save and accepted by restore. */
typedef uintptr_t hal_irq_state;
/**
 * hal_irq_enable() - 开启当前核 S-mode 全局中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_enable(void);
/**
 * hal_irq_disable() - 关闭当前核 S-mode 全局中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_disable(void);
/**
 * hal_irq_save() - 原子保存当前中断使能状态并关闭 S-mode 中断。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 供 hal_irq_restore() 恢复的不透明状态值。
 */
hal_irq_state hal_irq_save(void);
/**
 * hal_irq_restore() - 恢复由 hal_irq_save() 保存的中断使能状态。
 * @state: 输入只读；此前由当前核 hal_irq_save() 返回的不透明状态值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_irq_restore(hal_irq_state state);
/**
 * hal_hart_id() - 读取当前核的硬件线程号（hart ID）。
 *
 * 调用者必须已在启动阶段调用过 hal_cpu_init() 初始化 tp 寄存器。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 当前核启动时由 OpenSBI 传入的 hart ID。
 */
uint64_t hal_hart_id(void);
/**
 * hal_cpu_init() - 初始化当前核的每核寄存器标识（RV64 写入 tp）。
 * @boot_hart: 输入只读；OpenSBI 传入的当前核 hart ID。
 *
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_cpu_init(uint64_t boot_hart);
/**
 * hal_wfi() - 令当前核进入低功耗等待中断状态（WFI）。
 *
 * Context: 进程/空闲或次核停驻上下文；不获取锁；可能阻塞至下一中断到达。
 */
void hal_wfi(void);
/**
 * hal_mb() - 执行全向内存屏障（fence rw, rw）。
 *
 * 用于在 DMA/VirtIO 共享描述符与 MMIO 通知之间禁止读写越界重排。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mb(void);
/**
 * hal_rmb() - 执行读内存屏障（fence r, rw）。
 *
 * 确保先前对设备完成环（used ring）的读取先于后续负载读取生效。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_rmb(void);
/**
 * hal_wmb() - 执行写内存屏障（fence w, rw）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_wmb(void);
/**
 * hal_mmio_read8() - 从 MMIO 寄存器读取 8 位无符号值。
 * @address: 输入只读；已映射的有效 MMIO 寄存器地址（单位 bytes）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 8 位值。
 */
uint8_t hal_mmio_read8(uintptr_t address);
/**
 * hal_mmio_read16() - 从 MMIO 寄存器读取 16 位无符号值。
 * @address: 输入只读；2 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 16 位值。
 */
uint16_t hal_mmio_read16(uintptr_t address);
/**
 * hal_mmio_read32() - 从 MMIO 寄存器读取 32 位无符号值。
 * @address: 输入只读；4 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 32 位值。
 */
uint32_t hal_mmio_read32(uintptr_t address);
/**
 * hal_mmio_read64() - 从 MMIO 寄存器读取 64 位无符号值。
 * @address: 输入只读；8 字节对齐的有效 MMIO 寄存器地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 寄存器当前 64 位值。
 */
uint64_t hal_mmio_read64(uintptr_t address);
/**
 * hal_mmio_write8() - 向 MMIO 寄存器写入 8 位无符号值。
 * @address: 输入只读；已映射的有效 MMIO 寄存器地址。
 * @value: 输入只读；待写入的 8 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write8(uintptr_t address, uint8_t value);
/**
 * hal_mmio_write16() - 向 MMIO 寄存器写入 16 位无符号值。
 * @address: 输入只读；2 字节对齐的有效 MMIO 寄存器地址。
 * @value: 输入只读；待写入的 16 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write16(uintptr_t address, uint16_t value);
/**
 * hal_mmio_write32() - 向 MMIO 寄存器写入 32 位无符号值。
 * @address: 输入只读；4 字节对齐的有效 MMIO 寄存器地址。
 * @value: 输入只读；待写入的 32 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write32(uintptr_t address, uint32_t value);
/**
 * hal_mmio_write64() - 向 MMIO 寄存器写入 64 位无符号值。
 * @address: 输入只读；8 字节对齐的有效 MMIO 寄存器地址。
 * @value: 输入只读；待写入的 64 位数值。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_mmio_write64(uintptr_t address, uint64_t value);

/**
 * hal_trap_init() - 注册启动期致命陷入回调并将 stvec 指向 boot_trap。
 * @fatal: 输入只读；内核未捕获异常时调用的回调，可为 NULL（为 NULL 时直接关机）。
 *
 * 注意：实现直接写入全局静态变量 fatal_trap 且无锁保护，仅可在启动单核初始化阶段调用。
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_trap_init(void (*fatal)(uint64_t cause, uint64_t pc));
/**
 * hal_trap_set_user_handler() - 将 stvec 切换为用户态陷入统一入口 user_trap_entry。
 *
 * Context: 进程/调度上下文（进入用户态前，关中断）；不可休眠；不获取锁。
 */
void hal_trap_set_user_handler(void);
/**
 * hal_trap_set_timer_handler() - 将 stvec 切换为内核态定时器等待入口 supervisor_timer_entry。
 *
 * 仅配合 hal_timer_wait_until() 在内核态 WFI 期间捕获 S-mode 定时器中断。
 * Context: 调度空闲等待上下文（关中断）；不可休眠；不获取锁。
 */
void hal_trap_set_timer_handler(void);
/**
 * hal_trap_fault_state() - 读取当前硬件陷入控制状态寄存器（scause/sepc/stval）。
 * @cause: 输出，可为 NULL；非 NULL 时写入 scause 原始值。
 * @pc: 输出，可为 NULL；非 NULL 时写入 sepc 陷入指令地址。
 * @address: 输出，可为 NULL；非 NULL 时写入 stval 故障地址或非法指令编码。
 *
 * Context: 陷入/异常处理上下文；不可休眠，中断安全；不获取锁。
 */
void hal_trap_fault_state(uint64_t *cause, uint64_t *pc, uint64_t *address);
/**
 * hal_tf_kind() - 将 trap_frame 中的原始 scause 解码为架构无关陷入类别。
 * @tf: 输入只读；指向当前任务内核栈上的有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应的 enum hal_trap_kind 枚举值。
 */
enum hal_trap_kind hal_tf_kind(const struct trap_frame *tf);
/**
 * hal_tf_fault_address() - 读取 trap_frame 保存的缺页/故障虚拟地址（stval）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 原始 stval 寄存器的 64 位值。
 */
uint64_t hal_tf_fault_address(const struct trap_frame *tf);
/**
 * hal_tf_raw_cause() - 读取 trap_frame 保存的原始陷入原因寄存器（scause）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入分发上下文；不可休眠，中断安全；不获取锁。
 * Return: 原始 scause 寄存器的 64 位值。
 */
uint64_t hal_tf_raw_cause(const struct trap_frame *tf);
/**
 * hal_tf_syscall_nr() - 提取系统调用号（RV64 a7/x17）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 系统调用陷入上下文；不可休眠，中断安全；不获取锁。
 * Return: 用户态传入的系统调用号。
 */
uint64_t hal_tf_syscall_nr(const struct trap_frame *tf);
/**
 * hal_tf_syscall_arg() - 提取第 idx 个系统调用参数（RV64 a0-a5）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 * @idx: 输入只读；参数序号，有效范围 0..5，超出范围时返回 0。
 *
 * Context: 系统调用陷入上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应参数寄存器的 64 位原始值；idx >= 6 时返回 0。
 */
uint64_t hal_tf_syscall_arg(const struct trap_frame *tf, unsigned idx);
/**
 * hal_tf_set_ret() - 写入系统调用返回值寄存器（RV64 a0/x10）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @value: 输入只读；返回值或负 errno 的无符号表示。
 *
 * Context: 系统调用或唤醒上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_ret(struct trap_frame *tf, uint64_t value);
/**
 * hal_tf_get_pc() - 读取用户态返回程序计数器（sepc）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入或调度上下文；不可休眠，中断安全；不获取锁。
 * Return: 保存的 sepc 地址。
 */
uint64_t hal_tf_get_pc(const struct trap_frame *tf);
/**
 * hal_tf_set_pc() - 修改用户态返回程序计数器（sepc）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @pc: 输入只读；目标用户态虚拟指令地址。
 *
 * Context: 陷入、信号投递或阻塞回退上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_pc(struct trap_frame *tf, uint64_t pc);
/**
 * hal_tf_get_sp() - 读取用户态栈指针寄存器（RV64 sp/x2）。
 * @tf: 输入只读；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 陷入或信号处理上下文；不可休眠，中断安全；不获取锁。
 * Return: 用户态栈指针地址。
 */
uint64_t hal_tf_get_sp(const struct trap_frame *tf);
/**
 * hal_tf_set_sp() - 设置用户态栈指针寄存器（RV64 sp/x2）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @sp: 输入只读；目标用户态栈地址（ABI 要求 16 字节对齐）。
 *
 * Context: clone/execve/信号帧构造上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_sp(struct trap_frame *tf, uint64_t sp);
/**
 * hal_tf_set_tls() - 设置用户态线程局部存储指针（RV64 tp/x4）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 * @tls: 输入只读；CLONE_SETTLS 指定的用户态 TLS 基址。
 *
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_set_tls(struct trap_frame *tf, uint64_t tls);
/**
 * hal_tf_advance_syscall_pc() - 将 sepc 前进一条 ecall 指令长度（4 bytes）。
 * @tf: 输入输出；指向有效 trap_frame，不可为 NULL。
 *
 * Context: 系统调用分发或超时/信号唤醒上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_advance_syscall_pc(struct trap_frame *tf);
/**
 * hal_signal_frame_size() - 查询架构实时信号帧（rt_sigframe）占用字节数。
 *
 * Context: 信号投递与 rt_sigreturn 上下文；不可休眠，中断安全；不获取锁。
 * Return: 信号帧大小（单位 bytes，RV64 固定为 1088）。
 */
size_t hal_signal_frame_size(void);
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
/* 构造用户态实时信号帧（rt_sigframe），写入 siginfo 与 ucontext 寄存器快照 */
void hal_tf_setup_signal(struct trap_frame *tf, void *frame_buffer,
                         uint64_t user_frame, uint64_t handler,
                         uint64_t restorer, unsigned signal,
                         uint64_t saved_mask, uint32_t sender_pid,
                         uint32_t sender_uid, int32_t si_code);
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
                           uint64_t *saved_mask);
/**
 * hal_signal_trampoline() - 生成用户态信号返回跳板机器码（li a7,139; ecall）。
 * @instructions: 输出；2 个 uint32_t 指令槽，不可为 NULL。
 *
 * 调用者写入用户可执行页后必须调用 hal_icache_sync()。
 * Context: prepare_user_return 首次构造跳板页时；不可休眠；不获取锁。
 */
void hal_signal_trampoline(uint32_t instructions[2]);
/**
 * hal_extract_clone_args() - 按目标架构 ABI 从 trap_frame 提取归一化 clone 参数。
 * @tf: 输入只读；当前任务 trap_frame，不可为 NULL。
 * @out: 输出；接收归一化参数的结构体，不可为 NULL。
 *
 * RV64 参数顺序为 flags(a0), stack(a1), ptid(a2), tls(a3), ctid(a4)。
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_extract_clone_args(const struct trap_frame *tf, struct clone_args *out);
/**
 * hal_tf_copy_fp() - 仅复制浮点寄存器组（f0-f31）与 fcsr。
 * @dst: 输出；目标 trap_frame，不可为 NULL。
 * @src: 输入只读；源 trap_frame，不可为 NULL。
 *
 * Context: 进程/线程上下文复制；不可休眠，中断安全；不获取锁。
 */
/* The trap entry preserves FP state; this hook copies it for a future clone. */
void hal_tf_copy_fp(struct trap_frame *dst, const struct trap_frame *src);
/**
 * hal_tf_on_kernel_stack() - 计算任务内核栈顶对应的 trap_frame 存放地址。
 * @stack_top: 输入只读；16 字节对齐的任务内核栈顶地址，不可为 NULL。
 *
 * Context: 任务初始化与 clone 上下文；不可休眠，中断安全；不获取锁。
 * Return: 位于 stack_top 下方 sizeof(struct trap_frame) 处的指针。
 */
struct trap_frame *hal_tf_on_kernel_stack(void *stack_top);
/**
 * hal_tf_clone() - 完整复制整数、浮点与控制状态 trap_frame。
 * @dst: 输出；目标 trap_frame，不可为 NULL。
 * @src: 输入只读；源 trap_frame，不可为 NULL。
 *
 * Context: sys_clone 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_clone(struct trap_frame *dst, const struct trap_frame *src);
/**
 * hal_tf_reset_fp() - 将 trap_frame 中的浮点寄存器组与 fcsr 清零。
 * @tf: 输入输出；execve 替换镜像后的 trap_frame，不可为 NULL。
 *
 * Context: sys_execve 上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tf_reset_fp(struct trap_frame *tf);
void hal_fp_save(struct trap_frame *tf);
void hal_fp_restore(const struct trap_frame *tf);
int hal_tf_fp_is_off(const struct trap_frame *tf);
void hal_tf_fp_set_off(struct trap_frame *tf);
void hal_tf_fp_set_clean(struct trap_frame *tf);
int hal_copy_user_raw(void *dst, const void *src, size_t len);
int hal_strncpy_from_user_raw(char *dst, const char *src, size_t max_len);
uint64_t hal_ex_table_find(uint64_t pc);
/**
 * hal_enter_user() - 切换到 U-mode 运行用户程序，直至对应会话调用 hal_leave_user() 返回。
 * @entry: 输入只读；用户程序初始 PC（必须低于 HAL_USER_TOP）。
 * @stack: 输入只读；用户程序初始栈顶（16 字节对齐）。
 * @kernel_stack_top: 输入只读；根任务内核栈顶，不可为 NULL。
 *
 * 汇编实现保存内核被调用者保存寄存器，并在用户会话结束后从 hal_leave_user() 恢复返回。
 * Context: 内核驱动进程上下文（已激活目标页表与 user_set_mm）；不可在中断上下文调用；不获取锁。
 * Return: 根用户任务的退出状态码。
 */
/* Runs one user context and returns its exit status to the kernel driver. */
int64_t hal_enter_user(uint64_t entry, uint64_t stack, void *kernel_stack_top);
/**
 * hal_leave_user() - 结束当前用户态会话并将退出状态直接返回给 hal_enter_user() 调用方。
 * @status: 输入只读；根用户任务的退出状态码。
 *
 * 此函数永不返回当前调用点；调用者必须已解除用户页表激活并清理子任务。
 * Context: schedule_next() 调度上下文（关中断）；不可休眠；不获取锁。
 */
void hal_leave_user(int64_t status) __attribute__((noreturn));
/**
 * hal_debug_break() - 触发一条架构调试断点指令（RV64 ebreak），用于 M0 陷入自检。
 *
 * Context: 诊断测试上下文；不可休眠；不获取锁。
 */
void hal_debug_break(void);

/*
 * 架构无关页表权限位掩码（与硬件 PTE 位位置解耦，由 hal_pt_* 内部转换）。
 * 合法组合要求：写权限 HAL_PTE_W 必须伴随读权限 HAL_PTE_R。
 */
/* These flags express mapping permissions, not hardware PTE bit positions. */
#define HAL_PTE_R 1UL
#define HAL_PTE_W 2UL
#define HAL_PTE_X 4UL
#define HAL_PTE_U 8UL
/**
 * struct hal_page_table - 架构无关页表对象句柄。
 * @root: 顶级页表物理页（4KiB 对齐）指针；未创建或已销毁时为 NULL；
 *        由 hal_pt_create() 经 @alloc 分配，由 hal_pt_destroy() 经 @release 释放；
 *        无内部锁，调用方必须保证同一页表操作串行化。
 * @alloc: 页表页分配回调，成功返回清零的 4KiB 对齐物理页，OOM 返回 NULL；
 *         在 hal_pt_create() 至 hal_pt_destroy() 期间必须保持有效且不可为 NULL。
 * @release: 页表页及用户叶子物理页释放回调，接受可为 NULL 的指针；
 *           生命周期与 @alloc 相同。
 */
struct hal_page_table {
    void *root;
    void *(*alloc)(void);
    void (*release)(void *);
    uint16_t asid;
    uint32_t asid_gen;
    uint64_t cpu_mask;
};
/**
 * hal_pt_create() - 创建新地址空间页表并预挂载内核恒等/MMIO/RTC 映射。
 * @pt: 输出；待初始化的页表句柄，不可为 NULL。
 * @alloc: 输入只读；页帧分配回调，不可为 NULL。
 * @release: 输入只读；页帧释放回调，不可为 NULL。
 *
 * 任一初始页分配失败时自动回滚释放已分配页，不留泄漏。
 * Context: 进程/MM 创建上下文；不可休眠；不获取内部锁。
 * Return: 0 表示创建成功；-1 表示参数非法或页帧分配失败。
 */
int hal_pt_create(struct hal_page_table *pt, void *(*alloc)(void), void (*release)(void *));
/**
 * hal_pt_destroy() - 销毁页表并释放所有用户叶子页及各级页表页。
 * @pt: 输入输出；待销毁的页表句柄，允许为 NULL 或 root 为 NULL（此时为空操作）。
 *
 * @release_user: 逐个释放已撤销的用户映射及其引用，不负责页表页。
 * 调用者必须确保该页表当前未被硬件 satp 激活（先调用 hal_pt_deactivate() 或切换至其他页表）。
 * Context: 进程退出或 exec 失败回滚上下文；不可休眠；不获取内部锁。
 */
void hal_pt_destroy(struct hal_page_table *pt, void (*release_user)(void *));
/**
 * hal_pt_map() - 建立单页用户虚拟地址到物理页的映射。
 * @pt: 输入输出；有效页表句柄，不可为 NULL。
 * @va: 输入只读；HAL_PAGE_SIZE 对齐且小于 HAL_USER_TOP 的虚拟地址。
 * @page: 输入只读；HAL_PAGE_SIZE 对齐的物理页指针，不可为 NULL；所有权随映射计入页表。
 * @permissions: 输入只读；HAL_PTE_* 组合。U 单独表示不可访问的驻留页，W 必须伴随 R。
 *
 * 若目标槽位已存在有效映射则失败返回，不覆盖原映射。
 * Context: 缺页、ELF 装载或 mmap/COW 上下文；不可休眠；不获取内部锁。
 * Return: 0 表示映射成功；-1 表示参数非法、已映射或中间页表分配失败。
 */
int hal_pt_map(struct hal_page_table *pt, uint64_t va, void *page, uint64_t permissions);
/**
 * hal_pt_unmap() - 解除单页用户映射并刷新对应单页 TLB。
 * @pt: 输入输出；有效页表句柄，允许为 NULL。
 * @va: 输入只读；待解映射的用户虚拟地址（须位于 HAL_USER_TOP 之下）。
 *
 * 仅解除带 U 标志的用户叶子页，不释放物理页本身，由调用方按引用计数回收。
 * Context: munmap/brk/COW/madvise 上下文；不可休眠；不获取内部锁。
 * Return: 被解除映射的物理页基址；未映射或非用户页时返回 NULL。
 */
void *hal_pt_unmap(struct hal_page_table *pt, uint64_t va);
/**
 * hal_pt_protect() - 修改已映射用户页的读写执行权限并刷新单页 TLB。
 * @pt: 输入输出；有效页表句柄，不可为 NULL。
 * @va: 输入只读；待改权限的用户虚拟地址。
 * @permissions: 输入只读；新的 HAL_PTE_* 权限组合（W 须伴随 R）。
 *
 * Context: mprotect 或 COW 写保护/复用上下文；不可休眠；不获取内部锁。
 * Return: 0 表示更新成功；-1 表示目标未映射、非用户页或权限非法。
 */
int hal_pt_protect(struct hal_page_table *pt, uint64_t va, uint64_t permissions);
/* Permission-only batch. Serialize the address space until hal_pt_sync(),
 * including failure paths. No mapped frame may be freed in between. */
int hal_pt_protect_deferred(struct hal_page_table *pt, uint64_t va, uint64_t permissions);
void hal_pt_sync(const struct hal_page_table *pt);
/**
 * hal_pt_lookup() - 查询用户虚拟地址在指定权限下的对应物理地址。
 * @pt: 输入只读；有效页表句柄，允许为 NULL。
 * @va: 输入只读；用户虚拟地址（允许非页对齐，返回值保留页内偏移）。
 * @required: 输入只读；要求同时满足的 HAL_PTE_* 权限位掩码。
 *
 * Context: 任意内核上下文（copy_user/缺页/COW）；不可休眠，中断安全；不获取内部锁。
 * Return: 含页内偏移的物理地址；未映射或权限不足时返回 NULL。
 */
void *hal_pt_lookup(const struct hal_page_table *pt, uint64_t va, uint64_t required);
typedef int (*hal_pt_walk_cb)(uint64_t va, void *page, uint64_t perm, void *ctx);
/**
 * hal_pt_walk_user() - 遍历已经驻留的用户页表叶子项。
 * @pt: 输入只读；待遍历页表，不可在遍历期间释放。
 * @start: 输入只读；起始用户虚拟地址，单位为字节。
 * @end: 输入只读；排他上界，单位为字节。
 * @cb: 输入只读；每页回调，不可为 NULL。
 * @ctx: 输入输出；传给回调的调用者数据，可为 NULL。
 * Context: 调用者必须串行化页表更新；不获取内部锁。
 * Return: 成功返回 0；回调中止时透传其非零返回值。
 */
int hal_pt_walk_user(struct hal_page_table *pt, uint64_t start, uint64_t end,
                     hal_pt_walk_cb cb, void *ctx);
/**
 * hal_pt_activate() - 将目标页表及其 ASID 写入架构页表根寄存器。
 * @pt: 输入只读；已创建的有效页表句柄，不可为 NULL。
 *
 * RISC-V64 同代 ASID 切换免全量 TLB 刷新；代际回绕或无 ASID 时刷新。
 * Context: 进程切换或进入用户态前；调用者必须串行化 ASID 与页表生命周期；不休眠。
 */
void hal_pt_activate(const struct hal_page_table *pt);
/**
 * hal_pt_deactivate() - 关闭硬件分页（satp 置 0）回到物理地址直通模式并刷新 TLB。
 *
 * Context: 退出用户态会话返回内核驱动时；不可休眠；不获取内部锁。
 */
void hal_pt_deactivate(void);
/**
 * hal_tlb_flush_all() - 刷新当前核全部 TLB 项（sfence.vma）。
 *
 * 注意：当前仅刷新本核 TLB，尚未发送跨核 IPI shootdown。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tlb_flush_all(void);
/**
 * hal_tlb_flush_page() - 刷新当前核指定虚拟地址的单页 TLB 项。
 * @va: 输入只读；待失效的虚拟地址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_tlb_flush_page(uint64_t va);
void hal_tlb_flush_page_asid(uint64_t va, uint16_t asid);
void hal_sbi_rfence_sfence_vma_asid(uint64_t hart_mask, uint64_t start,
                                    uint64_t size, uint64_t asid);
uint64_t hal_tlb_shootdown_count(void);
/**
 * hal_icache_sync() - 同步当前核指令缓存与数据缓存（RV64 fence.i）。
 *
 * 写入用户态可执行指令（如信号跳板）后必须调用。
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 */
void hal_icache_sync(void);

/**
 * hal_timer_ticks() - 读取当前核单调递增的硬件计时器计数器（RV64 rdtime）。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 当前硬件计时器 tick 值（单位 ticks，频率由 hal_timer_freq() 给出）。
 */
uint64_t hal_timer_ticks(void);
/**
 * hal_timer_init() - 从设备树（FDT）解析 /cpus/timebase-frequency 并缓存基准频率。
 * @fdt: 输入只读；OpenSBI 传入的设备树物理基址，可为 NULL（为 NULL 时频率保持 0）。
 *
 * 注意：写入全局静态变量 timebase，仅可在启动早期单核初始化阶段调用。
 * Context: 启动早期上下文（关中断）；不可休眠；不获取锁。
 */
void hal_timer_init(const void *fdt);
/**
 * hal_timer_freq() - 返回已缓存的硬件计时器基准频率。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: 计时器频率（单位 Hz）；未初始化或 FDT 缺失时为 0。
 */
uint64_t hal_timer_freq(void);
/**
 * hal_timer_set_next() - 通过 SBI TIME 扩展设置下一次 S-mode 定时器中断到期时刻。
 * @deadline: 输入只读；绝对到期 tick 值（单位 ticks，UINT64_MAX 表示关闭定时中断）。
 *
 * 会同时置位 sie.STIE 允许定时器中断送达。
 * Context: 调度、睡眠或定时器中断处理上下文；不可休眠，中断安全；不获取锁。
 */
void hal_timer_set_next(uint64_t deadline);
/**
 * hal_timer_wait_until() - 在内核态通过 WFI 低功耗等待直至硬件计时器达到 deadline。
 * @deadline: 输入只读；目标绝对 tick 值（单位 ticks）。
 *
 * 内部临时切换 stvec 至 supervisor_timer_entry 并在 WFI 期间开启 SIE，
 * 返回前恢复 stvec 为 user_trap_entry 并关闭定时器。
 * Context: schedule_next() 无可运行任务时的空闲等待上下文（原为关中断）；不获取锁。
 */
void hal_timer_wait_until(uint64_t deadline);
/**
 * hal_rtc_nanoseconds() - 读取平台 Goldfish RTC 的 64 位 UTC 纳秒时间戳。
 *
 * 通过高位 Sv39 别名 0xffffffc000101000 访问，避免与低地址用户 ELF 映射冲突；
 * 先读低 32 位再读高 32 位以满足 Goldfish RTC 硬件锁存时序。
 * Context: 任意内核上下文（已激活含高位 RTC 映射的页表或处于直通模式）；不可休眠，中断安全；不获取锁。
 * Return: 自 Unix 纪元起的 UTC 时间（单位 ns）。
 */
uint64_t hal_rtc_nanoseconds(void);
/**
 * hal_uart_base() - 返回平台调试串口（16550 UART）MMIO 基址。
 *
 * Context: 任意内核上下文；不可休眠，中断安全；不获取锁。
 * Return: UART 寄存器物理基址（QEMU virt 为 0x10000000）。
 */
uintptr_t hal_uart_base(void);
/**
 * hal_virtio_mmio_base() - 返回第 slot 个 VirtIO-MMIO 设备槽位的寄存器基址。
 * @slot: 输入只读；槽位编号，有效范围 0..7。
 *
 * Context: 启动探测与块驱动上下文；不可休眠，中断安全；不获取锁。
 * Return: 对应槽位 MMIO 基址；slot >= 8 时返回 0。
 */
uintptr_t hal_virtio_mmio_base(unsigned slot);
/**
 * hal_shutdown() - 通过 SBI SRST 扩展触发整机主动关机（poweroff）。
 * @failed: 输入只读；0 表示正常关机，非 0 表示失败关机状态码。
 *
 * 此函数永不返回；若 SBI 调用未立即停机则循环执行 hal_wfi()。
 * Context: 关机路径（调用方须先完成文件系统写回与串口排空）；不可休眠；不获取锁。
 */
void hal_shutdown(int failed) __attribute__((noreturn));
void hal_plic_init(void);
uint32_t hal_plic_claim(void);
void hal_plic_complete(uint32_t irq);

#endif
