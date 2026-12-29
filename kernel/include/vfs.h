/*
 * VFS 四对象（mount/inode/dentry/pagecache）、Dcache/Icache 与 tmpfs 接口（vfs.h）。
 * 所属子系统：kernel/fs、kernel/mm。
 */
#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H

#include <stdint.h>
#include <stddef.h>
#include "list.h"
#include "page.h"

#define VFS_FS_EXT4   1U
#define VFS_FS_TMPFS  2U
#define VFS_FS_FAT    3U

/* memfd 的封印属于 inode，dup、重新打开和文件映射共享同一份状态。 */
#define VFS_MEMFD         0x80000000U
#define F_SEAL_SEAL       0x01U
#define F_SEAL_SHRINK     0x02U
#define F_SEAL_GROW       0x04U
#define F_SEAL_WRITE      0x08U
#define F_SEAL_FUTURE_WRITE 0x10U
#define VFS_WRITE_SEALS (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)

/* FS_IOC_{GET,SET}FLAGS and the EXT2 on-disk i_flags use the same bits. */
#define VFS_IMMUTABLE 0x10U
#define VFS_APPEND    0x20U
#define VFS_NODUMP    0x40U
#define VFS_NOATIME   0x80U
#define VFS_PROTECTED (VFS_IMMUTABLE | VFS_APPEND)
#define VFS_INODE_FLAGS (VFS_PROTECTED | VFS_NODUMP | VFS_NOATIME)

#define VFS_MOUNT_MAX 64
#define VFS_NAME_MAX  96

#define VFS_XATTR_MAX 65536U
#define VFS_XATTR_SMALL 128U
struct vfs_xattr {
    struct vfs_xattr *next;
    unsigned size;
    uint8_t index, len;
    char name[256]; /* suffix without namespace prefix */
    union {
        uint8_t value[VFS_XATTR_SMALL];
        uint8_t *pages[VFS_XATTR_MAX / HAL_PAGE_SIZE];
    };
};

/**
 * struct vfs_inode - 同一挂载点与 inode 编号对应的共享文件对象。
 * @fs_type: VFS_FS_EXT4、VFS_FS_TMPFS 或 VFS_FS_FAT；创建后保持不变。
 * @mount_id: 所属挂载标识，与 @ino 共同构成缓存键。
 * @ino: 文件系统 inode 编号；在挂载生命周期内标识该对象。
 * @mode: 文件类型与权限位掩码；由文件系统更新，调用者须串行化元数据访问。
 * @uid: 所有者用户 ID；由文件系统元数据或权限操作更新。
 * @gid: 所属组 ID；由文件系统元数据或权限操作更新。
 * @rdev: 特殊文件设备号；普通文件不使用。
 * @nlink: 当前目录链接数；降为零后仍可由 @refs 延长对象生命周期。
 * @blocks: 已分配空间的文件系统统计值，单位为 512 字节扇区。
 * @size: 逻辑文件长度，单位为字节；写入与截断须和页缓存串行化。
 * @atime: 最近访问时间，单位为秒；时钟基准由后端决定。
 * @mtime: 最近内容修改时间，单位为秒；时钟基准由后端决定。
 * @ctime: 最近元数据变更时间，单位为秒；时钟基准由后端决定。
 * @refs: 打开文件与 VMA 持有的原子引用数；最后引用与 @nlink 共同决定回收。
 * @seals: memfd 封印位掩码；高位用于标记 memfd，非 memfd 为零。
 * @dirty_meta: 非零表示内存元数据尚未与 EXT4 后端同步。
 * @ext4: EXT4 后端文件视图；仅 @fs_type 为 VFS_FS_EXT4 时有效。
 * @children: tmpfs 子目录项链表头；目录生命周期内有效。
 * @icache_node: inode 哈希桶节点，由 inode 缓存插入与删除。
 * @readpage: 页缓存缺页回调；无可读后端时可为 NULL。
 * @writepage: 页缓存写回回调；无可写后端时可为 NULL。
 *
 * inode 缓存分配与最终释放对象；调用者若跨查找保存指针，必须取得引用。
 * 哈希、目录项和元数据的修改由上层 VFS 路径串行化。
 */
