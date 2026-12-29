/*
 * EXT4 文件系统驱动（支持无分区表 raw 镜像的 4KiB 块、256B inode、64B 块组描述符与 Extent 树）
 * 提供：路径解析、目录遍历（含 . 和 ..）、普通文件读写/创建/截断/删除/重命名、
 * 以及开放引用计数与延迟删除（unlinked_inodes）语义。
 * 全局块缓存和 inode 工作缓冲没有内部锁；调用者须串行化 EXT4 操作。
 */
#include "kernel.h"

static uint8_t block[4096] __attribute__((aligned(16)));
static uint8_t allocation_bitmap[4096] __attribute__((aligned(8))), write_data_block[4096];
static uint8_t superblock[1024];
static uint32_t crc32c_table[256];
static uint32_t cached_fs_crc;
static int super_dirty;
static uint32_t block_size, inode_size, inodes_per_group, blocks_per_group, desc_size;
static uint64_t blocks_count;
static uint32_t inodes_count;
static int writable;                        /* 镜像特性校验通过后才允许写入 */
static uint32_t root_musl, root_glibc;
static unsigned script_count, elf_count;
static int catalog_overflow;
static uint32_t unlinked_inodes[2048];      /* 待释放的孤儿 inode 队列（维持打开句柄可用） */
static unsigned unlinked_count;

/**
 * struct inode - 从磁盘 inode 解码出的文件元数据与 extent 根。
 * @mode: 文件类型与权限位掩码，取值遵循 EXT4 inode 编码。
 * @size: 文件逻辑长度，单位为字节。
 * @flags: EXT4 inode 特性位掩码。
 * @nlink: 指向 inode 的目录项引用数。
 * @blocks: 已分配空间，单位为 512 字节扇区。
 * @generation: inode 世代号，用于元数据校验和。
 * @atime: 最近访问时间，单位为 Unix 秒。
 * @mtime: 最近修改时间，单位为 Unix 秒。
 * @ctime: 最近状态变更时间，单位为 Unix 秒。
 * @dtime: inode 最终释放时间，单位为 Unix 秒。
 * @extent: 60 字节 extent 根的磁盘编码；随本结构的调用栈生命周期有效。
 *
 * 调用者必须在修改磁盘副本时串行化 inode 与块缓存访问。
 */
struct inode {
    uint16_t mode;
    uint64_t size;
    uint32_t flags, nlink, blocks, generation, dtime;
    uint64_t atime, mtime, ctime;
    uint8_t extent[60];
};

/**
 * struct entry - 扫描测试盘时保留的脚本目录索引。
 * @ino: 发现时的 inode 编号；0 不是有效目录项。
 * @name: NUL 结尾的脚本文件名，容量为 96 字节。
 * @directory: NUL 结尾的目录前缀，容量为 16 字节。
 *
 * 静态数组在启动扫描后供入口查询读取；调用者必须串行化重新扫描。
 */
struct entry { uint32_t ino; char name[96], directory[16]; };
static struct entry scripts[96];

/**
 * ext4_discovered_script() - 返回已扫描脚本的路径。
 * @index: 输入只读；脚本索引，从零开始。
 * @path: 输出；调用者持有的路径缓冲区，可为 NULL 但会返回错误。
 * @capacity: 输入只读；@path 容量，单位为字节。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 找到返回 1，索引结束返回 0，缓冲区不足返回 -1。
 */
int ext4_discovered_script(unsigned index, char *path, size_t capacity) {
    if (index >= script_count) return 0;
    const struct entry *e = &scripts[index];
    size_t prefix = kstrlen(e->directory), suffix = kstrlen(e->name);
    if (!path || prefix + suffix + 1 > capacity) return -1;
    kmemcpy(path, e->directory, prefix);
    kmemcpy(path + prefix, e->name, suffix + 1);
    return 1;
}

static uint16_t u16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16; }

/**
 * ext4_statfs() - 填充当前文件系统的 statfs 字段。
 * @fields: 输出；至少容纳 15 个 uint64_t 字段，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 */
void ext4_statfs(uint64_t fields[15]) {
    kmemset(fields, 0, 15 * sizeof(uint64_t));
    fields[0] = 0xef53;
    fields[1] = block_size;
    fields[2] = u32(superblock + 4) | (uint64_t)u32(superblock + 336) << 32;
    fields[3] = u32(superblock + 12) | (uint64_t)u32(superblock + 344) << 32;
    fields[4] = fields[3];
    fields[5] = u32(superblock + 0);
    fields[6] = u32(superblock + 16);
    fields[8] = 255;
    fields[9] = block_size;
}
static void p16(uint8_t *p, uint16_t n) { p[0] = (uint8_t)n; p[1] = (uint8_t)(n >> 8); }
static void p32(uint8_t *p, uint32_t n) { p16(p, (uint16_t)n); p16(p + 2, (uint16_t)(n >> 16)); }

/**
 * crc32c_init_table() - 预计算 EXT4 元数据校验使用的 CRC32C 字节表。
 *
 * 每项按反射多项式推进八位，后续校验可逐字节查表。
 * Context: EXT4 初始化阶段；不可休眠；调用者须在首次校验前独占初始化。
 */
static void crc32c_init_table(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (unsigned b = 0; b < 8; b++)
            c = (c >> 1) ^ (c & 1 ? 0x82f63b78U : 0);
        crc32c_table[i] = c;
    }
}

static uint32_t crc32c(uint32_t crc, const void *buffer, size_t len) {
    const uint8_t *p = buffer;
    while (len--) crc = (crc >> 8) ^ crc32c_table[(crc ^ *p++) & 0xffU];
    return crc;
}
static uint32_t fs_checksum(void) { return cached_fs_crc; }
static uint32_t object_checksum(uint32_t ino, uint32_t generation, const void *data, size_t len) {
    uint8_t number[4];
    p32(number, ino);
    uint32_t crc = crc32c(fs_checksum(), number, 4);
    p32(number, generation);
    return crc32c(crc32c(crc, number, 4), data, len);
}

/*
 * x0 块缓存（统一读写入口）：以 4KiB 为粒度、直接映射、写回（write-back）。
 * - 读：命中直接拷贝；未命中以一次 8 扇区 virtio 请求整块读入。
 * - 写：写入缓存并置脏；被替换或 ext4_sync 时整块写回。整块覆盖不先读盘。
 * - 一致性：EXT4 元数据与文件数据共用同一份缓存，因此 read/write/mmap 写回看到同一内容；
 *   ext4_sync()（shutdown 必经）写回全部脏块后设备上才是权威镜像。
 * - 有界：BC_ENTRIES * 4KiB 的静态内存，冲突时先写回受害块。
 */
#define BC_BLOCK 4096UL
#define BC_ENTRIES 4096
/**
 * struct bc_entry - 一个直接映射的 4 KiB 写回缓存槽。
 * @block: 当前槽对应的文件系统块号。
 * @valid: 非零表示 @block 和 @data 可用。
 * @dirty: 非零表示 @data 尚未写回设备。
 * 内容和元数据分开存放；连续缓存槽可组成单次写回请求。
 *
 * 静态缓存不使用内部锁；调用者必须串行化替换、读写及写回。
 */
struct bc_entry { uint64_t block; uint8_t valid, dirty; };
static struct bc_entry bcache[BC_ENTRIES];
static uint8_t bc_storage[BC_ENTRIES * BC_BLOCK] __attribute__((aligned(HAL_PAGE_SIZE)));
static unsigned bc_dirty;
static inline uint8_t *bc_data(const struct bc_entry *e) {
    return bc_storage + (e - bcache) * BC_BLOCK;
}
static uint64_t bc_hits, bc_misses, bc_flushes;   /* 命中/缺失/写回统计，供性能记录使用 */

/**
 * bc_flush_entry() - 把受害缓存槽的脏 4 KiB 块写回设备。
 * @e: 输入输出；静态块缓存槽，不可为 NULL。
 *
 * 写失败保留 dirty 标志，调用者不得用新块覆盖此槽。
 * Context: 调用者必须串行化块缓存槽与设备请求；同步块 I/O 可等待完成。
 * Return: 成功或无需写回返回 0；设备写失败返回 -1。
 */
static int bc_flush_entry(struct bc_entry *e) {
    if (!e->valid || !e->dirty) return 0;
    if (block_write_n(e->block * (BC_BLOCK / 512), bc_data(e), (unsigned)(BC_BLOCK / 512))) return -1;
    e->dirty = 0;
    bc_dirty--;
    bc_flushes++;
    return 0;
}

/**
 * bc_get() - 取得块号对应的直接映射缓存槽。
 * @block: 输入只读；文件系统 4 KiB 块号。
 * @fill: 输入只读；非零表示未命中时须从盘读取；零要求调用者完整覆盖新块。
 *
 * 冲突时先写回旧脏块；写回或读取失败时不发布新块内容。返回的槽只借用，
 * 调用者必须在下一次可能替换同一槽之前完成访问。
 * Context: 调用者必须串行化缓存访问；命中不等待设备，未命中可等待块 I/O。
 * Return: 成功返回缓存槽；设备错误返回 NULL。
 */
static struct bc_entry *bc_get(uint64_t block, int fill) {
    struct bc_entry *e = &bcache[block & (BC_ENTRIES - 1)];
    if (e->valid && e->block == block) { bc_hits++; return e; }
    /* 冲突槽的脏数据必须先落盘；失败时不可用新块覆盖唯一的待写副本。 */
    if (bc_flush_entry(e)) return 0;
    if (fill) {
        bc_misses++;
        if (block_read_n(block * (BC_BLOCK / 512), bc_data(e), (unsigned)(BC_BLOCK / 512))) {
            e->valid = 0;
            return 0;
        }
    }
    e->block = block; e->valid = 1; e->dirty = 0;
    return e;
}

