/*
 * Linux EXT2 revision 1 loop 卷。通过内存目录树和统一页缓存提供文件访问。
 * 在未发布的树上检查目录、链接、块归属和计数，拒绝不能无损导入的格式。
 * 同步时先在稀疏的临时文件里重建布局，直到整卷成功才发布修改过的页。
 */
#include "kernel.h"
#include "vfs.h"

#define E2_ROOT 2U
#define E2_GROUPS 64U
#define E2_DEPTH 12U
#define E2_DIRECT 12U
#define E2_FILETYPE 2U
#define E2_SPARSE 1U
#define E2_EXT_ATTR 8U
#define E2_XATTR_MAGIC 0xea020000U

struct e2_super {
    uint32_t inodes, blocks, reserved, free_blocks, free_inodes, first, log_size, log_frag;
    uint32_t bpg, fpg, ipg, mtime, wtime;
    uint16_t mounts, max_mounts, magic, state, errors, minor;
    uint32_t checked, interval, os, rev;
    uint16_t uid, gid;
    uint32_t first_ino;
    uint16_t isize, group;
    uint32_t compat, incompat, ro_compat;
    uint8_t uuid[16];
};
struct e2_group {
    uint32_t blocks, inodes, table;
    uint16_t free_blocks, free_inodes, dirs, pad;
    uint32_t reserved[3];
};
struct e2_inode {
    uint16_t mode, uid;
    uint32_t size, atime, ctime, mtime, dtime;
    uint16_t gid, links;
    uint32_t sectors, flags, osd1, block[15], generation, acl, size_hi, faddr;
    uint32_t frag;
    uint16_t uid_hi, gid_hi;
    uint32_t reserved;
};
struct e2_entry { uint32_t ino; uint16_t len; uint8_t n, type; };
struct e2_xheader { uint32_t magic, refs, blocks, hash, reserved[4]; };
struct e2_xentry {
    uint8_t len, index;
    uint16_t offset;
    uint32_t block, size, hash;
    char name[];
};
_Static_assert(sizeof(struct e2_xheader) == 32, "EXT2 xattr header");
_Static_assert(sizeof(struct e2_xentry) == 16, "EXT2 xattr entry");
_Static_assert(sizeof(struct e2_super) == 120, "EXT2 superblock prefix");
_Static_assert(sizeof(struct e2_group) == 32, "EXT2 group");
_Static_assert(sizeof(struct e2_inode) == 128, "EXT2 inode");
_Static_assert(sizeof(struct e2_entry) == 8, "EXT2 directory header");

/* 只有非目录的多链接 inode 需要持有首个路径，按需分配。 */
struct e2_link {
    unsigned ino, left;
    struct vfs_inode *node;
    char path[256];
};
struct e2_links {
    struct e2_links *next;
    unsigned count;
    struct e2_link entries[14];
};
struct e2_cursor {
    struct e2_inode inode;
    uint32_t skip, data, last, end;
};
struct e2_vol {
    struct loop_update io;
    struct e2_super s;
    struct e2_group g[E2_GROUPS];
    unsigned bs, groups, desc, tables, next_group, next_ino, visited, used, resident;
    uint8_t *buf;
    struct e2_cursor *stack;
    struct e2_links *links;
    char path[256];
};
_Static_assert(sizeof(struct e2_vol) <= HAL_PAGE_SIZE, "EXT2 mount state");
_Static_assert(sizeof(struct e2_links) <= HAL_PAGE_SIZE, "EXT2 hard links");
_Static_assert((E2_DEPTH + 1) * sizeof(struct e2_cursor) <= HAL_PAGE_SIZE, "EXT2 cursors");

static int power_of(unsigned n, unsigned k) {
    while (n > 1 && n % k == 0) n /= k;
    return n == 1;
}

static int backup(struct e2_vol *v, unsigned i) {
    return i < 2 || !(v->s.ro_compat & E2_SPARSE) ||
           power_of(i, 3) || power_of(i, 5) || power_of(i, 7);
}

static unsigned group_start(struct e2_vol *v, unsigned i) {
    return v->s.first + i * v->s.bpg;
}

static unsigned group_size(struct e2_vol *v, unsigned i) {
    unsigned left = v->s.blocks - group_start(v, i);
    return left < v->s.bpg ? left : v->s.bpg;
}