struct vfs_inode {
    uint32_t fs_type;
    uint32_t mount_id;
    uint64_t ino;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint64_t rdev;
    uint32_t nlink;
    uint32_t inode_flags;
    struct vfs_xattr *xattrs;
    uint64_t data_version; /* Serialized tmpfs updates, including writes via loop fds */
    unsigned may_be_mapped;
    unsigned exec_refs;
    uint32_t blocks;
    uint64_t size;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
    uint32_t refs;                  /* 打开文件和 VMA 持有的引用 */
    uint32_t seals;                 /* memfd 封印位（0x80000000 标记为 memfd） */
    int dirty_meta;
    struct ext4_file ext4;
    struct list_head children;    /* tmpfs 目录子项链表（vfs_dentry.sibling_node） */
    struct vfs_dentry *dir_hint;  /* borrowed, invalidated before list mutation */
    uint64_t dir_parent, next_cookie;
    struct list_head tmpfs_pages; /* tmpfs 独有的驻留页，使用 page.lru 串联 */
    struct list_head icache_node; /* icache 哈希桶节点 */
    int (*readpage)(struct vfs_inode *inode, uint64_t index, void *page_buf);
    int (*writepage)(struct vfs_inode *inode, uint64_t index, const void *page_buf, size_t valid_bytes);
};

/* 同一卷的绑定挂载共享文件标识。句柄字节与 name_to_handle_at 保持一致。 */
struct vfs_file_handle_payload {
    uint32_t fs_type;
    uint32_t mount_id;
    uint64_t ino;
};

static inline struct vfs_file_handle_payload vfs_handle(const struct vfs_inode *node) {
    return (struct vfs_file_handle_payload){node->fs_type, node->mount_id, node->ino};
}

/* 目录变更提交后、回收 inode 前投递。子项名借用到本次调用结束。 */
#define FS_MODIFY      0x002U
#define FS_ATTRIB      0x004U
#define FS_MOVED_FROM  0x040U
#define FS_MOVED_TO    0x080U
#define FS_CREATE      0x100U
#define FS_DELETE      0x200U
#define FS_DELETE_SELF 0x400U
#define FS_MOVE_SELF   0x800U
void fsnotify_dirent(struct vfs_inode *parent, struct vfs_inode *node, const char *name,
                     unsigned mask, uint32_t cookie);
void fsnotify_move(struct vfs_inode *node, struct vfs_inode *src, const char *old_name,
                   struct vfs_inode *dst, const char *new_name);
void fsnotify_self(struct vfs_inode *node, unsigned mask);
void fsnotify_deleted(struct vfs_inode *node);
void fsnotify_unmount(uint32_t id);

/**
 * struct vfs_dentry - 父目录内一个已缓存的名称查找结果。
 * @mount_id: 所属挂载标识；与父 inode 和名称组成缓存键。
 * @parent_ino: 父目录 inode 编号。
 * @name_hash: 名称的 32 位哈希；命中后仍须比较 @name。
 * @inode: 借用的目标 inode；NULL 表示负缓存，即此前查找不存在。
 * @name: NUL 结尾名称，最大 VFS_NAME_MAX-1 字节。
 * @hash_node: 全局 dcache 哈希桶节点，由缓存插入和失效路径维护。
 * @sibling_node: tmpfs 父目录子项链表节点，未挂接时为空链表。
 *
 * dcache 对象池分配与释放本对象；修改目录后调用者必须失效相应名称。
 */
