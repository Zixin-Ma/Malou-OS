/*
 * 内存文件系统 tmpfs（tmpfs.c）。
 * 所属子系统：kernel/fs。
 * 设计说明：
 *   - 文件数据直接复用统一页缓存的 struct page（不写盘，仅在 unlink 且无引用时释放）；
 *   - 目录项直接挂在 parent_inode->children 链表上；
 *   - 支持多挂载实例、MS_RDONLY 校验、文件/目录/重命名/截断/mmap 与 execve。
 */
#include "kernel.h"
#include "slab.h"
#include "vfs.h"

static struct slab_cache tmpfs_dentry_slab;
#define TMPFS_BUCKETS 8192U
static struct list_head names[TMPFS_BUCKETS];

/* The name index borrows the dentry from the directory. It never stores a
 * negative entry; the sibling list remains the authority for iteration. */
static unsigned name_bucket(uint64_t ino, uint32_t hash) {
    return (ino * 131UL ^ hash) & (TMPFS_BUCKETS - 1);
}

static void insert_name(struct vfs_inode *parent, struct vfs_dentry *d) {
    parent->dir_hint = NULL;
    d->parent_ino = parent->ino;
    d->mount_id = parent->mount_id;
    d->name_hash = vfs_name_hash(d->name);
    d->cookie = 2 + parent->next_cookie++;
    if ((d->inode->mode & 0170000U) == 0040000U) d->inode->dir_parent = parent->ino;
    list_add(&d->hash_node, &names[name_bucket(parent->ino, d->name_hash)]);
    list_add_tail(&d->sibling_node, &parent->children);
}

static void detach_name(struct vfs_inode *parent, struct vfs_dentry *d) {
    parent->dir_hint = NULL;
    list_del(&d->hash_node);
    list_del(&d->sibling_node);
}

/* tmpfs size= accepts bytes, binary suffixes or a fraction of managed
 * memory. nr_blocks= is in pages. Zero removes the mount-specific cap. */
int tmpfs_parse_limit(const char *s, int blocks, unsigned *out) {
    if (!s || *s < '0' || *s > '9') return -EINVAL;
    uint64_t n = 0;
    while (*s >= '0' && *s <= '9') {
        unsigned d = *s++ - '0';
        if (n > (UINT64_MAX - d) / 10) return -ERANGE;
        n = n * 10 + d;
    }
    if (!blocks && *s == '%' && !s[1]) {
        if (n > 100) return -EINVAL;
        n = vm_total_pages() * n / 100;
    } else {
        if (*s) {
            unsigned shift;
            switch (*s++) {
            case 'k': case 'K': shift = 10; break;
            case 'm': case 'M': shift = 20; break;
            case 'g': case 'G': shift = 30; break;
            case 't': case 'T': shift = 40; break;
            default: return -EINVAL;
            }
            if (*s || n > (UINT64_MAX >> shift)) return -ERANGE;
            n <<= shift;
        }
        if (!blocks && n) n = ((n - 1) >> HAL_PAGE_SHIFT) + 1;
    }
    if (n > UINT32_MAX) return -ERANGE;
    *out = n ? (unsigned)n : vm_total_pages();
    return 0;
}
static uint64_t next_tmpfs_ino = 1000000UL;
static int tmpfs_ready;

/**
 * tmpfs_init() - 初始化目录项对象池和 inode 编号源。
 * Context: 首次创建 tmpfs 根目录前；调用者必须排除并发初始化；不休眠。
 */
void tmpfs_init(void) {
    slab_init(&tmpfs_dentry_slab, sizeof(struct vfs_dentry));
    for (unsigned i = 0; i < TMPFS_BUCKETS; ++i) list_init(&names[i]);
    next_tmpfs_ino = 1000000UL;
    tmpfs_ready = 1;
}

/* statfs 与 fstatfs 使用 ST_* 编码，区别于 fsmount 的属性位。 */
uint64_t tmpfs_stat_flags(const struct vfs_mount *mnt) {
    unsigned attrs = mnt->attrs;
    uint64_t flags = 0x20U | (attrs & 14U) | !!mnt->readonly;
    if (attrs & 0x10) flags |= 1024;
    else if (!(attrs & 0x20)) flags |= 4096;
    if (attrs & 0x80) flags |= 2048;
    if (attrs & VFS_NOSYMFOLLOW) flags |= 0x2000;
    return flags;
}

/* A successful sync covers the tree and the matching backing-file version.
 * Once mmap has made either side accessible without going through VFS
 * hooks, conservatively reserialize it on every sync. */
