/*
 * 侵入式双向链表与容器反查宏（list.h）。
 * 所属子系统：kernel/include。
 * 不变量：已初始化的空表满足 head->next == head && head->prev == head；
 *         已摘除的节点经 list_del() 后复位为自环，保证 list_linked() 为 0。
 */
#ifndef KERNEL_LIST_H
#define KERNEL_LIST_H

#include <stddef.h>

/**
 * struct list_head - 侵入式双向链表的节点或哨兵。
 * @prev: 前一节点；空表哨兵指向自身。
 * @next: 后一节点；摘除后重置为自身。
 *
 * 节点由其宿主对象持有；调用者必须串行化同一链表的修改。
 */
struct list_head {
    struct list_head *prev;
    struct list_head *next;
};

/**
 * LIST_HEAD_INIT() - 生成指向自身的空链表哨兵初值。
 * @name: 输入；正在定义的 struct list_head 对象名。
 * Context: 对象初始化表达式；不休眠，不获取锁。
 * Return: 前后指针均指向 @name 的初始化列表。
 */
#define LIST_HEAD_INIT(name) { &(name), &(name) }
/**
 * LIST_HEAD() - 定义并初始化一个空链表哨兵。
 * @name: 输入；新哨兵对象名，须在当前作用域唯一。
 * Context: 声明处展开；不休眠，不获取锁。
 */
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

/**
 * list_init() - 将节点初始化为可复用的空链表。
 * @head: 输入输出；调用者持有的有效节点，不可为 NULL。
 * Context: 调用者串行化节点访问；不休眠，不获取锁。
 */
static inline void list_init(struct list_head *head) {
    head->prev = head;
    head->next = head;
}

/**
 * list_empty() - 判断哨兵是否没有成员节点。
 * @head: 输入只读；已初始化的链表哨兵，不可为 NULL。
 * Context: 调用者须保证链表遍历期间稳定；不休眠，不获取锁。
 * Return: 空表返回 1，否则返回 0。
 */
static inline int list_empty(const struct list_head *head) {
    return head->next == head;
}

/**
 * list_linked() - 判断节点是否仍在某个链表中。
 * @node: 输入只读；已初始化节点，不可为 NULL。
 * Context: 调用者须保证节点状态稳定；不休眠，不获取锁。
 * Return: 已入链返回 1；自环或空指针状态返回 0。
 */
static inline int list_linked(const struct list_head *node) {
    return node->next != NULL && node->next != node;
}

/**
 * __list_insert() - 在相邻两节点之间接入一个未入链节点。
 * @node: 输入输出；待插入节点，不可为 NULL。
 * @prev: 输入输出；插入位置的前节点，不可为 NULL。
 * @next: 输入输出；插入位置的后节点，不可为 NULL。
 * Context: 调用者必须串行化链表修改；不休眠，不获取锁。
 */
static inline void __list_insert(struct list_head *node,
                                 struct list_head *prev,
                                 struct list_head *next) {
    next->prev = node;
    node->next = next;
    node->prev = prev;
    prev->next = node;
}

/**
 * list_add() - 将节点接到哨兵之后。
 * @node: 输入输出；未入链的宿主节点，不可为 NULL。
 * @head: 输入输出；已初始化的链表哨兵，不可为 NULL。
 * Context: 调用者必须串行化链表修改；不休眠，不获取锁。
 */
static inline void list_add(struct list_head *node, struct list_head *head) {
    __list_insert(node, head, head->next);
}

/**
 * list_add_tail() - 将节点接到哨兵之前。
 * @node: 输入输出；未入链的宿主节点，不可为 NULL。
 * @head: 输入输出；已初始化的链表哨兵，不可为 NULL。
 * Context: 调用者必须串行化链表修改；不休眠，不获取锁。
 */
static inline void list_add_tail(struct list_head *node, struct list_head *head) {
    __list_insert(node, head->prev, head);
}

/**
 * list_add_before() - 在指定节点之前插入新节点。
 * @node: 输入输出；未入链的宿主节点，不可为 NULL。
 * @target: 输入输出；已入链的目标节点，不可为 NULL。
 * Context: 调用者必须串行化链表修改；不休眠，不获取锁。
 */
