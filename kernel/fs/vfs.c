/*
 * VFS 挂载表管理与统一页缓存文件访问封装（vfs.c）。
 * 所属子系统：kernel/fs。
 */
#include "kernel.h"
#include "vfs.h"

static struct vfs_mount vfs_mounts[VFS_MOUNT_MAX];
static struct vfs_mount saved_mounts[VFS_MOUNT_MAX];
static int tmpfs_scope_active;
static uint32_t next_mount_id = 1;
static uint32_t next_group = 1;
static uint64_t mounted, saved_mask;
_Static_assert(VFS_MOUNT_MAX <= 64, "mount bitmap capacity");
static int vfs_initialized;

/**
 * vfs_init() - 初始化缓存、tmpfs 和默认临时挂载。
 * Context: 启动或首次 VFS 使用路径；调用者必须排除并发初始化；可能分配页。
 */
void vfs_init(void) {
    if (vfs_initialized) return;
    pagecache_init();
    dcache_init();
    tmpfs_init();
    kmemset(vfs_mounts, 0, sizeof(vfs_mounts));
    next_mount_id = 1;
    vfs_initialized = 1;
    /* 默认挂载 /tmp 与 /dev/shm 为 tmpfs（保留 /var/tmp 指向 EXT4） */
    (void)vfs_mount_tmpfs("/tmp", 0, 0);
    (void)vfs_mount_tmpfs("/dev/shm", 0, 0);
}

/* 分离的挂载由创建上下文持有，尚不参与路径匹配。 */
int vfs_prepare_tmpfs(struct vfs_mount *detached, uint16_t mode) {
    if (!vfs_initialized) vfs_init();
    uint32_t id = next_mount_id++;
    struct vfs_inode *root = tmpfs_create_root(id, mode);
    if (!root) return -ENOMEM;
    detached->id = id;
    detached->fs_type = VFS_FS_TMPFS;
    detached->page_limit = vm_total_pages() / 2;
    detached->root_inode = root;
    return 0;
}

/* 在同一临界区检查冲突并转移根 inode，失败仍由原对象持有。 */
int vfs_attach_tmpfs(struct vfs_mount *detached, const char *target) {
    size_t len = kstrlen(target);
    if (!detached->root_inode || target[0] != '/') return -EINVAL;
    if (len >= sizeof(detached->target)) return -ENAMETOOLONG;
    struct vfs_mount *slot = NULL;
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!vfs_mounts[i].used) {
            if (!slot) slot = &vfs_mounts[i];
        } else if (vfs_mounts[i].ns == active_mount_ns() && !kstrcmp(vfs_mounts[i].target, target)) return -EBUSY;
    }
    if (!slot) return -ENOMEM;
    struct vfs_mount *parent = vfs_find_mount(target, NULL, 0);
    *slot = *detached;
    slot->ns = active_mount_ns();
    slot->parent_id = parent ? parent->id : 0;
    kmemcpy(slot->target, target, len + 1);
    slot->used = 1;
    mounted |= 1UL << (slot - vfs_mounts);
    detached->root_inode = NULL;
    return 0;
}

/**
 * vfs_mount_tmpfs() - 在逻辑路径安装或重挂载 tmpfs。
 * @logical_target: 输入只读；NUL 结尾的绝对路径，不可为 NULL。
 * @readonly: 输入只读；非零将挂载设为只读。
 * @remount: 输入只读；非零只修改已有挂载的只读属性。
 * Context: 挂载系统调用或启动路径；调用者必须串行化挂载表与路径查找。
 * Return: 成功返回 0；参数、占用、容量或分配错误返回负 errno。
 */
int vfs_mount_tmpfs(const char *logical_target, int readonly, int remount) {
    if (!vfs_initialized) vfs_init();
    if (!logical_target || logical_target[0] != '/') return -EINVAL;
    size_t len = kstrlen(logical_target);
    if (len >= sizeof(vfs_mounts[0].target)) return -ENAMETOOLONG;
    struct vfs_mount *parent = vfs_find_mount(logical_target, NULL, 0);
    if (parent && !kstrcmp(parent->target, logical_target)) {
        if (!remount) return -EBUSY;
        parent->readonly = !!readonly;
        return 0;
    }
    if (remount) return -EINVAL;
    struct vfs_mount *slot = NULL;
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!vfs_mounts[i].used) { slot = &vfs_mounts[i]; break; }
    }
    if (!slot) return -ENOMEM;
    uint32_t id = next_mount_id++;
    struct vfs_inode *root = tmpfs_create_root(id, 01777);
    if (!root) return -ENOMEM;
    kmemset(slot, 0, sizeof(*slot));
    slot->ns = active_mount_ns();
    slot->parent_id = parent ? parent->id : 0;
    mounted |= 1UL << (slot - vfs_mounts);
    slot->used = 1;
    slot->id = id;
    slot->fs_type = VFS_FS_TMPFS;
    slot->page_limit = vm_total_pages() / 2;
    slot->readonly = !!readonly;
    slot->attrs = 0;
    kmemcpy(slot->target, logical_target, len + 1);
    slot->root_inode = root;
    return 0;
}

/* The mount table is serialized by the VFS syscall path. Each bind owns
 * one inode reference, never a second copy of the directory tree. */