/**
 * bc_flush_all() - 顺序写回全部脏块以完成文件系统同步。
 * Context: 同步或关机路径；调用者必须阻止并发修改缓存；可等待块设备完成。
 * Return: 全部写回成功返回 0；任一块失败返回 -1，失败块保持 dirty。
 */
static int bc_flush_all(void) {
    const unsigned sectors = BC_BLOCK / 512;
    for (unsigned i = 0; bc_dirty && i < BC_ENTRIES;) {
        struct bc_entry *e = &bcache[i];
        if (!e->valid || !e->dirty) { ++i; continue; }
        /* Submit only consecutive disk blocks in adjacent cache slots.
         * Keep every dirty bit until the device confirms the whole run. */
        unsigned count = 1;
        while (count < BLOCK_MAX_SECTORS / sectors && i + count < BC_ENTRIES &&
               e[count].valid && e[count].dirty && e[count].block == e->block + count)
            ++count;
        if (block_write_n(e->block * sectors, bc_data(e), count * sectors)) return -1;
        for (unsigned k = 0; k < count; ++k) e[k].dirty = 0;
        bc_dirty -= count;
        bc_flushes += count;
        i += count;
    }
    return 0;
}

/**
 * read_bytes() - 跨块缓存边界读取 EXT4 镜像字节。
 * @offset: 输入只读；磁盘起始字节偏移。
 * @dst: 输出；调用者持有至少 @n 字节缓冲区，不可为 NULL。
 * @n: 输入只读；读取长度，单位为字节；零表示无需访问设备。
 * Context: EXT4 读取路径；块设备轮询不可休眠；调用者须串行化全局块缓存。
 * Return: 全部读取成功返回 0；缓存或设备读取失败返回 -1。
 */
static int read_bytes(uint64_t offset, void *dst, size_t n) {
    uint8_t *out = dst;
    while (n) {
        size_t shift = (size_t)(offset % BC_BLOCK), take = BC_BLOCK - shift;
        if (take > n) take = n;
        struct bc_entry *e = bc_get(offset / BC_BLOCK, 1);
        if (!e) return -1;
        kmemcpy(out, bc_data(e) + shift, take);
        offset += take; out += take; n -= take;
    }
    return 0;
}

static int read_block(uint64_t nr, void *dst) {
    if (nr >= blocks_count) return -1;
    return read_bytes(nr * block_size, dst, block_size);
}

/**
 * write_bytes() - 将跨块写入合并到有界块缓存并标脏。
 * @offset: 输入只读；磁盘起始字节偏移。
 * @src: 输入只读；调用者持有至少 @n 字节数据，不可为 NULL。
 * @n: 输入只读；写入长度，单位为字节。
 *
 * 整块覆盖无需先读取旧块；局部写入先载入原内容以保留未覆盖字节。
 * Context: EXT4 修改路径；块设备轮询不可休眠；调用者须串行化全局块缓存。
 * Return: 全部写入缓存返回 0；缓存或设备读取失败返回 -1。
 */
static int write_bytes(uint64_t offset, const void *src, size_t n) {
    const uint8_t *in = src;
    while (n) {
        size_t shift = (size_t)(offset % BC_BLOCK), take = BC_BLOCK - shift;
        if (take > n) take = n;
        struct bc_entry *e = bc_get(offset / BC_BLOCK, take != BC_BLOCK);
        if (!e) return -1;
        kmemcpy(bc_data(e) + shift, in, take);
        if (!e->dirty) { e->dirty = 1; bc_dirty++; }
        offset += take; in += take; n -= take;
    }
    return 0;
}
static int write_block(uint64_t nr, const void *src) {
    return nr < blocks_count ? write_bytes(nr * block_size, src, block_size) : -1;
}

/**
 * ext4_init() - 读取并验证 x0 上的 EXT4 超级块。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；磁盘布局或读取错误返回 -1。
 */
int ext4_init(void) {
    crc32c_init_table();
    super_dirty = 0;
    if (read_bytes(1024, superblock, sizeof(superblock))) return -1;
    if (u16(superblock + 56) != 0xef53) { log_text("x0 EXT4 magic missing\n"); return -1; }
    cached_fs_crc = crc32c(UINT32_MAX, superblock + 104, 16);
    uint32_t log_block = u32(superblock + 24);
    block_size = 1024U << log_block;
    inode_size = u16(superblock + 88);
    inodes_per_group = u32(superblock + 40);
    blocks_per_group = u32(superblock + 32);
    inodes_count = u32(superblock);
    desc_size = u16(superblock + 254);
    blocks_count = u32(superblock + 4) | (uint64_t)u32(superblock + 336) << 32;
    uint32_t incompat = u32(superblock + 96);
    if (block_size != 4096 || inode_size < 128 || inode_size > block_size ||
        !inodes_per_group || !blocks_per_group || desc_size < 32 || desc_size > block_size ||
        !(incompat & 0x40) || (incompat & ~(uint32_t)0x2c2)) {
        log_text("unsupported EXT4 layout/features\n"); return -1;
    }
    writable = inode_size == 256 && desc_size == 64 &&
        (u32(superblock + 100) & 0x400) != 0 &&
        !(u32(superblock + 96) & ~0x2c2U);
    log_text("EXT4 block_size="); log_dec(block_size);
    log_text(" inode_size="); log_dec(inode_size);
    log_text(" features_incompat="); log_hex(incompat); log_text("\n");
    return 0;
}

/**
 * read_inode() - 解析块组 inode 表中的磁盘格式记录。
 * @ino: 输入只读；非零 EXT4 inode 编号。
 * @out: 输出；调用者持有的 inode 结构，不可为 NULL。
 *
 * 读取扩展时间戳与 extent 根；不支持非 extent inode。
 * Context: EXT4 查找路径；同步块 I/O 不休眠；调用者须保持元数据与块缓存稳定。
 * Return: 成功返回 0；编号、布局或读取失败返回 -1。
 */
static int read_inode(uint32_t ino, struct inode *out) {
    if (!ino) return -1;
    uint32_t group = (ino - 1) / inodes_per_group;
    uint32_t local = (ino - 1) % inodes_per_group;
    uint8_t desc[64];
    uint64_t gdt_off = (uint64_t)(block_size == 1024 ? 2 : 1) * block_size + (uint64_t)group * desc_size;
    if (read_bytes(gdt_off, desc, sizeof(desc))) return -1;
    uint64_t table = u32(desc + 8);
    if (desc_size >= 64) table |= (uint64_t)u32(desc + 40) << 32;
    if (!table || table >= blocks_count) return -1;
    uint8_t raw[160];
    kmemset(raw, 0, sizeof(raw));
    if (read_bytes(table * block_size + (uint64_t)local * inode_size, raw,
                   inode_size >= sizeof(raw) ? sizeof(raw) : 128)) return -1;
    out->mode = u16(raw);
    out->nlink = u16(raw + 26);
    out->atime = u32(raw + 8);
    out->ctime = u32(raw + 12);
    out->mtime = u32(raw + 16);
    out->dtime = u32(raw + 20);
    if (inode_size >= 160 && u16(raw + 128) >= 16) {
        out->ctime |= (uint64_t)(u32(raw + 132) & 3U) << 32;
        out->mtime |= (uint64_t)(u32(raw + 136) & 3U) << 32;
        out->atime |= (uint64_t)(u32(raw + 140) & 3U) << 32;
    }
    out->blocks = u32(raw + 28);
    out->size = u32(raw + 4) | (uint64_t)u32(raw + 108) << 32;
    out->flags = u32(raw + 32);
    out->generation = u32(raw + 100);
    kmemcpy(out->extent, raw + 40, 60);
    /* Only fast symlinks can use i_block without an extent header here. */
    if (!(out->flags & 0x80000) && !((out->mode & 0170000U) == 0120000U &&
          !out->blocks && out->size <= sizeof(out->extent))) {
        log_text("non-extent inode\n");
        return -1;
    }
    return 0;
}

/**
 * read_desc() - 验证并读取一个 64 字节 EXT4 块组描述符。
 * @group: 输入只读；有效块组编号。
 * @desc: 输出；调用者持有的 64 字节缓冲区，不可为 NULL。
 *
 * 计算校验和时临时清零校验字段，随后恢复读出的原值。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须串行化缓存访问。
 * Return: 校验通过返回 0；布局、读取或校验失败返回 -1。
 */
