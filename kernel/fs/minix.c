/*
 * MINIX V1 小卷。仅接收 tmpfs 文件支撑的完整 loop 设备，不访问启动盘。
 * 以现有内存目录树和统一页缓存作为工作集。挂载时从盘上逐项导入，
 * 同步时先在匿名文件中构造新布局，所有目标页就绪后再发布。
 */
#include "kernel.h"
#include "vfs.h"

#define BLOCK 1024U
#define DIRECT 7U
#define INDIRECT (BLOCK / sizeof(uint16_t))
#define MAX_FILE ((DIRECT + INDIRECT) * BLOCK)
#define MAX_DEPTH 12

struct mx_super {
    uint16_t inodes, zones, imap, zmap, first, shift;
    uint32_t max_size;
    uint16_t magic, state;
};
struct mx_inode {
    uint16_t mode, uid;
    uint32_t size, time;
    uint8_t gid, links;
    uint16_t zone[9];
};
struct mx_entry { uint16_t ino; char name[30]; };
_Static_assert(sizeof(struct mx_inode) == 32, "MINIX V1 inode");
_Static_assert(sizeof(struct mx_super) == 20, "MINIX V1 superblock");

struct mx_volume {
    struct mx_super sb;
    struct vfs_inode *image;
    unsigned width, next_inode, next_zone;
    char path[256];
    uint8_t buf[BLOCK];
};
_Static_assert(sizeof(struct mx_volume) <= HAL_PAGE_SIZE, "mount workspace");

static int get(struct mx_volume *v, uint64_t offset, void *p, unsigned n) {
    return tmpfs_read(v->image, offset, p, n) == (int)n ? 0 : -EIO;
}

static int put(struct mx_volume *v, uint64_t offset, const void *p, unsigned n) {
    int r = tmpfs_write(v->image, offset, p, n);
    return r == (int)n ? 0 : (r < 0 ? r : -ENOSPC);
}

static int read_super(struct mx_volume *v, struct vfs_inode *image) {
    v->image = image;
    struct mx_super *s = &v->sb;
    if (get(v, BLOCK, s, sizeof(*s))) return -EIO;
    if (s->magic != 0x137f && s->magic != 0x138f) return -EINVAL;
    if (s->state != 1 || s->shift || !s->inodes || s->first >= s->zones ||
        s->zones * BLOCK > image->size || s->inodes >= s->imap * BLOCK * 8 ||
        (unsigned)(s->zones - s->first) >= s->zmap * BLOCK * 8 ||
        (2U + s->imap + s->zmap) * BLOCK + s->inodes * sizeof(struct mx_inode) >
        s->first * BLOCK) return -EINVAL;
    v->width = s->magic == 0x137f ? 16 : 32;
    return 0;
}

static unsigned inode_at(struct mx_volume *v, unsigned ino) {
    return (2U + v->sb.imap + v->sb.zmap) * BLOCK + (ino - 1) * sizeof(struct mx_inode);
}

static int valid_zone(struct mx_volume *v, unsigned zone) {
    return zone >= v->sb.first && zone < v->sb.zones;
}

/* 一个文件最多支持七个直接区和一个一级间接块。拒绝二级间接、
 * 不支持的特殊文件和多链接，不将未导入的数据覆盖回原卷。 */
static int read_block(struct mx_volume *v, const struct mx_inode *in, unsigned i,
                      unsigned offset, void *out, unsigned len) {
    uint16_t zone;
    if (i < DIRECT) zone = in->zone[i];
    else {
        if (!in->zone[7]) zone = 0;
        else if (i >= DIRECT + INDIRECT || !valid_zone(v, in->zone[7]) ||
                 get(v, in->zone[7] * BLOCK + (i - DIRECT) * 2, &zone, 2)) return -EIO;
    }
    if (!zone) { kmemset(out, 0, len); return 0; }
    if (!valid_zone(v, zone)) return -EIO;
    return get(v, zone * BLOCK + offset, out, len);
}

