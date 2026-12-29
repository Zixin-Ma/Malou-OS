/* Host unit test for kernel/proc/elf.c. Only the surrounding MM, HAL and I/O
 * are doubles. They count loader operations, not disk traffic or elapsed time. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "vfs.h"

#define P HAL_PAGE_SIZE
#define CHECK(e) do { if (!(e)) { fprintf(stderr, "line %d: %s\n", __LINE__, #e); exit(1); } } while (0)

static struct vfs_inode node;
static struct page cached;
static struct mm spaces[2];
static _Alignas(4096) unsigned char cache[P], private_pages[2][P];
static unsigned char *mapped[2];
static unsigned allocs, reads, lookups, protections;
static int deny_cache;
static unsigned instance(const struct mm *m) {
    CHECK(m == &spaces[0] || m == &spaces[1]);
    return m == &spaces[1];
}
/* These eight fixtures exercise eager loading only. The current loader also
 * links an entry-fault path. Never emulate a successful fault in this test. */
int mm_fault(struct mm *mm, uint64_t address, uint64_t access) {
    (void)mm;
    fprintf(stderr, "unexpected mm_fault: address=%llu access=%llu\n",
            (unsigned long long)address, (unsigned long long)access);
    exit(EXIT_FAILURE);
}
void *mm_lookup_user(const struct mm *m, uint64_t va) {
    CHECK(va >= P && va < 2*P);
    unsigned char *base = mapped[instance(m)];
    return base ? base + (va-P) : NULL;
}
int mm_map_user(struct mm *m, uint64_t va, void *frame, uint64_t flags) {
    CHECK(va == P && !mapped[instance(m)]);
    CHECK(frame != cache || !(flags & MM_WRITE));
    mapped[instance(m)] = frame;
    return 0;
}
int mm_add_vma(struct mm *m, uint64_t a, uint64_t b, uint64_t prot,
               unsigned kind, const struct ext4_file *file, uint64_t off) {
    (void)m; (void)prot; (void)kind; (void)file; (void)off;
    CHECK(a == P && b == 2*P);
    return 0;
}
struct page *pagecache_get_or_read(struct vfs_inode *v, uint64_t index, int no_read) {
    CHECK(v == &node && index == 0 && !no_read);
    lookups++;
    return deny_cache ? NULL : &cached;
}
struct page *phys_to_page(const void *p) { return p == cache ? &cached : NULL; }
void *page_to_phys(const struct page *p) { CHECK(p == &cached); return cache; }
void page_put(struct page *p) { (void)p; CHECK(0); }
void *frame_alloc(void) {
    CHECK(allocs < 2);
    return memset(private_pages[allocs++], 0, P);
}
void frame_release(void *p) { (void)p; CHECK(0); }
int vfs_ext4_read(struct vfs_inode *v, uint64_t off, void *dst, size_t n) {
    CHECK(v == &node && off + n <= node.size);
    reads += n;
    memset(dst, 0x5a, n);
    return (int)n;
}
int tmpfs_read(struct vfs_inode *v, uint64_t off, void *dst, size_t n) {
    return vfs_ext4_read(v, off, dst, n);
}
int ext4_read_file(const struct ext4_file *f, uint64_t off, void *dst, size_t n) {
    (void)f; (void)off; (void)dst; (void)n;
    CHECK(0);
    return -1;
}
int hal_pt_protect(struct hal_page_table *pt, uint64_t va, uint64_t prot) {
    CHECK(va == P && (prot & HAL_PTE_U));
    CHECK(pt == &spaces[0].pt || pt == &spaces[1].pt);
    if (mapped[pt == &spaces[1].pt] == cache) CHECK(!(prot & MM_WRITE));
    protections++;
    return 0;
}
void hal_icache_sync(void) {}
void log_text(const char *msg) { fputs(msg, stderr); }
void log_hex(uint64_t x) { fprintf(stderr, "%lx", (unsigned long)x); }

static void trial(const char *name, unsigned flags, size_t bytes, size_t offset,
                  int overlap, int tmpfs, int fallback, int shared) {
    allocs = reads = lookups = protections = 0;
    mapped[0] = mapped[1] = NULL;
    node.fs_type = tmpfs ? VFS_FS_TMPFS : VFS_FS_EXT4;
    node.size = 2 * P;
    cached.mapping = &node;
    deny_cache = fallback;
    memset(cache, 0x5a, sizeof(cache));
    struct elf_image image = {.vnode=&node, .entry=P, .segment_count=1};
    image.segments[0] = (struct elf_segment){offset, P, bytes, P, P, flags};
    if (overlap) {
        image.segment_count++;
        image.segments[1] = (struct elf_segment){P/2, P + P/2, 0, P/2, P, 6};
    }
    for (int i=0; i<2; ++i) {
        uint64_t entry = 0;
        CHECK(elf_map_image(&spaces[i], &image, 0, &entry) == 0);
        CHECK(entry == P && mapped[i] && mapped[i][0] == 0x5a);
        CHECK(mapped[i][bytes-1] == 0x5a);
        if (bytes < P) CHECK(mapped[i][bytes] == 0 && mapped[i][P-1] == 0);
    }
    CHECK((mapped[0] == mapped[1]) == shared);
    CHECK(protections == 2 && allocs == (shared ? 0u : 2u));
    CHECK(reads == (shared ? 0u : 2*bytes));
    CHECK(lookups == (shared || fallback ? 2u : 0u));
    printf("%s,%u,%u,%u,%d\n", name, lookups, allocs, reads, shared);
}
int main(void) {
    puts("case,cache_calls,private_frames,loader_read_bytes,same_frame");
    trial("ext4_rx",  5, P,   0, 0, 0, 0, 1);
    trial("ext4_r",   4, P,   0, 0, 0, 0, 1);
    trial("offset",   5, P,   1, 0, 0, 0, 0);
    trial("tail",     5, P/2, 0, 0, 0, 0, 0);
    trial("writable", 6, P,   0, 0, 0, 0, 0);
    trial("overlap",  5, P,   0, 1, 0, 0, 0);
    trial("tmpfs",    5, P,   0, 0, 1, 0, 0);
    trial("fallback", 5, P,   0, 0, 0, 1, 0);
    return 0;
}