static uint64_t mount_bit(const struct vfs_mount *m) {
    return 1UL << (m - vfs_mounts);
}

static int path_covers(const char *dir, const char *path) {
    size_t len = kstrlen(dir);
    return kstrlen(path) >= len && (!path[len] || path[len] == '/') && !kmemcmp(dir, path, len);
}

static int rebase(char *out, const char *base, const char *suffix) {
    size_t n = kstrlen(base), add = kstrlen(suffix);
    if (n + add >= sizeof(vfs_mounts[0].target)) return -ENAMETOOLONG;
    kmemcpy(out, base, n);
    kmemcpy(out + n, suffix, add + 1);
    return 0;
}

/* Enumerate the actual subtree in parent-first order. Prefixes alone would
 * also include mounts hidden under a newer bind at the same pathname. */
struct mount_list { unsigned count, index[VFS_MOUNT_MAX]; };

static void subtree(struct vfs_mount *root, const char *path, int prune, struct mount_list *list) {
    list->index[0] = (unsigned)(root - vfs_mounts);
    list->count = 1;
    uint64_t left = mounted & ~mount_bit(root);
    for (unsigned n = 0; n < list->count; ++n) {
        struct vfs_mount *parent = &vfs_mounts[list->index[n]];
        for (uint64_t bits = left; bits; bits &= bits - 1) {
            unsigned i = (unsigned)__builtin_ctzll(bits);
            const struct vfs_mount *m = &vfs_mounts[i];
            if (m->parent_id != parent->id || (prune && m->unbindable)) continue;
            if (!n && !path_covers(path, m->target)) continue;
            list->index[list->count++] = i;
            left &= ~(1UL << i);
        }
    }
}

/* Leaving the last member of a peer group reparents its dependent slaves. */
static void leave_group(struct vfs_mount *m, int slave) {
    uint32_t group = m->peer;
    if (group) {
        m->peer = 0;
        int remains = 0;
        for (unsigned i = 0; i < VFS_MOUNT_MAX; ++i)
            if (vfs_mounts[i].used && vfs_mounts[i].peer == group) remains = 1;
        if (remains) {
            if (slave) m->master = group;
        } else {
            for (unsigned i = 0; i < VFS_MOUNT_MAX; ++i)
                if (vfs_mounts[i].used && vfs_mounts[i].master == group)
                    vfs_mounts[i].master = m->master;
        }
    }
    if (!slave) m->master = 0;
}

int vfs_change_propagation(const char *path, unsigned flags) {
    unsigned mode = flags & VFS_MS_PROPAGATION;
    if (!mode || (mode & (mode - 1)) || (flags & ~(VFS_MS_PROPAGATION | VFS_MS_REC | 32768U)))
        return -EINVAL;
    struct vfs_mount *m = vfs_find_mount(path, NULL, 0);
    if (!m || kstrcmp(m->target, path)) return -EINVAL;
    struct mount_list list;
    subtree(m, path, 0, &list);
    if (!(flags & VFS_MS_REC)) list.count = 1;
    for (unsigned n = 0; n < list.count; n++) {
        struct vfs_mount *it = &vfs_mounts[list.index[n]];
        if (mode == VFS_MS_SHARED) {
            if (!it->peer) it->peer = next_group++;
        } else leave_group(it, mode == VFS_MS_SLAVE);
        it->unbindable = mode == VFS_MS_UNBINDABLE;
    }
    return 0;
}

/* Directory hard links are not allowed. The path capacity bounds depth.
 * For a file with several hard links, return a name under this mount root. */
static int find_descendant(struct vfs_inode *dir, const struct vfs_inode *wanted,
                           char *buf, size_t pos) {
    if (dir == wanted) {
        buf[pos] = 0;
        return 1;
    }
    struct vfs_dentry *d;
    list_for_each_entry(d, &dir->children, sibling_node) {
        if (!d->inode || (d->inode != wanted && (d->inode->mode & 0170000) != 0040000)) continue;
        size_t len = kstrlen(d->name);
        if (pos + len + 1 >= 256) continue;
        buf[pos] = '/';
        kmemcpy(buf + pos + 1, d->name, len);
        if (find_descendant(d->inode, wanted, buf, pos + 1 + len)) return 1;
    }
    return 0;
}

int vfs_inode_path(struct vfs_mount *mnt, const struct vfs_inode *node, char path[256]) {
    if (!mnt || !mnt->root_inode || !node) return -ESTALE;
    size_t n = kstrlen(mnt->target);
    kmemcpy(path, mnt->target, n);
    return find_descendant(mnt->root_inode, node, path, n) ? 0 : -ESTALE;
}

static int project_path(char *out, struct vfs_mount *base, const char *path,
                        struct vfs_mount *peer, const char *prefix) {
    const char *suffix = path + kstrlen(base->target);
    if (base->root_inode == peer->root_inode) return rebase(out, prefix, suffix);
    struct vfs_inode *point;
    if (tmpfs_lookup(base, suffix, &point)) return -ENOENT;
    size_t len = kstrlen(prefix);
    kmemcpy(out, prefix, len);
    return find_descendant(peer->root_inode, point, out, len) ? 0 : -ENOENT;
}