static struct vfs_mount *note_change(struct vfs_inode *node, int mapped) {
    if (!node || node->fs_type != VFS_FS_TMPFS) return NULL;
    node->data_version++;
    if (mapped) node->may_be_mapped = 1;
    if (!node->mount_id) return NULL;
    struct vfs_mount *m = vfs_mount_by_id(node->mount_id);
    if (m && m->loop_image) {
        m->loop_clean = 0;
        if (mapped) m->loop_mapped = 1;
    }
    return m;
}

void tmpfs_changed(struct vfs_inode *node, int mapped) {
    (void)note_change(node, mapped);
}

/* One sample for all timestamps touched by this operation. Backends with
 * whole-second inodes report exactly what can survive a remount. */
void vfs_stamp(struct vfs_inode *node, uint64_t now_ns, unsigned fields) {
    struct vfs_mount *mnt = note_change(node, 0);
    uint64_t sec = now_ns / 1000000000UL;
    uint32_t ns = node->fs_type == VFS_FS_TMPFS && !(mnt && mnt->format) ?
                  now_ns % 1000000000UL : 0;
    if (fields & VFS_ATIME) { node->atime = sec; node->atime_nsec = ns; }
    if (fields & VFS_MTIME) { node->mtime = sec; node->mtime_nsec = ns; }
    if (fields & VFS_CTIME) { node->ctime = sec; node->ctime_nsec = ns; }
}

static int before_or_equal(uint64_t sec, uint32_t ns, uint64_t other, uint32_t other_ns) {
    return (int64_t)sec < (int64_t)other || (sec == other && ns <= other_ns);
}

void tmpfs_touch_atime(struct vfs_inode *node, uint32_t mount_id) {
    if (node->inode_flags & VFS_NOATIME) return;
    struct vfs_mount *mnt = vfs_mount_by_id(mount_id ? mount_id : node->mount_id);
    if (!mnt || mnt->readonly || (mnt->attrs & 0x10)) return;
    if ((mnt->attrs & 0x80) && (node->mode & 0170000U) == 0040000U) return;
    uint64_t now_ns = realtime_nanoseconds();
    uint64_t now = now_ns / 1000000000UL;
    unsigned ns = mnt->format ? 0 : now_ns % 1000000000UL;
    if ((mnt->attrs & 0x20) ||
        before_or_equal(node->atime, node->atime_nsec, node->mtime, node->mtime_nsec) ||
        before_or_equal(node->atime, node->atime_nsec, node->ctime, node->ctime_nsec) ||
        (int64_t)node->atime <= (int64_t)now - 86400) {
        if (node->atime != now || node->atime_nsec != ns)
            vfs_stamp(node, now_ns, VFS_ATIME);
    }
}

/**
 * tmpfs_create_root() - 为新挂载点分配根目录 inode。
 * @mount_id: 输入只读；新挂载实例标识。
 * @mode: 输入只读；目录权限位掩码，低 12 位有效。
 * Context: 挂载创建路径；调用者必须串行化 inode 编号与缓存；可分配内存。
 * Return: 成功返回借用的根 inode；分配失败返回 NULL。
 */
struct vfs_inode *tmpfs_create_root(uint32_t mount_id, uint16_t mode) {
    if (!tmpfs_ready) tmpfs_init();
    struct vfs_inode *root = vfs_icache_alloc(VFS_FS_TMPFS, mount_id, next_tmpfs_ino++);
    if (!root) return NULL;
    root->mode = (uint16_t)(0040000U | (mode & 07777U));
    root->nlink = 2;
    vfs_stamp(root, realtime_nanoseconds(), VFS_ATIME | VFS_MTIME | VFS_CTIME);
    return root;
}

/**
 * tmpfs_free_subtree() - 递归移除目录树中的名字并回收无引用 inode。
 * @node: 输入输出；仍有效的树根 inode，NULL 被忽略。
 * Context: 卸载路径；调用者必须排除并发查找、打开与映射；可释放页。
 */
static void tmpfs_free_subtree(struct vfs_inode *node) {
    if (!node) return;
    if ((node->mode & 0xf000U) == 0x4000U) {
        struct vfs_dentry *d, *tmp;
        list_for_each_entry_safe(d, tmp, &node->children, sibling_node) {
            detach_name(node, d);
            if (d->inode) tmpfs_free_subtree(d->inode);
            slab_free(d);
        }
    } else if (node->nlink > 1) {
        /* 每个目录项只移除一个名字。其他硬链接仍指向同一个 inode。 */
        node->nlink--;
        return;
    }
    node->nlink = 0;
    vfs_inode_reclaim_unlinked(node);
}

/**
 * tmpfs_destroy_mount() - 解除挂载根引用并清理其目录树。
 * @mnt: 输入输出；有效挂载对象；NULL 或空根被忽略。
 * Context: 卸载或会话结束；调用者必须先处理外部任务和映射引用。
 */
