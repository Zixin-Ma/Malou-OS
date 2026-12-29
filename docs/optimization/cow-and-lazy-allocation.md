# 写时复制与匿名映射

[内存实现](../../kernel/mm/vm.c) · [系统调用](../../kernel/syscall/proc.c) · [本轮串口摘录](../evidence/memory-575e39d.txt)

## 要验证的行为

- [COW 用例](../../tools/m2-cow-probe.c)在 fork 前把全局变量和私有匿名页分别写为 `0x12345678` 和 `0xabcdef`。子进程写入 `0xfeedbeef`、`0xdeadbeef`，再通过 gettimeofday 让内核写回用户缓冲区。子进程检查新值，父进程等待后检查两个原值及时间缓冲区的零值。这样能同时发现用户指令和内核 copyout 破坏隔离的问题。
- [匿名映射用例](../../tools/verification/lazy.c)先记录单次 270 MiB 申请的返回值。随后同时持有两个各 135 MiB 的私有匿名区，分别在偏移 0、67 MiB 和最后一个字节检查初始零值，再写入不同标记并回读。解除两段映射后重复一轮。若两段错误共享、旧内容泄漏或无法再次访问，程序以非零状态退出。
- [内存策略用例](../../tools/verification/mm-policy.c)核对文件描述符、共享映射、重映射别名、页锁定和父子进程隔离。
- [凭据用例](../../tools/verification/credentials.c)核对附加组、权限检查和能力切换。

## 复现步骤

按[构建说明](../build-and-run.md)设置并导出 `FS` 和 `QEMU`。从仓库根目录执行以下命令。

```sh
set -e
make all
for n in 1 2 8
do
    SMP="$n" bash tools/verification/run-memory.sh
done
```

[运行脚本](../../tools/verification/run-memory.sh)通过 debugfs 只读提取官方镜像里的 musl BusyBox，静态编译上述四个程序。每次启动使用独立的 64 MiB EXT4 测试盘，仅挂 x0。脚本打印日志目录，检查关键输出各出现一次，四个程序均退出 0，且 QEMU 在 60 秒内正常退出。

## 同一组输入在两个版本上的结果

2026 年 12 月 15 日在 WSL 2 的 Ubuntu 22.04 下用 GCC 11.4.0 构建内核 `575e39d`。使用 QEMU 9.2.1、virt、默认 BIOS 和 256 MiB 内存。每个配置运行一次。

| vCPU | COW 与内核代写 | 单次申请 270 MiB | 两段各 135 MiB | 内存策略与凭据 |
|---:|---|---|---|---|
| 1 | 通过 | 接受 | 通过 | 通过 |
| 2 | 通过 | 接受 | 通过 | 通过 |
| 8 | 通过 | 接受 | 通过 | 通过 |

[本轮串口](../evidence/memory-575e39d.txt)中三次单笔申请均成功，随后立即解除映射。此前 [3d03ad4 的记录](../evidence/memory-serial.txt)中，同一申请均返回 `ENOMEM`。单笔申请只记录地址区间能否建立，不能据此推断已有 270 MiB 物理内存驻留。

[报告](../design-report.pdf)第 6.3 节表 10 对应两段并存的独立验证。每轮在两个映射中共抽查 6 个位置，写入后解除再重建，检查数据隔离与初始零值。串口保留了各轮 fork 耗时，单次启动的结果仅用于功能复核。