static unsigned overhead(struct e2_vol *v, unsigned i) {
    return v->tables + 2 + (backup(v, i) ? 1 + v->desc : 0);
}

static uint64_t inode_pos(struct e2_vol *v, unsigned ino) {
    return (uint64_t)v->g[(ino - 1) / v->s.ipg].table * v->bs +
           (ino - 1) % v->s.ipg * v->s.isize;
}

static int read_super(struct e2_vol *v, struct vfs_inode *image) {
    struct e2_super *s = &v->s;
    v->io.image = image;
    if (loop_read(&v->io, 1024, s, sizeof(*s))) return -EIO;
    if (s->magic != 0xef53 || s->state != 1 || s->group || s->os || s->rev != 1 ||
        s->first_ino != 11 || (s->isize != 128 && s->isize != 256) || s->log_size > 2 ||
        s->log_frag != s->log_size || s->fpg != s->bpg ||
        s->first != !s->log_size || s->first >= s->blocks || s->reserved > s->blocks)
        return -EINVAL;
    /* 可读线性目录、稀疏超级块和 32 位文件大小。拒绝日志、extent 和保留 GDT。 */
    if ((s->compat & ~(0x20U | E2_EXT_ATTR)) || (s->incompat & ~E2_FILETYPE) ||
        (s->ro_compat & ~3U)) return -EOPNOTSUPP;
    v->bs = 1024U << s->log_size;
    if ((uint64_t)s->blocks * v->bs > image->size || !s->bpg || s->bpg > 8 * v->bs ||
        s->ipg < s->first_ino || s->ipg > 8 * v->bs || (s->ipg * s->isize) % v->bs)
        return -EINVAL;
    v->groups = 1 + (s->blocks - s->first - 1) / s->bpg;
    if (v->groups > E2_GROUPS || v->groups * s->ipg != s->inodes) return -EOPNOTSUPP;
    v->desc = (v->groups * sizeof(struct e2_group) + v->bs - 1) / v->bs;
    v->tables = s->ipg * s->isize / v->bs;
    if (loop_read(&v->io, (s->first + 1) * v->bs, v->g, v->groups * sizeof(*v->g))) return -EIO;
    unsigned free_b = 0, free_i = 0;
    for (unsigned i = 0; i < v->groups; i++) {
        struct e2_group *g = &v->g[i];
        unsigned meta = overhead(v, i);
        if (meta >= group_size(v, i) ||
            g->blocks != group_start(v, i) + meta - 2 - v->tables ||
            g->inodes != g->blocks + 1 || g->table != g->inodes + 1 ||
            g->free_blocks > group_size(v, i) - meta || g->free_inodes > s->ipg)
            return -EINVAL;
        free_b += g->free_blocks;
        free_i += g->free_inodes;
        v->used += meta;
    }
    if (free_b != s->free_blocks || free_i != s->free_inodes) return -EINVAL;
    return 0;
}

static int workspace(struct e2_vol *v) {
    v->buf = frame_alloc();
    v->stack = frame_alloc();
    return v->buf && v->stack ? 0 : -ENOMEM;
}

static void release(struct e2_vol *v) {
    while (v->links) {
        struct e2_links *l = v->links;
        v->links = l->next;
        frame_release(l);
    }
    if (v->buf) frame_release(v->buf);
    if (v->stack) frame_release(v->stack);
    frame_release(v);
}

static struct e2_link *link_entry(struct e2_vol *v, unsigned ino, struct vfs_inode *node) {
    for (struct e2_links *l = v->links; l; l = l->next)
        for (unsigned i = 0; i < l->count; i++) {
            struct e2_link *p = &l->entries[i];
            if (node ? p->node == node : p->ino == ino) return p;
        }
    if (!v->links || v->links->count == 14) {
        struct e2_links *l = frame_alloc();
        if (!l) return NULL;
        l->next = v->links;
        v->links = l;
    }
    return &v->links->entries[v->links->count++];
}

/* 仅在挂载的临时副本中逐项清除分配位，拒绝重复引用和未分配的块。 */
static int claim(struct e2_vol *v, unsigned bitmap, unsigned bit) {
    uint64_t pos = (uint64_t)bitmap * v->bs + bit / 8;
    uint8_t b, mask = 1U << (bit % 8);
    if (loop_read(&v->io, pos, &b, 1) || !(b & mask)) return -EINVAL;
    b &= ~mask;
    return loop_write(&v->io, pos, &b, 1);
}

