/*
 * VFS Dentry Cache 与 Inode Cache（dcache.c）。
 * 所属子系统：kernel/fs。
 * 设计说明：
 *   - icache 按 (mount_id, ino) 哈希缓存 struct vfs_inode；
 *   - dcache 按 (mount_id, parent_ino, name_hash) 哈希缓存正/负目录项（inode==NULL 为负缓存）；
 *   - 任何 create/mkdir/unlink/rmdir/rename 必须原子失效对应 dentry，禁止返回陈旧项。
 */
#include "kernel.h"
#include "slab.h"
#include "vfs.h"

#define ICACHE_BUCKETS 1024U
#define DCACHE_BUCKETS 2048U
#define DCACHE_MAX_ENTRIES 4096U

static struct list_head icache_hash[ICACHE_BUCKETS];
static struct list_head dcache_hash[DCACHE_BUCKETS];
static struct slab_cache inode_slab;
static struct slab_cache dentry_slab;
static unsigned dcache_count;
unsigned vfs_cache_pressure = 100;
static int dcache_ready;

/**
 * vfs_name_hash() - 计算目录项名称的哈希值。
 * @name: 输入只读；调用期间有效的 NUL 结尾名称，不可为 NULL。
 * Context: 任意已保证 @name 有效的调用上下文；不休眠，不获取锁。
 * Return: 返回 32 位哈希值；哈希相同仍须比较完整名称。
 */
uint32_t vfs_name_hash(const char *name) {
    uint32_t h = 2166136261U;
    for (const uint8_t *p = (const uint8_t *)name; *p; p++) {
        h ^= *p;
        h *= 16777619U;
    }
    return h;
}

static inline unsigned icache_bucket(uint32_t mount_id, uint64_t ino) {
    return (unsigned)(((uint64_t)mount_id * 1315423911UL ^ ino) & (ICACHE_BUCKETS - 1));
}

static inline unsigned dcache_bucket(uint32_t mount_id, uint64_t parent_ino, uint32_t nh) {
    return (unsigned)(((uint64_t)mount_id * 31UL ^ parent_ino * 131UL ^ nh) & (DCACHE_BUCKETS - 1));
}

/**
 * ext4_pc_readpage() - 将 EXT4 文件页读入页缓存并补零 EOF 之后的字节。
 * @inode: 输入只读；持有 EXT4 元数据的有效 inode，不可为 NULL。
 * @index: 输入只读；文件内零基页号，单位为页。
 * @page_buf: 输出；调用者拥有的完整页缓冲区，不可为 NULL。
 * Context: 页缓存缺页路径；调用者必须串行化 inode 与块缓存；同步 I/O 可等待设备。
 * Return: 成功返回 0；底层文件读取失败返回 -EIO。
 */
static int ext4_pc_readpage(struct vfs_inode *inode, uint64_t index, void *page_buf) {
    uint64_t off = index << HAL_PAGE_SHIFT;
    if (off >= inode->ext4.size) {
        kmemset(page_buf, 0, HAL_PAGE_SIZE);
        return 0;
    }
    int n = ext4_read_file(&inode->ext4, off, page_buf, HAL_PAGE_SIZE);
    if (n < 0) return -EIO;
    if ((size_t)n < HAL_PAGE_SIZE)
        kmemset((uint8_t *)page_buf + n, 0, HAL_PAGE_SIZE - (size_t)n);
    return 0;
}

/**
 * ext4_pc_writepage() - 将缓存页的有效前缀写入 EXT4 文件。
 * @inode: 输入输出；有效 EXT4 inode，不可为 NULL。
 * @index: 输入只读；文件内零基页号，单位为页。
 * @page_buf: 输入只读；至少包含 @valid_bytes 字节的调用者缓冲区。
 * @valid_bytes: 输入只读；页内需写回的字节数，零表示无操作。
 * Context: 页缓存写回路径；调用者必须串行化 inode 与块缓存；同步 I/O 可等待设备。
 * Return: 完整写入或空写返回 0；短写与错误返回 -EIO。
 */
static int ext4_pc_writepage(struct vfs_inode *inode, uint64_t index,
                             const void *page_buf, size_t valid_bytes) {
    uint64_t off = index << HAL_PAGE_SHIFT;
    if (!valid_bytes) return 0;
    int n = ext4_write_file(&inode->ext4, off, page_buf, valid_bytes);
    return n == (int)valid_bytes ? 0 : -EIO;
}

