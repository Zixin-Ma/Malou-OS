/* 分阶段挂载。上下文和分离挂载分别持有一页状态，最后关闭时释放未发布的树。 */
#include "syscall_internal.h"

enum context_phase { CONFIGURING, READY, PICKED, CONSUMED };
enum context_type { CTX_TMPFS, CTX_EXT2, CTX_EXT3, CTX_EXT4, CTX_VFAT, CTX_MINIX };

struct mount_context {
    struct vfs_mount tree;
    uint32_t clone_id; /* takes one detached bind slot until published */
    enum context_phase phase;
    enum context_type type;
    uint16_t mode;
    unsigned page_limit;
    char source[256];
};

static void context_close(struct open_file *file, int last) {
    if (!last) return;
    struct mount_context *ctx = file->priv;
    if (ctx->clone_id) vfs_discard_clone(ctx->clone_id);
    if (ctx->tree.root_inode) tmpfs_destroy_mount(&ctx->tree);
    frame_release(ctx);
}

const struct file_ops mount_context_ops = { .close = context_close };

static unsigned context_flags(unsigned flags) {
    return 2U | ((flags & 1) ? 02000000U : 0);
}

/* 块设备格式允许逐步配置 source，创建时仍须由对应的挂载后端验证。 */
int64_t sys_fsopen(uint64_t address, unsigned flags) {
    if (flags & ~1U) return -EINVAL;
    if (current->euid) return -EPERM;
    char name[64];
    int err = copy_user_string(address, name, sizeof(name));
    if (err) return err;
    static const char *const names[] = {"tmpfs", "ext2", "ext3", "ext4", "vfat", "minix"};
    unsigned type = 0;
    while (type < sizeof(names) / sizeof(*names) && kstrcmp(name, names[type])) type++;
    if (type == sizeof(names) / sizeof(*names)) return -ENODEV;
    struct mount_context *ctx = frame_alloc();
    if (!ctx) return -ENOMEM;
    ctx->mode = 01777;
    ctx->type = type;
    return install_page_object(FILE_FS_CONTEXT, context_flags(flags), ctx);
}

/* 查找目录，空路径仅在显式允许时引用 dirfd 本身。 */
static int directory_at(int dirfd, uint64_t address, int empty, char *path) {
    char input[256], physical[288], rel[256];
    int err = copy_user_string(address, input, sizeof(input));
    if (err) return err;
    if (!input[0] && empty) {
        input[0] = '.';
        input[1] = 0;
    }
    err = resolve_path(dirfd, input, path, physical);
    if (err) return err;
    if (!kstrcmp(path, "/")) return 0;
    struct vfs_mount *mnt = vfs_find_mount(path, rel, sizeof(rel));
    struct vfs_inode *v = NULL;
    if (mnt) err = tmpfs_lookup(mnt, rel, &v);
    else err = vfs_ext4_lookup_path(physical, &v);
    if (err || !v) return -ENOENT;
    if ((v->mode & 0170000U) != 0040000U) return -ENOTDIR;
    return 0;
}

/* 保存挂载 id，提交时重新校验，避免卸载后重用同一路径修改新实例。 */
int64_t sys_fspick(int dirfd, uint64_t address, unsigned flags) {
    if (flags & ~15U) return -EINVAL;
    if (current->euid) return -EPERM;
    char path[256];
    int err = directory_at(dirfd, address, flags & 8, path);
    if (err) return err;
    struct vfs_mount *mnt = vfs_find_mount(path, NULL, 0);
    if (mnt ? kstrcmp(path, mnt->target) : kstrcmp(path, "/")) return -EINVAL;
    struct mount_context *ctx = frame_alloc();
    if (!ctx) return -ENOMEM;
    ctx->phase = PICKED;
    ctx->type = !mnt ? CTX_EXT4 : mnt->format == &ext2_fs ? CTX_EXT2 :
                mnt->format == &minix_fs ? CTX_MINIX : CTX_TMPFS;
    ctx->tree.id = mnt ? mnt->id : 0;
    ctx->tree.readonly = mnt && mnt->readonly;
    return install_page_object(FILE_FS_CONTEXT, context_flags(flags), ctx);
}

static int set_parameter(struct mount_context *ctx, const char *name, const char *value) {
    if (!*name) return -EINVAL;
    if (!value && (!kstrcmp(name, "ro") || !kstrcmp(name, "rw"))) {
        ctx->tree.readonly = name[1] == 'o';
        return 0;
    }
    if (!value || !*value) return -EINVAL;
    if (!kstrcmp(name, "source") && ctx->phase == CONFIGURING) {
        if (ctx->source[0]) return -EINVAL;
        kmemcpy(ctx->source, value, kstrlen(value) + 1);
        return 0;
    }
    /* 这三种后端均在显式同步或卸载时写回，默认非同步挂载。 */
    if (!kstrcmp(name, "sync") && !kstrcmp(value, "false") &&
        (ctx->type == CTX_TMPFS || ctx->type == CTX_EXT2 || ctx->type == CTX_MINIX))
        return 0;
    if (ctx->type != CTX_TMPFS) return -EOPNOTSUPP;
    if (!kstrcmp(name, "size") || !kstrcmp(name, "nr_blocks"))
        return tmpfs_parse_limit(value, !kstrcmp(name, "nr_blocks"), &ctx->page_limit);
    if (!kstrcmp(name, "mode") && ctx->phase == CONFIGURING) {
        unsigned mode = 0;
        while (*value) {
            if (*value < '0' || *value > '7') return -EINVAL;
            mode = mode * 8 + (*value++ - '0');
            if (mode > 07777U) return -EINVAL;
        }
        ctx->mode = (uint16_t)mode;
        return 0;
    }
    return -EINVAL;
}