static int read_desc(uint32_t group, uint8_t desc[64]) {
    uint64_t groups = (blocks_count + blocks_per_group - 1) / blocks_per_group;
    if (!writable || group >= groups ||
        read_bytes(block_size + (uint64_t)group * desc_size, desc, 64)) return -1;
    uint16_t stored = u16(desc + 30);
    p16(desc + 30, 0);
    uint8_t g[4]; p32(g, group);
    uint16_t actual = (uint16_t)crc32c(crc32c(fs_checksum(), g, 4), desc, 64);
    p16(desc + 30, stored);
    return stored == actual ? 0 : -1;
}
static uint64_t desc_address(const uint8_t desc[64], unsigned lo) {
    return u32(desc + lo) | (uint64_t)u32(desc + lo + 32) << 32;
}
static int write_desc(uint32_t group, uint8_t desc[64]) {
    uint8_t g[4]; p32(g, group);
    p16(desc + 30, 0);
    p16(desc + 30, (uint16_t)crc32c(crc32c(fs_checksum(), g, 4), desc, 64));
    return write_bytes(block_size + (uint64_t)group * desc_size, desc, 64);
}
static int write_super_now(void) {
    p32(superblock + 1020, crc32c(UINT32_MAX, superblock, 1020));
    super_dirty = 0;
    return write_bytes(1024, superblock, sizeof(superblock));
}
static int write_super(void) {
    super_dirty = 1;
    return 0;
}
/**
 * change_bitmap() - 在指定块组中分配或释放 inode/数据块编号。
 * @group: 输入只读；有效块组索引。
 * @inode: 输入只读；非零操作 inode 位图，否则操作数据块位图。
 * @allocate: 输入只读；非零分配，零释放。
 * @number: 输入输出；释放时提供编号，分配时接收编号，不可为 NULL。
 *
 * 分配路径按 64 位字扫描空位；位图、组描述符与超级块计数一致更新。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须串行化全局缓存与块组更新。
 * Return: 成功返回 0；格式、容量、I/O 或计数不一致时返回 -1。
 */
static int change_bitmap(uint32_t group, int inode, int allocate, uint32_t *number) {
    uint8_t desc[64];
    uint8_t *bitmap = allocation_bitmap;
    if (read_desc(group, desc)) return -1;
    uint16_t bg_flags = u16(desc + 18);
    uint64_t address = desc_address(desc, inode ? 4 : 0);
    if (!address) return -1;
    uint32_t limit = inode ? inodes_per_group : blocks_per_group;
    uint64_t total = inode ? inodes_count : blocks_count;
    if ((uint64_t)group * limit >= total) return -1;
    if (limit > total - (uint64_t)group * limit) limit = (uint32_t)(total - (uint64_t)group * limit);
    if (limit > block_size * 8) return -1;
    unsigned count_off = inode ? 14 : 12;
    uint32_t free_group = u16(desc + count_off) | (uint32_t)u16(desc + count_off + 32) << 16;
    if (bg_flags & (inode ? 1U : 2U)) {
        /* 按需初始化 UNINIT 位图（inode 要求 ITABLE_ZEROED；block 仅限纯数据组 free_group==limit） */
        if (!allocate || free_group != limit) return -1;
        if (inode && !(bg_flags & 4U)) return -1;
        kmemset(bitmap, 0, block_size);
        for (uint32_t i = limit; i < block_size * 8; i++)
            bitmap[i / 8] |= (uint8_t)(1U << (i % 8));
        p16(desc + 18, (uint16_t)(bg_flags & ~(inode ? 1U : 2U)));
    } else if (read_block(address, bitmap)) {
        return -1;
    }
    uint32_t bit = limit;
    if (allocate) {
        const uint64_t *words = (const uint64_t *)(const void *)bitmap;
        uint32_t full_words = limit >> 6;
        for (uint32_t w = 0; w < full_words; w++) {
            if (words[w] != ~0ULL) {
                bit = (w << 6) + (uint32_t)__builtin_ctzll(~words[w]);
                break;
            }
        }
        if (bit == limit) {
            for (uint32_t i = full_words << 6; i < limit; i++)
                if (!(bitmap[i / 8] & (1U << (i % 8)))) { bit = i; break; }
        }
    } else {
        uint64_t base = (uint64_t)group * (inode ? inodes_per_group : blocks_per_group) +
                        (inode ? 1 : u32(superblock + 20));
        if (*number < base || *number - base >= limit) return -1;
        bit = (uint32_t)(*number - base);
    }
    if (bit == limit || (!!(bitmap[bit / 8] & (1U << (bit % 8)))) == !!allocate) return -1;
    bitmap[bit / 8] ^= (uint8_t)(1U << (bit % 8));
    if (inode) {
        uint32_t used = limit;
        while (used && !(bitmap[(used - 1) / 8] & (1U << ((used - 1) % 8)))) used--;
        uint32_t unused = inodes_per_group - used;
        p16(desc + 28, (uint16_t)unused);
        p16(desc + 50, (uint16_t)(unused >> 16));
    }
    uint32_t bitmap_crc = crc32c(fs_checksum(), bitmap,
                                   inode ? (inodes_per_group + 7) / 8 : block_size);
    p16(desc + (inode ? 26 : 24), (uint16_t)bitmap_crc);
    p16(desc + (inode ? 58 : 56), (uint16_t)(bitmap_crc >> 16));
    uint64_t free_total = u32(superblock + (inode ? 16 : 12));
    if (!inode) free_total |= (uint64_t)u32(superblock + 344) << 32;
    if ((allocate && (!free_group || !free_total)) ||
        (!allocate && (free_group >= limit || free_total >= total))) return -1;
    free_group += allocate ? -1 : 1;
    free_total += allocate ? -1 : 1;
    p16(desc + count_off, (uint16_t)free_group);
    p16(desc + count_off + 32, (uint16_t)(free_group >> 16));
    p32(superblock + (inode ? 16 : 12), (uint32_t)free_total);
    if (!inode) p32(superblock + 344, (uint32_t)(free_total >> 32));
    if (write_block(address, bitmap) || write_desc(group, desc) || write_super()) return -1;
    *number = group * (inode ? inodes_per_group : blocks_per_group) + bit +
              (inode ? 1 : u32(superblock + 20));
    return 0;
}
/**
 * allocate_number() - 从首选块组开始轮询分配空闲编号。
 * @preferred_group: 输入只读；优先搜索的块组编号。
 * @inode: 输入只读；非零分配 inode，否则分配数据块。
 * @number: 输出；已分配编号，不可为 NULL。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须串行化位图更新。
 * Return: 找到空位返回 0；所有块组失败返回 -1。
 */
static int allocate_number(uint32_t preferred_group, int inode, uint32_t *number) {
    uint32_t groups = (uint32_t)((blocks_count + blocks_per_group - 1) / blocks_per_group);
    for (uint32_t i = 0; i < groups; i++) {
        uint32_t group = (preferred_group + i) % groups;
        if (!change_bitmap(group, inode, 1, number)) return 0;
    }
    return -1;
}
/**
 * inode_offset() - 计算 inode 在块组表中的磁盘字节偏移。
 * @ino: 输入只读；范围 1 至 inodes_count 的 inode 编号。
 * @offset: 输出；磁盘字节偏移，不可为 NULL。
 * Context: EXT4 元数据读取路径；同步块 I/O 不休眠；调用者须保持块组描述符有效。
 * Return: 成功返回 0；无效编号或描述符返回 -1。
 */
static int inode_offset(uint32_t ino, uint64_t *offset) {
    if (!ino || ino > inodes_count) return -1;
    uint32_t group = (ino - 1) / inodes_per_group;
    uint8_t desc[64];
    if (read_desc(group, desc)) return -1;
    uint64_t table = desc_address(desc, 8);
    if (!table || table >= blocks_count) return -1;
    *offset = table * block_size + (uint64_t)((ino - 1) % inodes_per_group) * inode_size;
    return 0;
}
/**
 * write_inode() - 编码 inode 元数据并更新磁盘记录校验和。
 * @ino: 输入只读；有效 inode 编号。
 * @node: 输入只读；待写入的内存 inode，不可为 NULL。
 * @fresh: 输入只读；非零表示新建 inode，应先清零磁盘记录。
 *
 * 校验和字段清零后连同 inode 编号和 generation 计算，避免旧填充参与新对象状态。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须独占该 inode 更新。
 * Return: 成功写入缓存返回 0；定位、读取或缓存失败返回 -1。
 */
static int write_inode(uint32_t ino, const struct inode *node, int fresh) {
    uint8_t raw[256]; uint64_t offset;
    if (inode_offset(ino, &offset)) return -1;
    if (fresh) kmemset(raw, 0, sizeof(raw));
    else if (read_bytes(offset, raw, sizeof(raw))) return -1;
    p16(raw, node->mode);
    p32(raw + 4, (uint32_t)node->size);
    p32(raw + 8, node->atime); p32(raw + 12, node->ctime); p32(raw + 16, node->mtime);
    p32(raw + 20, node->dtime);
    if (inode_size >= 160) {
        p32(raw + 132, (uint32_t)(node->ctime >> 32) & 3U);
        p32(raw + 136, (uint32_t)(node->mtime >> 32) & 3U);
        p32(raw + 140, (uint32_t)(node->atime >> 32) & 3U);
    }
    p16(raw + 26, (uint16_t)node->nlink);
    p32(raw + 28, node->blocks); p32(raw + 32, node->flags);
    kmemcpy(raw + 40, node->extent, 60);
    p32(raw + 100, node->generation);
    p32(raw + 108, (uint32_t)(node->size >> 32));
    if (fresh) p16(raw + 128, 32);
    p16(raw + 124, 0); p16(raw + 130, 0);
    uint32_t crc = object_checksum(ino, node->generation, raw, sizeof(raw));
    p16(raw + 124, (uint16_t)crc); p16(raw + 130, (uint16_t)(crc >> 16));
    return write_bytes(offset, raw, sizeof(raw));
}

/**
 * extent_block() - 在至多三级 extent 树中定位逻辑数据块。
 * @node: 输入只读；有效 extent 根记录，不可为 NULL。
 * @logical: 输入只读；文件内逻辑块号。
 * @physical: 输出；命中时的磁盘物理块号，不可为 NULL。
 *
 * 每层验证 magic、深度及条目数量；稀疏区间与损坏记录分开返回。
 * Context: EXT4 文件读取或写入路径；同步块 I/O 不休眠；调用者须保持 inode 稳定。
 * Return: 命中返回 0；空洞返回 -2；格式或设备错误返回 -1。
 */
