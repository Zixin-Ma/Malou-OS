/*
 * SMP 自旋锁与全局锁序定义（spinlock.h）。
 * 全局强制锁序：
 *   MM(1) -> PT(2) -> VFS(3) -> INODE(4) -> PAGECACHE(5) -> WQ(6) -> RQ(7) -> FRAME(8)
 */
#ifndef SPINLOCK_H
#define SPINLOCK_H

#include <stdint.h>
#include <hal/hal.h>

/**
 * enum lock_rank - 从外向内获取全局锁的顺序编号。
 * @LOCK_RANK_NONE: 未设置锁等级。
 * @LOCK_RANK_MM: 地址空间元数据等级。
 * @LOCK_RANK_PT: 页表等级。
 * @LOCK_RANK_VFS: 路径与挂载等级。
 * @LOCK_RANK_INODE: inode 元数据等级。
 * @LOCK_RANK_PAGECACHE: 文件页缓存等级。
 * @LOCK_RANK_WQ: 等待队列等级。
 * @LOCK_RANK_RQ: 运行队列等级。
 * @LOCK_RANK_FRAME: 物理帧空闲链等级。
 */
enum lock_rank {
    LOCK_RANK_NONE      = 0,
    LOCK_RANK_MM        = 1,
    LOCK_RANK_PT        = 2,
    LOCK_RANK_VFS       = 3,
    LOCK_RANK_INODE     = 4,
    LOCK_RANK_PAGECACHE = 5,
    LOCK_RANK_WQ        = 6,
    LOCK_RANK_RQ        = 7,
    LOCK_RANK_FRAME     = 8
};

/**
 * struct spinlock - 使用原子获取/释放语义的自旋锁。
 * @locked: 零表示未持有；非零表示已持有，须经原子操作访问。
 * @rank: lock_rank 等级，用于调用侧锁序约定。
 *
 * 锁对象由所属子系统持有；持锁期间不可进入会休眠的路径。
 */
struct spinlock {
    volatile uint32_t locked;
    uint8_t rank;
};

/**
 * SPINLOCK_INIT() - 在声明时构造未持有的分级自旋锁。
 * @r: 输入只读；lock_rank 中的锁序等级。
 * Context: 静态或自动对象初始化；不涉及运行时锁操作。
 * Return: 可用于 struct spinlock 初始化的表达式。
 */
#define SPINLOCK_INIT(r) { .locked = 0, .rank = (uint8_t)(r) }

/**
 * spin_lock_init() - 初始化未持有的锁及其等级。
 * @lk: 输出；调用者持有的锁对象，不可为 NULL。
 * @rank: 输入只读；lock_rank 中的有效等级。
 * Context: 首次使用前、无并发持锁者；不休眠。
 */
static inline void spin_lock_init(struct spinlock *lk, enum lock_rank rank) {
    lk->locked = 0;
    lk->rank = (uint8_t)rank;
}

/**
 * spin_lock() - 自旋取得独占锁并建立获取屏障。
 * @lk: 输入输出；已初始化的锁，不可为 NULL。
 * Context: 不休眠；调用者必须遵守锁序，并在可能同核中断重入时先关中断。
 */
static inline void spin_lock(struct spinlock *lk) {
    while (__atomic_test_and_set(&lk->locked, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&lk->locked, __ATOMIC_RELAXED)) {
            __asm__ volatile("" ::: "memory");
        }
    }
}

/**
 * spin_unlock() - 以释放语义发布临界区写入并放开锁。
 * @lk: 输入输出；当前执行流持有的锁，不可为 NULL。
 * Context: 与对应 spin_lock() 成对；不休眠。
 */
static inline void spin_unlock(struct spinlock *lk) {
    __atomic_clear(&lk->locked, __ATOMIC_RELEASE);
}

/**
 * spin_lock_irqsave() - 关闭本核中断并取得锁。
 * @lk: 输入输出；已初始化的锁，不可为 NULL。
 * Context: 可能由中断路径共享的临界区；不休眠，须遵守锁序。
 * Return: 原中断状态，仅可传给对应 spin_unlock_irqrestore()。
 */
static inline hal_irq_state spin_lock_irqsave(struct spinlock *lk) {
    hal_irq_state st = hal_irq_save();
    spin_lock(lk);
    return st;
}

/**
 * spin_unlock_irqrestore() - 释放锁并恢复此前保存的本核中断状态。
 * @lk: 输入输出；当前执行流持有的锁，不可为 NULL。
 * @st: 输入只读；同一调用栈由 spin_lock_irqsave() 返回的状态。
 * Context: 与对应获取操作成对；不休眠。
 */
static inline void spin_unlock_irqrestore(struct spinlock *lk, hal_irq_state st) {
    spin_unlock(lk);
    hal_irq_restore(st);
}

#endif