void tmpfs_destroy_mount(struct vfs_mount *mnt) {
    if (!mnt || !mnt->root_inode) return;
    fsnotify_unmount(mnt->id);
    if (mnt->loop_image && !mnt->bound) {
        loop_mount_put(mnt->loop_index, mnt->loop_image);
        vfs_inode_put(mnt->loop_image);
        mnt->loop_image = NULL;
    }
    tmpfs_free_subtree(mnt->root_inode);
    mnt->root_inode = NULL;
}

/**
 * tmpfs_find_child() - 在目录名称索引中查找，哈希命中后比较完整名称。
 * @dir: 输入只读；仍有效的 tmpfs 目录 inode，不可为 NULL。
 * @name: 输入只读；NUL 结尾名称，不可为 NULL。
 * Context: 调用者必须串行化目录项修改；不休眠，不获取锁。
 * Return: 命中返回借用目录项，否则返回 NULL。
 */
static struct vfs_dentry *tmpfs_find_child(struct vfs_inode *dir, const char *name) {
    uint32_t hash = vfs_name_hash(name);
    struct vfs_dentry *d;
    list_for_each_entry(d, &names[name_bucket(dir->ino, hash)], hash_node) {
        if (d->name_hash == hash && d->parent_ino == dir->ino &&
            d->mount_id == dir->mount_id && !kstrcmp(d->name, name)) return d;
    }
    return NULL;
}

/**
 * tmpfs_walk_parent() - 将挂载内路径解析成父 inode 与末段名称。
 * @mnt: 输入只读；仍有效的 tmpfs 挂载，不可为 NULL。
 * @rel_path: 输入只读；挂载内 NUL 结尾路径，不可为 NULL。
 * @parent_out: 输出；调用者持有的 inode 指针槽，不可为 NULL。
 * @leaf: 输出；存放末段名称的缓冲区，不可为 NULL。
 * @leaf_cap: 输入只读；@leaf 容量，单位为字节，须大于零。
 * Context: 调用者必须串行化目录结构；不主动等待设备。
 * Return: 成功返回 0；路径、类型或长度错误返回负 errno。
 */