static int extent_block(const uint8_t *node, uint32_t logical, uint64_t *physical) {
    uint8_t indirect[4096];
    size_t available = 60;
    int expected_depth = -1;
    for (;;) {
        if (u16(node) != 0xf30a) return -1;
        uint16_t count = u16(node + 2), depth = u16(node + 6);
        if (!count || count > (available - 12) / 12 || depth > 3 ||
            (expected_depth >= 0 && depth != expected_depth)) return -1;
        const uint8_t *selected = 0;
        for (unsigned i = 0; i < count; i++) {
            const uint8_t *e = node + 12 + i * 12;
            if (u32(e) <= logical) selected = e;
            else break;
        }
        if (!selected) return -2; /* Sparse logical block before first extent. */
        if (!depth) {
            uint32_t start = u32(selected);
            uint16_t len = u16(selected + 4);
            if (!len || len > 32768) return -1;
            if (logical - start >= len) return -2;
            *physical = ((uint64_t)u16(selected + 6) << 32 | u32(selected + 8)) + logical - start;
            return 0;
        }
        uint64_t child = (uint64_t)u16(selected + 8) << 32 | u32(selected + 4);
        if (read_block(child, indirect)) return -1;
        node = indirect;
        available = sizeof(indirect);
        expected_depth = depth - 1;
    }
}

/**
 * read_file_block() - 读取文件逻辑块并将稀疏块呈现为零。
 * @file: 输入只读；有效 inode，不可为 NULL。
 * @logical: 输入只读；文件内逻辑块号。
 * @dst: 输出；调用者持有的完整块大小缓冲区，不可为 NULL。
 * Context: EXT4 文件或目录读取路径；同步块 I/O 不休眠；调用者须保持 inode 有效。
 * Return: 数据块或稀疏普通文件块读取成功返回 0；格式或设备错误返回 -1。
 */
static int read_file_block(const struct inode *file, uint32_t logical, void *dst) {
    uint64_t physical;
    int result = extent_block(file->extent, logical, &physical);
    if (result == -2 && (file->mode & 0xf000) == 0x8000) {
        kmemset(dst, 0, block_size);
        return 0;
    }
    if (result) return -1;
    return read_block(physical, dst);
}

/**
 * find_child() - 在父目录的有效记录中查找精确名称。
 * @parent: 输入只读；父目录 inode 编号。
 * @name: 输入只读；不要求 NUL 结尾的名称字节，不可为 NULL。
 * @name_len: 输入只读；名称长度，范围 1 至 255 字节。
 * @child: 输出；命中记录的 inode 编号，不可为 NULL。
 *
 * 逐条检查记录长度与对齐后再比较，拒绝损坏的目录布局。
 * Context: EXT4 路径查找；同步块 I/O 不休眠；调用者须串行化全局目录块缓冲。
 * Return: 命中返回 0；不存在、格式或设备错误返回 -1。
 */
static int find_child(uint32_t parent, const char *name, size_t name_len, uint32_t *child) {
    struct inode dir;
    if (!name_len || name_len > 255 || read_inode(parent, &dir) ||
        (dir.mode & 0xf000) != 0x4000) return -1;
    uint64_t blocks = (dir.size + block_size - 1) / block_size;
    if (blocks > 4096) return -1;
    for (uint32_t i = 0; i < blocks; i++) {
        if (read_file_block(&dir, i, block)) return -1;
        for (unsigned pos = 0; pos + 8 <= block_size;) {
            uint16_t rec = u16(block + pos + 4);
            uint8_t len = block[pos + 6];
            if (rec < 8 || rec % 4 || pos + rec > block_size || len > rec - 8) return -1;
            if (u32(block + pos) && len == name_len) {
                size_t j = 0;
                while (j < name_len && block[pos + 8 + j] == (uint8_t)name[j]) j++;
                if (j == name_len) { *child = u32(block + pos); return 0; }
            }
            pos += rec;
        }
    }
    return -1;
}

/**
 * ext4_lookup_child() - 按父 inode 和名称查找子项。
 * @parent_ino: 输入参数，有效目录 inode 编号。
 * @name: 输入参数，长度为 @name_len 的名称字节；不得为 NULL。
 * @name_len: 输入参数，名称长度，单位为字节。
 * @out: 输出；调用者持有的元数据缓冲区，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；编号或读取失败返回 -1。
 */
int ext4_lookup_child(uint32_t parent_ino, const char *name, size_t name_len, struct ext4_file *out) {
    uint32_t child = 0;
    if (!out || find_child(parent_ino, name, name_len, &child)) return -1;
    return ext4_stat_inode(child, out);
}

/**
 * ext4_stat_inode() - 从 inode 编号读取公开文件元数据。
 * @ino: 输入参数，有效 inode 编号。
 * @out: 输出参数，调用者持有的元数据缓冲区；不得为 NULL。
 * Context: 文件系统调用上下文；同步块设备读取；
 * 调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；编号或读取失败返回 -1。
 */
int ext4_stat_inode(uint32_t ino, struct ext4_file *out) {
    struct inode node;
    if (!out || read_inode(ino, &node)) return -1;
    out->inode = ino;
    out->mode = node.mode;
    out->size = node.size;
    out->nlink = node.nlink;
    out->blocks = node.blocks;
    out->atime = node.atime;
    out->mtime = node.mtime;
    out->ctime = node.ctime;
    return 0;
}

/* EXT4 symlinks store short targets in i_block or a single extent-backed
 * block. Only copy the requested prefix, without appending a NUL. */
static int read_link_prefix(const struct inode *node, void *dst, size_t count) {
    if ((node->mode & 0170000U) != 0120000U || count > node->size) return -1;
    if (!(node->flags & 0x80000U) && !node->blocks && node->size <= sizeof(node->extent))
        kmemcpy(dst, node->extent, count);
    else {
        if (node->size > block_size || read_file_block(node, 0, block)) return -1;
        kmemcpy(dst, block, count);
    }
    return 0;
}

int ext4_read_link(uint32_t ino, void *dst, size_t count) {
    struct inode node;
    if (!dst || read_inode(ino, &node)) return -1;
    return read_link_prefix(&node, dst, count);
}

/**
 * ext4_resolve_from() - 从指定 inode 逐段解析路径和符号链接。
 * @start_ino: 输入参数，解析起点 inode。
 * @path: 输入参数，NUL 结尾路径；不得为 NULL。
 * @root_prefix: 输入参数，可选绝对符号链接解析前缀。
 * @depth: 输入参数，当前符号链接递归深度，最多 8。
 * @out_ino: 输出参数，解析得到的 inode 编号；不得为 NULL。
 * Context: 文件系统查找路径；同步块设备读取；
 * 调用者必须串行化 EXT4 元数据缓存。
 * Return: 成功返回 0；路径或链接解析失败返回 -1。
 */
static int ext4_resolve_from(uint32_t start_ino, const char *path,
                             const char *root_prefix, unsigned depth, uint32_t *out_ino) {
    if (!path || !out_ino || depth > 8) return -1;
    uint32_t ino = start_ino;
    const char *p = path;
    if (*p == '/') {
        ino = 2;
        while (*p == '/') p++;
    }
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        while (*p == '/') p++;
        if (len == 1 && start[0] == '.') continue;
        uint32_t parent_ino = ino;
        if (find_child(ino, start, len, &ino)) return -1;
        struct inode node;
        if (read_inode(ino, &node)) return -1;
        if ((node.mode & 0xf000) == 0xa000) {
            /* 解析 EXT4 符号链接（<=60 字节内联快符号链接或数据块慢符号链接） */
            if (!node.size || node.size >= 256) return -1;
            char target[256];
            size_t tlen = (size_t)node.size;
            if (read_link_prefix(&node, target, tlen)) return -1;
            target[tlen] = 0;
            uint32_t resolved = 0;
            if (target[0] == '/') {
                int ok = -1;
                if (root_prefix && root_prefix[0]) {
                    char prefixed[320];
                    size_t plen = kstrlen(root_prefix);
                    if (plen + tlen + 1 <= sizeof(prefixed)) {
                        kmemcpy(prefixed, root_prefix, plen);
                        kmemcpy(prefixed + plen, target, tlen + 1);
                        ok = ext4_resolve_from(2, prefixed, root_prefix, depth + 1, &resolved);
                    }
                }
                if (ok) ok = ext4_resolve_from(2, target, root_prefix, depth + 1, &resolved);
                if (ok) return -1;
            } else {
                if (ext4_resolve_from(parent_ino, target, root_prefix, depth + 1, &resolved))
                    return -1;
            }
            ino = resolved;
        }
    }
    *out_ino = ino;
    return 0;
}

/**
 * ext4_open_path() - 沿绝对路径查找 inode。
 * @path: 输入参数，NUL 结尾的绝对路径；不得为 NULL。
 * @out: 输出参数，调用者持有的元数据缓冲区；不得为 NULL。
 *
 * 对 /musl 与 /glibc 前缀下的绝对符号链接保留套件根查找机会。
 * Context: 文件系统调用上下文；同步块设备读取；
 * 调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；路径无效、项不存在或读取失败返回 -1。
 */
int ext4_open_path(const char *path, struct ext4_file *out) {
    if (!path || !out || path[0] != '/') return -1;
    const char *prefix = 0;
    if (!kmemcmp(path, "/musl/", 6)) prefix = "/musl";
    else if (!kmemcmp(path, "/glibc/", 7)) prefix = "/glibc";
    uint32_t ino = 0;
    if (ext4_resolve_from(2, path, prefix, 0, &ino)) return -1;
    return ext4_stat_inode(ino, out);
}

