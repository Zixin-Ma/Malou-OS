/*
 * ELF64 RISC-V 可执行文件解析与映射模块
 * 负责校验 ELF 头与程序头表（PT_LOAD/PT_PHDR/PT_INTERP），并按 load bias 映射到用户地址空间。
 */
#include "kernel.h"
#include "vfs.h"

/**
 * elf_read_bytes() - 从镜像实际所属的文件系统读取指定区间。
 * @img: 输入只读；有效 ELF 镜像，不可为 NULL；调用期间保持 vnode 有效。
 * @off: 输入只读；文件起始字节偏移。
 * @dst: 输出；调用者持有的可写缓冲区，不可为 NULL。
 * @n: 输入只读；期望读取的字节数。
 *
 * Context: ELF 装载流程；底层同步设备轮询不可休眠；调用者须保证镜像不被并发释放。
 * Return: 实际读取字节数；底层文件系统的错误码原样返回。
 */
static int elf_read_bytes(const struct elf_image *img, uint64_t off, void *dst, size_t n) {
    if (img->vnode) {
        if (img->vnode->fs_type == VFS_FS_TMPFS) return tmpfs_read(img->vnode, off, dst, n);
        return vfs_ext4_read(img->vnode, off, dst, n);
    }
    return ext4_read_file(&img->file, off, dst, n);
}

/* 小端序基础读取辅助函数 */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

/* 解析 ELF64 RISC-V 文件：提取入口地址、PT_LOAD 段、PT_INTERP 路径与 PHDR 虚拟地址 */
/**
 * elf_inspect() - 验证 ELF64 RISC-V 镜像并提取装载信息。
 * @path: 输入只读；测试盘上的绝对路径，不可为 NULL。
 * @out: 输出；调用者持有的镜像描述符，不可为 NULL。
 *
 * 程序头须位于文件内；PT_INTERP 必须是有界的绝对路径。
 * Context: 进程装载上下文；同步 EXT4 读取不可休眠；调用者必须串行化文件系统访问。
 * Return: 有效镜像返回 0；格式、范围或读取错误返回 -1。
 */
int elf_inspect(const char *path, struct elf_image *out) {
    uint8_t eh[64], ph[56];
    if (!out || !path) return -1;
    out->vnode = NULL;
    out->demand_load = 0;
    char rel[256];
    struct vfs_mount *mnt = vfs_find_mount(path, rel, sizeof(rel));
    if (mnt && mnt->fs_type == VFS_FS_TMPFS) {
        if (tmpfs_lookup(mnt, rel, &out->vnode)) return -1;
        kmemset(&out->file, 0, sizeof(out->file));
        out->file.inode = (uint32_t)out->vnode->ino;
        out->file.mode = out->vnode->mode;
        out->file.size = out->vnode->size;
    } else if (vfs_ext4_lookup_path(path, &out->vnode) == 0 && out->vnode) {
        out->file = out->vnode->ext4;
        out->file.size = out->vnode->size;
    } else {
        if (ext4_open_path(path, &out->file)) return -1;
    }
    if (elf_read_bytes(out, 0, eh, sizeof(eh)) != sizeof(eh)) return -1;
    if (eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' ||
        eh[4] != 2 || eh[5] != 1 || eh[6] != 1 || rd16(eh + 18) != HAL_ELF_MACHINE ||
        rd16(eh + 52) != 64 || (rd16(eh + 16) != 2 && rd16(eh + 16) != 3)) return -1;
    out->type = rd16(eh + 16);
    out->float_abi = rd32(eh + 48) & 0x6; /* RISC-V ELF psABI 浮点调用约定 */
    out->entry = rd64(eh + 24);
    uint64_t phoff = rd64(eh + 32);
    out->phnum = rd16(eh + 56);
    uint16_t entsize = rd16(eh + 54);
    if (!out->phnum || out->phnum > 64 || entsize != sizeof(ph) ||
        phoff > out->file.size || (uint64_t)out->phnum * entsize > out->file.size - phoff) return -1;
    out->segment_count = 0;
    out->interpreter[0] = 0;
    out->phdr_vaddr = 0;
    out->image_end = 0;
    int have_phdr = 0, phdr_from_load = 0;
    for (unsigned i = 0; i < out->phnum; i++) {
        if (elf_read_bytes(out, phoff + (uint64_t)i * entsize, ph, sizeof(ph)) != sizeof(ph)) return -1;
        uint32_t kind = rd32(ph), flags = rd32(ph + 4);
        uint64_t offset = rd64(ph + 8), vaddr = rd64(ph + 16);
        uint64_t filesz = rd64(ph + 32), memsz = rd64(ph + 40), align = rd64(ph + 48);
        if (kind == 6) { out->phdr_vaddr = vaddr; have_phdr = 1; }
        if (kind == 3) {
            if (out->interpreter[0] || !filesz || filesz >= sizeof(out->interpreter) ||
                offset > out->file.size || filesz > out->file.size - offset ||
                elf_read_bytes(out, offset, out->interpreter, (size_t)filesz) != (int)filesz ||
                out->interpreter[filesz - 1] != 0 || out->interpreter[0] != '/') return -1;
        }
        if (kind != 1) continue;
        if (out->segment_count == ELF_MAX_SEGMENTS || filesz > memsz ||
            offset > out->file.size || filesz > out->file.size - offset ||
            vaddr + memsz < vaddr || (align && ((align & (align - 1)) ||
            ((vaddr - offset) & (align - 1))))) return -1;
        out->segments[out->segment_count++] = (struct elf_segment){offset, vaddr, filesz, memsz, align, flags};
        if (vaddr + memsz > out->image_end) out->image_end = vaddr + memsz;
        if (!have_phdr && phoff >= offset && phoff - offset < filesz &&
            (uint64_t)out->phnum * entsize <= filesz - (phoff - offset)) {
            out->phdr_vaddr = vaddr + (phoff - offset);
            phdr_from_load = 1;
        }
    }
    if (!out->segment_count || (!have_phdr && !phdr_from_load)) return -1;
    return 0;
}