static int tmpfs_walk_parent(struct vfs_mount *mnt, const char *rel_path,
                             struct vfs_inode **parent_out, char *leaf, size_t leaf_cap) {
    if (!mnt || !mnt->root_inode || !rel_path) return -EINVAL;
    struct vfs_inode *cur = mnt->root_inode;
    const char *p = rel_path;
    while (*p == '/') p++;
    if (!*p) {
        *parent_out = cur;
        leaf[0] = 0;
        return 0;
    }
    for (;;) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        const char *next = p;
        while (*next == '/') next++;
        if (len >= leaf_cap) return -ENAMETOOLONG;
        if (!*next) {
            if ((cur->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
            kmemcpy(leaf, start, len);
            leaf[len] = 0;
            *parent_out = cur;
            return 0;
        }
        char comp[VFS_NAME_MAX];
        if (len >= sizeof(comp)) return -ENAMETOOLONG;
        kmemcpy(comp, start, len);
        comp[len] = 0;
        if ((cur->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        if (kstrcmp(comp, ".") != 0) {
            struct vfs_dentry *d = tmpfs_find_child(cur, comp);
            if (!d || !d->inode) return -ENOENT;
            cur = d->inode;
        }
        p = next;
    }
}

/**
 * tmpfs_lookup() - 解析挂载内路径并返回目标 inode。
 * @mnt: 输入只读；仍有效的 tmpfs 挂载，不可为 NULL。
 * @rel_path: 输入只读；挂载内 NUL 结尾路径。
 * @out: 输出；调用者持有的指针槽；成功时得到借用 inode。
 * Context: 调用者必须串行化目录项与 inode 生命周期；不主动等待设备。
 * Return: 找到返回 0；不存在或路径非法返回负 errno。
 */
int tmpfs_lookup(struct vfs_mount *mnt, const char *rel_path, struct vfs_inode **out) {
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, rel_path, &parent, leaf, sizeof(leaf));
    if (r) return r;
    if (!leaf[0] || kstrcmp(leaf, ".") == 0) {
        *out = parent;
        return 0;
    }
    struct vfs_dentry *d = tmpfs_find_child(parent, leaf);
    if (!d || !d->inode) return -ENOENT;
    *out = d->inode;
    return 0;
}

/**
 * tmpfs_add_entry() - 在父目录发布一个新 inode 与名称。
 * @mnt: 输入输出；可写 tmpfs 挂载，不可为 NULL。
 * @parent: 输入输出；仍有效的父目录 inode，不可为 NULL。
 * @name: 输入只读；非空且非点组件的 NUL 结尾名称。
 * @full_mode: 输入只读；文件类型与权限位掩码。
 * @out: 输出；可为 NULL；成功时接收借用 inode。
 *
 * inode 分配后若目录项分配失败会回滚 inode，避免发布孤儿对象。
 * Context: 调用者必须串行化父目录、编号源及缓存；可分配内存。
 * Return: 成功返回 0；只读、重名、非法名称或无内存返回负 errno。
 */
static int tmpfs_add_entry(struct vfs_mount *mnt, struct vfs_inode *parent,
                           const char *name, uint16_t full_mode, struct vfs_inode **out) {
    if (mnt->readonly) return -EROFS;
    if (mnt->loop_image && kstrlen(name) > mnt->name_max)
        return -ENAMETOOLONG;
    if (!name[0] || kstrcmp(name, ".") == 0 || kstrcmp(name, "..") == 0) return -EINVAL;
    if (tmpfs_find_child(parent, name)) return -EEXIST;
    if (mnt->used) {
        int access = vfs_may_modify_dir(parent, NULL);
        if (access) return access;
    }
    if (parent->inode_flags & VFS_IMMUTABLE) return -EPERM;
    struct vfs_inode *inode = vfs_icache_alloc(VFS_FS_TMPFS, parent->mount_id, next_tmpfs_ino++);
    if (!inode) return -ENOMEM;
    struct vfs_dentry *d = slab_alloc(&tmpfs_dentry_slab);
    if (!d) {
        vfs_icache_remove(inode);
        return -ENOMEM;
    }
    vfs_init_owner(inode, parent, full_mode);
    inode->inode_flags = parent->inode_flags & (VFS_NODUMP | VFS_NOATIME);
    inode->nlink = (full_mode & 0xf000U) == 0x4000U ? 2 : 1;
    uint64_t now_ns = realtime_nanoseconds();
    vfs_stamp(inode, now_ns, VFS_ATIME | VFS_MTIME | VFS_CTIME);
    d->inode = inode;
    kmemcpy(d->name, name, kstrlen(name) + 1);
    list_init(&d->hash_node);
    list_init(&d->sibling_node);
    insert_name(parent, d);
    if ((full_mode & 0xf000U) == 0x4000U) parent->nlink++;
    vfs_stamp(parent, now_ns, VFS_MTIME | VFS_CTIME);
    if (out) *out = inode;
    fsnotify_dirent(parent, inode, name, FS_CREATE, 0);
    return 0;
}

/**
 * tmpfs_create() - 在挂载内创建普通文件。
 * @mnt: 输入输出；可写 tmpfs 挂载。
 * @rel_path: 输入只读；新文件的挂载内路径。
 * @mode: 输入只读；权限低 12 位。
 * @out: 输出；可为 NULL；成功时得到借用 inode。
 * Context: 调用者必须串行化目录变更；可分配内存。
 * Return: 成功返回 0；失败透传路径解析或创建的负 errno。
 */
int tmpfs_create(struct vfs_mount *mnt, const char *rel_path, uint16_t mode, struct vfs_inode **out) {
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, rel_path, &parent, leaf, sizeof(leaf));
    if (r) return r;
    return tmpfs_add_entry(mnt, parent, leaf, (uint16_t)(0100000U | (mode & 07777U)), out);
}

/**
 * tmpfs_mknod() - 按完整类型与权限位创建节点。
 * @mnt: 输入输出；可写 tmpfs 挂载。
 * @rel_path: 输入只读；新节点的挂载内路径。
 * @full_mode: 输入只读；文件类型与权限位掩码。
 * @out: 输出；可为 NULL；成功时得到借用 inode。
 * Context: 调用者必须串行化目录变更；可分配内存。
 * Return: 成功返回 0；失败透传路径解析或创建的负 errno。
 */
int tmpfs_mknod(struct vfs_mount *mnt, const char *rel_path, uint16_t full_mode, struct vfs_inode **out) {
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, rel_path, &parent, leaf, sizeof(leaf));
    if (r) return r;
    return tmpfs_add_entry(mnt, parent, leaf, full_mode, out);
}

/**
 * tmpfs_link() - 为非目录 inode 增加第二个目录名称。
 * @mnt: 输入输出；目标 tmpfs 挂载。
 * @old_rel: 输入只读；现存节点的挂载内路径。
 * @new_rel: 输入只读；新名称的挂载内路径。
 * Context: 调用者必须串行化目录与 nlink；可分配目录项。
 * Return: 成功返回 0；只读、目录目标、重名或分配失败返回负 errno。
 */