/* 在给定叶子节点（inode 内联或 4KiB 叶子块）中插入或合并逻辑块映射 */
/**
 * insert_leaf_extent() - 插入或合并叶节点中的单块映射。
 * @leaf: 输入输出；有效 extent 叶节点，不可为 NULL。
 * @max_entries: 输入只读；叶节点可容纳的最大条目数。
 * @logical: 输入只读；文件内逻辑块号。
 * @allocated: 输入只读；新分配的物理块号。
 *
 * 与前一项逻辑及物理均连续时扩展该项，否则按逻辑顺序插入。
 * Context: EXT4 写入路径；不可休眠；调用者须独占叶节点和分配位图。
 * Return: 成功返回 0；条目已满返回 -1。
 */
static int insert_leaf_extent(uint8_t *leaf, unsigned max_entries, uint32_t logical,
                              uint32_t allocated) {
    unsigned count = u16(leaf + 2), slot = 0;
    while (slot < count && u32(leaf + 12 + slot * 12) < logical) slot++;
    if (slot > 0) {
        uint8_t *prev = leaf + 12 + (slot - 1) * 12;
        uint32_t prev_log = u32(prev);
        uint32_t prev_len = u16(prev + 4);
        uint64_t prev_phys = (uint64_t)u16(prev + 6) << 32 | u32(prev + 8);
        if (logical == prev_log + prev_len && allocated == prev_phys + prev_len && prev_len < 32768) {
            p16(prev + 4, (uint16_t)(prev_len + 1));
            return 0;
        }
    }
    if (count >= max_entries) return -1;
    for (unsigned i = count; i > slot; i--)
        kmemcpy(leaf + 12 + i * 12, leaf + 12 + (i - 1) * 12, 12);
    uint8_t *e = leaf + 12 + slot * 12;
    p32(e, logical); p16(e + 4, 1); p16(e + 6, 0); p32(e + 8, allocated);
    p16(leaf + 2, (uint16_t)(count + 1));
    return 0;
}

/**
 * writable_block() - 为文件逻辑块取得或分配可写物理块。
 * @node: 输入输出；调用者独占的 inode，不可为 NULL。
 * @ino: 输入只读；该 inode 编号。
 * @logical: 输入只读；文件内逻辑块号。
 * @physical: 输出；对应物理块号，不可为 NULL。
 * @fresh: 输出；非零表示新分配块，调用者须初始化内容，不可为 NULL。
 *
 * 内联 extent 容量耗尽时升级为单个外部叶节点；部分预提交失败分支归还新分配块。
 * 注意：叶节点写回失败后的分配位图回滚并不完整，调用者须将该错误视为元数据异常。
 * Context: EXT4 文件写入路径；同步块 I/O 不休眠；调用者须串行化 inode 与位图修改。
 * Return: 成功返回 0；不支持的树深度、容量或 I/O 错误返回 -1。
 */
static int writable_block(struct inode *node, uint32_t ino, uint32_t logical,
                          uint64_t *physical, int *fresh) {
    if (!extent_block(node->extent, logical, physical)) { *fresh = 0; return 0; }
    uint8_t *root = node->extent;
    if (u16(root) != 0xf30a) return -1;
    uint16_t depth = u16(root + 6);
    if (depth > 1) return -1;
    uint32_t allocated;
    if (allocate_number((ino - 1) / inodes_per_group, 0, &allocated)) return -1;
    if (depth == 0) {
        if (!insert_leaf_extent(root, 4, logical, allocated)) {
            node->blocks += block_size / 512;
            *physical = allocated;
            *fresh = 1;
            return 0;
        }
        /* 内联 4 槽已满：升级为 depth=1 外部叶子块（最多 340 个 extent），支持多进程交错分配 */
        uint32_t leaf_blk;
        if (allocate_number((ino - 1) / inodes_per_group, 0, &leaf_blk)) {
            (void)change_bitmap(allocated / blocks_per_group, 0, 0, &allocated);
            return -1;
        }
        uint8_t leaf[4096];
        kmemset(leaf, 0, sizeof(leaf));
        unsigned old_count = u16(root + 2);
        p16(leaf, 0xf30a);
        p16(leaf + 2, (uint16_t)old_count);
        p16(leaf + 4, 340);
        p16(leaf + 6, 0);
        kmemcpy(leaf + 12, root + 12, old_count * 12);
        if (insert_leaf_extent(leaf, 340, logical, allocated)) {
            (void)change_bitmap(leaf_blk / blocks_per_group, 0, 0, &leaf_blk);
            (void)change_bitmap(allocated / blocks_per_group, 0, 0, &allocated);
            return -1;
        }
        p32(leaf + 4092, object_checksum(ino, node->generation, leaf, 4092));
        if (write_block(leaf_blk, leaf)) return -1;
        uint32_t first_log = u32(leaf + 12);
        kmemset(root + 12, 0, 48);
        p16(root + 2, 1);
        p16(root + 6, 1);
        p32(root + 12, first_log);
        p32(root + 16, leaf_blk);
        p16(root + 20, 0);
        node->blocks += 2 * (block_size / 512);
        *physical = allocated;
        *fresh = 1;
        return 0;
    }
    /* depth == 1：向唯一叶子块追加/合并 extent，必要时更新根索引起始逻辑块号 */
    if (u16(root + 2) != 1) {
        (void)change_bitmap(allocated / blocks_per_group, 0, 0, &allocated);
        return -1;
    }
    uint64_t leaf_blk = (uint64_t)u16(root + 20) << 32 | u32(root + 16);
    uint8_t leaf[4096];
    if (read_block(leaf_blk, leaf) || u16(leaf) != 0xf30a || u16(leaf + 6) != 0 ||
        insert_leaf_extent(leaf, 340, logical, allocated)) {
        (void)change_bitmap(allocated / blocks_per_group, 0, 0, &allocated);
        return -1;
    }
    p32(leaf + 4092, object_checksum(ino, node->generation, leaf, 4092));
    if (write_block(leaf_blk, leaf)) return -1;
    if (logical < u32(root + 12)) p32(root + 12, logical);
    node->blocks += block_size / 512;
    *physical = allocated;
    *fresh = 1;
    return 0;
}

/* 释放 depth=0 或 depth=1 extent 树占用的全部数据块与外部叶子块 */
/**
 * free_extent_tree() - 释放被截断 inode 的 extent 数据块及叶节点。
 * @root: 输入只读；inode 内的 extent 根记录，不可为 NULL。
 *
 * 当前写路径只处理深度 0 或 1；逐块归还位图，发现损坏时停止。
 * Context: EXT4 截断或最终 unlink 路径；同步块 I/O 不休眠；调用者须独占 inode 与位图更新。
 * Return: 完成返回 0；不支持的深度、损坏或写入失败返回 -1。
 */
static int free_extent_tree(const uint8_t *root) {
    uint16_t depth = u16(root + 6);
    unsigned count = u16(root + 2);
    if (depth == 0) {
        if (count > 4) return -1;
        for (unsigned i = 0; i < count; i++) {
            const uint8_t *e = root + 12 + i * 12;
            uint32_t length = u16(e + 4);
            uint64_t first = (uint64_t)u16(e + 6) << 32 | u32(e + 8);
            if (!length || first + length > blocks_count) return -1;
            for (uint32_t j = 0; j < length; j++) {
                uint32_t nr = (uint32_t)(first + j);
                if (change_bitmap(nr / blocks_per_group, 0, 0, &nr)) return -1;
            }
        }
        return 0;
    }
    if (depth == 1) {
        if (count > 4) return -1;
        uint8_t leaf[4096];
        for (unsigned idx = 0; idx < count; idx++) {
            const uint8_t *ie = root + 12 + idx * 12;
            uint64_t leaf_blk = (uint64_t)u16(ie + 8) << 32 | u32(ie + 4);
            if (read_block(leaf_blk, leaf) || u16(leaf) != 0xf30a || u16(leaf + 6) != 0) return -1;
            unsigned lcnt = u16(leaf + 2);
            if (lcnt > 340) return -1;
            for (unsigned i = 0; i < lcnt; i++) {
                const uint8_t *e = leaf + 12 + i * 12;
                uint32_t length = u16(e + 4);
                uint64_t first = (uint64_t)u16(e + 6) << 32 | u32(e + 8);
                if (!length || first + length > blocks_count) return -1;
                for (uint32_t j = 0; j < length; j++) {
                    uint32_t nr = (uint32_t)(first + j);
                    if (change_bitmap(nr / blocks_per_group, 0, 0, &nr)) return -1;
                }
            }
            uint32_t lnr = (uint32_t)leaf_blk;
            if (change_bitmap(lnr / blocks_per_group, 0, 0, &lnr)) return -1;
        }
        return 0;
    }
    return -1;
}

/**
 * ext4_write_file() - 写入普通文件并更新 inode 元数据。
 * @file: 输入输出；已打开普通文件的元数据，不可为 NULL。
 * @offset: 输入只读；文件字节偏移。
 * @src: 输入只读；至少包含 @count 字节，不可为 NULL。
 * @count: 输入只读；请求写入的字节数。
 *
 * 每块数据写入后只在循环结束更新一次 inode 时间与元数据，避免顺序写
 * 在每个块上重复提交 inode。块写失败时调用者须处理已写入的前缀。
 * Context: 文件系统调用上下文；同步块 I/O 可等待完成；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回写入字节数；参数、分配或 I/O 失败返回 -1。
 */
