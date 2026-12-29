/*
 * 统一等待队列（WaitQueue）实现（waitqueue.c）。
 * 所属子系统：kernel/syscall。
 */
#include "syscall_internal.h"

/**
 * wq_add() - 将任务的等待项登记到队尾。
 * @wq: 输入输出；已初始化的目标队列，NULL 被忽略。
 * @entry: 输入输出；任务持有的等待项，NULL 被忽略；旧登记会先摘除。
 * @task: 输入只读；有效任务，NULL 被忽略；须存活至摘除。
 * Context: 调用者必须将条件检查、入队和任务睡眠串行化；不主动休眠。
 */
void wq_add(struct wait_queue_head *wq, struct wait_queue_entry *entry, struct task *task) {
    if (!wq || !entry || !task) return;
    if (list_linked(&entry->node)) list_del(&entry->node);
    entry->task = task;
    list_add_tail(&entry->node, &wq->head);
}

/**
 * wq_remove() - 撤销等待项的现有登记。
 * @entry: 输入输出；有效等待项，NULL 被忽略；未入队时无操作。
 * Context: 调用者必须与唤醒路径串行化；不休眠，不获取锁。
 */
void wq_remove(struct wait_queue_entry *entry) {
    if (!entry) return;
    if (list_linked(&entry->node)) list_del(&entry->node);
}

/**
 * wq_wake_one() - 摘除队首等待项并尝试使其任务可运行。
 * @wq: 输入输出；已初始化队列，NULL 被忽略。
 *
 * 即使首项已非睡眠状态也会摘除；不会继续搜索后续条目。
 * Context: 调用者必须与条件检查和登记路径串行化；task_wake() 不执行跨 mm 拷贝。
 * Return: 实际唤醒任务返回 1；空队列或首项不可唤醒返回 0。
 */
int wq_wake_one(struct wait_queue_head *wq) {
    if (!wq || list_empty(&wq->head)) return 0;
    struct wait_queue_entry *e = list_first_entry(&wq->head, struct wait_queue_entry, node);
    list_del(&e->node);
    if (e->task && e->task->state == TASK_SLEEPING) {
        task_wake(e->task);
        return 1;
    }
    return 0;
}

/**
 * wq_wake_all() - 摘除全部等待项并唤醒仍处于睡眠态的任务。
 * @wq: 输入输出；已初始化队列，NULL 被忽略。
 * Context: 调用者必须与条件检查和登记路径串行化；不执行用户态数据拷贝。
 * Return: 实际唤醒的任务数。
 */
int wq_wake_all(struct wait_queue_head *wq) {
    if (!wq || list_empty(&wq->head)) return 0;
    int woke = 0;
    struct wait_queue_entry *e, *tmp;
    list_for_each_entry_safe(e, tmp, &wq->head, node) {
        list_del(&e->node);
        if (e->task && e->task->state == TASK_SLEEPING) {
            task_wake(e->task);
            woke++;
        }
    }
    return woke;
}
