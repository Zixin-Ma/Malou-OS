/*
 * 统一等待队列（WaitQueue）抽象接口。
 * 所属子系统：kernel/syscall。
 * 契约：
 *   - wq_wake_one() / wq_wake_all() 仅负责将等待者从队列摘除并置为 TASK_RUNNABLE，
 *     绝不在唤醒路径中执行跨 mm 数据拷贝。
 *   - 阻塞任务醒来后在自身地址空间内重入检查条件并完成用户态拷贝。
 */
#ifndef WAITQUEUE_H
#define WAITQUEUE_H

#include "list.h"

struct task;

/**
 * struct wait_queue_head - 一个等待条件对应的任务链表。
 * @head: 等待项链表哨兵；由 wq_init() 初始化。
 *
 * 条件检查、登记、睡眠与唤醒须由调用者按同一调度协议串行化。
 */
struct wait_queue_head {
    struct list_head head;
};

/**
 * struct wait_queue_entry - 一个任务在等待队列中的登记。
 * @node: 队列节点；摘除后复位为自环。
 * @task: 借用的等待任务；登记期间任务对象必须保持有效。
 *
 * 条目由等待方持有，唤醒方只摘除和改变任务状态。
 */
struct wait_queue_entry {
    struct list_head node;
    struct task *task;
};

/**
 * wq_init() - 初始化一个空等待队列。
 * @wq: 输出；调用者持有的队列，不可为 NULL。
 * Context: 首次登记前且无并发等待者；不休眠，不获取锁。
 */
static inline void wq_init(struct wait_queue_head *wq) {
    list_init(&wq->head);
}

/**
 * wq_empty() - 查询是否没有已登记的等待项。
 * @wq: 输入只读；已初始化队列，不可为 NULL。
 * Context: 调用者必须保证链表遍历期间稳定；不休眠，不获取锁。
 * Return: 空队列返回 1，否则返回 0。
 */
static inline int wq_empty(const struct wait_queue_head *wq) {
    return list_empty(&wq->head);
}

/**
 * wq_entry_init() - 绑定等待项与仍然存活的任务。
 * @e: 输出；等待方持有的条目，不可为 NULL。
 * @task: 输入只读；等待任务，不可为 NULL，须在登记期间保持有效。
 * Context: 条目入队前；不休眠，不获取锁。
 */
static inline void wq_entry_init(struct wait_queue_entry *e, struct task *task) {
    list_init(&e->node);
    e->task = task;
}

void wq_add(struct wait_queue_head *wq, struct wait_queue_entry *entry, struct task *task);
void wq_remove(struct wait_queue_entry *entry);
int wq_wake_one(struct wait_queue_head *wq);
int wq_wake_all(struct wait_queue_head *wq);

#endif