/**
 * dcache_init() - 初始化 inode 与目录项哈希表及其对象池。
 * Context: 启动阶段，首次路径查找之前；不休眠，不获取锁。
 */
void dcache_init(void) {
    for (unsigned i = 0; i < ICACHE_BUCKETS; i++) list_init(&icache_hash[i]);
    for (unsigned i = 0; i < DCACHE_BUCKETS; i++) list_init(&dcache_hash[i]);
    slab_init(&inode_slab, sizeof(struct vfs_inode));
    slab_init(&dentry_slab, sizeof(struct vfs_dentry));
    dcache_count = 0;
    dcache_ready = 1;
}

/**
 * vfs_icache_get() - 按挂载点与 inode 号查找驻留 inode。
 * @mount_id: 输入只读；VFS 挂载标识。
 * @ino: 输入只读；文件系统 inode 编号。
 * Context: 调用者必须串行化 inode 哈希表；不休眠，不获取锁。
 * Return: 命中返回借用指针，未初始化或未命中返回 NULL；需要跨调用保存时须 vfs_inode_get()。
 */
struct vfs_inode *vfs_icache_get(uint32_t mount_id, uint64_t ino) {
    if (!dcache_ready) return NULL;
    unsigned h = icache_bucket(mount_id, ino);
    struct vfs_inode *node;
    list_for_each_entry(node, &icache_hash[h], icache_node) {
        if (node->mount_id == mount_id && node->ino == ino) return node;
    }
    return NULL;
}

/**
 * vfs_icache_alloc() - 分配 inode 并发布到挂载点的哈希桶。
 * @fs_type: 输入只读；VFS_FS_* 文件系统类型。
 * @mount_id: 输入只读；新 inode 所属挂载标识。
 * @ino: 输入只读；对应文件系统 inode 编号。
 * Context: 调用者必须串行化同一键的创建与哈希表修改；页式 slab 分配不等待设备。
 * Return: 成功返回缓存持有的 inode；未初始化或分配失败返回 NULL。
 */
struct vfs_inode *vfs_icache_alloc(uint32_t fs_type, uint32_t mount_id, uint64_t ino) {
    if (!dcache_ready) return NULL;
    struct vfs_inode *node = slab_alloc(&inode_slab);
    if (!node) return NULL;
    node->fs_type = fs_type;
    node->mount_id = mount_id;
    node->ino = ino;
    list_init(&node->children);
    list_init(&node->tmpfs_pages);
    list_init(&node->icache_node);
    list_add(&node->icache_node, &icache_hash[icache_bucket(mount_id, ino)]);
    return node;
}

/**
 * vfs_icache_remove() - 驱逐 inode 的文件页并释放缓存对象。
 * @inode: 输入输出；待释放 inode，NULL 被忽略；调用后指针失效。
 *
 * 页缓存先于 inode 释放，防止残留页的 mapping 指向已释放对象。
 * Context: 调用者必须确保无打开引用、VMA 或并发路径查找仍使用该 inode。
 */
void vfs_icache_remove(struct vfs_inode *inode) {
    if (!inode) return;
    pagecache_evict_inode(inode);
    vfs_xattr_purge(inode);
    if (list_linked(&inode->icache_node)) list_del(&inode->icache_node);
    slab_free(inode);
}

/**
 * vfs_inode_get() - 为打开文件或 VMA 保留 inode 引用。
 * @inode: 输入输出；仍有效的 inode；NULL 被忽略。
 * Context: 可与其他引用计数操作并发；原子加法不休眠且不获取锁。
 */
void vfs_inode_get(struct vfs_inode *inode) {
    if (!inode) return;
    __atomic_fetch_add(&inode->refs, 1, __ATOMIC_RELAXED);
}

/**
 * vfs_inode_reclaim_unlinked() - 在无名字与外部引用时收回 inode。
 * @inode: 输入输出；仍有效的 inode，NULL 被忽略；回收后不得再使用。
 *
 * tmpfs 无磁盘后端，最后引用释放时驱逐其缓存页；EXT4 inode 不在此处释放。
 * Context: 调用者必须串行化 nlink 变化与 inode 生命周期；页引用使用原子操作。
 */