static inline void list_add_before(struct list_head *node, struct list_head *target) {
    __list_insert(node, target->prev, target);
}

/**
 * list_del() - 摘除节点并复位为自环，供再次入链。
 * @node: 输入输出；已入链节点，不可为 NULL。
 * Context: 调用者必须串行化链表修改；不休眠，不获取锁。
 */
static inline void list_del(struct list_head *node) {
    node->prev->next = node->next;
    node->next->prev = node->prev;
    node->prev = node;
    node->next = node;
}

/**
 * container_of() - 由成员地址求宿主对象地址。
 * @ptr: 输入参数，type 中 member 的有效地址；不得为 NULL。
 * @type: 输入参数，宿主结构体类型。
 * @member: 输入参数，位于 type 中的成员标识符。
 * Context: 纯地址计算，不休眠；调用者保证宿主生命周期及同步。
 * Return: 指向宿主对象的 type 指针。
 */
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))

/**
 * list_entry() - 从链表成员恢复宿主对象。
 * @ptr: 输入参数，宿主对象内的 list_head 地址。
 * @type: 输入参数，宿主对象类型。
 * @member: 输入参数，该对象中的链表成员名。
 * Context: 不休眠；调用者保证链表及对象仍有效。
 * Return: 指向宿主对象的指针。
 */
#define list_entry(ptr, type, member) \
    container_of(ptr, type, member)

/**
 * list_first_entry() - 取得非空链表的首个宿主对象。
 * @head: 输入参数，已初始化且非空的链表哨兵。
 * @type: 输入参数，宿主对象类型。
 * @member: 输入参数，链表成员名。
 * Context: 不休眠；调用者必须防止并发摘链。
 * Return: 首个宿主对象指针；空链表时结果无效。
 */
#define list_first_entry(head, type, member) \
    list_entry((head)->next, type, member)

/**
 * list_for_each() - 遍历链表节点。
 * @pos: 输出参数，逐次指向 list_head 节点。
 * @head: 输入参数，已初始化的链表哨兵。
 * Context: 不休眠；调用者必须在遍历期间稳定链表。
 */
#define list_for_each(pos, head) \
    for ((pos) = (head)->next; (pos) != (head); (pos) = (pos)->next)

/**
 * list_for_each_safe() - 预存后继以允许删除当前节点。
 * @pos: 输出参数，当前 list_head 节点。
 * @tmp: 输出参数，当前节点的后继暂存。
 * @head: 输入参数，已初始化的链表哨兵。
 * Context: 不休眠；仅允许当前遍历者删除当前节点，外部并发修改仍须同步。
 */
#define list_for_each_safe(pos, tmp, head) \
    for ((pos) = (head)->next, (tmp) = (pos)->next; (pos) != (head); \
         (pos) = (tmp), (tmp) = (pos)->next)

/**
 * list_for_each_entry() - 遍历链表中的宿主对象。
 * @pos: 输出参数，当前宿主对象指针。
 * @head: 输入参数，已初始化的链表哨兵。
 * @member: 输入参数，宿主对象内的链表成员名。
 * Context: 不休眠；调用者必须保证遍历期间链表稳定。
 */
#define list_for_each_entry(pos, head, member) \
    for ((pos) = list_entry((head)->next, __typeof__(*(pos)), member); \
         &(pos)->member != (head); \
         (pos) = list_entry((pos)->member.next, __typeof__(*(pos)), member))

/**
 * list_for_each_entry_safe() - 遍历并允许摘除当前宿主对象。
 * @pos: 输出参数，当前宿主对象指针。
 * @tmp: 输出参数，预先取得的后继宿主对象指针。
 * @head: 输入参数，已初始化的链表哨兵。
 * @member: 输入参数，宿主对象内的链表成员名。
 * Context: 不休眠；外部并发修改仍须由调用者同步。
 */
#define list_for_each_entry_safe(pos, tmp, head, member) \
    for ((pos) = list_entry((head)->next, __typeof__(*(pos)), member), \
         (tmp) = list_entry((pos)->member.next, __typeof__(*(pos)), member); \
         &(pos)->member != (head); \
         (pos) = (tmp), \
         (tmp) = list_entry((tmp)->member.next, __typeof__(*(pos)), member))

#endif
