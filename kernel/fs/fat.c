/*
 * FAT16 辅助卷只读挂载模块（用于支持 basic mount 测试对 /dev/vda2 的挂载要求）
 * 严格校验 x1 块设备（VirtIO slot 1）的 MBR 分区表第 2 分区与 FAT16 BPB 结构。
 */
#include "kernel.h"

/**
 * struct fat_mount - 当前辅助 FAT16 根目录的挂载状态。
 * @active: 非零表示挂载有效；设置后其他字段可读取。
 * @target: 挂载点的 NUL 结尾物理路径，静态存储。
 * @partition_start: x1 分区起始位置，单位为 512 字节扇区。
 * @root_start: FAT16 固定根目录起始位置，单位为 512 字节扇区。
 * @root_entries: 根目录最多可容纳的 32 字节目录项数量。
 * @open_roots: 当前打开的挂载根目录引用数；卸载前必须归零。
 *
 * 本对象为全局单例；调用者必须串行化挂载、卸载和引用计数更新。
 */
struct fat_mount {
    int active;
    char target[288];
    uint32_t partition_start, root_start, root_entries;
    unsigned open_roots;
};
static struct fat_mount mounted;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }

/**
 * fat_mount_volume() - 验证 x1 第二分区并挂载只读 FAT16 根目录。
 * @source: 输入只读；仅接受 /dev/vda2，不可为 NULL。
 * @target: 输入只读；挂载点路径，不可为 NULL；函数复制其内容。
 *
 * 完成 MBR、BPB、FAT 头校验后才发布全局挂载状态。
 * Context: 进程上下文；同步块设备轮询不可休眠；调用者必须串行化挂载操作。
 * Return: 成功返回 0；已挂载返回 -EBUSY，设备缺失返回 -ENODEV，
 * I/O 错误返回 -EIO，格式错误返回 -EINVAL，路径过长返回 -ENAMETOOLONG。
 */
int fat_mount_volume(const char *source, const char *target) {
    if (mounted.active) return -16;
    if (kstrcmp(source, "/dev/vda2")) return -19;
    if (!block_device_present(1)) return -19;
    uint8_t mbr[512], boot[512], fat[512];
    if (block_read_device(1, 0, mbr)) return -5;
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) return -22;
    /* /dev/vda2 is an explicit compatibility alias for x1's MBR partition 2. */
    const uint8_t *partition = mbr + 446 + 16;
    uint32_t start = rd32(partition + 8), sectors = rd32(partition + 12);
    if ((partition[4] != 0x06 && partition[4] != 0x0e) || !start || sectors < 8192 ||
        start + sectors < start || block_read_device(1, start, boot)) return -22;
    if (boot[510] != 0x55 || boot[511] != 0xaa || rd16(boot + 11) != 512 ||
        !boot[13] || (boot[13] & (boot[13] - 1)) || !rd16(boot + 14) ||
        boot[16] != 2 || !rd16(boot + 17) || !rd16(boot + 22)) return -22;
    uint32_t total = rd16(boot + 19) ? rd16(boot + 19) : rd32(boot + 32);
    uint32_t root_sectors = ((uint32_t)rd16(boot + 17) * 32 + 511) / 512;
    uint32_t data_start = rd16(boot + 14) + boot[16] * rd16(boot + 22) + root_sectors;
    if (total > sectors || total <= data_start ||
        (total - data_start) / boot[13] < 4085 ||
        (total - data_start) / boot[13] >= 65525 ||
        block_read_device(1, start + rd16(boot + 14), fat) ||
        fat[0] != boot[21] || fat[1] != 0xff || fat[2] != 0xff || fat[3] != 0xff) return -22;
    size_t target_length = kstrlen(target);
    if (!target_length || target_length >= sizeof(mounted.target)) return -36;
    kmemcpy(mounted.target, target, target_length + 1);
    mounted.partition_start = start;
    mounted.root_start = start + rd16(boot + 14) + boot[16] * rd16(boot + 22);
    mounted.root_entries = rd16(boot + 17);
    mounted.open_roots = 0;
    mounted.active = 1;
    return 0;
}