static int claim_block(struct e2_vol *v, unsigned block) {
    if (block < v->s.first || block >= v->s.blocks) return -EINVAL;
    unsigned i = (block - v->s.first) / v->s.bpg;
    unsigned bit = block - group_start(v, i);
    if (bit < overhead(v, i)) return -EINVAL;
    v->used++;
    return claim(v, v->g[i].blocks, bit);
}

/* 所有分配均在各块组元数据之后连续进行，最终据计数生成位图。 */
static int alloc_block(struct e2_vol *v, struct e2_inode *in, uint32_t *out) {
    while (v->next_group < v->groups && !v->g[v->next_group].free_blocks) v->next_group++;
    if (v->next_group == v->groups) return -ENOSPC;
    unsigned i = v->next_group;
    *out = group_start(v, i) + group_size(v, i) - v->g[i].free_blocks--;
    v->s.free_blocks--;
    in->sectors += v->bs / 512;
    return 0;
}

/* Direct and up to three levels of indirect blocks. On load we visit
 * logical blocks in order and check a pointer block only on first entry.
 * On save, a sparse file's resident pages can arrive in any order. Only
 * instantiate those branches which lead to an actual data block. */
static int next_block(struct e2_vol *v, struct e2_cursor *c, unsigned idx, int save) {
    struct e2_inode *in = &c->inode;
    unsigned per = v->bs / sizeof(uint32_t);
    unsigned slot = idx, level = 0, n = 0, span = 1;
    if (idx >= E2_DIRECT) {
        n = idx - E2_DIRECT;
        level = 1;
        span = per;
        while (n >= span) {
            if (level == 3) return -EFBIG;
            n -= span;
            level++;
            span *= per;
        }
        slot = E2_DIRECT + level - 1;
    }
    uint32_t block = in->block[slot];
    uint64_t pos = 0;
    c->data = 0;
    c->skip = 1;
    for (; level; level--) {
        if (!save) {
            if (!block) {
                c->skip = span - n;
                return 0;
            }
            if (!n) {
                int err = claim_block(v, block);
                if (err) return err;
            }
        } else if (!block) {
            int err = alloc_block(v, in, &block);
            if (err) return err;
            kmemset(v->buf, 0, v->bs);
            err = loop_write(&v->io, (uint64_t)block * v->bs, v->buf, v->bs);
            if (err) return err;
            if (!pos) in->block[slot] = block;
            else if ((err = loop_write(&v->io, pos, &block, 4))) return err;
        }
        span /= per;
        pos = (uint64_t)block * v->bs + (n / span) * 4;
        n %= span;
        if (loop_read(&v->io, pos, &block, 4)) return -EIO;
    }
    if (!save) {
        c->data = block;
        return block ? claim_block(v, block) : 0;
    }
    if (block) return -EINVAL;
    int err = alloc_block(v, in, &c->data);
    if (err) return err;
    if (!pos) in->block[slot] = c->data;
    else if ((err = loop_write(&v->io, pos, &c->data, 4))) return err;
    return 0;
}

/* A single, private external block. Names grow from the front, values
 * from the back, but value order is independent of the name order.
 * The mount is still private, so failed imports discard the whole tree. */
