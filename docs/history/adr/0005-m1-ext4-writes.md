# ADR 0005：在目标 EXT4 布局上直接维护写入元数据

> 早期记录 · `509340a` · [开发历程](../README.md)

## 背景

官方 basic 的 `openat/mkdir/unlink/mmap/munmap` 需要真实文件与目录变化。测试盘是无分区表 raw EXT4，启用了 `metadata_csum` 和 journal；原驱动及文件系统均只读。测例目录和官方 raw 镜像必须保留原样。

校验和字段、目录尾记录和 inode 布局按 [Linux 内核 EXT4 组描述符](https://www.kernel.org/doc/html/latest/filesystems/ext4/group_descr.html)与[动态结构文档](https://kernel.org/doc/html/v6.15/filesystems/ext4/dynamic.html)核对，并用目标镜像的已有校验和实测确认算法。

## 备选方案

1. 对创建/写入返回成功但不保存数据：不能通过重开读取、映射和文件系统一致性检查。
2. 仅做 RAM 文件覆盖层：可验证同次启动语义，但不满足本步要求的 EXT4 块分配、inode 与 extent 写入。
3. 为当前已核实的 EXT4 布局实现位图、inode、目录和内联 extent 写入，更新 `metadata_csum`；在 qcow2 覆盖层上测试并用 `e2fsck -fn` 验证。

## 决策

选择方案 3。块设备提供单扇区读写，EXT4 独占磁盘格式、校验和与分配；syscall 使用路径和文件接口，MM 使用文件 VMA。当前实现拒绝不符合可写布局的镜像，支持目标 basic 的普通文件与目录操作。

## 理由与代价

官方测例的写入、关闭重开、删除后旧 fd 读取、共享映射修改和解除映射都能由真实 inode 数据验证，正常关机后 `e2fsck -fn` 无错误；原始 raw 镜像通过 qcow2 backing 保持未改。代价是尚未实现 journal 事务恢复、任意深度 extent 树扩展、统一页缓存和并发写锁；崩溃或复杂并发写入不在当前通过结论内。后续应在 VFS/缓存层补齐这些机制，不把目标布局的受限实现误称通用 EXT4。