/* A mount event travels to peers, then down master-to-slave edges only. */
static void receivers(struct vfs_mount *start, struct mount_list *list) {
    list->count = 1;
    list->index[0] = (unsigned)(start - vfs_mounts);
    uint64_t left = mounted & ~mount_bit(start);
    for (unsigned n = 0; n < list->count; ++n) {
        const struct vfs_mount *m = &vfs_mounts[list->index[n]];
        if (!m->peer) continue;
        for (uint64_t bits = left; bits; bits &= bits - 1) {
            unsigned i = (unsigned)__builtin_ctzll(bits);
            struct vfs_mount *other = &vfs_mounts[i];
            if (other->peer != m->peer && other->master != m->peer) continue;
            list->index[list->count++] = i;
            left &= ~(1UL << i);
        }
    }
}

/* Build a complete new topology before touching references. This workspace
 * is outside the kernel stack and never held across a blocking operation. */
static struct vfs_mount staged[VFS_MOUNT_MAX];

int vfs_bind_mount(const char *source, const char *target, unsigned flags) {
    char rel[256];
    struct vfs_mount *src = vfs_find_mount(source, rel, sizeof(rel));
    if (!src || src->fs_type != VFS_FS_TMPFS) return -EOPNOTSUPP;
    struct vfs_inode *root = NULL;
    int err = tmpfs_lookup(src, rel, &root);
    if (err) return err;
    if ((root->mode & 0170000) != 0040000) return -ENOTDIR;
    int move = !!(flags & VFS_MS_MOVE);
    struct vfs_mount *dst = vfs_find_mount(target, NULL, 0);
    if (move) {
        struct vfs_mount *parent = vfs_mount_by_id(src->parent_id);
        if (*rel || (parent && parent->peer)) return -EINVAL;
        if (path_covers(source, target)) return -ELOOP;
    } else if (src->unbindable) return -EINVAL;

    struct mount_list from, to = {0};
    subtree(src, source, !move, &from);
    if (!move && !(flags & VFS_MS_REC)) from.count = 1;
    if (dst) receivers(dst, &to);
    else to.count = 1;
    if (dst && dst->peer)
        for (unsigned i = 0; i < from.count; i++)
            if (vfs_mounts[from.index[i]].unbindable) return -EINVAL;

    uint64_t used = mounted;
    /* Each follower inherits from its immediate upstream copy, not the
     * original source. Slots identify per-subtree groups in staged[]. */
    static uint8_t copies[VFS_MOUNT_MAX][VFS_MOUNT_MAX];
    kmemset(copies, 0, sizeof(copies));
    unsigned placed[VFS_MOUNT_MAX] = {0};
    kmemcpy(staged, vfs_mounts, sizeof(staged));
    for (unsigned k = 0; k < to.count; ++k) {
        struct vfs_mount *parent = dst ? &vfs_mounts[to.index[k]] : NULL;
        char path[256];
        err = k ? project_path(path, dst, target, parent, staged[to.index[k]].target)
                : rebase(path, "", target);
        if (err == -ENOENT) continue;
        if (err) return err;
        /* A peer rooted at the projected dentry can resolve back to the
         * same mountpoint. One event installs a single layer there. */
        if (k && parent->ns == dst->ns && !kstrcmp(path, target)) continue;
        unsigned upstream = 0;
        if (k && parent->peer != dst->peer) {
            for (unsigned j = 0; j < k; j++) {
                const struct vfs_mount *prev = &vfs_mounts[to.index[j]];
                if (!copies[j][0]) continue;
                if (parent->peer && prev->peer == parent->peer) {
                    upstream = j;
                    break;
                }
                if (prev->peer == parent->master) upstream = j;
            }
        }
        /* A receiver may already have a stack at this point. Resolve it
         * before copying so an unbindable boundary prunes the entire copy. */
        unsigned covers = 0;
        uint32_t anchor = parent ? parent->id : 0;
        if (k) {
            while (covers < VFS_MOUNT_MAX) {
                unsigned j;
                for (j = 0; j < VFS_MOUNT_MAX; j++) {
                    const struct vfs_mount *over = &staged[j];
                    if (over->used && over->ns == parent->ns && over->parent_id == anchor &&
                        !kstrcmp(over->target, path)) break;
                }
                if (j == VFS_MOUNT_MAX) break;
                if (staged[j].unbindable) { covers = VFS_MOUNT_MAX; break; }
                anchor = staged[j].id;
                covers++;
            }
            if (covers == VFS_MOUNT_MAX) continue;
        }
        for (unsigned n = 0; n < from.count; ++n) {
            unsigned i = from.index[n], slot = i;
            const struct vfs_mount *old = &vfs_mounts[i];
            if (!move || k) {
                if (used == UINT64_MAX) return -ENOSPC;
                slot = (unsigned)__builtin_ctzll(~used);
                used |= 1UL << slot;
            }
            struct vfs_mount *m = &staged[slot];
            *m = *old;
            m->ns = parent ? parent->ns : active_mount_ns();
            if (!move || k) {
                m->id = next_mount_id++;
                m->bound = 1;
            }
            if (!n) {
                m->root_inode = root;
                m->parent_id = anchor;
                m->cover_depth = covers;
            } else {
                const struct vfs_mount *p = vfs_mount_by_id(old->parent_id);
                if (!p) return -EINVAL;
                m->parent_id = staged[placed[p - vfs_mounts]].id;
            }
            err = rebase(m->target, path, n ? old->target + kstrlen(source) : "");
            if (err) return err;
            placed[i] = slot;
            copies[k][n] = slot + 1;
            if (dst && dst->peer) {
                if (!k) {
                    if (!m->peer) m->peer = next_group++;
                } else {
                    const struct vfs_mount *origin = &staged[copies[upstream][n] - 1];
                    if (parent->peer && parent->peer == vfs_mounts[to.index[upstream]].peer) {
                        m->peer = origin->peer;
                        m->master = origin->master;
                    } else {
                        m->master = origin->peer;
                        m->peer = parent->peer ? next_group++ : 0;
                    }
                }
            }
        }
    }
    for (uint64_t bits = used & ~mounted; bits; bits &= bits - 1)
        vfs_inode_get(staged[__builtin_ctzll(bits)].root_inode);
    kmemcpy(vfs_mounts, staged, sizeof(staged));
    mounted = used;
    return 0;
}