static int load_attrs(struct e2_vol *v, struct e2_inode *in, struct vfs_inode *node) {
    if (!in->acl) return 0;
    if (!(v->s.compat & E2_EXT_ATTR) || in->sectors < v->bs / 512) return -EINVAL;
    int err = claim_block(v, in->acl);
    if (err) return err;
    if (loop_read(&v->io, (uint64_t)in->acl * v->bs, v->buf, v->bs)) return -EIO;
    const struct e2_xheader *h = (const void *)v->buf;
    if (h->magic != E2_XATTR_MAGIC || !h->refs) return -EINVAL;
    if (h->refs != 1 || h->blocks != 1) return -EOPNOTSUPP;
    for (unsigned i = 0; i < 4; i++) if (h->reserved[i]) return -EOPNOTSUPP;
    unsigned end = v->bs, pos = sizeof(*h);
    uint8_t occupied[HAL_PAGE_SIZE / 32] = {0};
    while (pos + 4 <= end) {
        const struct e2_xentry *e = (const void *)(v->buf + pos);
        uint32_t tag;
        kmemcpy(&tag, e, sizeof(tag));
        if (!tag) return 0;
        if (pos + sizeof(*e) > end) return -EINVAL;
        const char *prefix = vfs_xattr_prefix(e->index);
        if (e->block || !prefix) return -EOPNOTSUPP;
        pos += sizeof(*e) + ((e->len + 3U) & ~3U);
        if (e->offset > v->bs || e->size > v->bs - e->offset || (e->offset & 3)) return -EINVAL;
        if (e->size && e->offset < end) end = e->offset;
        if (pos + 4 > end || !e->len || kstrlen(prefix) + e->len > 255) return -EINVAL;
        for (unsigned offset = e->offset; offset < e->offset + e->size; offset += 4) {
            uint8_t bit = 1U << ((offset / 4) & 7);
            if (occupied[offset / 32] & bit) return -EINVAL;
            occupied[offset / 32] |= bit;
        }
        char name[256];
        kmemcpy(name, e->name, e->len);
        name[e->len] = 0;
        if (kstrlen(name) != e->len) return -EINVAL;
        if (e->index == 6 && !kstrcmp(name, "capability")) return -EOPNOTSUPP;
        struct vfs_xattr *x = vfs_xattr_alloc(e->index, name, e->size);
        if (!x) return -ENOMEM;
        if (e->size) kmemcpy(vfs_xattr_data(x, 0), v->buf + e->offset, e->size);
        err = vfs_xattr_install(node, x, 1U);
        if (err) { vfs_xattr_free(x); return err; }
    }
    return -EINVAL;
}

static uint32_t fold_word(uint32_t hash, uint32_t word) {
    return ((hash << 16) | (hash >> 16)) ^ word;
}

static int save_attrs(struct e2_vol *v, struct e2_inode *in, struct vfs_inode *node) {
    if (!node->xattrs) return 0;
    int err = alloc_block(v, in, &in->acl);
    if (err) return err;
    v->s.compat |= E2_EXT_ATTR;
    kmemset(v->buf, 0, v->bs);
    struct e2_xheader *h = (void *)v->buf;
    h->magic = E2_XATTR_MAGIC;
    h->refs = h->blocks = 1;
    unsigned pos = sizeof(*h), end = v->bs;
    int hashable = 1;
    for (struct vfs_xattr *x = node->xattrs; x; x = x->next) {
        unsigned size = (x->size + 3) & ~3U;
        unsigned n = sizeof(struct e2_xentry) + ((x->len + 3U) & ~3U);
        if (pos + n + 4 + size > end) return -ENOSPC;
        struct e2_xentry *e = (void *)(v->buf + pos);
        end -= size;
        e->len = x->len;
        e->index = x->index;
        e->offset = size ? end : 0;
        e->size = x->size;
        kmemcpy(e->name, x->name, x->len);
        if (size) kmemcpy(v->buf + end, vfs_xattr_data(x, 0), x->size);
        uint32_t hash = 0;
        for (unsigned i = 0; i < x->len; i++)
            hash = ((hash << 5) | (hash >> 27)) ^ (uint8_t)x->name[i];
        for (unsigned i = 0; i < size; i += 4) {
            uint32_t word;
            kmemcpy(&word, v->buf + end + i, 4);
            hash = fold_word(hash, word);
        }
        e->hash = hash;
        if (!hash) hashable = 0;
        h->hash = fold_word(h->hash, hash);
        pos += n;
    }
    if (!hashable) h->hash = 0;
    return loop_write(&v->io, (uint64_t)in->acl * v->bs, v->buf, v->bs);
}

static unsigned dtype(uint16_t mode) {
    static const uint8_t types[] = {0, 5, 3, 0, 2, 0, 4, 0, 1, 0, 7, 0, 6, 0, 0, 0};
    return types[mode >> 12];
}

static int load_entry(struct e2_vol *v, struct vfs_mount *m, unsigned ino,
                      unsigned parent, unsigned len, unsigned depth);

