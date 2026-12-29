# 第一阶段：引导与真实磁盘（M0）

## 阶段目标

让内核从固件入口启动，读取评测提供的真实磁盘，并能发现测试入口、输出诊断和主动关机。此阶段的探针只证明底层路径可用，不代表用户态测例通过。

## 增加了什么

- 建立 OpenSBI S-mode 入口、陷入处理、UART 输出与基于 FDT 的时钟和内存探测。现行入口见 [`kernel_main()`](../../kernel/proc/init.c)，架构实现见 [`arch/riscv64/`](../../kernel/arch/riscv64/)。
- 接入 VirtIO x0 块设备，直接识别无分区表的 EXT4 超级块与目录。相关实现见 [`virtio_blk.c`](../../kernel/drivers/virtio_blk.c) 和 [`ext4.c`](../../kernel/fs/ext4.c)。
- 从磁盘目录项发现脚本入口，并在收尾时同步文件系统、排空串口、请求关机。发现路径在 [`scan_dir()`](../../kernel/fs/ext4.c)，收尾路径在 [`shutdown()`](../../kernel/lib/log.c)。

## 删除或收敛了什么

这一阶段的提交记录没有足够证据证明删除了独立旧模块。开发方式从仅检查启动日志，收敛为“实际读盘、解析目录、发现入口、主动退出”的闭环；探针输出不计为官方通过结果。

## 为什么这样做

评测盘是 raw EXT4，x0 是设备配置 ID，不能假设磁盘有 MBR/GPT，也不能把 x1 当作测试盘。先把设备、文件系统和退出路径接通，后续 syscall 与程序装载才有可复现的输入和结束条件。

## 验证记录

启动、读盘与目录发现见 [M0 追踪](early/traceability.md) 和 [M0 测试报告](early/test-report.md)。原始 serial-m0.log 未收录。

[阶段与提交对照](README.md)