/* A namespace reference belongs to a task or to an open namespace file.
 * Namespace zero is the session's initial namespace and is always pinned.
 * Copies share backing inodes and peer groups, never mutable mount records. */
static unsigned ns_refs[16];

void mount_ns_get(unsigned ns) {
    if (ns) ns_refs[ns]++;
}

int mount_ns_copy(unsigned source) {
    unsigned ns;
    for (ns = 1; ns < sizeof(ns_refs) / sizeof(ns_refs[0]); ns++)
        if (!ns_refs[ns]) break;
    if (ns == sizeof(ns_refs) / sizeof(ns_refs[0])) return -ENOSPC;
    uint64_t used = mounted;
    unsigned slots[VFS_MOUNT_MAX] = {0};
    for (uint64_t bits = mounted; bits; bits &= bits - 1) {
        unsigned i = (unsigned)__builtin_ctzll(bits);
        if (vfs_mounts[i].ns != source) continue;
        if (used == UINT64_MAX) return -ENOSPC;
        unsigned j = (unsigned)__builtin_ctzll(~used);
        used |= 1UL << j;
        slots[i] = j + 1;
        staged[j] = vfs_mounts[i];
        staged[j].id = next_mount_id++;
        staged[j].ns = ns;
        staged[j].bound = 1;
    }
    for (unsigned i = 0; i < VFS_MOUNT_MAX; ++i) {
        if (!slots[i]) continue;
        struct vfs_mount *m = &staged[slots[i] - 1];
        if (m->parent_id) {
            struct vfs_mount *p = vfs_mount_by_id(m->parent_id);
            if (!p || !slots[p - vfs_mounts]) return -EINVAL;
            m->parent_id = staged[slots[p - vfs_mounts] - 1].id;
        }
    }
    for (uint64_t bits = used & ~mounted; bits; bits &= bits - 1) {
        unsigned i = (unsigned)__builtin_ctzll(bits);
        vfs_mounts[i] = staged[i];
        vfs_inode_get(staged[i].root_inode);
    }
    mounted = used;
    ns_refs[ns] = 1;
    return (int)ns;
}

/* Keep an unreachable owner until the last alias in another namespace
 * disappears. The owner retains the directory tree for every such alias. */
static void reap_mount_owners(void) {
    for (uint64_t bits = mounted; bits; bits &= bits - 1) {
        struct vfs_mount *m = &vfs_mounts[__builtin_ctzll(bits)];
        if (m->ns != UINT32_MAX || vfs_mount_busy(m->id)) continue;
        int busy = 0;
        for (uint64_t rest = mounted; rest; rest &= rest - 1) {
            struct vfs_mount *other = &vfs_mounts[__builtin_ctzll(rest)];
            if (other->bound && other->root_inode->mount_id == m->id) { busy = 1; break; }
        }
        if (busy) continue;
        if (m->loop_image && vfs_sync_image(m)) continue;
        mounted &= ~mount_bit(m);
        tmpfs_destroy_mount(m);
        kmemset(m, 0, sizeof(*m));
    }
}

/* Namespace removal makes the mount unreachable, but writes through
 * previously opened files still belong to this superblock. */
void vfs_reap_detached(uint32_t mount_id) {
    struct vfs_mount *m = vfs_mount_by_id(mount_id);
    if (m && m->ns == UINT32_MAX) reap_mount_owners();
}

/* A detached bind pins the owning superblock exactly like a published
 * bind. It has no path, peer or parent until move_mount commits it.
 * Mount namespace ids are allocated from ns_refs; UINT32_MAX is used for
 * owners pending collection. No entry from either set is visible by path. */
#define NS_DETACHED (UINT32_MAX - 1U)
int vfs_clone_detached(uint32_t source_id, struct vfs_inode *root, uint32_t *id) {
    struct vfs_mount *source = vfs_mount_by_id(source_id);
    if (!source || !root || source->root_inode->mount_id != root->mount_id) return -ESTALE;
    if (source->unbindable) return -EINVAL;
    if ((root->mode & 0170000U) != 0040000U) return -EOPNOTSUPP;
    for (unsigned i = 0; i < VFS_MOUNT_MAX; ++i) {
        struct vfs_mount *slot = &vfs_mounts[i];
        if (slot->used) continue;
        *slot = *source;
        slot->id = next_mount_id++;
        slot->ns = NS_DETACHED;
        slot->target[0] = 0;
        slot->parent_id = slot->peer = slot->master = slot->cover_depth = 0;
        slot->bound = 1;
        slot->root_inode = root;
        vfs_inode_get(root);
        mounted |= mount_bit(slot);
        *id = slot->id;
        return 0;
    }
    return -ENOSPC;
}