/* 只有独占地址区间、页对齐且有完整文件数据的只读前缀可延后装载。
 * elf_inspect 已检查原始虚拟地址和文件范围，重叠判断无需叠加 bias。
 * 非整页尾部、BSS 及共享边界仍走原先的装载和权限合并路径。 */
static uint64_t elf_demand_bytes(const struct elf_image *image, const struct elf_segment *s) {
    if (!image->vnode || image->vnode->fs_type != VFS_FS_EXT4 ||
        !(s->flags & (4 | 1)) || (s->flags & 2) ||
        ((s->vaddr | s->offset) & (HAL_PAGE_SIZE - 1))) return 0;
    uint64_t len = s->filesz & ~(HAL_PAGE_SIZE - 1);
    if (!len) return 0;
    for (unsigned i = 0; i < image->segment_count; i++) {
        const struct elf_segment *other = &image->segments[i];
        if (other != s && other->memsz && other->vaddr < s->vaddr + len &&
            other->vaddr + other->memsz > s->vaddr) return 0;
    }
    return len;
}

/**
 * elf_map_image() - 按 load bias 装载 PT_LOAD 并登记页权限。
 * @mm: 输入输出；新进程的有效地址空间，不可为 NULL。
 * @image: 输入只读；已由 elf_inspect() 验证的镜像，不可为 NULL。
 * @bias: 输入只读；页对齐装载偏移，单位为字节。
 * @entry: 输出；装载后的主程序入口虚拟地址，不可为 NULL。
 *
 * 共享边界页只映射一次，最终权限由覆盖该页的段权限合并得到。
 * Context: 进程装载上下文；同步文件读取不可休眠；调用者必须独占 @mm。
 * Return: 成功返回 0；地址、分配、读取或映射失败返回 -1。
 */
