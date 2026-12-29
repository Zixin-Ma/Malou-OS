/*
 * LoongArch 陷入帧与 CSR 访问辅助接口。
 * 所属子系统：arch/loongarch64；陷入帧布局须与架构汇编一致。
 * CSR 宏直接访问当前处理器寄存器；调用者必须负责关中断及并发约束。
 */
#ifndef LA_PRIVATE_H
#define LA_PRIVATE_H
#include <stdint.h>
/**
 * csr_read() - 读取当前 CPU 的指定 CSR。
 * @reg: 输入；汇编 CSR 名称，编译期常量。
 * Context: 架构陷入或初始化上下文；不可休眠；不获取锁。
 * Return: 当前 CSR 的机器字值。
 */
#define csr_read(reg) __extension__ ({ unsigned long v; __asm__ volatile("csrrd %0, " #reg : "=r"(v)); v; })
/**
 * csr_write() - 写入当前 CPU 的指定 CSR。
 * @reg: 输入；汇编 CSR 名称，编译期常量。
 * @value: 输入只读；待写入的机器字位模式。
 * Context: 架构陷入或初始化上下文；不可休眠；调用者须保证寄存器状态切换顺序。
 */
#define csr_write(reg, value) do { unsigned long v = (value); __asm__ volatile("csrwr %0, " #reg : "+r"(v) :: "memory"); } while (0)
/**
 * struct trap_frame - LoongArch 异常入口与公共任务层共享的寄存器帧。
 * @r: 32 个整数寄存器原始值，按架构编号排列。
 * @pc: 异常返回用户指令地址，单位为字节。
 * @prmd: 异常前处理器模式位值。
 * @estat: 异常状态与原因编码。
 * @badv: 导致地址异常的虚拟地址。
 * @f: 32 个浮点寄存器原始位模式。
 * @fcsr: 浮点状态与控制位值。
 * @fcc: 浮点条件码位值。
 *
 * 帧由任务内核栈持有，汇编和 C 必须遵守相同的字段偏移。
 */
struct trap_frame {
    uint64_t r[32], pc, prmd, estat, badv;
    uint64_t f[32], fcsr, fcc;
};
#endif