void vfs_discard_clone(uint32_t id) {
    struct vfs_mount *m = vfs_mount_by_id(id);
    if (!m || m->ns != NS_DETACHED) return;
    mounted &= ~mount_bit(m);
    vfs_inode_put(m->root_inode);
    kmemset(m, 0, sizeof(*m));
    reap_mount_owners();
}

int vfs_publish_clone(uint32_t id, const char *target) {
    struct vfs_mount *m = vfs_mount_by_id(id);
    if (!m || m->ns != NS_DETACHED) return -EBUSY;
    size_t n = kstrlen(target);
    if (target[0] != '/') return -EINVAL;
    if (n >= sizeof(m->target)) return -ENAMETOOLONG;
    struct vfs_mount *parent = vfs_find_mount(target, NULL, 0);
    if (parent && !kstrcmp(parent->target, target)) return -EBUSY;
    if (parent && parent->peer) return -EOPNOTSUPP;
    kmemcpy(m->target, target, n + 1);
    m->parent_id = parent ? parent->id : 0;
    m->ns = active_mount_ns();
    return 0;
}

void mount_ns_put(unsigned ns) {
    if (!ns || --ns_refs[ns]) return;
    for (uint64_t bits = mounted; bits; bits &= bits - 1) {
        struct vfs_mount *m = &vfs_mounts[__builtin_ctzll(bits)];
        if (m->ns != ns) continue;
        leave_group(m, 0);
        if (m->bound) {
            mounted &= ~mount_bit(m);
            vfs_inode_put(m->root_inode);
            kmemset(m, 0, sizeof(*m));
        } else {
            m->ns = UINT32_MAX;
            m->parent_id = 0;
        }
    }
    reap_mount_owners();
}

int vfs_image_busy(const struct vfs_inode *image) {
    if (!image) return 0;
    for (uint64_t bits = mounted; bits; bits &= bits - 1)
        if (vfs_mounts[__builtin_ctzll(bits)].loop_image == image) return 1;
    return 0;
}

int vfs_sync_image(struct vfs_mount *m) {
    if (!m || !m->loop_image || m->bound || m->readonly) return 0;
    if (m->loop_image->seals & VFS_WRITE_SEALS) return -EPERM;
    if (m->loop_clean && !m->loop_mapped && !m->loop_image->may_be_mapped &&
        m->image_version == m->loop_image->data_version) return 0;
    int err = m->format->sync(m);
    if (!err) {
        m->image_version = m->loop_image->data_version;
        m->loop_clean = 1;
    }
    return err;
}

int vfs_sync_images(void) {
    for (uint64_t bits = mounted; bits; bits &= bits - 1) {
        struct vfs_mount *m = &vfs_mounts[__builtin_ctzll(bits)];
        if (!m->loop_image || m->bound) continue;
        int err = vfs_sync_image(m);
        if (err) return err;
    }
    return 0;
}

