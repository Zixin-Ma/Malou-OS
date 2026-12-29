/* tmpfs 文件支撑的 loop 卷共用的有界读写。同步时延迟发布修改过的页。 */
#include "kernel.h"
#include "vfs.h"

int loop_read(const struct loop_update *u, uint64_t pos, void *dst, size_t n) {
    if (pos > u->image->size || n > u->image->size - pos) return -EIO;
    if (!u->stage) return tmpfs_read(u->image, pos, dst, n) == (int)n ? 0 : -EIO;
    while (n) {
        size_t offset = pos & (HAL_PAGE_SIZE - 1);
        size_t len = HAL_PAGE_SIZE - offset;
        if (len > n) len = n;
        struct page *p = pagecache_lookup(u->stage, pos >> HAL_PAGE_SHIFT);
        if (p) {
            kmemcpy(dst, (uint8_t *)page_to_phys(p) + offset, len);
            page_put(p);
        } else if (tmpfs_read(u->image, pos, dst, len) != (int)len) return -EIO;
        pos += len;
        dst = (uint8_t *)dst + len;
        n -= len;
    }
    return 0;
}

int loop_write(struct loop_update *u, uint64_t pos, const void *src, size_t n) {
    if (pos > u->image->size || n > u->image->size - pos) return -ENOSPC;
    if (!u->stage) {
        u->stage = tmpfs_create_anon();
        if (!u->stage) return -ENOMEM;
        u->stage->size = u->image->size;
    }
    while (n) {
        uint64_t index = pos >> HAL_PAGE_SHIFT;
        size_t offset = pos & (HAL_PAGE_SIZE - 1);
        size_t len = HAL_PAGE_SIZE - offset;
        if (len > n) len = n;
        struct page *p = pagecache_lookup(u->stage, index);
        if (!p) {
            p = pagecache_get_or_read(u->stage, index, 1);
            if (!p) return -ENOSPC;
            /* 只复制首次写入的页，保留同页内未更新的块和引导信息。 */
            if (len != HAL_PAGE_SIZE)
                tmpfs_read(u->image, index << HAL_PAGE_SHIFT, page_to_phys(p), HAL_PAGE_SIZE);
        }
        kmemcpy((uint8_t *)page_to_phys(p) + offset, src, len);
        page_put(p);
        pos += len;
        src = (const uint8_t *)src + len;
        n -= len;
    }
    return 0;
}

int loop_finish(struct loop_update *u, int error) {
    if (u->stage) {
        if (!error) error = pagecache_commit_tmpfs(u->image, u->stage);
        vfs_inode_put(u->stage);
        u->stage = NULL;
    }
    return error;
}
