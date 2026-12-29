/*
 * 每核本地数据结构（percpu.h）。
 * 包含每核 hart_id、当前任务、FPU 所有者与 64 页本地空闲页帧缓存栈。
 */
#ifndef PERCPU_H
#define PERCPU_H

#include <stdint.h>

#define MAX_CPUS 8U
#define LOCAL_FREE_CAP 64U

struct task;

/**
 * struct cpu_local - 每个 hart 的任务、FP 及空闲帧局部状态。
 * @hart_id: 该槽对应的硬件 hart 编号。
 * @current: 借用的当前任务；空闲 hart 可为 NULL。
 * @fp_owner: 该 hart 上最近持有 FP 寄存器状态的任务；无所有者为 NULL。
 * @lock_depth: 当前持锁嵌套层数，范围受 @lock_rank_stack 容量限制。
 * @lock_rank_stack: 每层锁等级，最多 16 层；仅本 hart 更新。
 * @local_free_pages: 本 hart 持有的可复用物理页指针栈；未占用槽无意义。
 * @local_free_count: 栈中有效物理页数，范围 0..LOCAL_FREE_CAP。
 *
 * cpus[] 静态持有对象；跨 hart 访问需要同步，当前 hart 的局部栈由 MM 管理。
 */
struct cpu_local {
    uint64_t hart_id;
    struct task *current;
    struct task *fp_owner;
    unsigned lock_depth;
    uint8_t lock_rank_stack[16];
    void *local_free_pages[LOCAL_FREE_CAP];
    unsigned local_free_count;
};

extern struct cpu_local cpus[MAX_CPUS];
extern uint64_t boot_hart_id;

/**
 * my_cpu() - 取得当前启动 hart 索引的 per-CPU 状态槽。
 * Context: HAL/调度/MM 内核路径；不休眠，不获取锁。
 * Return: 返回 cpus[] 中的借用指针；调用者必须处理跨核共享访问的同步。
 */
static inline struct cpu_local *my_cpu(void) {
    return &cpus[boot_hart_id & (MAX_CPUS - 1U)];
}

#endif
