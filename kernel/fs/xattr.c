/* Extended attributes belong to the inode, not to a particular alias.
 * Mutations are serialized with VFS operations. Build the replacement
 * before publishing it so failure never destroys a previous value. */
#include "kernel.h"
#include "slab.h"
#include "vfs.h"

static struct slab_cache attr_slab;
static int initialized;

const char *vfs_xattr_prefix(unsigned index) {
    switch (index) {
    case 1: return "user.";
    case 4: return "trusted.";
    case 6: return "security.";
    default: return NULL;
    }
}

uint8_t *vfs_xattr_data(struct vfs_xattr *x, unsigned offset) {
    if (x->size <= VFS_XATTR_SMALL) return x->value + offset;
    return x->pages[offset >> HAL_PAGE_SHIFT] + (offset & (HAL_PAGE_SIZE - 1));
}

void vfs_xattr_free(struct vfs_xattr *x) {
    if (!x) return;
    if (x->size > VFS_XATTR_SMALL)
        for (unsigned i = 0; i * HAL_PAGE_SIZE < x->size; ++i)
            if (x->pages[i]) frame_release(x->pages[i]);
    slab_free(x);
}

void vfs_xattr_purge(struct vfs_inode *node) {
    while (node->xattrs) {
        struct vfs_xattr *x = node->xattrs;
        node->xattrs = x->next;
        vfs_xattr_free(x);
    }
}

struct vfs_xattr *vfs_xattr_alloc(unsigned index, const char *name, unsigned size) {
    const char *prefix = vfs_xattr_prefix(index);
    size_t len = kstrlen(name);
    if (!prefix || !len || kstrlen(prefix) + len > 255 || size > VFS_XATTR_MAX) return NULL;
    if (!initialized) {
        slab_init(&attr_slab, sizeof(struct vfs_xattr));
        initialized = 1;
    }
    struct vfs_xattr *x = slab_alloc(&attr_slab);
    if (!x) return NULL;
    x->index = index;
    x->len = len;
    kmemcpy(x->name, name, len + 1);
    x->size = size;
    if (size > VFS_XATTR_SMALL) {
        for (unsigned i = 0; i * HAL_PAGE_SIZE < size; ++i) {
            x->pages[i] = frame_alloc();
            if (!x->pages[i]) { vfs_xattr_free(x); return NULL; }
        }
    }
    return x;
}

/* This order is also the on-disk EXT2 order. */
static struct vfs_xattr **attr_slot(struct vfs_inode *node, unsigned index, const char *name) {
    size_t n = kstrlen(name);
    struct vfs_xattr **slot = &node->xattrs;
    while (*slot) {
        struct vfs_xattr *x = *slot;
        if (x->index > index || (x->index == index &&
            (x->len > n || (x->len == n && kmemcmp(x->name, name, n) >= 0)))) break;
        slot = &x->next;
    }
    return slot;
}

static int matches(struct vfs_xattr *x, unsigned index, const char *name) {
    return x && x->index == index && !kstrcmp(x->name, name);
}

struct vfs_xattr *vfs_xattr_get(struct vfs_inode *node, unsigned index, const char *name) {
    struct vfs_xattr *x = *attr_slot(node, index, name);
    return matches(x, index, name) ? x : NULL;
}

int vfs_xattr_remove(struct vfs_inode *node, unsigned index, const char *name) {
    struct vfs_xattr **slot = attr_slot(node, index, name);
    struct vfs_xattr *old = *slot;
    if (!matches(old, index, name)) return -ENODATA;
    *slot = old->next;
    vfs_xattr_free(old);
    return 0;
}

static unsigned disk_bytes(const struct vfs_xattr *x) {
    return 16 + ((x->len + 3U) & ~3U) + ((x->size + 3U) & ~3U);
}

/* Success transfers x to the inode. On failure the caller still owns x. */
int vfs_xattr_install(struct vfs_inode *node, struct vfs_xattr *x, unsigned flags) {
    struct vfs_xattr **slot = attr_slot(node, x->index, x->name);
    struct vfs_xattr *old = matches(*slot, x->index, x->name) ? *slot : NULL;
    if (old && (flags & 1U)) return -EEXIST;
    if (!old && (flags & 2U)) return -ENODATA;
    struct vfs_mount *m = node->mount_id ? vfs_mount_by_id(node->mount_id) : NULL;
    unsigned needed = 32 + 4 + disk_bytes(x);
    unsigned names = kstrlen(vfs_xattr_prefix(x->index)) + x->len + 1;
    for (struct vfs_xattr *a = node->xattrs; a; a = a->next) {
        if (a == old) continue;
        names += kstrlen(vfs_xattr_prefix(a->index)) + a->len + 1;
        if (names > VFS_XATTR_MAX) return -ENOSPC;
        needed += disk_bytes(a);
    }
    if (m && m->xattr_block_size && needed > m->xattr_block_size) return -ENOSPC;
    x->next = old ? old->next : *slot;
    *slot = x;
    vfs_xattr_free(old);
    return 0;
}