int tmpfs_link(struct vfs_mount *mnt, const char *old_rel, const char *new_rel) {
    struct vfs_inode *target = NULL;
    int r = tmpfs_lookup(mnt, old_rel, &target);
    if (r) return r;
    return tmpfs_link_inode(mnt, target, new_rel);
}

int tmpfs_link_inode(struct vfs_mount *mnt, struct vfs_inode *target, const char *new_rel) {
    if (mnt->readonly) return -EROFS;
    if (mnt->loop_image && mnt->format != &ext2_fs) return -EOPNOTSUPP;
    if (!target->nlink) return -ENOENT;
    if ((target->mode & 0xf000U) == 0x4000U) return -EPERM;
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, new_rel, &parent, leaf, sizeof(leaf));
    if (r) return r;
    if (!leaf[0]) return -EINVAL;
    if (target->mount_id != parent->mount_id) return -EXDEV;
    if (mnt->used) {
        if (target->inode_flags & VFS_PROTECTED) return -EPERM;
        if ((r = vfs_may_modify_dir(parent, NULL))) return r;
    }
    if (tmpfs_find_child(parent, leaf)) return -EEXIST;
    if (parent->inode_flags & VFS_IMMUTABLE) return -EPERM;
    if (target->nlink == UINT32_MAX || (mnt->format == &ext2_fs && target->nlink >= 65535U))
        return -EMLINK;
    struct vfs_dentry *d = slab_alloc(&tmpfs_dentry_slab);
    if (!d) return -ENOMEM;
    size_t len = kstrlen(leaf);
    d->inode = target;
    kmemcpy(d->name, leaf, len + 1);
    list_init(&d->hash_node);
    list_init(&d->sibling_node);
    insert_name(parent, d);
    target->nlink++;
    uint64_t now_ns = realtime_nanoseconds();
    vfs_stamp(target, now_ns, VFS_CTIME);
    vfs_stamp(parent, now_ns, VFS_MTIME | VFS_CTIME);
    fsnotify_self(target, FS_ATTRIB);
    fsnotify_dirent(parent, target, leaf, FS_CREATE, 0);
    return 0;
}

/**
 * tmpfs_symlink() - 创建符号链接并将目标路径写入 inode 数据页。
 * @mnt: 输入输出；可写 tmpfs 挂载。
 * @target: 输入只读；NUL 结尾链接目标文本，不可为 NULL。
 * @link_rel: 输入只读；新链接的挂载内路径。
 * Context: 调用者必须串行化目录与页缓存；可分配内存。
 * Return: 成功返回 0；创建失败透传负 errno，写入不完整返回 -EIO。
 */
int tmpfs_symlink(struct vfs_mount *mnt, const char *target, const char *link_rel) {
    struct vfs_inode *inode = NULL;
    int r = tmpfs_mknod(mnt, link_rel, 0120777U, &inode);
    if (r) return r;
    size_t len = kstrlen(target);
    if (len && tmpfs_write(inode, 0, target, len) != (int)len) return -EIO;
    return 0;
}

/**
 * tmpfs_create_anon() - 创建无目录链接但有初始引用的匿名文件。
 * Context: memfd 等匿名文件创建路径；调用者必须串行化编号源与缓存。
 * Return: 成功返回持有一份 refs 的 inode；无内存返回 NULL。
 */
struct vfs_inode *tmpfs_create_anon(void) {
    struct vfs_inode *inode = vfs_icache_alloc(VFS_FS_TMPFS, 0, next_tmpfs_ino++);
    if (!inode) return NULL;
    inode->mode = 0100600U;
    inode->nlink = 0;
    inode->refs = 1;
    inode->size = 0;
    vfs_stamp(inode, realtime_nanoseconds(), VFS_ATIME | VFS_MTIME | VFS_CTIME);
    return inode;
}

/**
 * tmpfs_mkdir() - 创建 tmpfs 子目录并维护父目录链接数。
 * @mnt: 输入输出；可写 tmpfs 挂载。
 * @rel_path: 输入只读；新目录的挂载内路径。
 * @mode: 输入只读；权限低 12 位。
 * @out: 输出；可为 NULL；成功时得到借用 inode。
 * Context: 调用者必须串行化目录结构；可分配内存。
 * Return: 成功返回 0；失败透传路径解析或创建的负 errno。
 */
int tmpfs_mkdir(struct vfs_mount *mnt, const char *rel_path, uint16_t mode, struct vfs_inode **out) {
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, rel_path, &parent, leaf, sizeof(leaf));
    if (r) return r;
    return tmpfs_add_entry(mnt, parent, leaf, (uint16_t)(0040000U | (mode & 07777U)), out);
}