static int load_node(struct mx_volume *v, struct vfs_mount *m, unsigned ino,
                     size_t len, unsigned depth) {
    if (depth > MAX_DEPTH || !ino || ino > v->sb.inodes || ++v->next_inode > v->sb.inodes)
        return -EINVAL;
    struct mx_inode in;
    if (get(v, inode_at(v, ino), &in, sizeof(in))) return -EIO;
    unsigned kind = in.mode & 0170000U;
    int dir = kind == 0040000U;
    if (in.size > MAX_FILE || in.zone[8] || (!dir && in.links != 1) ||
        (!dir && kind != 0100000U && kind != 0120000U)) return -EOPNOTSUPP;
    struct vfs_inode *node = m->root_inode;
    if (depth) {
        int err = tmpfs_mknod(m, v->path, in.mode, &node);
        if (err) return err;
    } else if (!dir) return -EINVAL;
    node->mode = in.mode;
    node->uid = in.uid;
    node->gid = in.gid;
    if (dir) {
        if (in.size % v->width) return -EINVAL;
        for (unsigned pos = 0; pos < in.size; pos += v->width) {
            struct mx_entry e = {0};
            int err = read_block(v, &in, pos / BLOCK, pos % BLOCK, &e, v->width);
            if (err) return err;
            if (!e.ino) continue;
            size_t n = 0;
            while (n < v->width - 2 && e.name[n]) {
                if (e.name[n] == '/') return -EINVAL;
                n++;
            }
            if (!n) return -EINVAL;
            if (e.name[0] == '.' && (n == 1 || (n == 2 && e.name[1] == '.'))) continue;
            if (len + 1 + n >= sizeof(v->path)) return -ENAMETOOLONG;
            v->path[len] = '/';
            kmemcpy(v->path + len + 1, e.name, n);
            v->path[len + 1 + n] = 0;
            err = load_node(v, m, e.ino, len + 1 + n, depth + 1);
            v->path[len] = 0;
            if (err) return err;
        }
    } else {
        for (unsigned pos = 0; pos < in.size; pos += BLOCK) {
            unsigned n = in.size - pos;
            if (n > BLOCK) n = BLOCK;
            int err = read_block(v, &in, pos / BLOCK, 0, v->buf, n);
            if (err) return err;
            if (tmpfs_write(node, pos, v->buf, n) != (int)n) return -ENOSPC;
        }
    }
    node->atime = node->mtime = node->ctime = in.time;
    node->atime_nsec = node->mtime_nsec = node->ctime_nsec = 0;
    return 0;
}

static int minix_load(struct vfs_mount *m, struct vfs_inode *image) {
    struct mx_volume *v = frame_alloc();
    if (!v) return -ENOMEM;
    int err = read_super(v, image);
    if (!err) err = load_node(v, m, 1, 0, 0);
    if (!err) m->name_max = v->width - 2;
    frame_release(v);
    return err;
}

/* 按连续区号重建目录和分配图。所有写入均指向尚未发布的临时卷。 */
static int add_block(struct mx_volume *v, struct mx_inode *in, unsigned i, unsigned *pos) {
    if (i >= DIRECT + INDIRECT) return -EFBIG;
    if (i == DIRECT) in->zone[7] = v->next_zone++;
    if (v->next_zone >= v->sb.zones) return -ENOSPC;
    uint16_t zone = v->next_zone++;
    *pos = zone * BLOCK;
    if (i < DIRECT) in->zone[i] = zone;
    else return put(v, in->zone[7] * BLOCK + (i - DIRECT) * 2, &zone, 2);
    return 0;
}

static int add_name(struct mx_volume *v, struct mx_inode *in, unsigned *pos,
                    const char *name, unsigned ino) {
    size_t n = kstrlen(name);
    if (n > v->width - 2) return -ENAMETOOLONG;
    if (!(in->size % BLOCK)) {
        int err = add_block(v, in, in->size / BLOCK, pos);
        if (err) return err;
    }
    struct mx_entry entry = { .ino = ino };
    kmemcpy(entry.name, name, n);
    int err = put(v, *pos + in->size % BLOCK, &entry, v->width);
    in->size += v->width;
    return err;
}