static int load_dir(struct e2_vol *v, struct vfs_mount *m, unsigned ino,
                    unsigned parent, unsigned len, unsigned depth) {
    struct e2_cursor *c = v->stack + depth;
    if (!c->inode.size || c->inode.size % v->bs) return -EINVAL;
    unsigned dots = 0;
    for (unsigned i = 0; i < c->inode.size / v->bs; i++) {
        int err = next_block(v, c, i, 0);
        if (err || !c->data) return err ? err : -EINVAL;
        for (unsigned off = 0; off < v->bs; ) {
            struct e2_entry d;
            uint64_t pos = (uint64_t)c->data * v->bs + off;
            if (off + sizeof(d) > v->bs || loop_read(&v->io, pos, &d, sizeof(d))) return -EIO;
            if (d.len < sizeof(d) + d.n || (d.len & 3) || d.len > v->bs - off) return -EINVAL;
            off += d.len;
            if (!d.ino) continue;
            if (!d.n || d.n >= VFS_NAME_MAX || len + 1 + d.n >= sizeof(v->path))
                return -ENAMETOOLONG;
            char *name = v->path + len + 1;
            if (loop_read(&v->io, pos + sizeof(d), name, d.n)) return -EIO;
            for (unsigned n = 0; n < d.n; n++) if (!name[n] || name[n] == '/') return -EINVAL;
            name[d.n] = 0;
            if (!kstrcmp(name, ".") || !kstrcmp(name, "..")) {
                if ((dots & d.n) || d.ino != (d.n == 1 ? ino : parent)) return -EINVAL;
                dots |= d.n;
                continue;
            }
            v->path[len] = '/';
            err = load_entry(v, m, d.ino, ino, len + 1 + d.n, depth + 1);
            v->path[len] = 0;
            if (err) return err;
        }
    }
    return dots == 3 ? 0 : -EINVAL;
}

static int load_file(struct e2_vol *v, struct e2_cursor *c, struct vfs_inode *node) {
    struct e2_inode *in = &c->inode;
    unsigned type = dtype(in->mode);
    if (type == 3 || type == 4) {
        node->rdev = in->block[0] ? in->block[0] : in->block[1];
        return 0;
    }
    unsigned attr_sectors = in->acl ? v->bs / 512 : 0;
    if (type == 7 && in->sectors == attr_sectors) {
        if (in->size >= sizeof(in->block)) return -EINVAL;
        return tmpfs_write(node, 0, in->block, in->size) == (int)in->size ? 0 : -ENOSPC;
    }
    if (type != 1 && type != 7) return in->size || in->sectors != attr_sectors ? -EINVAL : 0;
    for (uint64_t pos = 0; pos < in->size; pos += v->bs) {
        int err = next_block(v, c, pos / v->bs, 0);
        if (err) return err;
        if (!c->data) {
            pos += (uint64_t)(c->skip - 1) * v->bs;
            continue;
        }
        unsigned n = in->size - pos < v->bs ? in->size - pos : v->bs;
        if (loop_read(&v->io, (uint64_t)c->data * v->bs, v->buf, n)) return -EIO;
        if (tmpfs_write(node, pos, v->buf, n) != (int)n) return -ENOSPC;
    }
    node->size = in->size;
    return 0;
}

static int load_entry(struct e2_vol *v, struct vfs_mount *m, unsigned ino,
                      unsigned parent, unsigned len, unsigned depth) {
    if (depth > E2_DEPTH || ino > v->s.inodes || (depth && ino < v->s.first_ino))
        return -EINVAL;
    struct e2_cursor *c = v->stack + depth;
    struct e2_inode *in = &c->inode;
    if (loop_read(&v->io, inode_pos(v, ino), v->buf, v->s.isize)) return -EIO;
    /* Larger inodes are accepted only with no unrecognized extensions. */
    for (unsigned i = sizeof(*in); i < v->s.isize; ++i)
        if (v->buf[i]) return -EOPNOTSUPP;
    kmemcpy(in, v->buf, sizeof(*in));
    unsigned type = dtype(in->mode);
    if (!type || (!depth && type != 2) || !in->links || (in->flags & ~VFS_INODE_FLAGS) ||
        in->dtime || in->size_hi || in->faddr || in->frag) return -EOPNOTSUPP;
    if (type != 2 && in->links > 1) {
        struct e2_link *p = link_entry(v, ino, NULL);
        if (!p) return -ENOMEM;
        if (p->ino) {
            if (!p->left) return -EINVAL;
            p->left--;
            return tmpfs_link(m, p->path, v->path);
        }
        p->ino = ino;
        p->left = in->links - 1;
        kmemcpy(p->path, v->path, len + 1);
    }
    unsigned i = (ino - 1) / v->s.ipg;
    int err = claim(v, v->g[i].inodes, (ino - 1) % v->s.ipg);
    if (err) return err;
    v->visited++;
    struct vfs_inode *node = m->root_inode;
    if (depth && (err = tmpfs_mknod(m, v->path, in->mode, &node))) return err;
    node->mode = in->mode;
    node->uid = in->uid | ((uint32_t)in->uid_hi << 16);
    node->gid = in->gid | ((uint32_t)in->gid_hi << 16);
    if (type == 2) {
        err = load_dir(v, m, ino, parent, len, depth);
        if (!err && node->nlink != in->links) err = -EINVAL;
    } else err = load_file(v, c, node);
    v->resident += node->blocks / (HAL_PAGE_SIZE / 512);
    if (!err) err = load_attrs(v, in, node);
    node->inode_flags = in->flags;
    node->atime = in->atime;
    node->mtime = in->mtime;
    node->ctime = in->ctime;
    node->atime_nsec = node->mtime_nsec = node->ctime_nsec = 0;
    return err;
}