struct vfs_dentry {
    uint32_t mount_id;
    uint64_t parent_ino;
    uint32_t name_hash;
    uint64_t cookie;
    struct vfs_inode *inode;      /* NULL 表示负缓存（ENOENT） */
    char name[VFS_NAME_MAX];
    struct list_head hash_node;
    struct list_head sibling_node;
};

/**
 * struct vfs_mount - 挂载路由表中的一个文件系统实例。
 * @used: 非零表示槽位有效；零表示可复用。
 * @id: 本实例标识，供 inode 与 dentry 缓存区分命名空间。
 * @fs_type: VFS_FS_* 文件系统类型。
 * @readonly: 非零禁止修改后端；由挂载与重挂载操作更新。
 * @attrs: 挂载的 nosuid、nodev、noexec 和访问时间策略，采用 MOUNT_ATTR_* 编码。
 * @target: NUL 结尾挂载目标路径，容量 256 字节。
 * @root_inode: 原挂载拥有目录树，绑定实例只持有根 inode 引用。
 * @parent_id: 挂载点所在的父挂载，0 为根文件系统。
 * @peer: 共享传播组，0 表示不向外传播。
 * @master: 上游共享传播组，0 表示不接收单向传播。
 *
 * 全局挂载表持有本对象；路由、重挂载和卸载操作须由调用者串行化。
 */
struct vfs_mount {
    int used;
    uint32_t id;
    uint32_t fs_type;
    int readonly;
    unsigned attrs; /* MOUNT_ATTR_*，只读位由 readonly 统一管理 */
    char target[256];
    struct vfs_inode *root_inode;
    uint32_t parent_id, peer, master, ns;
    unsigned bound, unbindable, cover_depth;
    struct vfs_inode *loop_image; /* 仅原始挂载持有 loop 后备文件引用 */
    const struct loop_fs *format;
    unsigned loop_index, name_max, xattr_block_size;
    /* The owning mount accounts for all aliases of a tmpfs page. */
    unsigned resident_pages, page_limit;
    unsigned loop_clean, loop_mapped, expire_mark;
    uint64_t image_version;
};

/* 目录和文件内容共用 VFS 内存树，格式驱动负责块布局与同步。 */
struct loop_fs {
    const char *name;
    int (*load)(struct vfs_mount *mnt, struct vfs_inode *image);
    int (*sync)(struct vfs_mount *mnt);
    int (*stat)(const struct vfs_mount *mnt, uint64_t *fields);
};
extern const struct loop_fs minix_fs, ext2_fs;
/* 未发布的修改仅存在于 stage 的缓存页。调用者串行化挂载和后备文件写入。 */
struct loop_update {
    struct vfs_inode *image, *stage;
};
int loop_read(const struct loop_update *u, uint64_t pos, void *dst, size_t n);
int loop_write(struct loop_update *u, uint64_t pos, const void *src, size_t n);
int loop_finish(struct loop_update *u, int error);
int vfs_sync_image(struct vfs_mount *mnt);
const char *vfs_xattr_prefix(unsigned index);
struct vfs_xattr *vfs_xattr_alloc(unsigned index, const char *name, unsigned size);
void vfs_xattr_free(struct vfs_xattr *x);
void vfs_xattr_purge(struct vfs_inode *node);
uint8_t *vfs_xattr_data(struct vfs_xattr *x, unsigned offset);
struct vfs_xattr *vfs_xattr_get(struct vfs_inode *node, unsigned index, const char *name);
int vfs_xattr_install(struct vfs_inode *node, struct vfs_xattr *x, unsigned flags);
int vfs_xattr_remove(struct vfs_inode *node, unsigned index, const char *name);
int vfs_image_busy(const struct vfs_inode *image);
int vfs_sync_images(void);