int elf_map_image(struct mm *mm, const struct elf_image *image, uint64_t bias, uint64_t *entry) {
    if (!mm || !image || !entry || (bias & (HAL_PAGE_SIZE - 1)) || image->entry + bias < image->entry) return -1;
    uint64_t boundaries[ELF_MAX_SEGMENTS * 2];
    uint64_t demand[ELF_MAX_SEGMENTS] = {0};
    unsigned boundary_count = 0;
    for (unsigned i = 0; i < image->segment_count; i++) {
        const struct elf_segment *s = &image->segments[i];
        if (s->memsz == 0) continue;
        if (s->vaddr + bias < s->vaddr || s->vaddr + bias + s->memsz < s->vaddr + bias ||
            s->vaddr + bias + s->memsz > (1UL << 38)) return -1;
        uint64_t first = (s->vaddr + bias) & ~(HAL_PAGE_SIZE - 1);
        uint64_t last = (s->vaddr + bias + s->memsz + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
        boundaries[boundary_count++] = first;
        boundaries[boundary_count++] = last;
        uint64_t prot = 0;
        if (s->flags & 4) prot |= MM_READ;
        if (s->flags & 2) prot |= MM_READ | MM_WRITE;
        if (s->flags & 1) prot |= MM_EXEC;
        /* 检查该段是否可安全复用统一页缓存（仅限 EXT4 持久化文件的只读/可执行整页且无跨段可写重叠） */
        int can_share_pc = (image->vnode && image->vnode->fs_type == VFS_FS_EXT4 &&
                            !(s->flags & 2) &&
                            (((s->vaddr + bias) & (HAL_PAGE_SIZE - 1)) == (s->offset & (HAL_PAGE_SIZE - 1))));
        uint64_t seg_start = s->vaddr + bias;
        uint64_t seg_file_end = seg_start + s->filesz;
        if (image->demand_load) demand[i] = elf_demand_bytes(image, s);
        for (uint64_t va = first + demand[i]; va < last; va += HAL_PAGE_SIZE) {
            if (mm_lookup_user(mm, va)) continue;
            int shared_page = 0;
            if (can_share_pc && va >= seg_start && va + HAL_PAGE_SIZE <= seg_file_end) {
                /* 确认无其他可写段覆盖本页 */
                int writable_overlap = 0;
                for (unsigned j = 0; j < image->segment_count; j++) {
                    const struct elf_segment *o = &image->segments[j];
                    if (!o->memsz || !(o->flags & 2)) continue;
                    uint64_t of = (o->vaddr + bias) & ~(HAL_PAGE_SIZE - 1);
                    uint64_t ol = (o->vaddr + bias + o->memsz + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
                    if (va >= of && va < ol) { writable_overlap = 1; break; }
                }
                if (!writable_overlap) {
                    uint64_t foff = s->offset + (va - seg_start);
                    if (foff + HAL_PAGE_SIZE <= image->vnode->size) {
                        struct page *pc = pagecache_get_or_read(image->vnode, foff >> HAL_PAGE_SHIFT, 0);
                        if (pc) {
                            if (mm_map_user(mm, va, page_to_phys(pc), prot & ~MM_WRITE)) {
                                page_put(pc);
                                log_text("ELF pc page map failed at "); log_hex(va); log_text("\n");
                                return -1;
                            }
                            shared_page = 1;
                        }
                    }
                }
            }
            if (shared_page) continue;
            void *page = frame_alloc();
            if (!page) { log_text("ELF frame allocation failed\n"); return -1; }
            if (mm_map_user(mm, va, page, prot)) {
                log_text("ELF page map failed at "); log_hex(va); log_text("\n");
                frame_release(page); return -1;
            }
        }
        uint64_t pos = demand[i];
        while (pos < s->filesz) {
            uint64_t va = s->vaddr + bias + pos;
            void *dst = mm_lookup_user(mm, va);
            size_t n = HAL_PAGE_SIZE - (size_t)(va & (HAL_PAGE_SIZE - 1));
            if (n > s->filesz - pos) n = (size_t)(s->filesz - pos);
            if (!dst) {
                log_text("ELF segment unmapped at offset "); log_hex(s->offset + pos);
                log_text("\n"); return -1;
            }
            struct page *p = phys_to_page((void *)((uintptr_t)dst & ~(HAL_PAGE_SIZE - 1)));
            if (p && p->mapping == image->vnode) {
                pos += n;
                continue;
            }
            if (elf_read_bytes(image, s->offset + pos, dst, n) != (int)n) {
                log_text("ELF segment read failed at offset "); log_hex(s->offset + pos);
                log_text("\n"); return -1;
            }
            pos += n;
        }
    }
    for (unsigned i = 1; i < boundary_count; i++) {
        uint64_t value = boundaries[i];
        unsigned j = i;
        while (j && boundaries[j - 1] > value) {
            boundaries[j] = boundaries[j - 1];
            j--;
        }
        boundaries[j] = value;
    }
    for (unsigned i = 0; i + 1 < boundary_count; i++) {
        uint64_t first = boundaries[i], last = boundaries[i + 1];
        if (first == last) continue;
        uint64_t prot = 0;
        for (unsigned j = 0; j < image->segment_count; j++) {
            const struct elf_segment *s = &image->segments[j];
            if (!s->memsz) continue;
            uint64_t segment_first = (s->vaddr + bias) & ~(HAL_PAGE_SIZE - 1);
            uint64_t segment_last = (s->vaddr + bias + s->memsz + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
            if (first >= segment_last || last <= segment_first) continue;
            if (s->flags & 4) prot |= MM_READ;
            if (s->flags & 2) prot |= MM_READ | MM_WRITE;
            if (s->flags & 1) prot |= MM_EXEC;
            if (demand[j] && first == segment_first) {
                uint64_t end = first + demand[j];
                if (end > last || mm_add_vma(mm, first, end, prot, VMA_FILE,
                                             &image->file, s->offset)) return -1;
                first = end;
                break; /* 完整页与其他段不重叠，剩余区间结束于下一个段边界。 */
            }
        }
        if (!prot || first == last) continue;
        if (mm_add_vma(mm, first, last, prot, VMA_ANON, 0, 0)) {
            log_text("ELF VMA add failed at "); log_hex(first); log_text("\n");
            return -1;
        }
        for (uint64_t va = first; va < last; va += HAL_PAGE_SIZE)
            if (hal_pt_protect(&mm->pt, va, prot | HAL_PTE_U)) {
                log_text("ELF page protect failed at "); log_hex(va); log_text("\n");
                return -1;
            }
    }
    *entry = image->entry + bias;
    /* 普通 exec 保持原有装载路径，按需装载时在提交前验证入口。 */
    if (image->demand_load ? mm_fault(mm, *entry, MM_EXEC) : !mm_lookup_user(mm, *entry)) {
        log_text("ELF entry unmapped at "); log_hex(*entry); log_text("\n");
        return -1;
    }
    hal_icache_sync();
    return 0;
}