void vfs_inode_reclaim_unlinked(struct vfs_inode *inode) {
    if (!inode || inode->nlink || __atomic_load_n(&inode->refs, __ATOMIC_ACQUIRE)) return;
    fsnotify_deleted(inode);
    if (inode->fs_type == VFS_FS_TMPFS)
        vfs_icache_remove(inode); /* 已在释放 inode 前逐页摘除索引 */
    else {
        vfs_xattr_purge(inode);
        pagecache_evict_inode(inode);
    }
}

/**
 * vfs_inode_put() - 释放打开文件或 VMA 持有的一份 inode 引用。
 * @inode: 输入输出；此前已取得引用的 inode，NULL 被忽略；可能成为最后引用。
 * Context: 引用计数以原子操作更新；调用者仍须串行化 unlink 与对象回收。
 */
void vfs_inode_put(struct vfs_inode *inode) {
    if (!inode || !__atomic_load_n(&inode->refs, __ATOMIC_RELAXED)) return;
    if (__atomic_sub_fetch(&inode->refs, 1, __ATOMIC_ACQ_REL) == 0)
        vfs_inode_reclaim_unlinked(inode);
}

/**
 * vfs_ext4_get_inode() - 将磁盘 inode 元数据与唯一 VFS 缓存对象关联。
 * @ef: 输入只读；有效 EXT4 文件描述，不可为 NULL。
 *
 * 已有脏元数据时保留内存中的长度与 EXT4 文件视图，避免磁盘旧值覆盖未写回状态。
 * Context: 调用者必须串行化相同 inode 的加载与修改；可能分配 slab 对象。
 * Return: 返回借用的 VFS inode；缓存未初始化或分配失败返回 NULL。
 */
struct vfs_inode *vfs_ext4_get_inode(const struct ext4_file *ef) {
    if (!dcache_ready || !ef) return NULL;
    struct vfs_inode *node = vfs_icache_get(0, ef->inode);
    if (node) {
        node->mode = ef->mode;
        node->nlink = ef->nlink;
        node->blocks = ef->blocks;
        node->atime = ef->atime;
        node->mtime = ef->mtime;
        node->ctime = ef->ctime;
        if (!node->dirty_meta) {
            node->size = ef->size;
            node->ext4 = *ef;
        } else {
            node->ext4.mode = ef->mode;
            node->ext4.nlink = ef->nlink;
            node->ext4.atime = ef->atime;
            node->ext4.mtime = ef->mtime;
            node->ext4.ctime = ef->ctime;
        }
        return node;
    }
    node = vfs_icache_alloc(VFS_FS_EXT4, 0, ef->inode);
    if (!node) return NULL;
    node->mode = ef->mode;
    node->nlink = ef->nlink;
    node->blocks = ef->blocks;
    node->size = ef->size;
    node->atime = ef->atime;
    node->mtime = ef->mtime;
    node->ctime = ef->ctime;
    node->ext4 = *ef;
    node->readpage = ext4_pc_readpage;
    node->writepage = ext4_pc_writepage;
    return node;
}

/**
 * dcache_lookup() - 查询父 inode 下名称对应的正项或负项。
 * @mount_id: 输入只读；所属挂载标识。
 * @parent_ino: 输入只读；父目录 inode 编号。
 * @name: 输入只读；非空 NUL 结尾名称，调用期间有效。
 * Context: 调用者必须串行化目录项哈希表；不休眠，不获取锁。
 * Return: 命中返回借用目录项；未命中或无效参数返回 NULL；命中项的 inode 可为 NULL。
 */
