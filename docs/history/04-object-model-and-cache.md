# 第四阶段：对象模型与缓存重构（R1–R2）

## 阶段目标

把任务、文件、物理页和缓存从固定数组及重复扫描路径，整理为有明确引用和所有权的对象模型，降低常见文件操作成本。

## 增加了什么

- R1 引入侵入式链表、页式 slab、按需分块 fd 表、实时优先级位图、排序睡眠链和 PID/Futex 哈希桶。见 [`list.h`](../../kernel/include/list.h)、[`slab.c`](../../kernel/mm/slab.c)、[`core.c`](../../kernel/syscall/core.c)。
- R2 用 `struct page` 记录引用、映射、pin 与缓存归属，加入统一文件页缓存、Dentry/Inode 缓存、tmpfs 和挂载路由。见 [`page.h`](../../kernel/include/page.h)、[`pagecache.c`](../../kernel/mm/pagecache.c)、[`dcache.c`](../../kernel/fs/dcache.c)、[`vfs.c`](../../kernel/fs/vfs.c)。
- 文件读写与映射改为共享权威页的路径，减少同一 inode 数据的重复装载和陈旧副本。

## 删除或收敛了什么

`frame_refs[]` 由页描述符数组取代；固定容量对象池与全任务表扫描被按页分配、哈希或位图查询替换。对目录和文件内容的多份缓存逐步收敛到 inode、dentry 和 page cache 各自的职责。删除与替换的具体范围应以相应提交的 diff 为准。

## 为什么这样做

高频的 `open/stat/read/fork` 不应反复遍历全部任务、描述符或目录，也不能让 read/write/mmap 各自维护互不一致的文件页。明确 mapcount、引用与 pin 后，COW、回收和后续选择性页转移才有可检查的前提。

## 验证记录

R1/R2 的功能与基准记录见 [逐轮进度](../progress.md)，跨阶段性能数据的可比性限制见 [性能设计证据](../optimization/README.md)。本轮未复测。

[阶段与提交对照](README.md)