enum config_op {
    SET_FLAG, SET_STRING, SET_BINARY, SET_PATH, SET_PATH_EMPTY, SET_FD, CREATE, RECONFIGURE
};

/* 每类命令单独校验 key、value 和 aux，所有检查通过后才修改上下文。 */
int64_t sys_fsconfig(int fd, unsigned cmd, uint64_t key, uint64_t value, int aux) {
    if (fd < 0) return -EINVAL;
    switch (cmd) {
    case SET_FLAG: if (!key || value || aux) return -EINVAL; break;
    case SET_STRING: if (!key || !value || aux) return -EINVAL; break;
    case SET_BINARY: if (!key || !value || aux <= 0 || aux > 1048576) return -EINVAL; break;
    case SET_PATH: case SET_PATH_EMPTY:
        if (!key || !value || (aux < 0 && aux != -100)) return -EINVAL;
        break;
    case SET_FD: if (!key || value || aux < 0) return -EINVAL; break;
    case CREATE: case RECONFIGURE: if (key || value || aux) return -EINVAL; break;
    default: return -EOPNOTSUPP;
    }
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_FS_CONTEXT) return -EINVAL;
    struct mount_context *ctx = file->priv;
    if (ctx->phase != CONFIGURING && ctx->phase != PICKED) return -EBUSY;
    if (cmd == CREATE || cmd == RECONFIGURE) {
        if (current->euid) return -EPERM;
        const struct loop_fs *format = ctx->type == CTX_MINIX ? &minix_fs :
                                       ctx->type == CTX_EXT2 ? &ext2_fs : NULL;
        if (format && cmd == CREATE) {
            if (ctx->phase != CONFIGURING) return -EBUSY;
            int err = prepare_loop_mount(&ctx->tree, ctx->source, ctx->tree.readonly, format);
            if (err) return err;
            ctx->phase = READY;
            return 0;
        }
        if (!format && ctx->type != CTX_TMPFS) return -EOPNOTSUPP;
        if (cmd == RECONFIGURE) {
            if (ctx->phase != PICKED) return -EBUSY;
            struct vfs_mount *mnt = vfs_mount_by_id(ctx->tree.id);
            if (!mnt || mnt->format != format) return -ESTALE;
            if (format) {
                int err = prepare_loop_remount(mnt, ctx->tree.readonly);
                if (err) return err;
            }
            if (!format && ctx->page_limit) {
                if (ctx->page_limit < mnt->resident_pages) return -EINVAL;
                mnt->page_limit = ctx->page_limit;
            }
            mnt->readonly = ctx->tree.readonly;
            ctx->phase = CONSUMED;
        } else {
            if (ctx->phase != CONFIGURING) return -EBUSY;
            int err = vfs_prepare_tmpfs(&ctx->tree, ctx->mode);
            if (err) return err;
            if (ctx->page_limit) ctx->tree.page_limit = ctx->page_limit;
            ctx->phase = READY;
        }
        return 0;
    }
    if (cmd != SET_FLAG && cmd != SET_STRING) return -EOPNOTSUPP;
    char name[128], text[256];
    int err = copy_user_string(key, name, sizeof(name));
    if (err) return err;
    if (value && (err = copy_user_string(value, text, sizeof(text)))) return err;
    return set_parameter(ctx, name, value ? text : NULL);
}

int64_t sys_fsmount(int fd, unsigned flags, unsigned attrs) {
    if ((flags & ~1U) || (attrs & ~(0xbfU | VFS_NOSYMFOLLOW)) || (attrs & 0x30U) == 0x30U) return -EINVAL;
    if (current->euid) return -EPERM;
    struct open_file *file = fd_io_file(current->fd_table, fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_FS_CONTEXT) return -EINVAL;
    struct mount_context *ctx = file->priv;
    if (ctx->phase != READY) return -EBUSY;
    struct mount_context *detached = frame_alloc();
    if (!detached) return -ENOMEM;
    detached->tree = ctx->tree;
    detached->tree.attrs = attrs & ~1U;
    if (attrs & 1) detached->tree.readonly = 1;
    int out = install_page_object(FILE_DETACHED_MOUNT, O_PATH | (context_flags(flags) & ~2U), detached);
    if (out >= 0) {
        ctx->tree.root_inode = NULL;
        ctx->phase = CONSUMED;
    }
    return out;
}

