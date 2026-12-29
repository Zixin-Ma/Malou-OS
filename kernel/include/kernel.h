/*
 * 内核公共对象与跨子系统接口声明。
 * 所属子系统：启动、文件系统、ELF 装载、MM、用户态与组驱动。
 * 调用者须遵守各实现中的对象生命周期和串行化要求；架构操作通过 HAL 提供。
 */
#ifndef KERNEL_H
#define KERNEL_H
#include <stdint.h>
#include <stddef.h>
#include <hal/hal.h>
#include "errno.h"
#include "page.h"

void *kmemcpy(void *dst, const void *src, size_t n);
int kmemcmp(const void *a, const void *b, size_t n);
void *kmemset(void *dst, int value, size_t n);
int kstrcmp(const char *a, const char *b);
size_t kstrlen(const char *s);
int kendswith(const char *name, const char *suffix);
/* RTC anchored wall clock including clock_settime adjustments. */
uint64_t realtime_nanoseconds(void);
void log_text(const char *s);
void log_hex(uint64_t n);
void log_dec(uint64_t n);
void log_flush(void);
size_t log_copy(char *dst, size_t capacity, int clear);
void console_putc(char c);
void console_drain(void);
#ifdef MALOU_SHELL
int console_try_getc(void);
int run_interactive_shell(void);
#endif
void shutdown(int failed) __attribute__((noreturn));
void kernel_main(uint64_t hart, const void *fdt) __attribute__((noreturn));

/* 64 KiB fits a single contiguous virtio descriptor on the target. */
#define BLOCK_MAX_SECTORS 128U
int block_init(void);
int block_read(uint64_t sector, void *buf);
int block_write(uint64_t sector, const void *buf);
int block_read_n(uint64_t sector, void *buf, unsigned sectors);
int block_write_n(uint64_t sector, const void *buf, unsigned sectors);
void block_handle_irq(void);
int block_flush(void);
int block_read_device(unsigned device, uint64_t sector, void *buf);
int block_device_present(unsigned device);
struct ext4_dirent;
int fat_mount_volume(const char *source, const char *target);
int fat_unmount_volume(const char *target);
int fat_path_kind(const char *physical_path);
void fat_root_opened(void);
void fat_root_closed(void);
int fat_next_root_entry(uint64_t *cursor, struct ext4_dirent *entry);
int ext4_init(void);
int ext4_probe(void);
int ext4_discovered_script(unsigned index, char *path, size_t capacity);
/**
 * struct ext4_file - 已查找 inode 的公开元数据快照。
 * @inode: EXT4 inode 编号；由文件系统查找产生。
 * @nlink: 快照中的目录项引用数。
 * @blocks: 已分配空间，单位为 512 字节扇区。
 * @atime: 最近访问时间，单位为 Unix 秒。
 * @mtime: 最近修改时间，单位为 Unix 秒。
 * @ctime: 最近状态变更时间，单位为 Unix 秒。
 * @mode: 文件类型与权限位掩码。
 * @size: 文件逻辑长度，单位为字节。
 *
 * 调用者持有此值；修改文件后应使用文件系统接口刷新快照。
 */
struct ext4_file {
    uint32_t inode, nlink, blocks;
    uint64_t atime, mtime, ctime;
    uint16_t mode;
    uint64_t size;
};
int ext4_open_path(const char *absolute_path, struct ext4_file *file);
int ext4_lookup_child(uint32_t parent_ino, const char *name, size_t name_len, struct ext4_file *out);
int ext4_stat_inode(uint32_t inode, struct ext4_file *file);
int ext4_create_path(const char *absolute_path, unsigned mode, struct ext4_file *file);
int ext4_unlink_path(const char *absolute_path, unsigned flags);
int ext4_rename_path(const char *old_path, const char *new_path);
int ext4_set_times_inode(uint32_t inode, uint64_t atime, uint64_t mtime);
int ext4_chmod_inode(uint32_t ino, uint16_t mode);
int vfs_inode_referenced(uint32_t ino);
int ext4_truncate_file(struct ext4_file *file);
int ext4_write_file(struct ext4_file *file, uint64_t offset, const void *src, size_t count);
int ext4_sync(void);
int ext4_flush(void);
void ext4_cache_stats(uint64_t out[3]);
void ext4_statfs(uint64_t fields[15]);
int ext4_read_link(uint32_t ino, void *dst, size_t count);
int ext4_read_file(const struct ext4_file *file, uint64_t offset, void *dst, size_t count);
/**
 * struct ext4_dirent - 一次目录遍历返回的条目。
 * @inode: 目录项指向的 inode 编号。
 * @type: EXT4 目录项类型编码。
 * @name_len: 名称长度，单位为字节，不含结尾 NUL。
 * @name: NUL 结尾名称，由调用者持有的缓冲区保存。
 */
