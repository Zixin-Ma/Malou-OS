/*
 * RISC-V64 陷入帧的架构私有布局。
 * 所属子系统：arch/riscv64 的用户态陷入与上下文切换。
 * 对外接口：仅供本架构实现使用的 trap_frame；字段偏移必须与 user.S 一致。
 * 调用者必须按任务生命周期分配并保护陷入帧；本文件不管理锁。
 */
#ifndef RISCV64_PRIVATE_H
#define RISCV64_PRIVATE_H

#include <stdint.h>

/* Matches the save slots in user.S. Never included by common code. */
/**
 * struct trap_frame - 保存一次 RISC-V64 用户态陷入的完整寄存器状态。
 * @x: x0 至 x31 的整数寄存器值；无单位，由任务内核栈持有，切换时由汇编保存恢复。
 * @sepc: 返回用户态的指令地址，单位为字节；任务运行或信号恢复时更新。
 * @sstatus: 陷入时的状态寄存器快照，按硬件位域表示；与本帧同寿命。
 * @scause: 硬件异常或中断原因编码；与本次陷入对应。
 * @stval: 异常附加值，缺页时为故障虚拟地址，其他原因依硬件定义。
 * @f: f0 至 f31 的浮点寄存器位模式；与整数寄存器一同保存恢复。
 * @fcsr: 浮点控制状态寄存器位模式；与本帧同寿命。
 * @reserved: 保持汇编约定的帧布局；不得用作任务状态。
 *
 * 调用者必须在访问其他任务的帧时保证该任务不并发运行。
 */
struct trap_frame {
    uint64_t x[32];
    uint64_t sepc, sstatus, scause, stval;
    uint64_t f[32];
    uint64_t fcsr;
    uint64_t reserved;
};

#endif