/* Reserve the VFS slot before allocating the fd. The install helper takes
 * ownership of the context page even when no descriptor is available. */
int open_detached_tree(uint32_t source, struct vfs_inode *root, unsigned cloexec) {
    struct mount_context *ctx = frame_alloc();
    if (!ctx) return -ENOMEM;
    uint32_t id;
    int err = vfs_clone_detached(source, root, &id);
    if (err) { frame_release(ctx); return err; }
    ctx->clone_id = id;
    int fd = install_page_object(FILE_DETACHED_MOUNT, O_PATH | cloexec, ctx);
    if (fd < 0) vfs_discard_clone(id);
    return fd;
}

struct vfs_mount *mount_fd_tree(struct open_file *file) {
    if (!file || file->kind != FILE_DETACHED_MOUNT) return NULL;
    struct mount_context *ctx = file->priv;
    if (ctx->clone_id) return vfs_mount_by_id(ctx->clone_id);
    if (ctx->tree.root_inode) return &ctx->tree;
    return vfs_mount_by_id(ctx->tree.id);
}

/* Detached directory mounts only. Don't mutate a visible mount without
 * checking writers, propagation and descendants in the caller's namespace. */
int64_t sys_mount_setattr(int dirfd, uint64_t address, unsigned flags, uint64_t attr, uint64_t size) {
    if (flags & ~(0x100U | 0x800U | 0x1000U | 0x8000U)) return -EINVAL;
    if (size < 32) return -EINVAL;
    if (size > HAL_PAGE_SIZE) return -E2BIG;
    if (current->euid || !(current->cap_eff & (1UL << 21))) return -EPERM;
    struct { uint64_t set, clr, propagation, userns; } a;
    if (copy_user_in(&a, attr, sizeof(a))) return -EFAULT;
    for (uint64_t i = sizeof(a); i < size; ++i) {
        uint8_t tail;
        if (copy_user_in(&tail, attr + i, 1)) return -EFAULT;
        if (tail) return -E2BIG;
    }
    const uint64_t atime = 0x70, idmap = 0x100000, allowed = 0xff | VFS_NOSYMFOLLOW | idmap;
    if ((a.set | a.clr) & ~allowed) return -EINVAL;
    if ((a.clr & atime) && (a.clr & atime) != atime) return -EINVAL;
    if ((a.set & atime) && (!(a.clr & atime) ||
        ((a.set & atime) != 0x10 && (a.set & atime) != 0x20))) return -EINVAL;
    if (a.clr & idmap) return -EINVAL;
    if ((a.set & idmap) || a.propagation || (flags & 0x8000U)) return -EOPNOTSUPP;
    char path[256];
    int err = copy_user_string(address, path, sizeof(path));
    if (err) return err;
    if (path[0]) return -EOPNOTSUPP;
    if (!(flags & 0x1000U)) return -ENOENT;
    struct open_file *file = fd_file_get(current->fd_table, dirfd);
    if (!file) return -EBADF;
    if (file->kind != FILE_DETACHED_MOUNT) return -EOPNOTSUPP;
    struct mount_context *ctx = file->priv;
    if (ctx->phase == CONSUMED) return -EOPNOTSUPP;
    struct vfs_mount *m = mount_fd_tree(file);
    if (!m) return -ESTALE;
    unsigned next = ((m->attrs | !!m->readonly) & ~a.clr) | a.set;
    if (m->bound && !(next & 1U)) {
        struct vfs_mount *owner = vfs_mount_by_id(m->root_inode->mount_id);
        if (!owner || owner->readonly) return -EROFS;
    }
    m->attrs = next & ~1U;
    m->readonly = next & 1U;
    return 0;
}

/* 支持将 fsmount 或 open_tree 克隆产生的分离树一次性安装到目录。 */
int64_t sys_move_mount(int from, uint64_t oldpath, int to, uint64_t newpath, unsigned flags) {
    if (flags & ~0x377U) return -EINVAL;
    if (current->euid) return -EPERM;
    if (!(flags & 4) || (flags & 0x300U)) return -EOPNOTSUPP;
    struct open_file *file = fd_file_get(current->fd_table, from);
    if (!file) return -EBADF;
    if (file->kind != FILE_DETACHED_MOUNT) return -EINVAL;
    struct mount_context *ctx = file->priv;
    if (ctx->phase == CONSUMED || (!ctx->clone_id && !ctx->tree.root_inode)) return -EBUSY;
    char path[256];
    int err = copy_user_string(oldpath, path, sizeof(path));
    if (err) return err;
    if (path[0]) return -ENOENT;
    err = directory_at(to, newpath, flags & 0x40U, path);
    if (err) return err;
    if (ctx->tree.loop_image && !loop_source_current(&ctx->tree)) return -ESTALE;
    err = ctx->clone_id ? vfs_publish_clone(ctx->clone_id, path) :
                          vfs_attach_tmpfs(&ctx->tree, path);
    if (!err) ctx->phase = CONSUMED;
    return err;
}