static int ext2_load(struct vfs_mount *m, struct vfs_inode *image) {
    struct e2_vol *v = frame_alloc();
    if (!v) return -ENOMEM;
    int err = read_super(v, image);
    unsigned metadata = v->used;
    if (!err) err = workspace(v);
    if (!err) err = load_entry(v, m, E2_ROOT, E2_ROOT, 0, 0);
    if (!err && (v->used + v->s.first + v->s.free_blocks != v->s.blocks ||
        v->visited + v->s.first_ino - 2 + v->s.free_inodes != v->s.inodes)) err = -EINVAL;
    for (struct e2_links *l = v->links; l && !err; l = l->next)
        for (unsigned i = 0; i < l->count; i++) if (l->entries[i].left) err = -EINVAL;
    if (!err) {
        m->xattr_block_size = v->bs;
        /* Keep space for both copies needed by an atomic flush: the private
         * stage and the loop file. The third copy is the resident VFS data.
         * Backing blocks, not the host RAM size, also bound a small volume.
         * Reserve indirect blocks for dense files. Sparse/metadata-heavy
         * layouts can still hit ENOSPC in the staged allocator at sync. */
        uint64_t per = v->bs / sizeof(uint32_t);
        uint64_t indirect = 0;
        for (uint64_t n = v->s.free_blocks; n > 1; ) {
            n = (n + per - 1) / per;
            indirect += n;
        }
        uint64_t free = v->s.free_blocks;
        free = free > indirect ? free - indirect : 0;
        uint64_t disk = v->resident + free * v->bs / HAL_PAGE_SIZE;
        uint64_t overhead = ((uint64_t)metadata * v->bs + HAL_PAGE_SIZE - 1) / HAL_PAGE_SIZE;
        uint64_t ram = vm_free_pages() + v->resident;
        ram = ram > 2 * overhead ? (ram - 2 * overhead) / 3 : 0;
        m->resident_pages = v->resident;
        m->page_limit = ram < disk ? ram : disk;
    }
    /* claim 只使用私有分配位图，载入卷不写原始文件。 */
    if (v->io.stage) vfs_inode_put(v->io.stage);
    release(v);
    return err;
}

static int add_name(struct e2_vol *v, struct e2_cursor *c, const char *name,
                    unsigned ino, unsigned type) {
    unsigned n = kstrlen(name);
    unsigned size = (sizeof(struct e2_entry) + n + 3) & ~3U;
    int err;
    if (!c->data || c->end + size > v->bs) {
        err = next_block(v, c, c->inode.size / v->bs, 1);
        if (err) return err;
        c->inode.size += v->bs;
        c->end = 0;
        kmemset(v->buf, 0, v->bs);
        err = loop_write(&v->io, (uint64_t)c->data * v->bs, v->buf, v->bs);
        if (err) return err;
    }
    uint64_t pos = (uint64_t)c->data * v->bs;
    if (c->end) {
        uint16_t prev_len = c->end - c->last;
        err = loop_write(&v->io, pos + c->last + 4, &prev_len, 2);
        if (err) return err;
    }
    struct e2_entry d = {ino, v->bs - c->end, n, v->s.incompat & E2_FILETYPE ? type : 0};
    err = loop_write(&v->io, pos + c->end, &d, sizeof(d));
    if (!err) err = loop_write(&v->io, pos + c->end + sizeof(d), name, n);
    c->last = c->end;
    c->end += size;
    return err;
}