int ext4_write_file(struct ext4_file *file, uint64_t offset, const void *src, size_t count) {
    if (!writable || !file || !src || (file->mode & 0xf000) != 0x8000 ||
        offset > 0x7fffffffUL || count > 0x7fffffffUL - offset) return -1;
    struct inode node;
    if (read_inode(file->inode, &node)) return -1;
    const uint8_t *in = src;
    size_t done = 0;
    while (done < count) {
        uint32_t logical = (uint32_t)(offset / block_size);
        uint64_t physical;
        int fresh;
        if (writable_block(&node, file->inode, logical, &physical, &fresh)) return -1;
        size_t shift = (size_t)(offset % block_size), take = block_size - shift;
        if (take > count - done) take = count - done;
        if (take == block_size) {
            if (write_block(physical, in + done)) return -1;
        } else {
            if (fresh) kmemset(write_data_block, 0, block_size);
            else if (read_block(physical, write_data_block)) return -1;
            kmemcpy(write_data_block + shift, in + done, take);
            if (write_block(physical, write_data_block)) return -1;
        }
        offset += take; done += take;
        if (offset > node.size) node.size = offset;
    }
    node.mtime = node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    if (write_inode(file->inode, &node, 0)) return -1;
    file->size = node.size; file->blocks = node.blocks;
    file->mtime = node.mtime; file->ctime = node.ctime;
    return (int)done;
}

/**
 * ext4_truncate_file() - 释放普通文件的数据 extent 并清空长度。
 * @file: 输入输出；已打开普通文件的元数据，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；只读、类型或 I/O 错误返回 -1。
 */
int ext4_truncate_file(struct ext4_file *file) {
    if (!writable || !file || (file->mode & 0xf000) != 0x8000) return -1;
    struct inode node;
    if (read_inode(file->inode, &node) || free_extent_tree(node.extent)) return -1;
    kmemset(node.extent + 12, 0, 48);
    p16(node.extent + 2, 0);
    p16(node.extent + 6, 0);
    node.size = 0; node.blocks = 0;
    node.mtime = node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    if (write_inode(file->inode, &node, 0)) return -1;
    file->size = 0; file->blocks = 0; file->mtime = node.mtime; file->ctime = node.ctime;
    return 0;
}

/**
 * split_parent() - 解析绝对路径并查找其父目录。
 * @path: 输入只读；NUL 结尾的绝对路径，不可为 NULL。
 * @parent: 输出；调用者持有的父目录元数据，不可为 NULL。
 * @name: 输出；指向 @path 内最后分量的借用指针，不可为 NULL。
 * Context: EXT4 命名空间修改路径；同步查找不可休眠；调用者须保持 @path 有效。
 * Return: 成功返回 0；非法路径返回 -EINVAL，过长返回 -ENAMETOOLONG，父项不存在返回 -ENOENT，父项不是目录返回 -ENOTDIR。
 */
static int split_parent(const char *path, struct ext4_file *parent, const char **name) {
    if (!path || path[0] != '/') return -22;
    const char *slash = path, *p = path;
    while (*p) { if (*p == '/') slash = p; p++; }
    size_t length = (size_t)(p - slash - 1);
    if (!length || length > 255 || (length == 1 && slash[1] == '.') ||
        (length == 2 && slash[1] == '.' && slash[2] == '.')) return -22;
    char parent_path[288];
    size_t prefix = (size_t)(slash - path);
    if (prefix >= sizeof(parent_path)) return -36;
    if (!prefix) { parent_path[0] = '/'; parent_path[1] = 0; }
    else { kmemcpy(parent_path, path, prefix); parent_path[prefix] = 0; }
    if (ext4_open_path(parent_path, parent)) return -2;
    if ((parent->mode & 0xf000) != 0x4000) return -20;
    *name = slash + 1;
    return 0;
}
static int write_dir_block(uint32_t ino, const struct inode *dir, uint64_t physical) {
    if (u16(block + 4088) != 12 || block[4091] != 0xde) return -1;
    p32(block + 4092, object_checksum(ino, dir->generation, block, 4084));
    return write_block(physical, block);
}
/**
 * dir_insert() - 在父目录中插入一个短目录项。
 * @parent: 输入只读；父目录 inode 编号。
 * @name: 输入只读；NUL 结尾名称，长度至多 255 字节，不可为 NULL。
 * @child: 输入只读；新目录项引用的 inode 编号。
 * @type: 输入只读；EXT4 目录项文件类型编码。
 *
 * 优先复用现有记录中的空隙；空间不足时扩展目录并重算尾部校验和。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须串行化父目录更新。
 * Return: 成功返回 0；读取、分配或写回失败返回 -1。
 */
static int dir_insert(uint32_t parent, const char *name, uint32_t child, uint8_t type) {
    struct inode dir;
    if (read_inode(parent, &dir) || (dir.mode & 0xf000) != 0x4000) return -1;
    size_t name_len = kstrlen(name), needed = (8 + name_len + 3) & ~(size_t)3;
    for (uint32_t logical = 0; logical < dir.size / block_size; logical++) {
        uint64_t physical;
        if (extent_block(dir.extent, logical, &physical) || read_block(physical, block)) return -1;
        for (unsigned pos = 0; pos + 8 <= block_size;) {
            uint32_t entry_ino = u32(block + pos);
            uint16_t rec = u16(block + pos + 4);
            uint8_t len = block[pos + 6];
            if (rec < 8 || rec % 4 || pos + rec > block_size || len > rec - 8) return -1;
            if (pos == 4084 && block[pos + 7] == 0xde) break;
            size_t used = entry_ino ? ((8 + len + 3) & ~(size_t)3) : 0;
            if (rec >= used + needed) {
                unsigned inserted = pos + (unsigned)used;
                if (entry_ino) p16(block + pos + 4, (uint16_t)used);
                p32(block + inserted, child);
                p16(block + inserted + 4, (uint16_t)(rec - used));
                block[inserted + 6] = (uint8_t)name_len;
                block[inserted + 7] = type;
                kmemcpy(block + inserted + 8, name, name_len);
                return write_dir_block(parent, &dir, physical);
            }
            pos += rec;
        }
    }
    /* 现有目录块已满：扩展目录追加一个新的 4KiB 目录块 */
    uint32_t new_logical = (uint32_t)(dir.size / block_size);
    uint64_t new_phys = 0;
    int fresh = 0;
    if (writable_block(&dir, parent, new_logical, &new_phys, &fresh)) return -1;
    dir.size += block_size;
    dir.mtime = dir.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    kmemset(block, 0, block_size);
    p32(block, child);
    p16(block + 4, (uint16_t)(block_size - 12));
    block[6] = (uint8_t)name_len;
    block[7] = type;
    kmemcpy(block + 8, name, name_len);
    p16(block + 4088, 12);
    block[4091] = 0xde;
    if (write_dir_block(parent, &dir, new_phys) || write_inode(parent, &dir, 0)) return -1;
    return 0;
}
/**
 * dir_remove() - 从父目录移除一个名称并返回原 inode。
 * @parent: 输入只读；父目录 inode 编号。
 * @name: 输入只读；待删除的 NUL 结尾名称，不可为 NULL。
 * @child: 输出；原目录项 inode 编号，不可为 NULL。
 *
 * 合并前一条记录的长度以回收空间；首条记录只清除 inode 编号。
 * Context: EXT4 元数据修改路径；同步块 I/O 不休眠；调用者须串行化父目录更新。
 * Return: 成功返回 0；名称不存在或 I/O 失败返回 -1。
 */
static int dir_remove(uint32_t parent, const char *name, uint32_t *child) {
    struct inode dir;
    if (read_inode(parent, &dir) || (dir.mode & 0xf000) != 0x4000) return -1;
    size_t name_len = kstrlen(name);
    for (uint32_t logical = 0; logical < dir.size / block_size; logical++) {
        uint64_t physical;
        if (extent_block(dir.extent, logical, &physical) || read_block(physical, block)) return -1;
        unsigned previous = block_size;
        for (unsigned pos = 0; pos + 8 <= block_size;) {
            uint32_t entry_ino = u32(block + pos);
            uint16_t rec = u16(block + pos + 4);
            uint8_t len = block[pos + 6];
            if (rec < 8 || rec % 4 || pos + rec > block_size || len > rec - 8) return -1;
            if (entry_ino && len == name_len &&
                !kmemcmp(block + pos + 8, name, name_len)) {
                *child = entry_ino;
                if (previous < block_size)
                    p16(block + previous + 4, (uint16_t)(u16(block + previous + 4) + rec));
                else p32(block + pos, 0);
                return write_dir_block(parent, &dir, physical);
            }
            previous = pos;
            pos += rec;
        }
    }
    return -1;
}
/**
 * change_dir_count() - 调整块组描述符中的已用目录计数。
 * @group: 输入只读；目标块组编号。
 * @delta: 输入只读；增加或减少的目录数，单位为目录项。
 * Context: EXT4 建立或删除目录路径；同步块 I/O 不休眠；调用者须串行化描述符更新。
 * Return: 成功返回 0；计数下溢、校验或写入失败返回 -1。
 */
static int change_dir_count(uint32_t group, int delta) {
    uint8_t desc[64];
    if (read_desc(group, desc)) return -1;
    uint32_t count = u16(desc + 16) | (uint32_t)u16(desc + 48) << 16;
    if (delta < 0 && !count) return -1;
    count += delta;
    p16(desc + 16, (uint16_t)count); p16(desc + 48, (uint16_t)(count >> 16));
    return write_desc(group, desc);
}