int vfs_umount(const char *path, int detach) {
    struct vfs_mount *m = vfs_find_mount(path, NULL, 0);
    if (!m || kstrcmp(m->target, path)) return -EINVAL;
    struct vfs_mount *parent = vfs_mount_by_id(m->parent_id);
    for (unsigned depth = 0; depth < m->cover_depth && parent; depth++)
        parent = vfs_mount_by_id(parent->parent_id);
    uint64_t remove = mount_bit(m);
    if (parent && parent->peer) {
        struct mount_list partners;
        receivers(parent, &partners);
        for (unsigned i = 1; i < partners.count; i++) {
            struct vfs_mount *p = &vfs_mounts[partners.index[i]];
            char alias[256];
            if (project_path(alias, parent, path, p, p->target)) continue;
            for (unsigned j = 0; j < VFS_MOUNT_MAX; j++) {
                struct vfs_mount *other = &vfs_mounts[j];
                if (!other->used || other->root_inode != m->root_inode || kstrcmp(other->target, alias)) continue;
                struct vfs_mount *at = vfs_mount_by_id(other->parent_id);
                while (at && at != p && !kstrcmp(at->target, alias)) at = vfs_mount_by_id(at->parent_id);
                if (at == p)
                    remove |= 1UL << j;
            }
        }
    }
    for (uint64_t bits = remove; bits; bits &= bits - 1) {
        struct mount_list list;
        struct vfs_mount *at = &vfs_mounts[__builtin_ctzll(bits)];
        subtree(at, at->target, 0, &list);
        if (!detach && vfs_mount_busy(at->id)) {
            if (at == m) return -EBUSY;
            remove &= ~mount_bit(at);
            continue;
        }
        if (!detach && list.count > 1) {
            if (at == m) return -EBUSY;
            /* A propagated unmount may remove a covered layer while
             * retaining the local mount stacked directly over it. */
            for (unsigned j = 1; j < list.count; ++j) {
                struct vfs_mount *child = &vfs_mounts[list.index[j]];
                if (!(remove & mount_bit(child)) && kstrcmp(child->target, at->target))
                    remove &= ~mount_bit(at);
            }
            continue;
        }
        for (unsigned j = 1; j < list.count; j++) remove |= 1UL << list.index[j];
    }
    /* Never destroy an owning superblock while another live bind uses it. */
    for (uint64_t bits = mounted & ~remove; bits; bits &= bits - 1) {
        struct vfs_mount *other = &vfs_mounts[__builtin_ctzll(bits)];
        if (!other->bound) continue;
        struct vfs_mount *owner = vfs_mount_by_id(other->root_inode->mount_id);
        if (owner && (remove & mount_bit(owner))) return -EBUSY;
    }
    /* 在修改挂载关系、释放绑定引用之前完成写回。失败时挂载保持可访问。 */
    for (uint64_t bits = remove; bits; bits &= bits - 1) {
        struct vfs_mount *at = &vfs_mounts[__builtin_ctzll(bits)];
        if (!at->loop_image || at->bound) continue;
        int err = vfs_sync_image(at);
        if (err) return err;
    }
    for (uint64_t bits = mounted & ~remove; bits; bits &= bits - 1) {
        struct vfs_mount *child = &vfs_mounts[__builtin_ctzll(bits)];
        struct vfs_mount *p = vfs_mount_by_id(child->parent_id);
        while (p && (remove & mount_bit(p))) {
            child->parent_id = p->parent_id;
            if (child->cover_depth) child->cover_depth--;
            p = vfs_mount_by_id(child->parent_id);
        }
    }
    for (uint64_t bits = remove; bits; bits &= bits - 1) {
        struct vfs_mount *at = &vfs_mounts[__builtin_ctzll(bits)];
        leave_group(at, 0);
        if (at->bound) vfs_inode_put(at->root_inode);
    }
    for (uint64_t bits = remove; bits; bits &= bits - 1) {
        struct vfs_mount *at = &vfs_mounts[__builtin_ctzll(bits)];
        if (!at->bound && detach && vfs_mount_busy(at->id)) {
            at->ns = UINT32_MAX;
            at->parent_id = 0;
            remove &= ~mount_bit(at);
            continue;
        }
        if (!at->bound) tmpfs_destroy_mount(at);
        kmemset(at, 0, sizeof(*at));
    }
    mounted &= ~remove;
    reap_mount_owners();
    return 0;
}

static unsigned saved_cache_pressure;

/**
 * vfs_enter_tmpfs_scope() - 为独立执行会话建立新的临时挂载表。
 *
 * 先保存原表，再创建新的 /tmp 与 /dev/shm；创建失败时恢复旧表。
 * Context: 测试组会话切换路径；调用者必须排除并发挂载和旧作用域引用。
 * Return: 成功返回 0；已有作用域返回 -EBUSY；挂载失败透传负 errno。
 */
int vfs_enter_tmpfs_scope(void) {
    if (tmpfs_scope_active) return -EBUSY;
    saved_cache_pressure = vfs_cache_pressure;
    kmemcpy(saved_mounts, vfs_mounts, sizeof(vfs_mounts));
    saved_mask = mounted;
    mounted = 0;
    kmemset(vfs_mounts, 0, sizeof(vfs_mounts));
    tmpfs_scope_active = 1;

    int status = vfs_mount_tmpfs("/tmp", 0, 0);
    if (!status) status = vfs_mount_tmpfs("/dev/shm", 0, 0);
    if (status) vfs_leave_tmpfs_scope();
    return status;
}

/**
 * vfs_leave_tmpfs_scope() - 销毁会话临时挂载并恢复先前挂载表。
 *
 * 调用者必须先释放当前会话的任务、打开文件和映射引用。
 * Context: 会话结束路径；调用者必须串行化挂载表；可释放物理页。
 */
void vfs_leave_tmpfs_scope(void) {
    if (!tmpfs_scope_active) return;
    (void)vfs_sync_images();
    vfs_cache_pressure = saved_cache_pressure;
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!vfs_mounts[i].used || !vfs_mounts[i].bound) continue;
        vfs_inode_put(vfs_mounts[i].root_inode);
        vfs_mounts[i].used = 0;
    }
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (vfs_mounts[i].used) tmpfs_destroy_mount(&vfs_mounts[i]);
    }
    kmemcpy(vfs_mounts, saved_mounts, sizeof(vfs_mounts));
    mounted = saved_mask;
    tmpfs_scope_active = 0;
}

/**
 * vfs_find_mount() - 逐层进入可见的挂载，避免越过覆盖层访问下层子挂载。
 * @logical_path: 输入只读；NUL 结尾绝对路径，不可为 NULL。
 * @rel_path: 输出；挂载内相对路径缓冲区，可为 NULL。
 * @rel_cap: 输入只读；@rel_path 容量，单位为字节；零时不写入。
 * Context: 路径解析路径；调用者必须串行化挂载表更新；不主动等待设备。
 * Return: 命中返回借用挂载对象；无效路径或无匹配返回 NULL。
 */