struct ext4_dirent { uint32_t inode; uint8_t type, name_len; char name[256]; };
int ext4_next_dirent(const struct ext4_file *dir, uint64_t *cursor, struct ext4_dirent *entry);

#define ELF_MAX_SEGMENTS 16
/**
 * struct elf_segment - 已验证的一个 ELF PT_LOAD 段。
 * @offset: 文件内起始偏移，单位为字节。
 * @vaddr: 未加装载偏移的目标虚拟地址，单位为字节。
 * @filesz: 文件中有效数据长度，单位为字节。
 * @memsz: 内存映射长度，单位为字节，须不小于 @filesz。
 * @align: ELF 指定的对齐量，单位为字节；0 表示无额外约束。
 * @flags: ELF PF_R/PF_W/PF_X 权限位掩码。
 */
struct elf_segment {
    uint64_t offset, vaddr, filesz, memsz, align;
    uint32_t flags;
};
/**
 * struct elf_image - ELF 镜像检查结果及有界段清单。
 * @file: 镜像对应的 EXT4 文件快照。
 * @vnode: 镜像所属 VFS inode 指针；文件系统查找失败时为 NULL，调用者须保持其有效。
 * @entry: ELF 入口虚拟地址，尚未加 load bias，单位为字节。
 * @phdr_vaddr: 程序头表虚拟地址，尚未加 load bias，单位为字节。
 * @image_end: 最高段结束虚拟地址，单位为字节。
 * @type: ELF 文件类型，当前接受 ET_EXEC 或 ET_DYN。
 * @phnum: ELF 程序头条目数。
 * @float_abi: 目标架构浮点 ABI 标记；从 ELF 头提取的低位编码。
 * @segment_count: @segments 中有效 PT_LOAD 段数，最大 ELF_MAX_SEGMENTS。
 * @interpreter: NUL 结尾 PT_INTERP 路径；首字节为 NUL 表示无解释器。
 * @segments: 按文件程序头顺序保存的段描述；仅前 @segment_count 项有效。
 */
struct elf_image {
    struct ext4_file file;
    struct vfs_inode *vnode;
    uint64_t entry, phdr_vaddr, image_end;
    uint16_t type, phnum;
    uint8_t float_abi;
    uint8_t demand_load; /* 批量启动可按需映射只读整页，默认预装入 */
    unsigned segment_count;
    char interpreter[128];
    struct elf_segment segments[ELF_MAX_SEGMENTS];
};
struct mm;
int elf_inspect(const char *path, struct elf_image *out);
int elf_map_image(struct mm *mm, const struct elf_image *image, uint64_t bias, uint64_t *entry);

/**
 * struct vma - 一个半开用户虚拟地址授权区间。
 * @start: 页对齐起始地址，单位为字节。
 * @end: 页对齐排他上界，单位为字节。
 * @prot: MM_READ/MM_WRITE/MM_EXEC 权限位掩码。
 * @kind: VMA_ANON 或 VMA_FILE。
 * @is_stack: 由 exec 建立的用户栈，拆分、移动后仍独立于普通数据映射。
 * @user_prot: 用户请求的原始 PROT 位，最高位标记特殊零设备映射。
 * @file: 文件映射时的文件元数据快照；匿名映射时不使用。
 * @vnode: 文件页缓存 inode 引用；匿名映射为 NULL，VMA 销毁时释放。
 * @file_offset: 映射起点对应的文件偏移，单位为字节。
 * @shared: 非零表示共享映射；零表示私有映射。
 *
 * 由所属 mm 的 @vmas 数组持有；调用者必须串行化地址空间修改。
 */