/* 统一页缓存接口（kernel/mm/pagecache.c） */
void pagecache_init(void);
struct page *pagecache_lookup(struct vfs_inode *inode, uint64_t index);
struct page *pagecache_get_or_read(struct vfs_inode *inode, uint64_t index, int no_read);
void pagecache_mark_dirty(struct page *p);
int pagecache_writeback_inode(struct vfs_inode *inode);
int pagecache_writeback_all(void);
void pagecache_truncate_inode(struct vfs_inode *inode, uint64_t new_size);
void pagecache_punch_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end);
int pagecache_reserve_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end, int zero);
int pagecache_shift_tmpfs(struct vfs_inode *inode, uint64_t start, uint64_t end, int insert);
int pagecache_commit_tmpfs(struct vfs_inode *image, struct vfs_inode *stage);
void pagecache_evict_inode(struct vfs_inode *inode);
size_t pagecache_reclaim(size_t target_pages);
void pagecache_drop_clean(void);
void pagecache_deactivate(struct vfs_inode *inode, uint64_t first, uint64_t end, int pageout);
void pagecache_stats(uint64_t out[4]);

/* Dcache / Icache 接口（kernel/fs/dcache.c） */
void dcache_init(void);
uint32_t vfs_name_hash(const char *name);
extern unsigned vfs_cache_pressure;
struct vfs_inode *vfs_icache_get(uint32_t mount_id, uint64_t ino);
struct vfs_inode *vfs_icache_alloc(uint32_t fs_type, uint32_t mount_id, uint64_t ino);
void vfs_icache_remove(struct vfs_inode *inode);
void vfs_inode_get(struct vfs_inode *inode);
void vfs_init_owner(struct vfs_inode *inode, const struct vfs_inode *parent, uint16_t mode);
int vfs_may_modify_dir(const struct vfs_inode *dir, const struct vfs_inode *victim);
void vfs_inode_put(struct vfs_inode *inode);
void vfs_inode_reclaim_unlinked(struct vfs_inode *inode);
struct vfs_inode *vfs_ext4_get_inode(const struct ext4_file *ef);
int vfs_ext4_lookup_nofollow(const char *physical_path, struct vfs_inode **out);
int vfs_ext4_lookup_path(const char *physical_path, struct vfs_inode **out);
struct vfs_dentry *dcache_lookup(uint32_t mount_id, uint64_t parent_ino, const char *name);
void dcache_put(uint32_t mount_id, uint64_t parent_ino, const char *name, struct vfs_inode *inode);
void dcache_invalidate_name(uint32_t mount_id, uint64_t parent_ino, const char *name);
void dcache_invalidate_path(const char *physical_path);
void dcache_invalidate_ext4_all(void);

/* EXT4 经由统一页缓存的读写/截断接口（kernel/fs/vfs.c） */
int vfs_ext4_read(struct vfs_inode *inode, uint64_t offset, void *dst, size_t count);
int vfs_ext4_write(struct vfs_inode *inode, uint64_t offset, const void *src, size_t count);
int vfs_ext4_truncate(struct vfs_inode *inode, uint64_t new_size);
int vfs_ext4_sync_inode(struct vfs_inode *inode);

/* tmpfs 内存文件系统接口（kernel/fs/tmpfs.c） */
void tmpfs_init(void);
struct vfs_inode *tmpfs_create_root(uint32_t mount_id, uint16_t mode);
void tmpfs_destroy_mount(struct vfs_mount *mnt);
int tmpfs_lookup(struct vfs_mount *mnt, const char *rel_path, struct vfs_inode **out);
int tmpfs_create(struct vfs_mount *mnt, const char *rel_path, uint16_t mode, struct vfs_inode **out);
int tmpfs_mknod(struct vfs_mount *mnt, const char *rel_path, uint16_t full_mode, struct vfs_inode **out);
int tmpfs_link(struct vfs_mount *mnt, const char *old_rel, const char *new_rel);
int tmpfs_link_inode(struct vfs_mount *mnt, struct vfs_inode *target, const char *new_rel);
int tmpfs_symlink(struct vfs_mount *mnt, const char *target, const char *link_rel);
struct vfs_inode *tmpfs_create_anon(void);
int tmpfs_mkdir(struct vfs_mount *mnt, const char *rel_path, uint16_t mode, struct vfs_inode **out);
int tmpfs_unlink(struct vfs_mount *mnt, const char *rel_path, unsigned flags);
enum { VFS_RENAME_NOREPLACE = 1, VFS_RENAME_EXCHANGE = 2 };
int tmpfs_rename(struct vfs_mount *old_mnt, const char *old_rel,
                 struct vfs_mount *new_mnt, const char *new_rel, unsigned flags);
