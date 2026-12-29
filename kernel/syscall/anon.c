/* 以一页私有状态承载小型匿名文件。所有操作沿用系统调用串行化协议。 */
#include "syscall_internal.h"

/**
 * install_page_object() - 将已初始化的一页状态交给打开对象。
 * @kind: 带最后引用释放回调的打开对象类型。
 * @flags: 访问模式及 O_CLOEXEC 等打开标志。
 * @state: 调用者独占的页帧，失败同样由本函数归还。
 * Return: 新描述符或负 errno。
 */
int install_page_object(enum file_kind kind, unsigned flags, void *state) {
    int fd = fd_alloc_slot(current->fd_table, 0, fd_limit());
    if (fd < 0) {
        frame_release(state);
        return fd;
    }
    struct open_file *file = file_alloc();
    if (!file) {
        frame_release(state);
        return -ENFILE;
    }
    file_set_kind(file, kind);
    file->refs = 1;
    file->priv = state;
    file->flags = flags & ~02000000U;
    struct fd_entry *entry = fd_entry_get(current->fd_table, fd);
    entry->flags = !!(flags & 02000000U);
    entry->file = file;
    return fd;
}

static void page_object_close(struct open_file *file, int last) {
    if (last) frame_release(file->priv);
}

const struct file_ops page_object_ops = { .close = page_object_close };

/* BPF_MAP_TYPE_HASH 使用紧凑键值表，ARRAY 的键隐含为 32 位下标。 */
struct small_map {
    uint32_t type, key_size, value_size, limit, used;
    uint8_t slots[];
};

struct map_attr {
    uint32_t fd, pad;
    uint64_t key, value, flags;
};

static int create_map(const uint32_t *attr) {
    unsigned type = attr[0], key = attr[1], value = attr[2], count = attr[3];
    if (type != 1 && type != 2) return -EOPNOTSUPP;
    if (!key || !value || !count || (type == 2 && key != 4)) return -EINVAL;
    if (attr[4] || attr[5] || attr[6]) return -EOPNOTSUPP;
    uint64_t stride = (uint64_t)value + (type == 1 ? key : 0);
    if (key > 128 || count > (HAL_PAGE_SIZE - sizeof(struct small_map)) / stride)
        return -E2BIG;
    struct small_map *map = frame_alloc();
    if (!map) return -ENOMEM;
    map->type = type;
    map->key_size = key;
    map->value_size = value;
    map->limit = count;
    map->used = type == 2 ? count : 0;
    return install_page_object(FILE_BPF_MAP, 02000002U, map);
}

/**
 * sys_bpf() - 创建和操作有界的数组及散列表。
 * @cmd: CREATE、LOOKUP、UPDATE、DELETE 或 GET_NEXT_KEY。
 * @address: 用户 bpf_attr。
 * @size: 属性长度，短结构末尾按零处理。
 * Return: 描述符、0 或负 errno。未实现的命令返回 EOPNOTSUPP。
 */
int64_t sys_bpf(unsigned cmd, uint64_t address, unsigned size) {
    if (cmd > 4) return -EOPNOTSUPP;
    if (size > HAL_PAGE_SIZE) return -E2BIG;
    union {
        uint32_t words[36];
        struct map_attr elem;
    } attr = {0};
    unsigned copied = size < sizeof(attr) ? size : sizeof(attr);
    if (copy_user_in(&attr, address, copied)) return -EFAULT;
    for (unsigned i = cmd ? sizeof(attr.elem) : 44; i < size; i++) {
        uint8_t byte;
        if (i < sizeof(attr)) byte = ((uint8_t *)&attr)[i];
        else if (copy_user_in(&byte, address + i, 1)) return -EFAULT;
        if (byte) return -E2BIG;
    }
    if (cmd == 0) return create_map(attr.words);
    struct map_attr *arg = &attr.elem;
    struct open_file *file = fd_io_file(current->fd_table, (int)arg->fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_BPF_MAP || arg->flags > (cmd == 2 ? 2U : 0U)) return -EINVAL;
    struct small_map *map = file->priv;
    int array = map->type == 2;
    unsigned prefix = array ? 0 : map->key_size;
    unsigned stride = prefix + map->value_size;
    uint8_t key[128];
    unsigned index = map->used;
    if (cmd != 4 || arg->key) {
        if (copy_user_in(key, arg->key, map->key_size)) return -EFAULT;
        if (array) kmemcpy(&index, key, sizeof(index));
        else for (index = 0; index < map->used; index++)
            if (!kmemcmp(map->slots + index * stride, key, prefix)) break;
    }
    int found = index < map->used;
    if (cmd == 4) {
        index = found ? index + 1 : 0;
        if (index >= map->used) return -ENOENT;
        const void *next = array ? (const void *)&index : map->slots + index * stride;
        return copy_user_out(arg->value, next, map->key_size);
    }
    if (cmd == 3 && array) return -EINVAL;
    if (!found && cmd != 2) return -ENOENT;
    if (cmd == 2) {
        if (found && arg->flags == 1) return -EEXIST;
        if (!found && array) return -E2BIG;
        if (!found && arg->flags == 2) return -ENOENT;
        if (!found && map->used == map->limit) return -E2BIG;
        /* 先完成整个用户拷贝，EFAULT 时不能破坏已有值。 */
        uint8_t *temp = frame_alloc();
        if (!temp) return -ENOMEM;
        int err = copy_user_in(temp, arg->value, map->value_size);
        if (!err) {
            uint8_t *slot = map->slots + index * stride;
            if (prefix) kmemcpy(slot, key, prefix);
            kmemcpy(slot + prefix, temp, map->value_size);
            if (!found) map->used++;
        }
        frame_release(temp);
        return err;
    }
    uint8_t *slot = map->slots + index * stride;
    if (cmd == 1) return copy_user_out(arg->value, slot + prefix, map->value_size);
    if (index != --map->used) kmemcpy(slot, map->slots + map->used * stride, stride);
    return 0;
}