struct vfs_mount *vfs_find_mount(const char *logical_path, char *rel_path, size_t rel_cap) {
    struct vfs_mount *m = vfs_umount_target(logical_path, rel_path, rel_cap);
    if (m) m->expire_mark = 0;
    return m;
}

/* Looking up the target of umount must not itself count as renewed use. */
struct vfs_mount *vfs_umount_target(const char *logical_path, char *rel_path, size_t rel_cap) {
    if (!vfs_initialized || !logical_path || logical_path[0] != '/') return NULL;
    struct vfs_mount *best = NULL;
    size_t best_len = 0;
    size_t path_len = kstrlen(logical_path);
    unsigned ns = active_mount_ns();
    uint64_t remaining = mounted;
    while (remaining) {
        unsigned pick = VFS_MOUNT_MAX;
        size_t len = path_len + 1;
        for (uint64_t bits = remaining; bits; bits &= bits - 1) {
            unsigned i = (unsigned)__builtin_ctzll(bits);
            struct vfs_mount *m = &vfs_mounts[i];
            if (m->ns != ns || m->parent_id != (best ? best->id : 0)) continue;
            size_t tlen = kstrlen(m->target);
            if (tlen >= len || (logical_path[tlen] && logical_path[tlen] != '/')) continue;
            if (kmemcmp(logical_path, m->target, tlen)) continue;
            pick = i;
            len = tlen;
        }
        if (pick == VFS_MOUNT_MAX) break;
        remaining &= ~(1UL << pick);
        best = &vfs_mounts[pick];
        best_len = len;
    }
    if (best && rel_path && rel_cap) {
        const char *rem = logical_path + best_len;
        while (*rem == '/') rem++;
        size_t rlen = kstrlen(rem);
        if (rlen >= rel_cap) rlen = rel_cap - 1;
        kmemcpy(rel_path, rem, rlen);
        rel_path[rlen] = 0;
    }
    return best;
}

/**
 * vfs_mount_by_id() - 按挂载标识查找当前作用域实例。
 * @mount_id: 输入只读；有效挂载标识。
 * Context: 调用者必须串行化挂载表更新；不休眠。
 * Return: 命中返回借用挂载对象，否则返回 NULL。
 */
struct vfs_mount *vfs_mount_by_id(uint32_t mount_id) {
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (vfs_mounts[i].used && vfs_mounts[i].id == mount_id) return &vfs_mounts[i];
    }
    return NULL;
}

/**
 * vfs_format_mounts() - 序列化当前挂载表为 proc 风格文本。
 * @buf: 输出；调用者持有的缓冲区，不可为 NULL。
 * @cap: 输入只读；缓冲区容量，单位为字节，必须大于零。
 * Context: proc 文件读取路径；调用者必须串行化挂载表更新；不休眠。
 * Return: 实际写入字节数，不含末尾 NUL。
 */
size_t vfs_format_mounts(char *buf, size_t cap) {
    static const char base[] = "/dev/root / ext4 rw,relatime 0 0\nproc /proc proc rw,nosuid,nodev,noexec 0 0\n";
    size_t pos = 0;
    size_t blen = sizeof(base) - 1;
    if (blen >= cap) blen = cap - 1;
    kmemcpy(buf, base, blen);
    pos = blen;
    for (unsigned i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!vfs_mounts[i].used || vfs_mounts[i].ns != active_mount_ns()) continue;
        const char *pre = "tmpfs ";
        char dev[] = "/dev/loop0 ";
        if (vfs_mounts[i].loop_image) {
            dev[9] += vfs_mounts[i].loop_index;
            pre = dev;
        }
        unsigned attr = vfs_mounts[i].attrs;
        const char *options[] = {
            " ", vfs_mounts[i].format ? vfs_mounts[i].format->name : "tmpfs", " ",
            vfs_mounts[i].readonly ? "ro" : "rw",
            attr & 2 ? ",nosuid" : "", attr & 4 ? ",nodev" : "", attr & 8 ? ",noexec" : "",
            attr & 0x10 ? ",noatime" : attr & 0x20 ? ",strictatime" : ",relatime",
            attr & 0x80 ? ",nodiratime" : "", " 0 0\n"
        };
        char mid[96];
        size_t n = 0;
        for (unsigned j = 0; j < sizeof(options) / sizeof(*options); j++) {
            size_t len = kstrlen(options[j]);
            kmemcpy(mid + n, options[j], len);
            n += len;
        }
        mid[n] = 0;
        size_t l1 = kstrlen(pre), l2 = kstrlen(vfs_mounts[i].target), l3 = kstrlen(mid);
        if (pos + l1 + l2 + l3 >= cap) break;
        kmemcpy(buf + pos, pre, l1); pos += l1;
        kmemcpy(buf + pos, vfs_mounts[i].target, l2); pos += l2;
        kmemcpy(buf + pos, mid, l3); pos += l3;
    }
    buf[pos] = 0;
    return pos;
}

/**
 * vfs_ext4_read() - 经唯一文件页缓存读取 EXT4 内容。
 * @inode: 输入只读；仍有效的 EXT4 inode，NULL 被视为 EOF。
 * @offset: 输入只读；文件字节偏移。
 * @dst: 输出；至少容纳 @count 字节的调用者缓冲区。
 * @count: 输入只读；请求字节数。
 * Context: 调用者必须串行化文件长度与页缓存；缺页可等待块 I/O。
 * Return: 已读取字节数，EOF 为 0；首次缺页失败返回 -EIO。
 */