/**
 * ext4_create_path() - 在父目录中创建普通文件或目录。
 * @path: 输入只读；NUL 结尾的绝对路径，不可为 NULL。
 * @mode: 输入只读；文件类型与权限位掩码。
 * @out: 输出；新 inode 的公开元数据，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；失败返回对应负 errno 或 -1。
 */
int ext4_create_path(const char *path, unsigned mode, struct ext4_file *out) {
    if (!writable) return -30;
    if (!out) return -22;
    struct ext4_file parent, existing;
    const char *name;
    int error = split_parent(path, &parent, &name);
    if (error) return error;
    if (!ext4_open_path(path, &existing)) return -17;
    int directory = (mode & 0xf000) == 0x4000;
    uint32_t ino = 0;
    if (allocate_number((parent.inode - 1) / inodes_per_group, 1, &ino)) return -28;
    struct inode node;
    kmemset(&node, 0, sizeof(node));
    node.mode = (uint16_t)((directory ? 0x4000 : 0x8000) | (mode & 0777));
    node.nlink = directory ? 2 : 1;
    node.flags = 0x80000;
    node.generation = (uint32_t)hal_timer_ticks();
    node.atime = node.mtime = node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    p16(node.extent, 0xf30a); p16(node.extent + 4, 4);
    if (directory) {
        uint32_t data_block;
        if (allocate_number((ino - 1) / inodes_per_group, 0, &data_block)) return -1;
        node.size = block_size; node.blocks = block_size / 512;
        p16(node.extent + 2, 1);
        p16(node.extent + 12 + 4, 1); p32(node.extent + 12 + 8, data_block);
        kmemset(block, 0, block_size);
        p32(block, ino); p16(block + 4, 12); block[6] = 1; block[7] = 2; block[8] = '.';
        p32(block + 12, parent.inode); p16(block + 16, 4072);
        block[18] = 2; block[19] = 2; block[20] = '.'; block[21] = '.';
        p16(block + 4088, 12); block[4091] = 0xde;
        if (write_dir_block(ino, &node, data_block)) return -1;
    }
    if (write_inode(ino, &node, 1) ||
        dir_insert(parent.inode, name, ino, directory ? 2 : 1)) return -1;
    if (directory) {
        struct inode parent_node;
        if (read_inode(parent.inode, &parent_node)) return -1;
        parent_node.nlink++;
        parent_node.mtime = parent_node.ctime = node.ctime;
        if (write_inode(parent.inode, &parent_node, 0) ||
            change_dir_count((ino - 1) / inodes_per_group, 1)) return -1;
    }
    return ext4_stat_inode(ino, out);
}

/**
 * dir_is_empty() - 检查目录除点目录项外是否还有成员。
 * @ino: 输入只读；目录 inode 编号。
 * Context: EXT4 rmdir 路径；同步块 I/O 不休眠；调用者须防止并发目录变更。
 * Return: 空目录返回 1，非空返回 0，遍历错误返回 -1。
 */
static int dir_is_empty(uint32_t ino) {
    struct ext4_file dir;
    if (ext4_stat_inode(ino, &dir)) return -1;
    uint64_t cursor = 0;
    struct ext4_dirent entry;
    int result;
    while ((result = ext4_next_dirent(&dir, &cursor, &entry)) > 0)
        if (kstrcmp(entry.name, ".") && kstrcmp(entry.name, "..")) return 0;
    return result < 0 ? -1 : 1;
}

/* 两条删除路径都先记录实际删除时间，再将 inode 归还位图。 */
/**
 * reclaim_unlinked_inode() - 在最后引用消失时归还已断链 inode。
 * @ino: 输入只读；待回收 inode 编号。
 * @node: 输入输出；调用者持有的已断链 inode，不可为 NULL。
 *
 * 先写删除时间，再释放 extent 和 inode 位图，避免未记录删除状态就丢失所有权。
 * Context: EXT4 关闭或 unlink 收尾路径；同步块 I/O 不休眠；调用者须串行化 inode 引用与分配位图。
 * Return: 完成返回 0；元数据或设备写入失败返回 -1。
 */
static int reclaim_unlinked_inode(uint32_t ino, struct inode *node) {
    node->dtime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    if (write_inode(ino, node, 0)) return -1;
    if ((node->flags & 0x80000U) && free_extent_tree(node->extent)) return -1;
    uint32_t freed = ino;
    return change_bitmap((ino - 1) / inodes_per_group, 1, 0, &freed);
}

/**
 * ext4_unlink_path() - 移除目录项并延迟回收无链接 inode。
 * @path: 输入只读；NUL 结尾的绝对路径，不可为 NULL。
 * @flags: 输入只读；0 或 AT_REMOVEDIR 位 0x200。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；失败返回对应负 errno。
 */
int ext4_unlink_path(const char *path, unsigned flags) {
    if (!writable) return -30;
    if (flags & ~0x200U) return -22;
    struct ext4_file parent;
    const char *name;
    int error = split_parent(path, &parent, &name);
    if (error) return error;
    uint32_t ino;
    if (find_child(parent.inode, name, kstrlen(name), &ino)) return -2;
    struct inode node;
    if (read_inode(ino, &node)) return -5;
    int directory = (node.mode & 0xf000) == 0x4000;
    if (!!(flags & 0x200) != directory) return directory ? -21 : -20;
    if (directory && dir_is_empty(ino) != 1) return -39;
    if (!node.nlink) return -5;
    if (unlinked_count == sizeof(unlinked_inodes) / sizeof(unlinked_inodes[0])) return -28;
    uint32_t removed;
    if (dir_remove(parent.inode, name, &removed) || removed != ino) return -5;
    node.nlink = directory ? 0 : node.nlink - 1;
    node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    if (write_inode(ino, &node, 0)) return -5;
    if (!node.nlink) {
        if (!vfs_inode_referenced(ino)) {
            if (reclaim_unlinked_inode(ino, &node)) return -5;
        } else {
            unlinked_inodes[unlinked_count++] = ino;
        }
    }
    struct inode parent_node;
    if (read_inode(parent.inode, &parent_node)) return -5;
    if (directory) {
        parent_node.nlink--;
        if (change_dir_count((ino - 1) / inodes_per_group, -1)) return -5;
    }
    parent_node.mtime = parent_node.ctime = node.ctime;
    return write_inode(parent.inode, &parent_node, 0) ? -5 : 0;
}

/**
 * ext4_set_times_inode() - 更新 inode 访问与修改时间。
 * @ino: 输入只读；有效 inode 编号。
 * @atime: 输入只读；访问时间，单位为 Unix 秒。
 * @mtime: 输入只读；修改时间，单位为 Unix 秒。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；只读返回 -EROFS，I/O 错误返回 -EIO。
 */
int ext4_set_times_inode(uint32_t ino, uint64_t atime, uint64_t mtime) {
    if (!writable) return -30;
    struct inode node;
    if (read_inode(ino, &node)) return -5;
    node.atime = atime;
    node.mtime = mtime;
    node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    return write_inode(ino, &node, 0) ? -5 : 0;
}

/**
 * ext4_chmod_inode() - 修改 inode 权限位并刷新状态变更时间。
 * @ino: 输入参数，有效 inode 编号。
 * @mode: 输入参数，低 12 位为新权限及特殊模式位。
 * Context: 可写 EXT4 元数据路径；同步块设备 I/O；
 * 调用者必须串行化 inode 修改。
 * Return: 成功返回 0；只读文件系统返回 -EROFS，I/O 错误返回 -EIO。
 */
int ext4_chmod_inode(uint32_t ino, uint16_t mode) {
    if (!writable) return -30;
    struct inode node;
    if (read_inode(ino, &node)) return -5;
    node.mode = (uint16_t)((node.mode & 0xf000U) | (mode & 07777U));
    node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    return write_inode(ino, &node, 0) ? -5 : 0;
}

/**
 * ext4_rename_path() - 在同一父目录中重命名目录项。
 * @old_path: 输入只读；原绝对路径，不可为 NULL。
 * @new_path: 输入只读；目标绝对路径，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；失败返回对应负 errno。
 */
int ext4_rename_path(const char *old_path, const char *new_path) {
    if (!writable) return -30;
    struct ext4_file from, to;
    const char *old_name, *new_name;
    int result = split_parent(old_path, &from, &old_name);
    if (result) return result;
    result = split_parent(new_path, &to, &new_name);
    if (result) return result;
    if (from.inode != to.inode) return -18;
    if (kstrcmp(old_name, new_name) == 0) return 0;
    uint32_t ino, existing;
    if (find_child(from.inode, old_name, kstrlen(old_name), &ino)) return -2;
    if (!find_child(to.inode, new_name, kstrlen(new_name), &existing)) return -17;
    struct inode node;
    if (read_inode(ino, &node)) return -5;
    uint8_t type = (node.mode & 0xf000) == 0x4000 ? 2 : 1;
    if (dir_insert(to.inode, new_name, ino, type)) return -28;
    uint32_t removed;
    if (dir_remove(from.inode, old_name, &removed) || removed != ino) {
        (void)dir_remove(to.inode, new_name, &removed);
        return -5;
    }
    node.ctime = (uint32_t)(realtime_nanoseconds() / 1000000000UL);
    return write_inode(ino, &node, 0) ? -5 : 0;
}

/* 仅写回脏缓存块（不回收孤儿 inode），供 sync/fsync/fdatasync 使用 */
/**
 * ext4_flush() - 将脏缓存块写回设备。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；写回失败返回 -1。
 */