/* 只支持当前线程的软件 CPU_CLOCK / TASK_CLOCK，计数单位为 ns。 */
struct cpu_counter {
    struct task *task;
    uint64_t start, total;
    unsigned enabled, exclude_user, exclude_kernel;
};

static unsigned live_counters;

static uint64_t counter_ticks(const struct cpu_counter *c) {
    return (c->exclude_user ? 0 : c->task->user_ticks) +
           (c->exclude_kernel ? 0 : c->task->kernel_ticks);
}

static void stop_counter(struct cpu_counter *c) {
    if (c->enabled) c->total += counter_ticks(c) - c->start;
    c->enabled = 0;
}

/* 任务槽位复用前冻结读数，dup/fork 继承的描述符仍可读出最终计数。 */
void perf_task_exit(struct task *task) {
    if (!live_counters) return;
    struct open_file *file;
    list_for_each_entry(file, &active_files_list, active_node) {
        if (file->kind != FILE_PERF) continue;
        struct cpu_counter *c = file->priv;
        if (c->task != task) continue;
        stop_counter(c);
        c->task = NULL;
    }
}

static int64_t perf_read(struct open_file *file, int fd, uint64_t addr, uint64_t count) {
    (void)fd;
    if (count < 8) return -ENOSPC;
    struct cpu_counter *c = file->priv;
    uint64_t ticks = c->total + (c->enabled ? counter_ticks(c) - c->start : 0);
    uint64_t freq = hal_timer_freq();
    if (!freq) return -EIO;
    uint64_t ns = ticks / freq * 1000000000ULL + (ticks % freq) * 1000000000ULL / freq;
    return copy_user_out(addr, &ns, sizeof(ns)) ? -EFAULT : 8;
}

static void perf_close(struct open_file *file, int last) {
    if (last) live_counters--;
    page_object_close(file, last);
}

const struct file_ops perf_file_ops = { .read = perf_read, .close = perf_close };

/* 对单个事件操作，PERF_IOC_FLAG_GROUP 也只包含自身。 */
int64_t perf_ioctl(struct open_file *file, unsigned request, uint64_t arg) {
    struct cpu_counter *c = file->priv;
    if (arg & ~1UL) return -EINVAL;
    if (request == 0x2400U) {
        if (!c->task) return -ESRCH;
        if (!c->enabled) c->start = counter_ticks(c);
        c->enabled = 1;
    } else if (request == 0x2401U) {
        stop_counter(c);
    } else if (request == 0x2403U) {
        c->total = 0;
        if (c->enabled) c->start = counter_ticks(c);
    } else return -ENOTTY;
    return 0;
}

/* perf_event_attr 前 48 字节包含本后端支持的全部字段。 */
int64_t sys_perf_event_open(uint64_t addr, int pid, int cpu, int group, unsigned long flags) {
    struct {
        uint32_t type, size;
        uint64_t config, period, sample_type, read_format, bits;
    } attr;
    if (flags & ~15UL || pid < -1 || cpu < -1 || (pid == -1 && cpu == -1)) return -EINVAL;
    if (copy_user_in(&attr, addr, sizeof(attr))) return -EFAULT;
    if (attr.size && (attr.size < 64 || attr.size > HAL_PAGE_SIZE)) return -E2BIG;
    if (attr.type != 1 || attr.config > 1) return -ENODEV;
    if (cpu != -1 || (pid && (uint32_t)pid != current->tid) || group != -1 ||
        (flags & ~8UL) || attr.period || attr.sample_type || attr.read_format ||
        (attr.bits & ~0xf1UL)) return -EOPNOTSUPP;
    struct cpu_counter *c = frame_alloc();
    if (!c) return -ENOMEM;
    c->task = current;
    c->exclude_user = !!(attr.bits & 16);
    c->exclude_kernel = !!(attr.bits & 32);
    c->enabled = !(attr.bits & 1);
    c->start = counter_ticks(c);
    int fd = install_page_object(FILE_PERF, 2U | (flags & 8 ? 02000000U : 0), c);
    if (fd >= 0) live_counters++;
    return fd;
}