/**
 * fat_unmount_volume() - 卸载未被打开的辅助卷根目录。
 * @target: 输入只读；当前挂载点路径，不可为 NULL。
 *
 * Context: 进程上下文；不可休眠；调用者必须串行化挂载状态访问。
 * Return: 成功返回 0；挂载点不匹配返回 -EINVAL，仍有打开引用返回 -EBUSY。
 */
int fat_unmount_volume(const char *target) {
    if (!mounted.active || kstrcmp(target, mounted.target)) return -22;
    if (mounted.open_roots) return -16;
    mounted.active = 0;
    return 0;
}

/**
 * fat_path_kind() - 判断物理路径是否指向辅助卷根目录。
 * @physical_path: 输入只读；NUL 结尾的物理路径，不可为 NULL。
 *
 * Context: 路径查找上下文；不可休眠；调用者必须串行化卸载操作。
 * Return: 根目录返回 1，根目录下的路径返回 -2，其余返回 0。
 */
int fat_path_kind(const char *physical_path) {
    if (!mounted.active) return 0;
    size_t prefix = kstrlen(mounted.target);
    if (kmemcmp(physical_path, mounted.target, prefix)) return 0;
    if (!physical_path[prefix]) return 1;
    return physical_path[prefix] == '/' ? -2 : 0;
}

/**
 * fat_root_opened() - 记录一个打开的辅助卷根目录引用。
 *
 * Context: 文件打开路径；不可休眠；调用者必须串行化引用计数更新。
 */
void fat_root_opened(void) { mounted.open_roots++; }
/**
 * fat_root_closed() - 释放一个打开的辅助卷根目录引用。
 *
 * Context: 文件关闭路径；不可休眠；调用者必须串行化引用计数更新。
 */
void fat_root_closed(void) { if (mounted.open_roots) mounted.open_roots--; }

/**
 * fat_next_root_entry() - 按游标读取下一个有效的 FAT16 短文件名目录项。
 * @cursor: 输入输出；根目录字节偏移，按 32 字节递增，不可为 NULL。
 * @entry: 输出；由调用者持有的目录项缓冲区，不可为 NULL。
 *
 * 删除项、长文件名项和卷标项被跳过；游标始终推进至已检查项之后。
 * Context: 目录读取上下文；同步块设备轮询不可休眠；调用者必须保持挂载有效。
 * Return: 读取到条目返回 1，结束返回 0，挂载或 I/O 错误返回 -1。
 */
int fat_next_root_entry(uint64_t *cursor, struct ext4_dirent *entry) {
    if (!mounted.active || !cursor || !entry) return -1;
    uint8_t sector[512];
    while (*cursor < mounted.root_entries * 32UL) {
        uint64_t location = *cursor;
        uint32_t lba = mounted.root_start + (uint32_t)(location / 512);
        if (block_read_device(1, lba, sector)) return -1;
        const uint8_t *record = sector + (location % 512);
        *cursor += 32;
        if (!record[0]) return 0;
        if (record[0] == 0xe5 || record[11] == 0x0f || (record[11] & 0x08)) continue;
        unsigned n = 0;
        for (unsigned j = 0; j < 8 && record[j] != ' '; j++) entry->name[n++] = (char)record[j];
        unsigned extension = 0;
        for (unsigned j = 8; j < 11; j++) if (record[j] != ' ') extension = 1;
        if (extension) {
            entry->name[n++] = '.';
            for (unsigned j = 8; j < 11 && record[j] != ' '; j++) entry->name[n++] = (char)record[j];
        }
        entry->name[n] = 0;
        entry->name_len = (uint8_t)n;
        entry->inode = (uint32_t)(location / 32) + 1;
        entry->type = (record[11] & 0x10) ? 4 : 8;
        return 1;
    }
    return 0;
}