struct vma {
    uint64_t start, end, prot;
    uint8_t policy; /* VM_LOCKED, VM_DONTFORK, VM_WIPEONFORK */
    unsigned kind;
    uint8_t user_prot;
    uint8_t is_stack;
    uint8_t shared_no_write; /* 创建时不具备升级为共享可写映射的权限 */
    struct ext4_file file;
    struct vfs_inode *vnode;
    uint64_t file_offset;
    unsigned shared;
};
/**
 * struct mm - 进程地址空间的页表与 VMA 状态。
 * @pt: 页表句柄；由 mm_create() 创建，mm_destroy() 销毁。
 * @vmas: 有界 VMA 数组；仅前 @vma_count 项有效。
 * @vma_count: 当前有效区间数，范围为 0 至 128。
 * @mmap_hint: 最近映射后的建议地址，单位为字节。
 * @brk_base: 堆允许增长的起始地址，单位为字节。
 * @brk_current: 当前字节粒度 break 地址，单位为字节。
 * @signal_trampoline: 用户态信号返回跳板地址，单位为字节；0 表示未设置。
 * @locked_bytes: mlock 路径记录的锁定范围字节数；当前不表示物理页 pin。
 * @heap_vma: 堆区间在 @vmas 中的索引；-1 表示尚未创建。
 * @last_vma: 最近命中的 VMA 索引；-1 表示缓存失效。
 *
 * 调用者持有对象并负责串行化 VMA、页表和页帧引用的访问。
 */
struct mm {
    struct hal_page_table pt;
    struct vma vmas[128];
    unsigned vma_count;
    uint64_t mmap_hint, brk_base, brk_current, signal_trampoline;
    uint64_t locked_bytes;
    unsigned lock_future; /* 1 for immediate fault-in, 2 for MCL_ONFAULT */
    uint64_t resident_pages, peak_resident_pages;
    int heap_vma;
    int last_vma;
    struct vfs_inode *executable; /* One reference for the lifetime of this address space */
    struct uffd_context *uffds; /* 借用 fd 所有的注册表，fork 不复制 */
};
int uffd_registered(struct mm *mm, uint64_t address);
int uffd_unmap(struct mm *mm, uint64_t start, uint64_t end);
void uffd_detach_mm(struct mm *mm);
int vm_init(const void *fdt);
void *frame_alloc(void);
void frame_release(void *page);
void vm_memory_kib(uint64_t *total, uint64_t *free);
int mm_create(struct mm *out);
int mm_clone_copy(const struct mm *source, struct mm *destination);
void mm_destroy(struct mm *mm);
int mm_map_user(struct mm *mm, uint64_t va, void *page, uint64_t flags);
void *mm_lookup_user(const struct mm *mm, uint64_t va);
void *mm_user_access(const struct mm *mm, uint64_t va, uint64_t flags);
#ifndef CONFIG_PAGE_STEAL
#define CONFIG_PAGE_STEAL 0
#endif

/**
 * struct vm_steal_stats - 条件页转移的运行计数快照。
 * @attempt: 尝试次数。
 * @success: 成功转移次数。
 * @fallback: 条件不满足或转移失败次数。
 * @shootdown_ipi: HAL 记录的远端 TLB 失效请求次数。
 *
 * 按值复制给调用者；并发读取不保证所有字段来自同一时刻。
 */
struct vm_steal_stats {
    uint64_t attempt;
    uint64_t success;
    uint64_t fallback;
    uint64_t shootdown_ipi;
};

int vm_steal_page(struct mm *src_mm, uint64_t src_va, struct mm *dst_mm, uint64_t dst_va);
void vm_steal_get_stats(struct vm_steal_stats *out);
void mm_activate(const struct mm *mm);
int mm_add_vma(struct mm *mm, uint64_t start, uint64_t end, uint64_t prot,
               unsigned kind, const struct ext4_file *file, uint64_t file_offset);