/**
 * tmpfs_unlink() - 移除名称并在无引用时回收目标 inode。
 * @mnt: 输入输出；可写 tmpfs 挂载。
 * @rel_path: 输入只读；待移除节点的挂载内路径。
 * @flags: 输入只读；AT_REMOVEDIR 位要求目标为非空子项为零的目录。
 *
 * 目录项先脱链，打开文件或 VMA 的引用可继续维持 inode 与数据页。
 * Context: 调用者必须串行化目录、nlink、refs 与页缓存生命周期。
 * Return: 成功返回 0；只读、类型、非空或路径错误返回负 errno。
 */
int tmpfs_unlink(struct vfs_mount *mnt, const char *rel_path, unsigned flags) {
    if (mnt->readonly) return -EROFS;
    struct vfs_inode *parent = NULL;
    char leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(mnt, rel_path, &parent, leaf, sizeof(leaf));
    if (r) return r;
    if (!leaf[0]) return -EBUSY;
    struct vfs_dentry *d = tmpfs_find_child(parent, leaf);
    if (!d || !d->inode) return -ENOENT;
    struct vfs_inode *target = d->inode;
    r = vfs_may_modify_dir(parent, target);
    if (r) return r;
    int is_dir = (target->mode & 0xf000U) == 0x4000U;
    if (flags & 0x200U) { /* AT_REMOVEDIR */
        if (!is_dir) return -ENOTDIR;
        if (!list_empty(&target->children)) return -ENOTEMPTY;
    } else if (is_dir) {
        return -EISDIR;
    }
    detach_name(parent, d);
    slab_free(d);
    if (is_dir && parent->nlink > 2) parent->nlink--;
    if (target->nlink) target->nlink--;
    if (is_dir) target->nlink = 0;
    uint64_t now_ns = realtime_nanoseconds();
    vfs_stamp(parent, now_ns, VFS_MTIME | VFS_CTIME);
    vfs_stamp(target, now_ns, VFS_CTIME);
    if (!is_dir) fsnotify_self(target, FS_ATTRIB);
    fsnotify_dirent(parent, target, leaf, FS_DELETE, 0);
    vfs_inode_reclaim_unlinked(target);
    return 0;
}

/**
 * tmpfs_rename() - 在同一挂载内移动名称并可替换现有目标。
 * @old_mnt: 输入输出；源 tmpfs 挂载。
 * @old_rel: 输入只读；源节点的挂载内路径。
 * @new_mnt: 输入输出；目标挂载，必须与 @old_mnt 相同。
 * @new_rel: 输入只读；目标挂载内路径。
 *
 * 替换已有目录前检查类型和空目录条件；被替换 inode 可由外部引用继续持有。
 * Context: 调用者必须串行化两个父目录与 inode 生命周期；不等待设备。
 * Return: 成功或同名对象返回 0；跨挂载、只读、类型和路径错误返回负 errno。
 */