int tmpfs_read(struct vfs_inode *inode, uint64_t offset, void *dst, size_t count);
int tmpfs_write(struct vfs_inode *inode, uint64_t offset, const void *src, size_t count);
int tmpfs_parse_limit(const char *s, int blocks, unsigned *out);
int tmpfs_truncate(struct vfs_inode *inode, uint64_t new_size);
int tmpfs_next_dirent(struct vfs_inode *dir, uint64_t *cursor, struct ext4_dirent *entry);

/* VFS inode 的引用计数；调用者串行化文件与地址空间操作。 */

/* VFS 挂载表与全局初始化（kernel/fs/vfs.c） */
void vfs_init(void);
int vfs_enter_tmpfs_scope(void);
void vfs_leave_tmpfs_scope(void);
size_t vfs_format_mounts(char *buf, size_t cap);
void loop_reset_all(void);
void loop_mount_put(unsigned idx, const struct vfs_inode *image);
int vfs_mount_tmpfs(const char *logical_target, int readonly, int remount);
int vfs_prepare_tmpfs(struct vfs_mount *detached, uint16_t mode);
void tmpfs_touch_atime(struct vfs_inode *node, uint32_t mount_id);
void tmpfs_changed(struct vfs_inode *node, int mapped);
enum { VFS_ATIME = 1, VFS_MTIME = 2, VFS_CTIME = 4 };
void vfs_stamp(struct vfs_inode *node, uint64_t now_ns, unsigned fields);
uint64_t tmpfs_stat_flags(const struct vfs_mount *mnt);
int vfs_attach_tmpfs(struct vfs_mount *detached, const char *target);
#define VFS_NOSYMFOLLOW 0x00200000U
int vfs_clone_detached(uint32_t source_id, struct vfs_inode *root, uint32_t *id);
int vfs_publish_clone(uint32_t id, const char *target);
void vfs_discard_clone(uint32_t id);
int vfs_umount(const char *logical_target, int detach);
int vfs_mount_busy(uint32_t mount_id);
void vfs_reap_detached(uint32_t mount_id);
struct vfs_mount *vfs_umount_target(const char *path, char *rel, size_t capacity);
#define VFS_MS_BIND        (1U << 12)
#define VFS_MS_MOVE        (1U << 13)
#define VFS_MS_REC         (1U << 14)
#define VFS_MS_UNBINDABLE  (1U << 17)
#define VFS_MS_PRIVATE     (1U << 18)
#define VFS_MS_SLAVE       (1U << 19)
#define VFS_MS_SHARED      (1U << 20)
#define VFS_MS_PROPAGATION (VFS_MS_UNBINDABLE | VFS_MS_PRIVATE | VFS_MS_SLAVE | VFS_MS_SHARED)
int vfs_change_propagation(const char *path, unsigned flags);
int vfs_bind_mount(const char *source, const char *target, unsigned flags);
unsigned active_mount_ns(void);
int mount_ns_copy(unsigned source);
void mount_ns_get(unsigned ns);
void mount_ns_put(unsigned ns);
struct vfs_mount *vfs_find_mount(const char *logical_path, char *rel_path, size_t rel_cap);
struct vfs_mount *vfs_mount_by_id(uint32_t mount_id);
int vfs_inode_path(struct vfs_mount *mnt, const struct vfs_inode *node, char path[256]);

#endif