static int save_file(struct e2_vol *v, struct e2_cursor *c, struct vfs_inode *node) {
    struct e2_inode *in = &c->inode;
    unsigned type = dtype(node->mode);
    if (type == 3 || type == 4) {
        if (node->rdev > UINT32_MAX) return -EOVERFLOW;
        in->block[node->rdev > 65535] = node->rdev;
        return 0;
    }
    if (type != 1 && type != 7) return node->size ? -EOPNOTSUPP : 0;
    if (node->size > UINT32_MAX) return -EFBIG;
    in->size = node->size;
    if (type == 7 && node->size < sizeof(in->block))
        return tmpfs_read(node, 0, in->block, in->size) == (int)in->size ? 0 : -EIO;
    /* A missing page is a hole. The cache owns each resident page during
     * this serialized traversal. Never materialize a hole merely for sync. */
    struct page *p;
    list_for_each_entry(p, &node->tmpfs_pages, lru) {
        uint64_t base = p->index << HAL_PAGE_SHIFT;
        if (base >= node->size) continue;
        if (p->flags & PG_UNWRITTEN) return -EIO;
        const uint8_t *src = page_to_phys(p);
        for (unsigned off = 0; off < HAL_PAGE_SIZE && base + off < node->size; off += v->bs) {
            uint64_t pos = base + off;
            unsigned n = node->size - pos < v->bs ? node->size - pos : v->bs;
            int err = next_block(v, c, pos / v->bs, 1);
            if (err) return err;
            const void *data = src + off;
            if (n < v->bs) {
                kmemcpy(v->buf, data, n);
                kmemset(v->buf + n, 0, v->bs - n);
                data = v->buf;
            }
            err = loop_write(&v->io, (uint64_t)c->data * v->bs, data, v->bs);
            if (err) return err;
        }
    }
    return 0;
}

static int save_entry(struct e2_vol *v, struct vfs_inode *node, unsigned parent,
                      unsigned depth, unsigned *id) {
    if (depth > E2_DEPTH) return -ENAMETOOLONG;
    unsigned type = dtype(node->mode);
    if (!type) return -EOPNOTSUPP;
    if (!node->nlink || node->nlink > 65535) return -EOVERFLOW;
    if (type != 2 && node->nlink > 1) {
        struct e2_link *p = link_entry(v, 0, node);
        if (!p) return -ENOMEM;
        if (p->node) {
            if (!p->left) return -EINVAL;
            p->left--;
            *id = p->ino;
            return 0;
        }
        p->node = node;
        p->ino = v->next_ino;
        p->left = node->nlink - 1;
    }
    unsigned ino = depth ? v->next_ino++ : E2_ROOT;
    if (ino > v->s.inodes) return -ENOSPC;
    *id = ino;
    struct e2_group *g = &v->g[(ino - 1) / v->s.ipg];
    if (depth) {
        g->free_inodes--;
        v->s.free_inodes--;
    }
    struct e2_cursor *c = v->stack + depth;
    kmemset(c, 0, sizeof(*c));
    struct e2_inode *in = &c->inode;
    in->mode = node->mode;
    in->flags = node->inode_flags;
    in->links = node->nlink;
    in->uid = node->uid;
    in->uid_hi = node->uid >> 16;
    in->gid = node->gid;
    in->gid_hi = node->gid >> 16;
    in->atime = node->atime;
    in->ctime = node->ctime;
    in->mtime = node->mtime;
    int err;
    if (type == 2) {
        g->dirs++;
        err = add_name(v, c, ".", ino, 2);
        if (!err) err = add_name(v, c, "..", parent, 2);
        if (err) return err;
        struct vfs_dentry *d;
        list_for_each_entry(d, &node->children, sibling_node) {
            unsigned child;
            err = save_entry(v, d->inode, ino, depth + 1, &child);
            if (!err) err = add_name(v, c, d->name, child, dtype(d->inode->mode));
            if (err) return err;
        }
    } else {
        err = save_file(v, c, node);
        if (err) return err;
    }
    err = save_attrs(v, in, node);
    if (err) return err;
    kmemcpy(v->buf, in, sizeof(*in));
    if (v->s.isize > sizeof(*in)) kmemset(v->buf + sizeof(*in), 0, v->s.isize - sizeof(*in));
    return loop_write(&v->io, inode_pos(v, ino), v->buf, v->s.isize);
}