struct vfs_dentry *dcache_lookup(uint32_t mount_id, uint64_t parent_ino, const char *name) {
    if (!dcache_ready || !name || !name[0]) return NULL;
    uint32_t nh = vfs_name_hash(name);
    unsigned h = dcache_bucket(mount_id, parent_ino, nh);
    struct vfs_dentry *d;
    list_for_each_entry(d, &dcache_hash[h], hash_node) {
        if (d->mount_id == mount_id && d->parent_ino == parent_ino &&
            d->name_hash == nh && kstrcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

/**
 * dcache_put() - 缓存路径查找结果并在容量到顶时清空 EXT4 项。
 * @mount_id: 输入只读；所属挂载标识。
 * @parent_ino: 输入只读；父目录 inode 编号。
 * @name: 输入只读；非空且短于 VFS_NAME_MAX 的名称。
 * @inode: 输入只读；借用的命中 inode；NULL 表示负目录项。
 * Context: 调用者必须串行化目录变化、inode 生命周期与哈希表；可能分配 slab 对象。
 */
void dcache_put(uint32_t mount_id, uint64_t parent_ino, const char *name, struct vfs_inode *inode) {
    if (!dcache_ready || !name || !name[0]) return;
    size_t len = kstrlen(name);
    if (len >= VFS_NAME_MAX) return;
    struct vfs_dentry *existing = dcache_lookup(mount_id, parent_ino, name);
    if (existing) {
        existing->inode = inode;
        return;
    }
    /* 加大回收压力时降低可重建目录项的软上限。始终保留硬上限，
     * 不驱逐有状态的 tmpfs 目录项，不影响打开的 inode 或脏页。 */
    unsigned limit = DCACHE_MAX_ENTRIES;
    if (vfs_cache_pressure > 100) {
        limit = DCACHE_MAX_ENTRIES * 100U / vfs_cache_pressure;
        if (!limit) limit = 1;
    }
    if (dcache_count >= limit) {
        dcache_invalidate_ext4_all();
    }
    struct vfs_dentry *d = slab_alloc(&dentry_slab);
    if (!d) return;
    d->mount_id = mount_id;
    d->parent_ino = parent_ino;
    d->name_hash = vfs_name_hash(name);
    d->inode = inode;
    kmemcpy(d->name, name, len + 1);
    list_init(&d->hash_node);
    list_init(&d->sibling_node);
    list_add(&d->hash_node, &dcache_hash[dcache_bucket(mount_id, parent_ino, d->name_hash)]);
    dcache_count++;
}

/**
 * dcache_invalidate_name() - 使指定父目录与名称的缓存结果失效。
 * @mount_id: 输入只读；所属挂载标识。
 * @parent_ino: 输入只读；父目录 inode 编号。
 * @name: 输入只读；待失效的非空名称。
 * Context: 调用者必须串行化目录修改与哈希表；不休眠，不获取锁。
 */
void dcache_invalidate_name(uint32_t mount_id, uint64_t parent_ino, const char *name) {
    struct vfs_dentry *d = dcache_lookup(mount_id, parent_ino, name);
    if (!d) return;
    list_del(&d->hash_node);
    if (dcache_count) dcache_count--;
    slab_free(d);
}

/**
 * dcache_invalidate_path() - 将 EXT4 绝对路径缩小到父 inode 与叶名称后定向失效。
 * @physical_path: 输入只读；NUL 结尾的绝对物理路径；NULL 或非绝对路径被忽略。
 *
 * 父路径超出局部缓冲区时退回全量失效，避免缓存保留未知的新旧结果。
 * Context: 路径修改后调用；调用者必须串行化 EXT4 与 dcache；解析父目录可等待设备。
 */
void dcache_invalidate_path(const char *physical_path) {
    if (!dcache_ready || !physical_path || physical_path[0] != '/') return;
    const char *slash = physical_path;
    for (const char *p = physical_path; *p; p++)
        if (*p == '/') slash = p;
    const char *leaf = slash + 1;
    if (!leaf[0]) return;
    uint64_t parent_ino = 2;
    if (slash > physical_path) {
        size_t plen = (size_t)(slash - physical_path);
        if (plen >= 288) { dcache_invalidate_ext4_all(); return; }
        char pdir[288];
        kmemcpy(pdir, physical_path, plen);
        pdir[plen] = 0;
        struct vfs_inode *pv = NULL;
        if (vfs_ext4_lookup_path(pdir, &pv) || !pv) return;
        parent_ino = pv->ino;
    }
    dcache_invalidate_name(0, parent_ino, leaf);
}

/**
 * dcache_invalidate_ext4_all() - 清除 EXT4 挂载点的所有正负目录项。
 * Context: 目录范围变化或缓存容量回退路径；调用者必须串行化路径查找与目录修改。
 */
void dcache_invalidate_ext4_all(void) {
    if (!dcache_ready) return;
    for (unsigned i = 0; i < DCACHE_BUCKETS; i++) {
        struct vfs_dentry *d, *tmp;
        list_for_each_entry_safe(d, tmp, &dcache_hash[i], hash_node) {
            if (d->mount_id == 0) {
                list_del(&d->hash_node);
                if (dcache_count) dcache_count--;
                slab_free(d);
            }
        }
    }
}

/* Lookup relative to an already resolved parent, leaving the last EXT4
 * link intact even if the target is missing or a prior lookup followed it. */
int vfs_ext4_lookup_nofollow(const char *physical, struct vfs_inode **out) {
    if (!physical || physical[0] != '/' || !out) return -EINVAL;
    size_t len = kstrlen(physical), off = len;
    while (off && physical[off - 1] != '/') off--;
    if (!off || off == len) return vfs_ext4_lookup_path(physical, out);
    char parent[288];
    if (off >= sizeof(parent)) return -ENAMETOOLONG;
    kmemcpy(parent, physical, off);
    parent[off] = 0;
    struct vfs_inode *dir;
    int err = vfs_ext4_lookup_path(parent, &dir);
    if (err) return err;
    if ((dir->mode & 0170000U) != 0040000U) return -ENOTDIR;
    struct vfs_dentry *d = dcache_lookup(0, dir->ino, physical + off);
    if (d) {
        *out = d->inode;
        return *out ? 0 : -ENOENT;
    }
    struct ext4_file entry;
    if (ext4_lookup_child((uint32_t)dir->ino, physical + off, len - off, &entry))
        return -ENOENT;
    *out = vfs_ext4_get_inode(&entry);
    if (!*out) return -ENOMEM;
    dcache_put(0, dir->ino, physical + off, *out);
    return 0;
}

/**
 * vfs_ext4_lookup_path() - 逐组件解析 EXT4 绝对路径并复用正负目录项。
 * @physical_path: 输入只读；NUL 结尾的绝对物理路径，不可为 NULL。
 * @out: 输出；调用者拥有的 inode 指针槽，不可为 NULL；成功时得到借用指针。
 *
 * 长组件和符号链接回退到底层 EXT4 路径解析；不存在的组件建立负缓存。
 * Context: 调用者必须串行化目录变更、dcache 与 inode 生命周期；缓存缺失可等待设备。
 * Return: 成功返回 0；参数错误返回 -EINVAL，未找到返回 -ENOENT，分配失败返回 -ENOMEM。
 */
int vfs_ext4_lookup_path(const char *physical_path, struct vfs_inode **out) {
    if (!physical_path || physical_path[0] != '/' || !out) return -EINVAL;
    if (!dcache_ready) {
        struct ext4_file ef;
        if (ext4_open_path(physical_path, &ef)) return -ENOENT;
        *out = vfs_ext4_get_inode(&ef);
        return *out ? 0 : -ENOMEM;
    }
    struct vfs_inode *cur = vfs_icache_get(0, 2);
    if (!cur) {
        struct ext4_file root_ef;
        if (ext4_stat_inode(2, &root_ef)) return -ENOENT;
        cur = vfs_ext4_get_inode(&root_ef);
        if (!cur) return -ENOMEM;
    }
    const char *p = physical_path + 1;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        if ((cur->mode & 0xf000U) != 0x4000U) return -ENOTDIR;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len >= VFS_NAME_MAX) {
            struct ext4_file ef;
            if (ext4_open_path(physical_path, &ef)) return -ENOENT;
            *out = vfs_ext4_get_inode(&ef);
            return *out ? 0 : -ENOMEM;
        }
        char comp[VFS_NAME_MAX];
        kmemcpy(comp, start, len);
        comp[len] = 0;
        if (kstrcmp(comp, ".") == 0) continue;
        struct vfs_dentry *d = dcache_lookup(0, cur->ino, comp);
        if (d) {
            if (!d->inode) return -ENOENT;
            if ((d->inode->mode & 0xf000U) == 0xa000U) {
                struct ext4_file ef;
                if (ext4_open_path(physical_path, &ef)) return -ENOENT;
                *out = vfs_ext4_get_inode(&ef);
                return *out ? 0 : -ENOMEM;
            }
            cur = d->inode;
            continue;
        }
        struct ext4_file child_ef;
        if (ext4_lookup_child((uint32_t)cur->ino, comp, len, &child_ef)) {
            dcache_put(0, cur->ino, comp, NULL); /* 负缓存 */
            return -ENOENT;
        }
        if ((child_ef.mode & 0xf000U) == 0xa000U) {
            struct ext4_file ef;
            if (ext4_open_path(physical_path, &ef)) return -ENOENT;
            *out = vfs_ext4_get_inode(&ef);
            return *out ? 0 : -ENOMEM;
        }
        struct vfs_inode *child = vfs_ext4_get_inode(&child_ef);
        if (!child) return -ENOMEM;
        dcache_put(0, cur->ino, comp, child);
        cur = child;
    }
    *out = cur;
    return 0;
}