int tmpfs_rename(struct vfs_mount *old_mnt, const char *old_rel,
                 struct vfs_mount *new_mnt, const char *new_rel, unsigned flags) {
    if (old_mnt != new_mnt) return -EXDEV;
    if (old_mnt->readonly) return -EROFS;
    struct vfs_inode *old_parent = NULL, *new_parent = NULL;
    char old_leaf[VFS_NAME_MAX], new_leaf[VFS_NAME_MAX];
    int r = tmpfs_walk_parent(old_mnt, old_rel, &old_parent, old_leaf, sizeof(old_leaf));
    if (r) return r;
    r = tmpfs_walk_parent(new_mnt, new_rel, &new_parent, new_leaf, sizeof(new_leaf));
    if (r) return r;
    if (!old_leaf[0] || !new_leaf[0]) return -EINVAL;
    if (new_mnt->loop_image && kstrlen(new_leaf) > new_mnt->name_max)
        return -ENAMETOOLONG;
    struct vfs_dentry *src = tmpfs_find_child(old_parent, old_leaf);
    if (!src || !src->inode) return -ENOENT;
    struct vfs_dentry *dst = tmpfs_find_child(new_parent, new_leaf);
    if (flags == VFS_RENAME_NOREPLACE && dst) return -EEXIST;
    if (flags == VFS_RENAME_EXCHANGE && !dst) return -ENOENT;
    int src_dir = (src->inode->mode & 0xf000U) == 0x4000U;
    if (src_dir) {
        /* 目录没有硬链接，规范化后的同一挂载内路径可用于判定后代。 */
        size_t n = kstrlen(old_rel);
        if (kstrlen(new_rel) > n && new_rel[n] == '/' && !kmemcmp(old_rel, new_rel, n))
            return -EINVAL;
    }
    if (dst && dst->inode == src->inode) return 0;
    r = vfs_may_modify_dir(old_parent, src->inode);
    if (!r) r = vfs_may_modify_dir(new_parent, dst ? dst->inode : NULL);
    if (r) return r;
    if (dst && dst->inode) {
        int dst_dir = (dst->inode->mode & 0xf000U) == 0x4000U;
        if (flags == VFS_RENAME_EXCHANGE) {
            size_t n = kstrlen(new_rel);
            if (dst_dir && kstrlen(old_rel) > n && old_rel[n] == '/' &&
                !kmemcmp(new_rel, old_rel, n)) return -EINVAL;
            /* Both dentries exist. All failure checks precede the exchange
             * and notification follows the atomic namespace update. */
            detach_name(old_parent, src);
            detach_name(new_parent, dst);
            kmemcpy(src->name, new_leaf, kstrlen(new_leaf) + 1);
            kmemcpy(dst->name, old_leaf, kstrlen(old_leaf) + 1);
            insert_name(old_parent, dst);
            insert_name(new_parent, src);
            if (old_parent != new_parent && dst_dir != src_dir) {
                struct vfs_inode *lose = src_dir ? old_parent : new_parent;
                struct vfs_inode *gain = src_dir ? new_parent : old_parent;
                if (lose->nlink > 2) lose->nlink--;
                gain->nlink++;
            }
            uint64_t now = realtime_nanoseconds();
            vfs_stamp(old_parent, now, VFS_MTIME | VFS_CTIME);
            if (new_parent != old_parent) vfs_stamp(new_parent, now, VFS_MTIME | VFS_CTIME);
            vfs_stamp(dst->inode, now, VFS_CTIME);
            vfs_stamp(src->inode, now, VFS_CTIME);
            fsnotify_move(src->inode, old_parent, old_leaf, new_parent, new_leaf);
            fsnotify_move(dst->inode, new_parent, new_leaf, old_parent, old_leaf);
            return 0;
        }
        if (dst_dir && !src_dir) return -EISDIR;
        if (!dst_dir && src_dir) return -ENOTDIR;
        if (dst_dir && !list_empty(&dst->inode->children)) return -ENOTEMPTY;
        detach_name(new_parent, dst);
        struct vfs_inode *old_dst = dst->inode;
        slab_free(dst);
        if (old_dst->nlink) old_dst->nlink--;
        if (dst_dir) {
            old_dst->nlink = 0;
            if (new_parent->nlink > 2) new_parent->nlink--;
        }
        vfs_inode_reclaim_unlinked(old_dst);
    }
    detach_name(old_parent, src);
    if (src_dir && old_parent != new_parent) {
        if (old_parent->nlink > 2) old_parent->nlink--;
        new_parent->nlink++;
    }
    kmemcpy(src->name, new_leaf, kstrlen(new_leaf) + 1);
    insert_name(new_parent, src);
    uint64_t now_ns = realtime_nanoseconds();
    if (old_parent != new_parent) vfs_stamp(old_parent, now_ns, VFS_MTIME | VFS_CTIME);
    vfs_stamp(new_parent, now_ns, VFS_MTIME | VFS_CTIME);
    vfs_stamp(src->inode, now_ns, VFS_CTIME);
    fsnotify_move(src->inode, old_parent, old_leaf, new_parent, new_leaf);
    return 0;
}

/**
 * tmpfs_read() - 从内存文件页读取内容并为未驻留空洞补零。
 * @inode: 输入只读；仍有效的 tmpfs inode，NULL 被视为 EOF。
 * @offset: 输入只读；文件字节偏移。
 * @dst: 输出；至少容纳 @count 字节的调用者缓冲区。
 * @count: 输入只读；请求读取字节数。
 * Context: 调用者必须串行化文件长度与页缓存；不等待块设备。
 * Return: 实际读取字节数，EOF 为 0。
 */
int tmpfs_read(struct vfs_inode *inode, uint64_t offset, void *dst, size_t count) {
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
        struct page *p = pagecache_lookup(inode, pg_idx);
        if (!p) {
            kmemset((uint8_t *)dst + done, 0, chunk);
        } else {
            kmemcpy((uint8_t *)dst + done, (uint8_t *)page_to_phys(p) + pg_off, chunk);
            page_put(p);
        }
        done += chunk;
    }
    return (int)done;
}

/**
 * tmpfs_write() - 将用户提供的数据写入 tmpfs 的唯一缓存页。
 * @inode: 输入输出；仍有效的 tmpfs inode，不可为 NULL。
 * @offset: 输入只读；文件字节偏移。
 * @src: 输入只读；至少包含 @count 字节的调用者缓冲区。
 * @count: 输入只读；请求写入字节数。
 *
 * 分配失败且已有前缀写入时返回已写字节数；tmpfs 页无磁盘写回目标。
 * Context: 调用者必须串行化 inode 长度与页缓存；可分配物理页。
 * Return: 实际写入字节数；首次分配失败返回 -ENOSPC，空 inode 返回 -EINVAL。
 */