static int save_node(struct mx_volume *v, struct vfs_inode *node, unsigned parent,
                     unsigned depth) {
    if (depth > MAX_DEPTH || v->next_inode > v->sb.inodes) return -ENOSPC;
    if (node->uid > 65535 || node->gid > 255 || node->nlink > 250) return -EOVERFLOW;
    struct mx_inode in = { .mode = node->mode, .uid = node->uid, .gid = node->gid,
                           .links = node->nlink, .time = node->mtime };
    unsigned ino = v->next_inode++, pos = 0;
    unsigned kind = in.mode & 0170000U;
    if (kind == 0040000U) {
        int err = add_name(v, &in, &pos, ".", ino);
        if (!err) err = add_name(v, &in, &pos, "..", parent);
        if (err) return err;
        struct vfs_dentry *d;
        list_for_each_entry(d, &node->children, sibling_node) {
            err = add_name(v, &in, &pos, d->name, v->next_inode);
            if (!err) err = save_node(v, d->inode, ino, depth + 1);
            if (err) return err;
        }
    } else {
        if (in.links != 1 || (kind != 0100000U && kind != 0120000U)) return -EOPNOTSUPP;
        if (node->size > MAX_FILE || node->size > v->sb.max_size) return -EFBIG;
        in.size = node->size;
        for (unsigned off = 0; off < in.size; off += BLOCK) {
            unsigned n = in.size - off;
            if (n > BLOCK) n = BLOCK;
            int err = add_block(v, &in, off / BLOCK, &pos);
            if (err) return err;
            if (tmpfs_read(node, off, v->buf, n) != (int)n) return -EIO;
            err = put(v, pos, v->buf, n);
            if (err) return err;
        }
    }
    return put(v, inode_at(v, ino), &in, sizeof(in));
}

static int bitmap(struct mx_volume *v, unsigned start, unsigned blocks, unsigned used, unsigned end) {
    for (unsigned b = 0; b < blocks; b++) {
        kmemset(v->buf, 0, BLOCK);
        for (unsigned j = 0; j < BLOCK * 8; j++) {
            unsigned bit = b * BLOCK * 8 + j;
            if (bit < used || bit >= end) v->buf[j / 8] |= 1U << (j & 7);
        }
        if (put(v, (start + b) * BLOCK, v->buf, BLOCK)) return -ENOSPC;
    }
    return 0;
}

static int minix_sync(struct vfs_mount *m) {
    struct vfs_inode *image = m->loop_image;
    struct mx_volume *v = frame_alloc();
    if (!v) return -ENOMEM;
    int err = read_super(v, image);
    if (err) { frame_release(v); return err; }
    v->image = tmpfs_create_anon();
    if (!v->image) { frame_release(v); return -ENOMEM; }
    v->next_inode = 1;
    v->next_zone = v->sb.first;
    err = save_node(v, m->root_inode, 1, 0);
    if (!err) err = bitmap(v, 2, v->sb.imap, v->next_inode, v->sb.inodes + 1U);
    if (!err) err = bitmap(v, 2 + v->sb.imap, v->sb.zmap,
                           v->next_zone - v->sb.first + 1, v->sb.zones - v->sb.first + 1);
    /* 只覆盖位图、已用 inode 表和数据区。保留引导扇区及原超级块。
     * 先取得全部目标缓存页，避免在分配失败后留下半个新文件系统。 */
    if (!err) {
        uint64_t end = v->next_zone * BLOCK;
        for (uint64_t pos = 0; pos < end; pos += HAL_PAGE_SIZE) {
            struct page *p = pagecache_get_or_read(image, pos >> HAL_PAGE_SHIFT, 1);
            if (!p) { err = -ENOSPC; break; }
            page_put(p);
        }
        for (uint64_t pos = 2 * BLOCK; !err && pos < end; pos += BLOCK) {
            kmemset(v->buf, 0, BLOCK);
            tmpfs_read(v->image, pos, v->buf, BLOCK);
            if (tmpfs_write(image, pos, v->buf, BLOCK) != BLOCK) err = -EIO;
        }
    }
    vfs_inode_put(v->image);
    frame_release(v);
    return err;
}

static int minix_stat(const struct vfs_mount *m, uint64_t *fields) {
    struct mx_volume *v = frame_alloc();
    if (!v) return -ENOMEM;
    int err = read_super(v, m->loop_image);
    if (!err) {
        fields[0] = v->sb.magic;
        fields[1] = fields[9] = BLOCK;
        fields[2] = v->sb.zones - v->sb.first;
        fields[5] = v->sb.inodes;
        fields[8] = v->width - 2;
        for (unsigned i = 0; i < (unsigned)v->sb.imap + v->sb.zmap; i++) {
            err = get(v, (2 + i) * BLOCK, v->buf, BLOCK);
            if (err) break;
            for (unsigned j = 0; j < BLOCK * 8; j++)
                if (!(v->buf[j / 8] & (1U << (j & 7)))) fields[i < v->sb.imap ? 6 : 3]++;
        }
        fields[4] = fields[3];
    }
    frame_release(v);
    return err;
}

const struct loop_fs minix_fs = {
    .name = "minix", .load = minix_load, .sync = minix_sync, .stat = minix_stat
};