int vfs_ext4_read(struct vfs_inode *inode, uint64_t offset, void *dst, size_t count) {
    if (!inode || offset >= inode->size || !count) return 0;
    uint64_t rem = inode->size - offset;
    if (count > rem) count = (size_t)rem;
    size_t done = 0;
    while (done < count) {
        uint64_t pos = offset + done;
        uint64_t pg_idx = pos >> HAL_PAGE_SHIFT;
        size_t pg_off = (size_t)(pos & (HAL_PAGE_SIZE - 1));
        size_t chunk = HAL_PAGE_SIZE - pg_off;
        if (chunk > count - done) chunk = count - done;
        struct page *p = pagecache_get_or_read(inode, pg_idx, 0);
        if (!p) return done ? (int)done : -EIO;
        kmemcpy((uint8_t *)dst + done, (uint8_t *)page_to_phys(p) + pg_off, chunk);
        page_put(p);
        done += chunk;
    }
    return (int)done;
}

/**
 * vfs_ext4_write() - 修改统一文件页缓存并延迟写回 EXT4。
 * @inode: 输入输出；仍有效的 EXT4 inode，不可为 NULL。
 * @offset: 输入只读；文件字节偏移。
 * @src: 输入只读；至少包含 @count 字节的调用者缓冲区。
 * @count: 输入只读；请求字节数。
 *
 * 覆盖完整新页时免读盘；增长文件同时更新内存长度与脏元数据。
 * Context: 调用者必须串行化 inode、页缓存与映射；缺页和阈值回写可等待 I/O。
 * Return: 已写入字节数；首段分配失败返回 -ENOMEM，参数错误返回 -EINVAL。
 */
int vfs_ext4_write(struct vfs_inode *inode, uint64_t offset, const void *src, size_t count) {
    if (!inode) return -EINVAL;
    size_t done = 0;
    while (done < count) {
        uint64_t pos = offset + done;
        uint64_t pg_idx = pos >> HAL_PAGE_SHIFT;
        size_t pg_off = (size_t)(pos & (HAL_PAGE_SIZE - 1));
        size_t chunk = HAL_PAGE_SIZE - pg_off;
        if (chunk > count - done) chunk = count - done;
        int full_overwrite = (pg_off == 0 && chunk == HAL_PAGE_SIZE) ||
                             (pg_off == 0 && pos >= inode->size);
        struct page *p = pagecache_get_or_read(inode, pg_idx, full_overwrite);
        if (!p) return done ? (int)done : -ENOMEM;
        kmemcpy((uint8_t *)page_to_phys(p) + pg_off, (const uint8_t *)src + done, chunk);
        if (pos + chunk > inode->size) {
            inode->size = pos + chunk;
            inode->ext4.size = inode->size;
            inode->blocks = (uint32_t)((inode->size + 511UL) / 512UL);
            inode->ext4.blocks = inode->blocks;
        }
        inode->dirty_meta = 1;
        pagecache_mark_dirty(p);
        page_put(p);
        done += chunk;
    }
    return (int)done;
}

/**
 * vfs_ext4_truncate() - 调整文件长度并同步页缓存的 EOF 视图。
 * @inode: 输入输出；仍有效的 EXT4 inode，不可为 NULL。
 * @new_size: 输入只读；目标长度，单位为字节。
 *
 * 缩短时驱逐尾部页；扩展时经写路径填零；清空文件调用后端释放 extent。
 * Context: 调用者必须串行化 inode、页缓存及映射；后端操作可等待 I/O。
 * Return: 成功返回 0；失败返回 -EINVAL、-EIO 或扩展写入错误。
 */
int vfs_ext4_truncate(struct vfs_inode *inode, uint64_t new_size) {
    if (!inode) return -EINVAL;
    pagecache_truncate_inode(inode, new_size);
    if (new_size == 0) {
        if (ext4_truncate_file(&inode->ext4)) return -EIO;
        inode->size = 0;
        inode->blocks = 0;
        inode->dirty_meta = 0;
        return 0;
    }
    if (new_size > inode->size) {
        static uint8_t zero[4096];
        uint64_t pos = inode->size;
        while (pos < new_size) {
            size_t n = new_size - pos > sizeof(zero) ? sizeof(zero) : (size_t)(new_size - pos);
            int w = vfs_ext4_write(inode, pos, zero, n);
            if (w < 0) return w;
            pos += (size_t)w;
        }
        return 0;
    }
    inode->size = new_size;
    inode->ext4.size = new_size;
    inode->dirty_meta = 1;
    return 0;
}

/**
 * vfs_ext4_sync_inode() - 将指定 EXT4 inode 的脏页写回后端。
 * @inode: 输入输出；仍有效的 inode；NULL 或其他文件系统视为无需同步。
 * Context: 同步或关闭路径；调用者必须串行化 inode 与页缓存；可等待 I/O。
 * Return: 写回成功返回 0；任一页失败返回 -EIO。
 */
int vfs_ext4_sync_inode(struct vfs_inode *inode) {
    if (!inode || inode->fs_type != VFS_FS_EXT4) return 0;
    return pagecache_writeback_inode(inode);
}