static int reset_groups(struct e2_vol *v) {
    v->s.free_blocks = 0;
    v->s.free_inodes = v->s.inodes - (v->s.first_ino - 1);
    v->next_ino = v->s.first_ino;
    for (unsigned i = 0; i < v->groups; i++) {
        struct e2_group *g = &v->g[i];
        /* 删除的旧 inode 不能留下带链接数的有效模式。保留 EXT2 保留区。 */
        if (g->free_inodes < v->s.ipg) {
            uint8_t empty[256] = {0};
            if (loop_read(&v->io, (uint64_t)g->inodes * v->bs, v->buf, v->bs)) return -EIO;
            for (unsigned bit = i ? 0 : v->s.first_ino - 1; bit < v->s.ipg; bit++) {
                if (!(v->buf[bit / 8] & (1U << (bit % 8)))) continue;
                int err = loop_write(&v->io, inode_pos(v, i * v->s.ipg + bit + 1), empty, v->s.isize);
                if (err) return err;
            }
        }
        g->dirs = 0;
        g->free_inodes = v->s.ipg - (i ? 0 : v->s.first_ino - 1);
        g->free_blocks = group_size(v, i) - overhead(v, i);
        v->s.free_blocks += g->free_blocks;
    }
    return 0;
}

static int write_bitmap(struct e2_vol *v, unsigned block, unsigned used, unsigned total) {
    kmemset(v->buf, 0xff, v->bs);
    unsigned first = (used + 7) / 8, end = total / 8;
    if (first < end) kmemset(v->buf + first, 0, end - first);
    for (unsigned i = used; i < first * 8 && i < total; i++)
        v->buf[i / 8] &= ~(1U << (i % 8));
    for (unsigned i = end * 8; i < total; i++)
        if (i >= used) v->buf[i / 8] &= ~(1U << (i % 8));
    return loop_write(&v->io, (uint64_t)block * v->bs, v->buf, v->bs);
}

static int save_groups(struct e2_vol *v) {
    v->s.wtime = realtime_nanoseconds() / 1000000000UL;
    for (unsigned i = 0; i < v->groups; i++) {
        struct e2_group *g = &v->g[i];
        unsigned size = group_size(v, i);
        int err = write_bitmap(v, g->blocks, size - g->free_blocks, size);
        if (!err) err = write_bitmap(v, g->inodes, v->s.ipg - g->free_inodes, v->s.ipg);
        if (err) return err;
        if (!backup(v, i)) continue;
        uint64_t pos = (uint64_t)group_start(v, i) * v->bs;
        v->s.group = i;
        err = loop_write(&v->io, i ? pos : 1024, &v->s, sizeof(v->s));
        if (!err) err = loop_write(&v->io, pos + v->bs, v->g, v->groups * sizeof(*v->g));
        if (err) return err;
    }
    return 0;
}

static int ext2_sync(struct vfs_mount *m) {
    struct e2_vol *v = frame_alloc();
    if (!v) return -ENOMEM;
    unsigned root;
    int err = read_super(v, m->loop_image);
    if (!err) err = workspace(v);
    if (!err) err = reset_groups(v);
    if (!err) err = save_entry(v, m->root_inode, E2_ROOT, 0, &root);
    for (struct e2_links *l = v->links; l && !err; l = l->next)
        for (unsigned i = 0; i < l->count; i++) if (l->entries[i].left) err = -EINVAL;
    if (!err) err = save_groups(v);
    err = loop_finish(&v->io, err);
    release(v);
    return err;
}

static int ext2_stat(const struct vfs_mount *m, uint64_t *fields) {
    struct e2_vol *v = frame_alloc();
    if (!v) return -ENOMEM;
    int err = read_super(v, m->loop_image);
    if (!err) {
        fields[0] = v->s.magic;
        fields[1] = fields[9] = v->bs;
        fields[2] = v->s.blocks - v->used - v->s.first;
        fields[3] = v->s.free_blocks;
        fields[4] = v->s.free_blocks > v->s.reserved ? v->s.free_blocks - v->s.reserved : 0;
        fields[5] = v->s.inodes;
        fields[6] = v->s.free_inodes;
        for (unsigned i = 0; i < 16; i++) fields[7] ^= (uint64_t)v->s.uuid[i] << (8 * (i % 8));
        fields[8] = m->name_max;
    }
    release(v);
    return err;
}

const struct loop_fs ext2_fs = {
    .name = "ext2", .load = ext2_load, .sync = ext2_sync, .stat = ext2_stat
};