int tmpfs_write(struct vfs_inode *inode, uint64_t offset, const void *src, size_t count) {
    if (!inode) return -EINVAL;
    if (!count) return 0;
    if (inode->inode_flags & VFS_IMMUTABLE) return -EPERM;
    if ((inode->inode_flags & VFS_APPEND) && offset != inode->size) return -EPERM;
    if (inode->seals & VFS_WRITE_SEALS) return -EPERM;
    if ((inode->seals & F_SEAL_GROW) &&
        (offset > inode->size || count > inode->size - offset)) return -EPERM;
    size_t done = 0;
    while (done < count) {
        uint64_t pos = offset + done;
        uint64_t pg_idx = pos >> HAL_PAGE_SHIFT;
        size_t pg_off = (size_t)(pos & (HAL_PAGE_SIZE - 1));
        size_t chunk = HAL_PAGE_SIZE - pg_off;
        if (chunk > count - done) chunk = count - done;
        struct page *p = pagecache_get_or_read(inode, pg_idx, 1);
        if (!p) {
            if (!done) return -ENOSPC;
            break;
        }
        kmemcpy((uint8_t *)page_to_phys(p) + pg_off, (const uint8_t *)src + done, chunk);
        page_put(p);
        done += chunk;
    }
    if (offset + done > inode->size) inode->size = offset + done;
    vfs_stamp(inode, realtime_nanoseconds(), VFS_MTIME | VFS_CTIME);
    return (int)done;
}

/**
 * tmpfs_truncate() - 调整内存文件长度并清理 EOF 后的页。
 * @inode: 输入输出；仍有效的 tmpfs inode，不可为 NULL。
 * @new_size: 输入只读；目标长度，单位为字节。
 * Context: 调用者必须串行化 inode 长度、页缓存和映射；不等待块设备。
 * Return: 成功返回 0；空 inode 返回 -EINVAL。
 */
int tmpfs_truncate(struct vfs_inode *inode, uint64_t new_size) {
    if (!inode) return -EINVAL;
    if (inode->inode_flags & VFS_PROTECTED) return -EPERM;
    if ((new_size < inode->size && (inode->seals & F_SEAL_SHRINK)) ||
        (new_size > inode->size && (inode->seals & F_SEAL_GROW))) return -EPERM;
    if (new_size < inode->size) pagecache_truncate_inode(inode, new_size);
    inode->size = new_size;
    vfs_stamp(inode, realtime_nanoseconds(), VFS_MTIME | VFS_CTIME);
    return 0;
}

/**
 * tmpfs_next_dirent() - 按目录游标返回下一个名称记录。
 * @dir: 输入只读；仍有效的 tmpfs 目录 inode，不可为 NULL。
 * @cursor: 输入输出；零基目录位置，前两项为点和双点。
 * @entry: 输出；调用者持有的目录记录，不可为 NULL。
 * Context: 调用者必须串行化目录项链表与游标；不等待设备。
 * Return: 产生记录返回 1，结束返回 0，参数无效返回 -EINVAL。
 */
int tmpfs_next_dirent(struct vfs_inode *dir, uint64_t *cursor, struct ext4_dirent *entry) {
    if (!dir || !cursor || !entry) return -EINVAL;
    uint64_t idx = *cursor;
    if (idx == 0) {
        entry->inode = (uint32_t)dir->ino;
        entry->type = 4;
        entry->name_len = 1;
        entry->name[0] = '.'; entry->name[1] = 0;
        *cursor = 1;
        return 1;
    }
    if (idx == 1) {
        entry->inode = (uint32_t)(dir->dir_parent ? dir->dir_parent : dir->ino);
        entry->type = 4;
        entry->name_len = 2;
        entry->name[0] = '.'; entry->name[1] = '.'; entry->name[2] = 0;
        *cursor = 2;
        return 1;
    }
    struct list_head *pos = dir->children.next;
    if (dir->dir_hint && idx >= dir->dir_hint->cookie)
        pos = &dir->dir_hint->sibling_node;
    for (; pos != &dir->children; pos = pos->next) {
        struct vfs_dentry *d = list_entry(pos, struct vfs_dentry, sibling_node);
        if (d->cookie < idx) continue;
        dir->dir_hint = d;
        entry->inode = (uint32_t)d->inode->ino;
        entry->type = (uint8_t)(d->inode->mode >> 12);
        size_t n = kstrlen(d->name);
        entry->name_len = (uint8_t)n;
        kmemcpy(entry->name, d->name, n + 1);
        *cursor = d->cookie + 1;
        return 1;
    }
    return 0;
}