int ext4_flush(void) {
    if (super_dirty && write_super_now()) return -1;
    return bc_flush_all();
}

/* 缓存统计（命中/缺失/写回块数），供性能记录读取 */
/**
 * ext4_cache_stats() - 读取块缓存累计统计。
 * @out: 输出；三个 uint64_t 元素依次为命中、未命中和写回次数，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 */
void ext4_cache_stats(uint64_t out[3]) { out[0] = bc_hits; out[1] = bc_misses; out[2] = bc_flushes; }

/**
 * ext4_sync() - 回收孤儿 inode 并写回全部脏块。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回 0；回收或写回失败返回 -1。
 */
int ext4_sync(void) {
    while (unlinked_count) {
        uint32_t ino = unlinked_inodes[unlinked_count - 1];
        struct inode node;
        if (read_inode(ino, &node) || node.nlink || reclaim_unlinked_inode(ino, &node)) return -1;
        unlinked_count--;
    }
    if (super_dirty && write_super_now()) return -1;
    return bc_flush_all();
}

/**
 * ext4_read_file() - 从普通文件读取有效范围内的数据。
 * @file: 输入只读；已打开普通文件的元数据，不可为 NULL。
 * @offset: 输入只读；文件字节偏移。
 * @dst: 输出；至少容纳 @count 字节，不可为 NULL。
 * @count: 输入只读；请求读取的字节数。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 成功返回读取字节数，文件尾返回 0，参数或 I/O 错误返回 -1。
 */
int ext4_read_file(const struct ext4_file *file, uint64_t offset, void *dst, size_t count) {
    if (!file || !dst || (file->mode & 0xf000) != 0x8000) return -1;
    struct inode node;
    if (read_inode(file->inode, &node)) return -1;
    if (offset >= node.size) return 0;
    if (count > node.size - offset) count = (size_t)(node.size - offset);
    if (count > 0x7fffffff) return -1;
    uint8_t scratch[4096];
    uint8_t *out = dst;
    size_t done = 0;
    while (done < count) {
        uint64_t logical = offset / block_size;
        if (logical > UINT32_MAX || read_file_block(&node, (uint32_t)logical, scratch)) return -1;
        size_t shift = (size_t)(offset % block_size);
        size_t n = block_size - shift;
        if (n > count - done) n = count - done;
        kmemcpy(out + done, scratch + shift, n);
        offset += n; done += n;
    }
    return (int)done;
}

/**
 * ext4_next_dirent() - 按磁盘目录游标读取下一个有效条目。
 * @dir: 输入只读；已打开目录的元数据，不可为 NULL。
 * @cursor: 输入输出；目录字节偏移，不可为 NULL。
 * @entry: 输出；调用者持有的目录项缓冲区，不可为 NULL。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 找到条目返回 1，结束返回 0，格式或 I/O 错误返回 -1。
 */
int ext4_next_dirent(const struct ext4_file *dir, uint64_t *cursor, struct ext4_dirent *entry) {
    if (!dir || !cursor || !entry || (dir->mode & 0xf000) != 0x4000) return -1;
    struct inode node;
    if (read_inode(dir->inode, &node)) return -1;
    while (*cursor < node.size) {
        uint64_t logical = *cursor / block_size;
        unsigned pos = (unsigned)(*cursor % block_size);
        if (logical > UINT32_MAX || pos + 8 > block_size ||
            read_file_block(&node, (uint32_t)logical, block)) return -1;
        uint16_t rec = u16(block + pos + 4);
        uint8_t len = block[pos + 6];
        if (rec < 8 || rec % 4 || pos + rec > block_size || len > rec - 8) return -1;
        uint32_t ino = u32(block + pos);
        *cursor += rec;
        if (!ino) continue;
        entry->inode = ino;
        entry->type = block[pos + 7];
        entry->name_len = len;
        kmemcpy(entry->name, block + pos + 8, len);
        entry->name[len] = 0;
        return 1;
    }
    return 0;
}

/**
 * remember_script() - 将发现的测试脚本纳入有界入口目录表。
 * @ino: 输入只读；脚本 inode 编号。
 * @directory: 输入只读；NUL 结尾目录路径，不可为 NULL。
 * @name: 输入只读；长度为 @len 的脚本名称字节，不可为 NULL。
 * @len: 输入只读；名称长度，单位为字节。
 *
 * 容量或路径超限时设置 catalog_overflow，避免发布截断条目。
 * Context: 启动期脚本扫描；不可休眠；调用者须串行化全局目录表。
 */
static void remember_script(uint32_t ino, const char *directory, const char *name, unsigned len) {
    if (script_count >= sizeof(scripts) / sizeof(scripts[0]) || len >= sizeof(scripts[0].name)) {
        log_text("script catalog overflow\n"); catalog_overflow = 1; return;
    }
    size_t directory_len = kstrlen(directory);
    if (directory_len >= sizeof(scripts[0].directory)) {
        log_text("script directory too long\n"); catalog_overflow = 1; return;
    }
    struct entry *e = &scripts[script_count++];
    e->ino = ino;
    kmemcpy(e->directory, directory, directory_len + 1);
    kmemcpy(e->name, name, len);
    e->name[len] = 0;
}

/**
 * scan_dir() - 从真实 EXT4 目录项发现测试脚本和可执行入口。
 * @ino: 输入只读；待扫描目录的 inode 编号。
 * @path: 输入只读；该目录的绝对路径，不可为 NULL。
 * @root: 输入只读；非零表示根目录，需识别 musl/glibc 子目录。
 *
 * 对每条记录检查边界与长度，目录变动须由调用者在扫描期间排除。
 * Context: 启动期测试发现流程；同步块 I/O 不休眠；调用者须串行化脚本目录表更新。
 * Return: 扫描成功返回 0；损坏、目录过大或 I/O 失败返回 -1。
 */
static int scan_dir(uint32_t ino, const char *path, int root) {
    struct inode dir;
    if (read_inode(ino, &dir) || (dir.mode & 0xf000) != 0x4000) return -1;
    unsigned begin = script_count;
    uint32_t candidate_elf = 0;
    char candidate_name[96] = {0};
    uint64_t blocks = (dir.size + block_size - 1) / block_size;
    if (blocks > 4096) return -1;
    for (uint32_t i = 0; i < blocks; i++) {
        if (read_file_block(&dir, i, block)) return -1;
        for (unsigned pos = 0; pos + 8 <= block_size;) {
            uint32_t child = u32(block + pos);
            uint16_t rec = u16(block + pos + 4);
            uint8_t len = block[pos + 6], type = block[pos + 7];
            if (rec < 8 || rec % 4 || pos + rec > block_size || len > rec - 8) {
                log_text("invalid EXT4 directory record\n"); return -1;
            }
            if (child && len) {
                char name[256];
                kmemcpy(name, block + pos + 8, len); name[len] = 0;
                if (root && type == 2) {
                    if (kstrcmp(name, "musl") == 0) root_musl = child;
                    if (kstrcmp(name, "glibc") == 0) root_glibc = child;
                }
                if (type == 1 && kendswith(name, "_testcode.sh")) remember_script(child, path, name, len);
                if (type == 1 && !candidate_elf && len < sizeof(candidate_name) &&
                    !kendswith(name, ".sh")) {
                    candidate_elf = child;
                    kmemcpy(candidate_name, name, len + 1);
                }
            }
            pos += rec;
        }
    }
    log_text("scan "); log_text(path); log_text(" scripts="); log_dec(script_count - begin); log_text("\n");
    for (unsigned i = begin; i < script_count; i++) {
        struct inode script;
        /* 入口已由目录项登记。空脚本合法，诊断读取失败也不阻断其他入口。 */
        if (read_inode(scripts[i].ino, &script)) continue;
        log_text("entry "); log_text(path); log_text(scripts[i].name);
        log_text(" inode="); log_dec(scripts[i].ino);
        log_text(" bytes="); log_dec(script.size); log_text("\n");
    }
    if (candidate_elf) {
        struct inode file;
        if (read_inode(candidate_elf, &file) || !file.size || read_file_block(&file, 0, block)) return 0;
        if (block[0] == 0x7f && block[1] == 'E' && block[2] == 'L' && block[3] == 'F' &&
            block[4] == 2 && u16(block + 18) == HAL_ELF_MACHINE) {
            elf_count++;
            log_text("ELF64 " HAL_ELF_LABEL " "); log_text(path); log_text(candidate_name);
            log_text(" entry="); log_hex((uint64_t)u32(block + 24) | (uint64_t)u32(block + 28) << 32);
            log_text("\n");
        } else {
            log_text("first regular file is not " HAL_ELF_LABEL " ELF: "); log_text(candidate_name); log_text("\n");
        }
    }
    return 0;
}

/**
 * ext4_probe() - 扫描根目录与 libc 子目录中的脚本和 ELF。
 *
 * Context: 文件系统调用上下文；同步块设备轮询不可休眠；调用者必须串行化 EXT4 全局缓存及元数据访问。
 * Return: 发现脚本返回 0；扫描失败或目录溢出返回 -1。ELF 探测只用于诊断。
 */
int ext4_probe(void) {
    if (scan_dir(2, "/", 1)) return -1;
    if (root_musl && scan_dir(root_musl, "/musl/", 0)) return -1;
    if (root_glibc && scan_dir(root_glibc, "/glibc/", 0)) return -1;
    if (catalog_overflow) return -1;
    log_text("total scripts="); log_dec(script_count);
    log_text(" ELF probes="); log_dec(elf_count); log_text("\n");
    if (!script_count) { log_text("no test script found\n"); return -1; }
    return 0;
}