int mm_add_stack(struct mm *mm, uint64_t start, uint64_t end);
int mm_reserve_anon(struct mm *mm, uint64_t length, uint64_t prot, uint64_t *address);
int mm_map_shm(struct mm *mm, void **pages, unsigned npages, uint64_t prot, uint64_t *address);
void shm_mapping_changed(void *page, int attached);
int mm_reserve_file(struct mm *mm, uint64_t length, uint64_t prot,
                    const struct ext4_file *file, uint64_t offset, int shared,
                    uint64_t *address);
int mm_reserve_vnode(struct mm *mm, uint64_t length, uint64_t prot,
                     struct vfs_inode *vnode, uint64_t offset, int shared,
                     uint64_t *address);
int mm_reserve_fixed(struct mm *mm, uint64_t address, uint64_t length,
                     uint64_t prot, const struct ext4_file *file,
                     uint64_t offset, int shared);
int mm_reserve_fixed_vnode(struct mm *mm, uint64_t address, uint64_t length,
                           uint64_t prot, struct vfs_inode *vnode,
                           uint64_t offset, int shared);
int mm_unmap(struct mm *mm, uint64_t address, uint64_t length);
int mm_protect(struct mm *mm, uint64_t address, uint64_t length, uint64_t prot);
int mm_msync(struct mm *mm, uint64_t address, uint64_t length, unsigned flags);
enum { VM_LOCKED = 1U, VM_DONTFORK = 2U, VM_WIPEONFORK = 4U, VM_NODUMP = 8U };
int mm_mlock(struct mm *mm, uint64_t address, uint64_t length, int prefault, uint64_t limit);
int mm_lock_all(struct mm *mm, unsigned flags, uint64_t limit);
int mm_advise(struct mm *mm, uint64_t address, uint64_t length, int advice);
int mm_has_vma(struct mm *mm, uint64_t va);
int mm_mremap(struct mm *mm, uint64_t old_addr, uint64_t old_size,
              uint64_t new_size, unsigned flags, uint64_t new_addr,
              uint64_t lock_limit, uint64_t *out_addr);
int mm_fault(struct mm *mm, uint64_t address, uint64_t access);
uint64_t mm_brk(struct mm *mm, uint64_t requested, uint64_t limit);

#define VMA_ANON 0U
#define VMA_FILE 1U

#define MM_READ  HAL_PTE_R
#define MM_WRITE HAL_PTE_W
#define MM_EXEC  HAL_PTE_X
int user_set_mm(struct mm *mm);
void *user_kernel_stack_top(void);
void user_set_root(const char *physical_root);
void user_set_cwd(const char *logical_cwd);
void user_set_comm(const char *name);
void user_set_deadline_ticks(uint64_t deadline);
struct trap_frame *user_trap(struct trap_frame *frame);

/**
 * struct exec_state - 构建完成且尚未提交的进程镜像。
 * @mm: 新地址空间；成功后由调用者接管并最终销毁。
 * @entry: 首条用户态指令地址；动态镜像时为解释器入口。
 * @stack: 16 字节对齐的初始用户栈指针，单位为字节。
 * @brk: 主程序映像末端的初始 break，单位为字节。
 */
struct exec_state {
    struct mm mm;
    uint64_t entry, stack, brk;
};
int exec_prepare(const char *physical_path, const char *interpreter_root, struct exec_state *out);
int exec_prepare_batch(const char *path, const char *interpreter_root,
                       const char *const *argv, unsigned argc,
                       const char *const *envp, unsigned envc, struct exec_state *out);
int exec_prepare_args(const char *physical_path, const char *interpreter_root,
                      const char *const *argv, unsigned argc,
                      const char *const *envp, unsigned envc, struct exec_state *out);
int run_basic_groups(int nested_only);
int run_m2_groups(int nested_only);
int run_m3_groups(int nested_only);
int run_m4_groups(void);
int run_default_groups(void);

#endif
