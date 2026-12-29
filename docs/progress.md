# 开发进度与实验记录

> 历史路径和环境按当时记录保留。[版本对照](history/README.md) · [专项验证](optimization/README.md) · [实验数据](evidence/README.md)

## 2026-12-15 · 交付前专项复核

- **PASS**　内核 `575e39d` 在干净目录执行 `make all`，生成入口为 `0x80200000` 的静态 RISC-V ELF64 和 9,437,184 字节辅助盘。内核代码与构建规则未变。
- **PASS**　[ELF 立即装载实验](optimization/elf-page-cache.md)此前缺少 `mm_fault` 的宿主定义。补上误调用即失败的测试桩后，8 行输出与原始 CSV 相同。另在临时测试副本中主动调用该桩，得到 `unexpected mm_fault` 和退出码 1。
- **PASS**　QEMU 9.2.1、256 MiB、1/2/8 核上的四个专项程序均退出 0。单笔 270 MiB 申请在这三次运行中均被接受。[串口摘录](evidence/memory-575e39d.txt)保留五轮 fork 原始采样。
- **复算范围**　复算第五轮 LTP 配对、inode 抽样和第七轮对照。没有重跑全量 basic、libctest、LTP 或线上评测。材料整理和测试工具的 AI 辅助情况见[使用记录](ai-usage.md)。

## 2026-12-15 · M5 · RV64 双 LTP 计分与整机核验（PARTIAL）

本轮基线为比赛 GitLab `main@ba96b7f`，数据来自 BJTU 本机的 QEMU 9.2.1，内存 1 GiB。根目录 `make all` 在干净副本可重建，`readelf -h -l kernel-rv` 确认为 RISC-V ELF64，可执行入口 `0x80200000`。重建后的可加载内容与受测内核一致。未引入第三方预编译依赖。

| 配置 | LTP | 计分记录 | 原始分（基线 → 本轮） | 状态 124（基线 → 本轮） |
| --- | --- | ---: | ---: | ---: |
| 单核默认启动 | glibc | 2840 | 8372 → 10393 | 56 → 40 |
| 单核默认启动 | musl | 2820 | 8322 → 10337 | 55 → 39 |
| 8 核专项 | glibc | 2840 | 8372 → 10384 | 56 → 40 |
| 8 核专项 | musl | 2820 | 8322 → 10319 | 54 → 39 |

单核在启动后 1174.87 秒结束 musl，2061.90 秒结束 glibc。两套均逐项核对名称、顺序、退出状态和评分行，历史 glibc 在 inode02 之后缺失的 2084 个名称全部有计分记录，其中 678 项有正分，合计 6524 分。8 核专项两组各一对 START/END，QEMU 退出 0，标准错误为空。8 核 musl 的 `fs_bind_move08.sh` 超时，少计 18 分。

按本地配置在默认启动的第 3600 秒留存原始串口输出，用现有评分器生成 `rank=1969.0697331403373`。此时已开始 21 组，结束 20 组，无交叠。lmbench-musl 仍在执行，lmbench-glibc 和两组 UnixBench 尚未开始。整机继续运行，当前未核验本轮单核整机的最终关机。基线为完整运行，两个采样点不同，不能直接对比整机总分。线上时限、成绩和排名以平台为准。

### 改动与边界

- 对照镜像中的 `ltp_testcode.sh` 和安装清单，LTP 在 iozone 后、lmbench 前执行。逐项看门狗从 ELF 9 秒、脚本 4 秒调整为 11 秒、6 秒。`gettimeofday02` 需要约十秒主动采样，`linktest.sh` 创建大量链接。有限空闲等待的补偿上限保留。默认不设 LTP 整组截止时间，保留每一项的退出状态、实际输出和失败记录。
- `fanotify01/10/14/16`、`ioctl_loop*`、`mount_setattr01`、`statx08`、`fcntl38/39`。新增非日志 EXT2 卷，和 MINIX 共用 loop 写回。以 tmpfs 文件为后备，挂载时导入，写回前暂存修改并先取得所需页。分配失败不发布半套修改。支持部分扩展属性、目录通知、文件锁、时间戳和 fd 异步通知。EXT2 不支持共享扩展属性块，EXT4 上的扩展属性不持久化。临时 EXT2 卷写回后在宿主用 `e2fsck -fn` 核对，五阶段退出 0。该诊断构建仅供检查卷内容，串口转储造成的单项超时不计入正式测试结果。
- `close_range01`、`clone302`、`futex_wake02`、`getrusage03`、`epoll_pwait03`。fd 表按需分块扩展到 1024，处理线程组信号、SIGCHLD 唤醒、消息队列及有期限的等待。补充组凭据排序后发布，共享只读引用，失败保留旧值。musl 的 `setgroups03` 期望拒绝 33 个组，本实现按 65536 上限接受，有一条断言失分。
- 更新 COW 权限时合并页表失效操作，保留写保护、父子隔离和内核写用户页的缺页路径。共享匿名映射使用按需分配的共同后备。用户拷贝在两端均按 64 字节对齐且页号低 6 位相同的情况下分组读写，每条访存有缺页恢复入口。EXT4 做连续写回合并，单次传输最多 128 个扇区。网络调整 TCP 分段、缓冲区复用及 UDP 分段发送，保留错误返回。
- 构建面向 RV64，默认开启 GCC LTO，可用 `LTO=0` 关闭。按工具链能力选择 CSR 和指令栅栏参数，旧版汇编器仅给用户上下文汇编启用 D 扩展。两套 RISC-V GCC 9.4、11.4 均构建通过。额外检查 LoongArch 编译，未运行该架构。没有更改官方镜像、测例或判分器，提交不含编译产物。

### 专项和复核

- 两套编译器构建的 8 核 basic、BusyBox、Lua、libctest 回归均合计 726。原始 basic checker 逐项确认每库 32 项、102/102 断言。BusyBox 每库 53 → 54，增加 `df`，`kill 10` 仍缺分。Lua 每库 9。libctest 的静态、动态安装清单分别执行 107、110 项，musl 通过 107、110 项，glibc 通过 89、90 项。评分器每库另列镜像清单缺少的静态 `crypt`、`pleval` 和动态 `crypt`。
- x0 为官方无分区 EXT4 镜像的独立副本，SHA-256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8`。x1 为根目录构建生成的 FAT 辅助盘。无 x1 仍发现 24 个入口，basic 两库各 92 分，缺 mount 与 umount，QEMU 正常退出。提交构建保留 x1。
- 独立 256 MiB 测试盘用 `SMP=1` 和 `SMP=8` 运行 `bash tools/verification/run-memory.sh`，检查 COW、懒分配、映射别名、锁定、凭据与符号链接，均通过。该测试不要求创建大型 loop 卷。当前系统 tmpfs 默认限额为可管理页数的一半，256/512 MiB 下不能为需要 300 MiB 后备文件的部分 LTP 测试完成预分配。仅在 1 GiB 配置核验双 LTP 总分。
- 性能组用相同镜像和内存配置，配对记录在 `perf-pairs.csv`。每轮先合计双库再取中位数。五对 iperf 13.7648 → 21.8580、netperf 17.8966 → 18.6476、cyclictest 11.0254 → 12.3664、libcbench 66.6027 → 67.7633。iozone 三对 77.4394 → 78.1444，第四对收尾时中止，未启动第五对。单次波动不能据此推断线上成绩。

### 复查方法

原始日志在本地 `docs/logs/ltp-rv-20261215-round7/`，本轮默认启动的采样目录为 `cut3600-rel35All-xmlz_sp8`。运行 `python3 -B tools/verification/compare-rv.py` 可从[保留的计分记录](evidence/ltp-rv-20261215-round7/summary.csv)所在目录复算。使用原始日志时依次传入 `--logs` 后的四个目录 `origAll-d3l7v6xv`、`cut3600-rel35All-xmlz_sp8`、`origSMP-lzl1sfmp`、`rel35SMP-xd9bcpps`，并加 `--checkpoint`。表中 full 表示单核默认启动，ltp 表示 8 核专项。`sources.csv` 将默认启动本轮采样标为 after_3600s。`at-3600s.csv` 的折算值仅供估算。

## 2026-12-15 · M5 · RV64 LTP 挂载、文件通知与等待（PARTIAL）

基于比赛 GitLab `main@165d251`。官网公开榜单 12 月 14 日 22:46:19 的 Malou 第 22 次评测为 1536.1385，ltp-glibc-rv 3588，ltp-musl-rv 6616。此次没有取得第 22 次的逐项报告，无法确定线上中断位置或原因。此前第 21 次缺失的 2084 个名称取自 12 月 13 日 round5final-glibc 计分表中 inode02 之后的记录。下面所有分数均来自 BJTU 本地运行。

### 修改和边界

| 范围 | 源码证据、实现和已知限制 |
|---|---|
| LTP 批量启动 | 对照实际 `ltp_testcode.sh` 和安装目录，统一按字典顺序串行执行，不再把脚本放在末尾。沿用第一张 EXT4 缓存页读取文件头。批量入口显式启用只读整页按需映射，要求偏移对齐、没有段重叠。VMA 持有文件引用，入口先取指验证，部分页、BSS 和可写段仍预装入。其余组及用户态 exec 沿用原有预装入入口。 |
| 等待与超时 | `timerfd01`、`epoll_pwait03`、`pselect01`、`select02`。timerfd 的打开对象持有定时节点，到期唤醒 poll 等待者，读成功后再排下一周期，撤销和最后关闭时摘链。ppoll、pselect 先校验 timespec。仅 LTP 传入有限会话预算。ELF 9 秒、脚本 4 秒，调度器无可运行任务且完成有期限的休眠时，按已等待的时间最多追加一份初始预算。无限阻塞和自旋不补偿，不改变时钟及应用请求的休眠。 |
| 临时卷 | `lib/tst_test.c`、`lib/tst_mkfs.c`、`fanotify10.c`。LTP 环境用 `LTP_DEV_FS_TYPE=minix` 指定缺省格式。镜像自带 BusyBox 的 `mkfs.minix` 实际格式化 loop 卷，指定文件系统及遍历全部文件系统的用例仍由 LTP 自己选择。tmpfs 卸载丢失目录树，不能满足反复挂载场景。新的 MINIX V1 后端只处理 tmpfs 文件支撑、无偏移和长度限制的 loop 卷，不写官方盘。装载时检查超级块并读入目录、inode 和数据。同步时先在匿名文件构造位图、inode、目录及数据，预留后备页后发布，普通卸载写回失败时保留挂载。传统 mount、fsopen 和 fsconfig 的创建路径共用准备逻辑。仅支持 1 KiB 区、14/30 字节名称、7 个直接区和单级间接区，单文件写回上限 519 KiB，深度上限 12。不支持双重间接、硬链接和特殊文件的持久化。statfs 的空闲统计基于已写回的位图。 |
| 文件事件 | `fanotify06/09/10`。按 PRE_CONTENT、CONTENT、NOTIF 顺序分发，区分挂载实例和后端卷，区分新旧忽略掩码对子项和目录的处理。fdinfo 读取实际标记。事件队列持有 inode 至读取或释放，最后关闭时释放组。权限事件、完整 FID 报告和可驱逐标记未支持。vfs_cache_pressure 调整可重建目录缓存软上限，会话退出恢复原值。 |
| 跨进程向量 I/O | RV 270/271，`cma/process_vm01.c`、`process_vm_readv02/03.c`、`process_vm_writev02.c`。在系统调用串行区检查任务、凭据、dumpable 及 capability。先快照两组最多各 1024 项的 iovec，逐页走 copy_mm_in/out 的缺页及 COW 路径，支持短传输并在失败时释放快照和缓冲页。只接受零 flags，未覆盖完整用户命名空间和 Linux 安全模块策略。 |
| 其他 ABI | `lseek11`、`fallocate04`、`openat202`、`getdents02`、`[f]setxattr01`、`execve03`。tmpfs 按实际页分配统计块数，SEEK_DATA 和 SEEK_HOLE 成功后才发布共享偏移。openat2 检查目录边界、跨挂载和符号链接限制，不具备可靠受限跟随或缓存保证时返回 EAGAIN。目录已删除返回 ENOENT，xattr 名称最长 255 字节，超长参数返回 E2BIG。KCONFIG_PATH 指向按已注册接口生成的 /proc/config，只列出已导出的功能组。 |

### 构建和复核

BJTU 本机旧交叉工具链未能编译浮点汇编，采用 WSL 的 riscv64-linux-gnu-gcc 11.4.0 从 Git 暂存树导出源码并执行根目录 `make -j10 all`。默认产物为静态 ELF64 RISC-V，入口 `0x80200000`。单套加 `M4_GROUP_TEST`、`M4_FILTER="ltp"` 和对应的 `M4_GLIBC_ONLY` 或 `M4_MUSL_ONLY`，连续运行只过滤组名。重新构建的三份过滤版本与发送到 BJTU 的 ELF 可装载字节及 disk.img 分别相同。专项在独立源码副本按清单下标抽样，不进入提交源码。测试树和判分程序均未修改。

BJTU 的 hyp0805 上使用 QEMU 9.2.1，virt、默认 BIOS、1 GiB、默认单核、UTC RTC、-nographic、-no-reboot、-snapshot。原存储出现 I/O 阻塞，正式对照用内存盘上的同一份只读 x0 原始 EXT4 镜像和独立快照，SHA256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8`。x1 为本项目源码生成的辅助盘。每次启动内部串行跑测试点，独立虚拟机之间可同时运行。使用 `python3 -B score-rv.py` 计分，结合 `tools/verification/verify-ltp.py` 核对组标记、唯一名称、退出行、计分顺序、总分、stderr 及正常关机。日志尾部沿用了旧 M0 诊断文字，实际执行以完整组标记和逐项计分表为准。

### 完整 LTP 实测

下表按相同启动方式对照，各跑一次。单套基线为 `mem-rv15base-{glibc,musl}1`，本轮为 `split15-{glibc,musl}1`。连续运行由 `plain15-dual1` 对照 `release15-dual1`，同一台虚拟机内先 musl 后 glibc。

| 运行方式 | 计分条目 | main | 本轮 | 增量 | 返回 124 的项数（前 → 后） |
|---|---:|---:|---:|---:|---:|
| 单套 glibc | 2840 | 7717 | 8351 | +634 | 57 → 57 |
| 单套 musl | 2820 | 7666 | 8322 | +656 | 57 → 55 |
| 连续 glibc | 2840 | 7710 | 8358 | +648 | 59 → 56 |
| 连续 musl | 2820 | 7666 | 8319 | +653 | 58 → 54 |

- 两种方式均完整匹配 5660 个名称，最后一项均为 zram_lib.sh。每套的 96 个 fs_bind 脚本合计 2583 分。按历史名称核对，glibc 此前缺少的 2084 项全部进入本轮计分表，单套合计 6075 分，连续合计 6096 分。调整顺序后 inode02 之后实际有 1846 条，不能按旧行号截取。
- 主要增量来自 fanotify10 每套 +420（另有 31 条跳过）、四个 process_vm 用例合计每套 +60、fanotify09 每套 +19、lseek11 每套 +15。单套中 glibc 的 pselect01_64 返回 124，减少 7 分。连续运行中 musl 的 which01.sh 返回 124，减少 3 分。对应各自基线没有其他降分项。完整的返回 124 名单见本地 `verified.txt`。
- 单套 glibc 耗时 830 → 959 秒，musl 809 → 911 秒。双套连续耗时 1734 → 1862 秒，增加 128 秒。各自评分组正常结束且 QEMU 退出码为 0。该结果仅覆盖 LTP，不代表全部套件能在平台时限内完成。按用户要求未跑 basic、libctest 或性能组。其他组配置和评分器未改，通用系统调用及 VFS 改动仍存在回归风险。未发起云端重评。

### 专项与分步验证

日志、命令、镜像校验和、score-rv 的 JSON、`runs.csv`、`changes.csv`、`comparison.csv` 和 `history.csv` 均保存在本地 `docs/logs/ltp-rv-20261215-bjtu/`。其中 `audit.py` 做逐组完整性检查，`summary.py` 生成主要对照及历史缺失条目。测试目录位于 BJTU 的 `.os-cmp-validation/malou-ltp-1215`。

- 首轮全量 A/B 只改变加载与排序，`clean15` → `rv15lazy` 的 glibc 为 7717 → 7723，musl 为 7643 → 7673。此轮与后续内存盘快照分开统计。后续 `credit15` 单套为 7791 / 7741，已覆盖 timerfd、路径语义与有限空闲补偿。
- 改用真实 loop 测试卷后，`score15` 两套分别得 8346 / 8296。逐项核对发现 fsconfig02 因 fsopen 缺少 MINIX 上下文从 26 降为 0，修复后才开始 `split15` 和 `release15`。LTP 的 fanotify10 在原先的 tmpfs 试验中卸载后丢失目录，使用 MINIX 后可反复重新挂载。独立诊断构建仅运行这项 LTP，导出首次写回卷，BJTU 上额外的只读卷检查在宿主磁盘等待中止，未产生结论。对同一份导出数据使用 WSL 的 `fsck.minix -f -s -v` 返回 0，确认 35 个普通文件、19 个目录。诊断输出不参与评分。
- 99 项专项两套在同一虚拟机依次执行。1 核按下表各取五次。8 核 `accept15-dual8` 为 glibc 2586、musl 2575，用时 147 秒。musl 少 14 分来自 epoll_pwait03 返回 124。timerfd_settime02 仍会超时。分数来自实际 Summary，未把跳过的断言记为通过。

| 99 项 × 两套 | glibc 原始分数 | musl 原始分数 | 整机耗时样本（秒） | 中位数（glibc / musl / 秒） |
|---|---|---|---|---|
| 基线 | 1947、1947、1947、1947、1947 | 1949、1949、1949、1942、1949 | 119、119、121、120、119 | 1947 / 1949 / 119 |
| 本轮 | 2586、2586、2586、2586、2586 | 2589、2575、2589、2589、2589 | 143、146、142、142、142 | 2586 / 2589 / 142 |

## 2026-12-14 · M5 · RISC-V64 LTP 后半段记录缺失（PARTIAL）

第 21 次线上评测的 glibc 计分表止于 inode02，共 755 条、1754 分。此前同源码的本地完整运行有 2839 条、7715 分，按名称核对后缺失的 2084 条都在 inode02 后面。线上可下载的串口文件在 musl 阶段已截断，无法确定 glibc 停止的直接原因。对照记录位于本地 `docs/logs/ltp-rv-20261213-round5/online-20261214.md`。

- tmpfs 回收（专项 PASS）。inode02 批量创建和删除目录及文件。原先每次销毁 inode 都会遍历全局驻留页两次。现在 tmpfs 页借用原 LRU 节点挂在所属 inode 下，截断、打洞和回收仅遍历该文件。保留统一哈希、缓存引用和原有串行化约束，EXT4 继续使用全局 LRU。拆除目录树按目录项递减文件硬链接数，名字和外部引用都归零后才摘页、释放 inode。未增加页分配或新的失败路径。
- LTP 驱动（专项 PASS）。默认遍历完整清单，开发构建可用正值 `LTP_GROUP_BUDGET_SECONDS` 启用整组时限。保留 ELF 9 秒、脚本 2.5 秒的单项保护与清理。真实退出状态另起一行，避免未换行的程序输出吞掉结束标记。未改测试盘、测例、评分器及其他组配置。
- 提交构建（PASS）。独立干净目录执行根目录 `make all`，得到 ELF64 RISC-V 的 `kernel-rv`，入口 0x80200000。辅助 disk.img 重建后哈希与原版一致。QEMU 9.2.1，virt，1 GiB，官方 pre-20250615 镜像 x0 与自建 x1，snapshot，先 musl 再 glibc，单次启动串行运行两组后主动关机。

以下为 GitLab 3bbb94f 与本次修改的 LTP 抽样。仅在独立验证副本选取 musl 20 项、glibc 21 项，并通过读取测试盘 LTP 文件建立不同缓存负载。每配置各 1 次，表中为串口 RUN 到退出标记的秒数，括号内为退出码。提交内核不含抽样及预读代码。

| 配置 | glibc inode02 旧版 | glibc inode02 新版 | 新版两组解析记录数 |
|---|---:|---:|---:|
| 1 核，无预读 | 2.788 (0) | 1.883 (0) | 20 / 21 |
| 1 核，预读 32768 页 | 6.292 (0) | 1.975 (0) | 20 / 21 |
| 1 核，预读 98304 页 | 10.682 (124) | 1.837 (0) | 20 / 21 |
| 8 核，无预读 | 未跑 | 1.974 (0) | 20 / 21 |

旧版高缓存负载时两组 inode02 均超时，随后仍执行 inotify01。新版各次均无单项超时，均运行到 zram_lib.sh，组结束标记齐全，QEMU 退出码为 0。官方脚本解析旧版各 20 条，新版多出 glibc 的 cpuset_memory_pressure（0 分）。共同条目的 pass、all、score 逐项一致，两组抽样各 1224 分，仍有部分断言失败。日志保存在本地 `docs/logs/ltp-rv-20261214-continuous/` 的 delivery.log、prev-short* 和 next-short* 目录下。

按用户要求仅短测 LTP，未跑 basic、libctest 或其他组，也未重跑全量。线上全量恢复待验证，需检查 glibc 在 inode02 后的条目、最后一项及整机耗时。取消默认 1200 秒整组上限后仍受平台整机时限约束。

## 2026-12-13 · M5 · RISC-V64 LTP 第五轮

本轮从第四轮版本 `round4` 继续，累计对照 GitLab `main@7516856`。先验证挂载实现和脚本时限（`round5`），再验证修正进程统计和 ELF 时限后的最终候选（`round5final`）。仅运行 RISC-V LTP，保留原有目录扫描、排序、逐项执行、评分器和组预算。未调整其他测试组的配置。共享代码也供其他程序使用，单独的 LTP 回归无法证明其他评分保持不变。

### 实现与边界

| 范围 | 状态 | 行为及限制 |
|---|---|---|
| mount、umount2（RV 40、39） | PARTIAL | 绑定和移动 tmpfs 目录时不再要求文件系统类型指针。支持 MS_BIND、MS_REC、MS_MOVE、MS_SHARED、MS_SLAVE、MS_PRIVATE、MS_UNBINDABLE 及子树分离。按父子关系处理覆盖、同级共享、向从属挂载传播和多层转发。检查移动环、禁止绑定的子树和卸载时的引用。缺少 EXT4 或单文件绑定、完整的忙引用检查及部分重挂载属性。 |
| clone、unshare、setns（RV 220、97、268） | PARTIAL | CLONE_NEWNS 复制挂载记录和父关系，保留共享 inode 和传播组。任务和 /proc/<pid>/ns/mnt 打开的文件分别持有引用。setns 支持类型 0 和 CLONE_NEWNS，拒绝错误 fd、类型或共享的文件系统上下文。权限检查基于有效 UID，未覆盖完整 capability 和用户命名空间语义。 |
| /proc/<pid>/stat | PARTIAL | 第 7 至 13 列保留 tty_nr 到 cmajflt 的位置，删除多余的占位列。utime、stime 位于第 14、15 列，沿用 times(2) 的 USER_HZ 转换和任务实际记账。完整的进程组统计、终端和缺页统计尚未覆盖。 |
| LTP 单项时限 | PARTIAL | 同类入口统一处理。脚本 1 → 2.5 秒，允许多进程脚本完成实际工作及清理。ELF 8 → 9 秒，LTP 定时器标准七组采样本身请求睡眠合计 8.25 秒。组预算仍为 1200 秒，启动每项前检查。未按名称调节、缩短实际睡眠或跳过工作。多变体测试仍可能超时。 |

挂载表依赖现有内核串行区。绑定、移动和传播先在独立暂存表中检查路径与槽位，验证完成才增加 inode 引用并发布。复制命名空间失败时不发布半成品。解除绑定时先释放别名，跨命名空间仍有别名时保留后端所有者。全局 64 个挂载槽、初始命名空间加 15 个动态命名空间。专项覆盖了传播和销毁，未穷尽资源耗尽及并发交错。

依据 LTP 20240524 的 fs_bind 系列脚本、挂载及命名空间系统调用测例、`clock_gettime/clock_gettime01.c`、`lib/tst_timer_test.c`、RV64 Linux UAPI 和本地镜像实际日志。未修改测例、镜像、判分程序或驱动的输出格式。

### 构建与专项

- 根目录 `make -s -j10 all` 及从 Git 源文件归档独立重建均通过。默认 kernel-rv 为静态 ELF64 RISC-V，入口 `0x80200000`。两次默认构建的可加载内容和构建生成的辅助 FAT 盘一致。新增的五个系统调用实现文件均纳入构建，未提交编译产物或第三方二进制。
- 单核完整回归分别使用 `-DM4_GROUP_TEST -DM4_FILTER=\"ltp\"` 加 `-DM4_GLIBC_ONLY` 或 `-DM4_MUSL_ONLY`，每套独立启动。两份最终 ELF 的 SHA-256 与验证机收到的文件一致，另在干净目录逐一重建，对比 objcopy 导出的可加载内容均一致。
- QEMU 9.2.1、virt、1 GiB、默认 BIOS、UTC、-snapshot、-no-reboot。x0 为 pre-20250615 无分区 raw EXT4，SHA-256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8`。常规 x1 为构建生成的 disk.img。独立虚拟机存在并行运行，组内所有顶层用例仍串行执行。各配置为单次样本，耗时用于检查是否超预算，未测性能中位数。
- 专项筛选仅在构建副本中生效，未计入全量分数。表中 glibc、musl 均为原始分，括号内为状态 124 的数量。

| 日志 | 每套启动数 | glibc | musl | 内容 |
|---|---:|---:|---:|---|
| round4 同名子集 | 96 | 17 (68) | 56 (31) | 原绑定挂载脚本 |
| bind5allA-0 | 96 | 2244 (7) | 2322 (5) | 初版绑定实现与 1 秒上限 |
| bind5allD-0 | 96 | 2583 (0) | 2583 (0) | 修正传播、命名空间和清理，2.5 秒上限，全部退出 0 |
| time5a-0 | 17 | 99 (3) | 99 (3) | 每套从 34 增加 65，clock_gettime01 增加 16，另外七项各增加 7 |
| r5nox1-0 | 10 | 159 (0) | 159 (0) | 仅 x0，两组均发现并执行，所有专项退出 0，QEMU 主动关机 |

### 单核全量对照

| 版本 | glibc 原始分 | musl 原始分 | 合计折算分 | 状态 124（glibc / musl） | 秒（glibc / musl） |
|---|---:|---:|---:|---:|---:|
| main@7516856 | 4055 | 4004 | 665.2519 | 225 / 229 | 966 / 912 |
| round4 | 5061 | 5049 | 744.2537 | 143 / 103 | 922 / 888 |
| round5 | 7641 | 7591 | 895.1112 | 70 / 70 | 958 / 962 |
| round5final | 7715 | 7663 | 898.7288 | 61 / 59 | 1010 / 954 |

- 全量成绩按原始评分器的分组结果与 postwork 交叉检查，每组折算使用 500 × log10(1 + 9 × 原始分 / 10000)。相对 main，glibc 增加 3660 原始分，musl 增加 3659 原始分，折算合计增加 233.4769 分。每套各有 215 和 222 项增分，均没有同名用例降分。
- 最终版相对 round4 增加 2654 和 2614 原始分。原超时项中分别有 82、44 项不再超时，合计贡献 2151、1091 分，无新增 124。两套的 96 个绑定脚本均全部正常完成，各计 2583 分。相比 round5，最终版另增加 74 和 72 原始分，折算合计增加 3.6175 分。不同运行中个别用例可能受调度和时间波动影响。
- 最终版与 main 的启动名单及顺序相同，glibc 启动 2840、解析 2839，musl 启动和解析均为 2820。glibc 的 cpuset_memory_pressure 结束标记与用户输出连行，评分器未单独识别，与 main 一致。中间版本 round5 的 musl shm_test 也有连行，该轮为 124。保持日志原样，未补分。
- 两次全量的四个 QEMU 实例均在组时限内完成，组起止标记及用例结束状态齐全，进程退出 0，stderr 为空。LTP 仍为 PARTIAL，最终版还有 120 项 124，包含多变体定时采样、持续运行的辅助程序和部分线程等待。继续统一延长看门狗会增加整组超时风险。

### 八核与交付检查

- 在相同 QEMU、镜像和 1 GiB 内存下用 -smp 8 串行启动专项对照，基线为 round4。首批每套 83 项，glibc 1007 → 1912、musl 1004 → 1909，各 36 项增分，无降分。加入时钟专项后每套 91 项，glibc 1040 → 1976、musl 1038 → 1973，各 39 项增分，无降分。两套分别从 4、3 个状态 124 降至 0。两次 91 项对照 QEMU 分别用时 139 和 127 秒，正常关机。
- 本地归档在 `docs/logs/ltp-rv-20261213-round5/`。各启动目录保留 command、serial.log、exit、stderr、score、result.groups.json 和 result.rank.json。核对 `evidence5.sha256` 后运行 `python3 -B verify_r5.py`。完整对照见 `round5final-changes.csv`、`main5final-changes.csv`、`clock5-changes.csv` 和 `timeout-changes.csv`。八核对照见 `r5finalsmp-changes.csv`。构建记录见 `clean-build.log` 与 `round5final-verify.log`。日志和补丁仅作开发留档，不随比赛源码提交。
- 当前限定本地只测 LTP。未在本轮单独执行 basic、libctest、其他套件、LoongArch 或 Linux guest strace。未验证项包括其他组实际得分、共享内核路径在更广负载下的行为和平台端资源限制的影响。评测平台最终成绩以推送后的正式回执为准。

## 2026-12-12 · M5 · RISC-V64 LTP 第四轮

基线为第三轮最终版本 `round3final`，原始分 glibc 4818、musl 4759。累计对照沿用 GitLab `main@7516856`。只运行 RISC-V LTP，未改测例、评分器、时钟、驱动的执行清单和时限。ELF 单项 8 秒，脚本 1 秒，组预算 1200 秒。专项筛选仅用于独立构建副本。未运行其他测试组、LoongArch、Linux guest strace 或线上评测。下述系统调用、信号和 /proc 行为也供其他程序使用，无法由本轮结果确认非 LTP 分数。

### 实现范围与证据

| 范围 | 状态 | 行为及边界 |
|---|---|---|
| userfaultfd（RV 282） | PARTIAL | 匿名私有 VMA 的 missing 模式，支持 CLOEXEC、NONBLOCK、USER_MODE_ONLY 和 API、REGISTER、UNREGISTER、WAKE、COPY、ZEROPAGE。事件保存在阻塞任务中，缺页重试保留原用户 PC 与寄存器。打开对象持有一页上下文，最多 128 个登记区间。unmap、brk 缩小、关闭和 mm 销毁时撤销相应登记并唤醒。未实现 WP、minor、fork 事件或对内核态用户拷贝的阻塞补页。 |
| System V 消息队列（186–189） | PARTIAL | 读写权限、IPC_NOWAIT、MSG_COPY、MSG_STAT_ANY、MSG_INFO。队列空或满时按对象 ID 和方向等待，在调度器串行区内登记或唤醒。信号或删除分别返回 EINTR 或 EIDRM。非删除唤醒时重试原调用，未对等待中的发送者保留用户缓冲快照。每队列最多 32 条，每条最多 2048 字节。 |
| System V 信号量（190–193） | PARTIAL | 每次最多 32 个操作，在临时值和调整量上验证完整数组，成功才提交。条件不满足时复制请求并按绝对 tick 等待，处理 EAGAIN、EINTR、EIDRM。GETNCNT、GETZCNT 统计实际睡眠者。支持 IPC_INFO、SEM_INFO、SEM_STAT_ANY、SEM_UNDO 和 CLONE_SYSVSEM，最后引用退出回滚。SETVAL、SETALL 和删除清理旧调整量。固定池 16 组，每组最多 32 个。 |
| System V 共享内存（194–197） | PARTIAL | 检查访问权限、对齐和地址占用，支持 SHM_RND、SHM_RDONLY、SHM_STAT、SHM_STAT_ANY。按共享段首页的 PTE 映射和解除记录附着次数，覆盖 fork 和地址空间销毁，RMID 后等最后一个附着解除再释放段。64 段，每段最多 64 页。SHM_HUGETLB、SHM_REMAP 和 SHM_EXEC 未实现，多页段部分 munmap、分裂重映射的计数语义未全面覆盖。 |
| /proc 进程和 IPC 统计 | PARTIAL | stat、status 按真实任务状态显示 R、S、T、Z、X。/proc/sysvipc/msg、sem、shm 按池中活跃对象输出，/proc/sys/kernel 的 sem、shmmax、shmmni、shmall、msgmni 只读。未实现可写 IPC 运行时限制。 |
| 用户访存异常 | PARTIAL | userfaultfd 和常规缺页路径均无法处理时，按 VMA 和访问权限区分 SIGSEGV 的 MAPERR、ACCERR 和文件越界的 SIGBUS。RV64 小端信号帧传递 si_addr，默认处置使用线程组退出与 wait 状态。其他架构未验证。 |

依据 LTP 20240524 的 `lib/tst_fd.c`、`testcases/kernel/syscalls/` 下的 userfaultfd、splice、ipc、mmap、mprotect 源码，以及 RV64 Linux UAPI 头。未改动只读测例或判分脚本。开发归档中的 `rv-abi-round4.c` 使用 `riscv64-linux-gnu-gcc -std=c11 -Wall -Werror -fsyntax-only` 检查 IPC 结构体大小、关键偏移、命令值和 userfaultfd ioctl 编码，PASS。

### 构建与专项

- 在 WSL 项目根执行 `make -s -j10 all`，PASS。独立副本加 `-DM4_GROUP_TEST -DM4_FILTER=\"ltp\"` 和 `-DM4_GLIBC_ONLY` 或 `-DM4_MUSL_ONLY` 分别构建。默认 RV64 ELF kernel-rv 与两份单组 ELF 均在干净目录重建，逐一比较 objcopy 导出的可加载内容，一致。x1 为构建生成的 FAT 辅助卷。
- QEMU 9.2.1、virt、1 GiB、默认 BIOS、UTC、-snapshot、-no-reboot。x0 为 pre-20250615 无分区 raw EXT4，SHA-256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8`。单核全量的两个 libc 各自独立启动，并行执行，其他专项与全量错开。
- 单核开发专项按第三轮同名用例对照。表内为原始分增量。各轮筛选有重叠，不累加。首版 IPC 的 semctl01 因 stat 状态失真从 3 分降到 0，修复后恢复并升至 13 分。

| 日志 | 每套用例 | glibc | musl | 阶段 |
|---|---:|---:|---:|---|
| uffd4-0 | 19 | +50 | +50 | 匿名页事件及补页 |
| ipc4-0 | 35 | +35 | +35 | 消息队列与信号量初版 |
| ipc4b-0 | 35 | +61 | +61 | 进程状态 |
| ipc4c-0 | 74 | +154 | +154 | 共享内存、IPC 统计及 userfaultfd |
| ipc4d-0 | 107 | +162 | +164 | 增加地址校验、异常信号和上轮超时项，随后统一创建者和附加组权限检查 |

### 单核全量对照

| 评分项 | 启动 / 解析 | 原始分 | 折算分 | 增分 / 降分项 | 状态 124 | 耗时（秒） |
|---|---|---|---|---|---|---|
| ltp-glibc-rv | 2840 / 2838 | 4818 → 5061 (+243) | 363.6160 → 372.3381 (+8.7221) | 60 / 0 | 215 → 143 | 1065 → 922 |
| ltp-musl-rv | 2820 / 2819 | 4759 → 5049 (+290) | 361.4444 → 371.9155 (+10.4711) | 91 / 0 | 213 → 103 | 1072 → 888 |

- 合计原始分 9577 → 10110 (+533)，折算分 725.0605 → 744.2537 (+19.1932)。对照 main 累计增加 2051 原始分和 79.0017 折算分。上轮恢复的 glibc 五项和 musl 四项本次仍有得分。以上为单次完整启动样本，分组判分脚本和 postwork 本地结果，未以重复测量确定中位数或宣称性能提升比例。
- 两组均按前轮相同顺序运行到组末，QEMU 主动退出，退出码 0，stderr 为空。按启动项核对所有结束状态，按判分器原始结果计算得分。glibc 的 cpuset_memory_pressure 仍与前轮一样未被解析。glibc 的 fs_bind09.sh 和 musl 的 fs_bind_rbind09.sh 在 124 超时时用户输出与结束标记连行，本轮未被单独解析，上轮两项均为 0 分。保留原始日志，比较脚本单列这三项且不补分。
- 原超时项中，glibc 72 项不再超时，其中 34 项获得 89 分，19 项退出码为 0。musl 110 项不再超时，其中 59 项获得 130 分，19 项退出码为 0。两组均无新增 124。超时减少并不代表整项通过。部分 fs_bind 脚本有挂载、卸载或命名空间错误，仅计实际断言。本轮脚本合计贡献 123 原始分，非脚本贡献 410 原始分。
- 两组同有的增量包含 splice07 +47、semop02 +23、shmctl01 和 shmctl04 各 +12、futex_wake03 +11、semctl01 和 msgctl06 各 +10、semop03、semctl09 和 select03 各 +8。splice07 仍有 25 个 skipped，未计通过。

### 8 核与交付复核

- 在全量结束后串行执行 `baseR4smp-0`、`nowR4smp-0` 两次启动，分别为第三轮和第四轮，每次在 8 核 1 GiB 下顺序运行两套 LTP，各 107 个同名专项。glibc 原始分 1052 → 1214，31 项增加，0 项下降，状态 124 从 7 降至 1。musl 原始分 1050 → 1214，32 项增加，0 项下降，状态 124 从 9 降至 2。两次退出码为 0，耗时为 161 和 61 秒。专项不另计入全量。
- 日志目录为 `docs/logs/ltp-rv-20261212-round4/`，含原始串口、启动命令、退出状态、判分原件、哈希清单、重建校验和逐项对照表。前缀 ref、round3final、round4 分别为 GitLab main、上轮最终版本和本轮。在归档内执行 `sha256sum -c evidence4.sha256` 与 `python3 -B verify_r4.py` 可复核，逐项比较表为 `round4-changes.csv`、`timeout-changes.csv` 和 `r4smp-changes.csv`。
- 未改其他套件的执行路径。剩余 246 个 124 中 140 个来自脚本，另有 106 个来自非脚本。后续优先检查 fs_bind 的挂载传播与清理、阻塞等待的未完成路径。暂无非 LTP 回归数据，未提交或推送。

## 2026-12-12 · M5 · RISC-V64 LTP 第三轮

本轮以第二轮工作树为基线，单核 LTP 原始分 glibc 4533、musl 4488。另以第一轮对照第二轮定位超时丢分，以 GitLab `main@7516856` 计算累计增量。只运行 LTP。未运行其他组、LoongArch、线上评测或 Linux guest strace，无法实测非 LTP 分数是否不变。

### 实现与约束

| 范围 | 状态 | 行为与边界 |
|---|---|---|
| 内存复制和清零 | PARTIAL | 对齐的大块内存每次处理 4 个 64 位字，使用 may_alias 类型，非对齐及尾部保留按字节处理。不改页的 COW 所有权及用户拷贝地址检查。通用路径也影响其他组，未衡量非 LTP 性能。 |
| LTP 驱动 | PARTIAL | 在 `kernel/proc/group.c` 将所有 LTP ELF 的单项看门狗由 5 秒改为 8 秒。脚本仍为 1 秒，整组仍在每项启动前检查 1200 秒预算。不按程序名调整时限，不更改测试目录、判分输出、真实时钟、调度量子或其他组入口。 |
| memfd_create、fcntl、mmap、mprotect、mremap、ftruncate、fallocate、write、pwrite | PARTIAL | 名称上限 249 字节，超长返回 EINVAL。封印保存在 inode。已有可升级的共享映射阻止 F_SEAL_WRITE 并返回 EBUSY，新共享映射继承只读上限，私有映射保留 COW。F_SEAL_FUTURE_WRITE 允许先前取得的映射继续写。支持 /proc/self/fd/N 重新打开 memfd 并保留独立偏移。tmpfs 支持 PUNCH_HOLE 与 KEEP_SIZE 组合，整页只在缓存独占时释放，否则原地清零。现有稀疏扩展仍不预留全部物理空间。 |
| mq_timedsend、mq_timedreceive、mq_notify | PARTIAL | 读写等待队列按真实 CLOCK_REALTIME 绝对期限换算硬件 ticks。非阻塞返回 EAGAIN，到期返回 ETIMEDOUT，信号可中断或按 SA_RESTART 重试。补充 poll、最后引用释放、通知参数校验。SIGEV_THREAD 不支持，等待中修改墙钟的行为未覆盖。 |
| io_uring_setup、io_uring_enter、io_uring_register（425 至 427） | PARTIAL | 同步执行 NOP、READ、WRITE、READ_FIXED、WRITE_FIXED。每个队列最多 64 个 SQE，独立共享 SQ、CQ、SQE 页。注册最多 16 个向量、64 页。只允许可写匿名缓冲，每次固定缓冲 I/O 重查原页。无异步工作线程，等待未就绪且无提交时返回 EAGAIN，不支持的操作拒绝执行。 |
| F_SETLKW / F_OFD_SETLKW | PARTIAL | 冲突时在记录锁表槽上登记，关闭、解锁或缩小区间时唤醒，原任务重新检查锁范围和所有者。支持信号中断和 SA_RESTART。非阻塞冲突仍为 EAGAIN。区分 flock、按进程持有的 POSIX 锁及按打开对象持有的 OFD 锁。POSIX 直接等待链成环时返回 EDEADLK，多线程复杂等待图未覆盖。 |
| proc 与资源限制 | PARTIAL | clone 继承 comm 和可执行路径，/proc/self/comm 读取线程组首线程名称。RLIMIT_NOFILE 的硬上限超过 FD_MAX 返回 EPERM。 |

任务表、fd 表和页缓存操作沿用内核现有串行临界区。memfd 在分配打开对象后尝试截断，失败丢弃新对象，成功才发布 fd。消息队列睡眠前登记，唤醒在原地址空间重查。复制失败不消费消息。io_uring 的映射持有 inode 引用，注册页另外持有普通引用及 pin，注册失败回滚，注销或最后关闭释放。队列大小与内核游标独立保存。

### 构建与复核

- 依据 LTP 20240524 的 `lib/tst_fd.c`、`include/lapi/io_uring.h`、`testcases/kernel/fs/fsx-linux/` 和 `testcases/kernel/syscalls/` 下的 fork、memfd_create、mq_timedsend、mq_timedreceive、mq_notify、io_uring、prctl、setrlimit、openat2、fcntl 等源码。未修改原测例、镜像和 judge。
- 构建 PASS。WSL 使用 riscv64-linux-gnu-gcc 11.4.0，项目根执行 `make -s -j10 all`，生成 RV64 ELF `kernel-rv` 与 FAT 辅助盘。独立副本加 `-DM4_GROUP_TEST -DM4_FILTER=\"ltp\"` 和 `-DM4_GLIBC_ONLY` 或 `-DM4_MUSL_ONLY` 构建单组。干净重建比较 objcopy 后的可加载内容，默认构建及两份单组构建分别一致。
- QEMU 9.2.1，virt，1 GiB，默认 BIOS，UTC RTC，`-snapshot -no-reboot`。x0 为 pre-20250615 无分区 EXT4 镜像，x1 为源码构建的 FAT。两套 libc 各用一次独立单核启动，两次启动并行。其他专项均错开这段时间。
- 日志目录 `docs/logs/ltp-rv-20261212-round3/`。前缀 ref、fixed、round2、round3 分别为 main、第一轮、第二轮及本轮的锁修复前版本。最终版使用 round3final 前缀。保留 `round3final-verify.log`、`evidence3final.sha256`、`verify_r3final.py`、单次启动命令、原始串口和官方判分结果。对照表由 `python3 -B verify_r3final.py` 从归档数据重算。

### 单核全量验收

两次 QEMU 均在组预算内主动退出，退出码 0，stderr 为空。入口次序与上轮相同，glibc 的 `cpuset_memory_pressure` 末尾仍缺换行，judge 没有将它单独解析。按判分器实收值统计，未替它补分。

| 评分项 | 启动 / 解析 | 上轮 → 本轮原始分 | 上轮 → 本轮折算分 | 增分 / 降分项 | 状态 124 | 耗时（秒） |
|---|---|---|---|---|---|---|
| ltp-glibc-rv | 2840 / 2839 | 4533 → 4818 (+285) | 352.9190 → 363.6160 (+10.6970) | 21 / 0 | 229 → 215 | 976 → 1065 |
| ltp-musl-rv | 2820 / 2820 | 4488 → 4759 (+271) | 351.1808 → 361.4444 (+10.2636) | 21 / 0 | 229 → 213 | 961 → 1072 |

合计原始分 9021 → 9577（+556），折算分 704.0998 → 725.0605（+20.9606）。每组由官方 postwork 按 `500 * log10(1 + 9 * raw / 10000)` 计算，合计和增量使用舍入前数值。相对 GitLab main 合计 +1518 原始分、+59.8085 折算分。逐项数据见 `round3final-changes.csv` 和 `main3final-changes.csv`。最终版全量为每组一次，不能由此推断耗时稳定或全部超时已消失。

上轮超时丢失的 9 个入口本轮全部退出 0。以第一轮实得分为恢复上限，glibc 拿回 53 分，musl 拿回 36 分，合计 89/89。详见 `recovered.csv`。其他净增 467 原始分，包括恢复项超出第一轮的部分，未重复计分。

| libc | 第一轮 → 第二轮 → 第三轮原始分 |
|---|---|
| glibc | fcntl15_64 12 → 0 → 12，fsx-linux 1 → 0 → 1，kcmp01 5 → 0 → 5，memfd_create01 27 → 0 → 157，mmap06 8 → 0 → 8 |
| musl | fork_procs 1 → 0 → 1，llistxattr01 1 → 0 → 1，mount01 2 → 0 → 2，mq_timedsend01 32 → 0 → 34 |

两套的 memfd_create01 为 157/157、memfd_create02 为 14/14、mq_timedsend01 为 34/34、mq_timedreceive01 为 30/30、io_uring01 为 6/6。splice07 由 474 增至 519，失败 0、跳过 48。mq_notify03 仍超时。相对上轮，glibc 另有一个原已零分的入口变为 124，两个 libc 均无原始分降低。

锁修复前中间版单核全量为 4805 和 4737，合计 723.7685 折算分。中间版 fcntl36 在首个通过断言前就因 EAGAIN 中断，glibc 较上轮少 3 分、musl 少 2 分。最终版两套的 fcntl36 和 fcntl36_64 均为 7/7。中间版的 musl mallocstress 得 1 分，最终版与第二轮均超时得 0 分。最终结果仅采用锁修复后版本的完整运行。

### 专项对照

以下两组对照在合入阻塞记录锁前完成，不计入最终全量分数。仅在独立构建副本筛选 LTP 子集。8 核使用 `r3focus.filter`，两版均启动 45 项，分别保存在 `baseR3smp-0` 和 `nowR3smp-0`。glibc 与 musl 各自 784 → 993（+209），每套 12 项增加，0 项降低，状态 124 从 1 减至 0。两版在同一 QEMU 环境顺序启动，未与全量运行重叠。

1 核使用 `r3retry.filter`，只包含 9 个上轮掉分项以及 memfd_create02、mq_timedreceive01、io_uring01。每轮交替先运行新版或旧版，日志在 `{base,now}R3retry-{1..5}`。当次真实耗时从发出用例开始行前到结束行后，包含装载和清理。每轮均保持正式版本各自的 5 秒或 8 秒时限，超时为截尾样本，不把时限当完成用时，不由此计算纯性能提升。

| libc | 上轮 5 次原始分 | 锁修复前 5 次原始分 | 增量中位数 / 范围 | fsx-linux 通过次数 |
|---|---|---|---|---|
| glibc | 117、117、117、117、118 | 271、271、271、271、271 | +154 / +153 至 +154 | 1/5 → 5/5 |
| musl | 117、117、117、117、117 | 271、271、271、271、271 | +154 / +154 至 +154 | 0/5 → 5/5 |

详见 `retry-samples.json` 和 `retry-times.json`。新版 10 次 fsx-linux 实际用时 5.072 至 6.718 秒，与放宽单项时限的作用一致。fork_procs 仍执行 1000 次创建与等待，耗时中位数 glibc 2.711 → 2.384 秒，musl 3.107 → 2.314 秒。该项所有样本均在 5 秒内结束。每个版本均为串行重复，未固定随机文件操作的种子。

开发用单核日志另保留 `r3prev-0`（上轮）、`r3grace-0`（上轮仅放宽 ELF 时限）、`r3word-0`（仅宽访存）、`r3seal-0`（封印）、`r3queue-0`（队列）和 `r3io-0`（同步队列 I/O）以便定位。

### 最终版记录锁专项

使用 `r3locks.filter` 在同一份专项构建上分别跑单核 `tryR3lock-0` 与 8 核 `finalR3lock8-0`。两套 libc 各启动 80 个实际安装入口。单核专项、单核全量中的这 80 项和 8 核专项均为每套 274 原始分。每种配置下，fcntl36 与 fcntl36_64 各 7 条通过、0 失败。详见 `lock-samples.csv`。旧版同名子集的 95 / 132 分来自旧版单核全量，包含此前超时或仅部分得分的其他入口。

未通过的部分仍包括个别时钟、同步等待、消息队列线程通知及脚本环境。两组最终全量共 428 个状态 124。单项时限调整增加了本地全量耗时，在线上资源、其他套件同次启动及外部限时下的效果仍未验证。没有调整其他组配置或评测顺序。源码改动尚未提交或推送。

## 2026-12-12 · M5 · RISC-V64 LTP 第二轮

本轮从上一轮已核验的工作树继续，首要对照为 `fixed-glibc`（4202）和 `fixed-musl`（4146）。另保留与 GitLab `main@7516856` 的累计对照。只运行 LTP，未测试其他套件、其他架构或线上平台。

### 实现范围

| 入口 | 状态 | 实现及限制 |
|---|---|---|
| `bpf(280)` 数据映射 | PARTIAL | 支持 HASH、ARRAY 的创建、查找、更新、删除与遍历。每个映射的元数据和内容合计最多一页。数组键固定 4 字节，数组不允许删除。更新在用户输入完整复制后生效。不支持加载程序。 |
| `perf_event_open(241)` | PARTIAL | 基于当前线程 user_ticks、kernel_ticks 读取 CPU_CLOCK 和 TASK_CLOCK，支持 enable、disable、reset、退出冻结。硬件计数器和分组采样不支持。LTP 文件描述符组合覆盖了创建，独立的 perf_event_open01 因缺少 proc 接口跳过，尚未验证数值精度。 |
| `fanotify_init(262)`、`fanotify_mark(263)` | PARTIAL | 支持 tmpfs 通知类、inode 和挂载标记、直接子项、忽略掩码、阻塞及非阻塞读取、poll。每组最多 32 个标记和 128 个待取事件。权限响应、FID 报告等模式未实现。 |
| `fsopen(430)`、`fsconfig(431)`、`fsmount(432)`、`fspick(433)`、`move_mount(429)` | PARTIAL | tmpfs 支持配置、创建分离树、安装和按挂载 id 重配置只读状态。ext2/3/4、vfat 支持配置上下文并存储 source，分离树创建返回 EOPNOTSUPP。既有挂载树搬迁、克隆和命名空间隔离未实现。 |
| tmpfs 属性、statfs、fstatfs、statx | PARTIAL | 从挂载表读取只读、设备、执行和访问时间策略。根据 vnode 判断 tmpfs 根目录，statx 报告 STATX_ATTR_MOUNT_ROOT。非 tmpfs 的 fstatfs 沿用旧路径。 |
| `unshare(97)`、prctl、sched_rr_get_interval | PARTIAL | CLONE_FILES 和 CLONE_FS 先备妥私有副本再切换。CLONE_NEWNS 仍不支持。补充 ambient 能力及上界、定时器松弛量继承与重置、对应的 proc 读取和负 pid 校验。 |

按现有内核临界区串行修改打开对象和任务表。描述符关闭到最后引用时释放后端。fanotify 的队列和返回给读者的 fd 分别持有 inode 引用，复制失败时撤销新 fd、保留未读事件。分离的 tmpfs 根从配置上下文转移到挂载 fd，成功安装后由挂载表持有。配置失败、挂载冲突及提前关闭不会发布半成品。

### 构建及测量

- 构建 PASS。WSL 交叉编译器、镜像指纹、单组编译选项和上一轮一致。仅在 `kernel/Makefile` 增加三个源码单元。默认 `make -j10 all` 生成 RV64 ELF 和 FAT 盘。整理调用表后再次从干净副本重建，默认、musl、glibc 各自的可加载内容与整理前一致。
- 源码依据为 LTP 20240524 的 `lib/tst_fd.c`、`testcases/kernel/syscalls/` 下的 splice、accept、readahead、bpf_map、fanotify、fsconfig、fsmount、fspick、move_mount、statx、prctl、unshare 等用例及 RV64 Linux UAPI。没有修改官方用例、镜像、判分器、单项或全组时限。
- QEMU 9.2.1，virt，1 GiB，默认 BIOS、UTC RTC、`-snapshot`、`-no-reboot`。x0 原始 EXT4 评测盘，x1 为源码构建的 FAT 辅助盘。单核每个 libc 用独立启动完整扫描目录。8 核仅在独立构建副本筛选 LTP 入口，两版使用同一清单。重复样本不替换全量分数。
- 本地日志在 `docs/logs/ltp-rv-20261212-round2/`。目录前缀 `ref` 为 main，`fixed` 为上轮，`round2` 为本轮。未进行 Linux guest strace 或非 LTP 性能测量。

### 单核全量结果

功能状态 PARTIAL。本轮各跑一次完整目录，启动清单和顺序与上轮一致。两次 QEMU 均在组预算内主动关机，进程退出 0，stderr 为空。glibc 的 `cpuset_memory_pressure` 延续原有末尾缺少换行的问题，在两版均未被判分器单独识别。未修改输出或补分。

| 评分项 | 启动 / 解析 | 上轮 → 本轮原始分 | 上轮 → 本轮折算分 | 增分 / 降分项 | 状态 124 | 运行秒数 |
|---|---|---|---|---|---|---|
| ltp-glibc-rv | 2840 / 2839 | 4202 → 4533 (+331) | 339.7957 → 352.9190 (+13.1233) | 30 / 5 | 225 → 229 | 903 → 976 |
| ltp-musl-rv | 2820 / 2820 | 4146 → 4488 (+342) | 337.4948 → 351.1808 (+13.6860) | 30 / 4 | 224 → 229 | 858 → 961 |

两组合计原始分 8348 → 9021（+673），折算分 677.2905 → 704.0998（+26.8093）。与最初 GitLab main 相比，合计原始分 8059 → 9021（+962），折算分 665.2519 → 704.0998（+38.8479）。折算采用同一版本的官方 judge 和 postwork，逐组按 `500 * log10(1 + 9 * raw / 10000)` 核算。只比较功能得分，不据此推断性能提升。

每套的 `splice07` 由 279 → 474（失败 0、跳过 69）。`fanotify01` 新增 39 分、`fsconfig02` 新增 26 分、`fsmount01` 新增 16 分。`mount03` 两套均为 19 分，glibc 增 18，musl 增 12。所有降分项在本轮都是状态 124，已在净增量中扣除，下一步关注在完整目录顺序下复现超时。

原始证据已校验。日志目录内执行 `python3 -B verify.py` 校验 SHA-256、分组、用例顺序、结束状态和计分，输出 `round2-changes.csv`（对上轮）、`main-changes.csv`（对 main）和复测 JSON。两份补丁分别适用上轮代码与 `main@7516856`，包含三个新增源码文件。日志和补丁均在忽略目录内。

### 单核超时复测

按完整目录对照发现的状态 124 单独筛选用例，分两批对两套 libc 各运行 5 轮。表中数据为对应 libc 的判分原始分。两版在同轮交替先后顺序，维持原有的每个 ELF 5 秒预算。原始样本和退出码在 `retry-samples.json`、`extra-samples.json`，未将复测分数加回全量。

| 组和用例 | 全量变化 | 上轮 5 次 | 本轮 5 次 |
|---|---:|---|---|
| glibc fcntl15_64 | 12 → 0 | 均 12 | 均 12 |
| glibc fsx-linux | 1 → 0 | 0、0、0、0、1 | 0、0、0、0、1 |
| glibc kcmp01 | 5 → 0 | 5、5、0、0、5 | 均 5 |
| glibc memfd_create01 | 27 → 0 | 均 27 | 均 27 |
| glibc mmap06 | 8 → 0 | 均 8 | 均 8 |
| musl fork_procs | 1 → 0 | 均 1 | 均 1 |
| musl llistxattr01 | 1 → 0 | 均 1 | 均 1 |
| musl mount01 | 2 → 0 | 均 2 | 均 2 |
| musl mq_timedsend01 | 32 → 0 | 均 32 | 均 32 |

两批 21 个用例的配对复测没有出现新版本低于旧版本的原始分。`memfd_create01` 和 `mq_timedsend01` 在两版复测时均仍有失败断言，退出状态为 1，得分来自通过的部分。`fsx-linux` 在两版各超时 4 次，仍不稳定。单次全量出现的时限波动未能确定原因。

### 8 核 LTP 专项

在独立副本使用 `c5.filter` 选取每套实际安装的 134 个入口，交替两版运行次序。前后镜像、CPU、内存和单项预算一致。配对运行目录为 `{base,now}R2smp-{0,2,3,4,5}`，逐例数据在 `smp-samples.json`。下列数字仅表示专项原始分。

| 组 | 上轮 5 次 | 本轮 5 次 | 增量中位数 | 增量范围 |
|---|---|---|---|---|
| glibc | 536、536、536、536、536 | 917、917、917、917、917 | +381 | +381 至 +381 |
| musl | 543、543、543、543、543 | 919、919、916、919、919 | +376 | +373 至 +376 |

首轮每套 29 项增分，0 项降分。5 轮中仅第 3 轮 musl 的 `open_tree02` 在 5 秒时限内没有结束，原始分从 3 降至 0。其余轮次该项均为 3 分。`batch2-0`、`batch3-0`、`batch4-0` 为开发过程中 19、53、92 项的单核专项，只用于定位问题。

## 2026-12-12 · M5 · RISC-V64 LTP

基线为 GitLab `main@7516856`。本轮只测 RV 的 LTP。单核分别构建 musl 和 glibc 入口，每次启动扫描一套完整安装目录。8 核只跑与修改相关的 LTP 子集。其余组未复测。

### 机制与范围

| 入口 | 状态 | 可观察行为与边界 |
|---|---|---|
| `splice`、`O_PATH`、`open_tree(428)` | PARTIAL | 拒绝不可读写的端点、目录和追加目标。源管道先窥读，按实际写入量消费。非克隆路径引用复用 openat，克隆和空路径模式仍不支持。 |
| `readahead(213)` | PARTIAL | 通过统一页缓存预读 EXT4 普通文件，每次最多 32 页，逐页归还借用引用。保持文件偏移，按 EOF 限幅。 |
| `signalfd4(74)`、`rt_sigpending(136)`、`rt_sigtimedwait` | PARTIAL | 共享打开对象保存选取掩码，CLOEXEC 按 fd 保存。读取、等待和 poll 检查目标任务的待决集合，成功复制后消费。沿用每个信号一位的模型，同号实时信号多次排队仍缺失。 |
| `ppoll(73)`、`rt_sigsuspend(133)` | PARTIAL | 登记睡眠前安装临时掩码并检查待决位。信号帧保存原掩码，正常唤醒或超时在返回用户态时恢复。ppoll 区分过大的 nfds（EINVAL）和不可访问的数组（EFAULT），仍限制为 128 项。 |
| tmpfs 创建、chmod 与 ftruncate | PARTIAL | 目录项发布前处理父目录组继承、附加组及 umask。拒绝只读描述符截断。组继承的验证限于 tmpfs。 |
| inotify 与 `/proc/<pid>/fdinfo` | PARTIAL | 从目标 fd 和监视表生成实际位置、标志和掩码。处理一次性监视与 tmpfs 删除后的事件过滤。路径监视仍有跨重命名和同名重建限制。 |

上述操作沿用内核现有的系统调用与任务状态串行化协议。8 核启动结果仅覆盖已执行场景。未改测试发现、计时预算、官方镜像或判分器。

### 构建与计分

- WSL 中使用 RISC-V GCC 11.4.0，在提交根执行 `make -j10 all` 生成 ELF64 RISC-V `kernel-rv` 和 FAT 辅助盘。干净构建的默认内核与工作区内核可加载内容一致。BJTU 的 GCC 9.4 无法识别默认 ISA 扩展，实测使用 WSL 交叉编译产物。
- 单组构建命令为 `make -j10 all EXTRA_CFLAGS='-DM4_GROUP_TEST -DM4_FILTER=\"ltp\" -DM4_MUSL_ONLY'`，glibc 改用 `-DM4_GLIBC_ONLY`。基线和候选使用同一组选择参数。BJTU 上使用 QEMU 9.2.1、virt、1 GiB、默认 BIOS、UTC RTC、`-no-reboot` 和 `-snapshot`。x0 为 pre-20250615 原始 EXT4 盘，x1 为源码构建的 FAT 盘。x0 SHA-256 为 `95973543db6b84a9a5e70f30da466ce292867aff5b689fb14c88dc9406e378b8`。
- 源码与镜像版本为 LTP 20240524。依据 `lib/tst_fd.c`、`testcases/kernel/syscalls/` 下的 splice、accept、readahead、signalfd、sigpending、open_tree、creat、mkdir、inotify 等用例，以及目标 RISC-V UAPI 校核。原始分取官方 `judge_ltp-{musl,glibc}.py` 从 Summary 解析的 passed 总和，折算分按 `postwork.py` 的 `500 * log10(1 + 9 * raw / 10000)` 计算。
- 构建 PASS。默认配置、musl 单组和 glibc 单组分别从干净副本编译，使用 `riscv64-linux-gnu-objcopy -O binary` 和 `cmp` 核对各自可加载内容。两套实测 ELF 的完整 SHA-256 与上传前一致。

### 单核完整目录对照

LTP 功能验收为 PARTIAL。以下为同一镜像、相同单组参数下的各一次单核全量运行，计分器使用 BJTU 上 `autotest@d1bb3a3` 的 judge 与 postwork。分数为本地判分结果，未向平台提交。

| 组 | 启动 / 判分器解析 | 原始分 | 折算分 | 增分 / 降分项 | 状态 124 | 运行秒数 |
|---|---|---|---|---|---|---|
| ltp-glibc-rv | 2840 / 2839 | 4055 → 4202 (+147) | 333.7031 → 339.7957 (+6.0926) | 24 / 0 | 225 → 225 | 966 → 903 |
| ltp-musl-rv | 2820 / 2820 | 4004 → 4146 (+142) | 331.5488 → 337.4948 (+5.9460) | 23 / 0 | 229 → 224 | 912 → 858 |

两组原始分合计增加 289，折算分增加 12.0386。每组前后启动顺序一致，每个入口都有结束状态。四次 QEMU 均在组内时限内主动退出，退出码为 0，stderr 为空。glibc 的 `cpuset_memory_pressure` 输出末尾无换行，结束标记紧随用法文本，判分器在两版均未单独解析该项。保留原日志，未补分。基线已有的 `kernel/lib/log.c` 诊断尾行含“no tests executed”，核对执行情况使用实际组标记、入口记录和 Summary。

两套 libc 共同增分最多的是 `splice07`（203 → 279，失败断言 12 → 0）。修复管道两端校验，同时让文件描述符生成器能覆盖 signalfd 与非克隆 open_tree 引用。两套的 `readahead01` 均由 0 → 15，`creat09` 由 0 → 8，`inotify12` 由 4 → 9。glibc 的 `sigwaitinfo01`、`sigtimedwait01` 各增加 5 分，musl 两项仍超时。基线的 `pidfd_open03` 和 musl 的 `epoll_wait03` 有超时，不能把这些分数的变化全部归因于内核修复。

### RV LTP 专项与复测

- 8 核专项在独立构建副本按相同清单筛选入口。最初的 56 项中，musl 原始分 477 → 609，glibc 483 → 625。全量对照发现中间版本的 `ppoll01` 两套均从 18 降至 16。加入临时掩码和坏地址处理后，将专项扩至每套 63 项，`ppoll01` 两套均为 20 分。
- 8 核最终专项（`refmore8-0`、`fixed8-0`）中，glibc 510 → 653，20 项增加、0 项降低。musl 504 → 627，19 项增加，`splice04` 和 `waitid08` 在打印首条用例断言前超时，分别少 1 和 10 分。专项分数不并入单核全量结果。
- 中间版本的 `fsx-linux` 在 glibc 全量中超时。5 次 1 核配对复测中，glibc 的基线通过 1 次，中间版本通过 0 次，其余为 124。musl 两版均为 5 次 124。保留原始 `{ref,final}-fsx-{1..5}` 样本。

最终版本用 6 项 LTP 子集在 1 核和 8 核各做 5 轮配对复测，每轮交替基线与候选的执行顺序。样本在 `repeat{ref,fixed}-{1,8}-{1..5}` 和 `repeated.json` 中。下表为每组 5 次的退出状态 0 次数（基线 → 候选）。多次配对的原始分逐轮保留，未用专项结果替换全量计分。

| 用例 | 1 核 glibc | 1 核 musl | 8 核 glibc | 8 核 musl |
|---|---|---|---|---|
| ppoll01 | 0 → 5 | 0 → 5 | 0 → 5 | 0 → 5 |
| splice04、msgsnd01、pread01_64（各项） | 5 → 5 | 5 → 5 | 5 → 5 | 5 → 5 |
| waitid08 | 5 → 5 | 5 → 4 | 5 → 5 | 5 → 5 |
| fsx-linux | 3 → 0 | 0 → 0 | 0 → 1 | 0 → 0 |

`ppoll01` 四种配置各轮的原始分都从 18 增至 20。`waitid08` 的 1 核 musl 候选原始分为 0、10、10、10、10，中位数为 10。`fsx-linux` 使用时间播种的随机文件操作，1 核 glibc 基线原始分为 1、0、0、1、1，候选为五个 0，中位数从 1 降到 0。8 核 glibc 候选为 0、1、0、0、0。超时返回 124，是否有稳定影响仍需定位。

### 原始证据

- 单核全量基线为 `ref-{musl,glibc}`，最终结果为 `fixed-{musl,glibc}`。`opt-*`、`final-*` 是修复 ppoll 前的中间构建，`ref8-0` 与 `last8-0` 为早期 56 项专项。
- 本地证据目录 `docs/logs/ltp-rv-20261212/` 按仓库约定忽略。保留 QEMU 命令、串口、进程退出码、分组结果和计分输出，`python3 -B verify.py` 校对用例顺序、结束标记和分数并生成差异表。
- `fixed-comparison.json`、`fixed-changes.csv` 对应单核全量，`more8-comparison.json` 和 `more8-changes.csv` 对应 8 核 63 项。原始证据下载后通过 `sha256sum -c evidence.sha256`。本轮未运行其他套件或 Linux guest strace，未测量跨套件性能。

> 2026-12-10 `comment` 分支注释与文档续作：已逐一检查 `kernel/` 下 49 个 C/H 文件，其中 44 个文件补充或修正了中文文件头、类型、公共函数、函数式宏及复杂私有函数注释；其余 5 个文件的现有注释保留。所有非 `static` 函数定义均有对应 kernel-doc 函数头；自解释的一行私有适配函数依注释规范省略函数头。已新增 [文档导航](README.md)、[性能设计证据](optimization/README.md) 与 [八篇阶段文档](history/README.md)。改动文件与 `HEAD` 的去注释词法序列一致，`git diff --check` 通过；本轮按用户要求未运行 kernel-doc、checkpatch、编译或测例，故注释生成器与构建结果未验证。历史阶段及测例状态仍以对应原始日志为准。

| 对象/入口 | 状态 | 证据 |
|---|---|---|
| M0 S-mode boot、UART、FDT timebase/rdtime、trap、SBI shutdown | PASS（当前目标 QEMU 10.0.2） | `docs/logs/serial-m0.log`, `serial-trap.log` |
| x0 virtio-mmio v1 只读 IN、无 x1、双盘识别 | PASS（QEMU 10.0.2） | `serial-m0.log`, `serial-dual-disk.log` |
| virtio-mmio v2 | PARTIAL（有代码，未实机验证） | `kernel/virtio.c` |
| EXT4 4 KiB/extent/目录只读、根及 musl/glibc 脚本扫描、ELF 头 | PASS（目标镜像布局）；通用 EXT4 PARTIAL | `serial-m0.log`, `serial-root-fixture.log` |
| M1 syscall、进程/线程、MM、VFS 写、脚本/ELF 实际执行 | PARTIAL（仅单任务机制专项）；官方脚本执行 NOT_STARTED | 下列 M1 专项日志；无 basic 组输出 |
| basic run-all、libctest、性能、SMP | NOT_STARTED | 阶段未到；未宣称通过 |
| QEMU 10.0.2 当前目标版本 | PASS（环境核验） | 用户最新要求；`zhouzhouyi/os-contest:20260510` 内 `qemu-system-riscv64 --version` 为 10.0.2 |
| M1 只读路径查找/文件读取、ELF 程序头与解释器解析 | PARTIAL | `kernel/ext4.c`, `kernel/elf.c`; `docs/logs/serial-m1-elf.log` |
| M1 Sv39、VMA、匿名懒分配、PT_LOAD | PARTIAL | `kernel/vm.c`; `docs/logs/serial-m1-vm.log`；尚无 COW、完整页生命周期 |
| M1 U-mode trap、FP 保存、单任务 fd 表与 EXT4 读写子集 | PARTIAL | `kernel/arch/riscv64/user.S`, `kernel/syscall/dispatch.c`；第 2 步覆盖层日志见文末；尚无调度和通用页缓存 |

当前直接启动的官方 basic 单项中，`brk/getpid/getppid/write/gettimeofday/uname/open/read/fstat/getcwd/getdents/dup/dup2/sleep/times` 的 checker 断言均通过；详见 [阶段测试报告](history/early/test-report.md)。这不是 `run-all.sh`，没有官方测试组调度与全套串行输出。下文第 2 步已新增目标 EXT4 镜像上的创建/写入/目录操作/文件映射。fork/wait、管道、真实 mount、脚本执行仍未实现。下一项未通过验收门是 M1 basic 全组逐断言；尚不可合并主分支。

2026-11-28 HAL/目录重构后，上述 15 个直接单项共 43/43 断言在同一目标容器复测通过；标准构建、M0、FS/VM/USER 专项和 trap 诊断也复测。当前源码路径以 [HAL 重构](history/early/hal-refactor.md) 对照表为准；上方历史日志证据不因文件迁移改名。M1 阶段门仍未通过。

## M1 逐步开发：第 1 步（2026-11-29）

| 对象 | 状态 | 实际证据 |
|---|---|---|
| 同一次启动串行执行官方 `brk`、`getpid` | PASS（开发专项，不等于 `run-all.sh`） | `docs/logs/serial-m1-serial.log`、`checker-m1-serial.json`；两项各 3/3，`verify-m1-serial.py` 退出 0，QEMU 退出 0 |
| 用户非页异常不终止整机 | PASS（单任务故障隔离专项） | `serial-m1-fault.log`：`ebreak` cause 3 后继续运行 `getpid` 3/3，QEMU 主动退出 0 |
| 既有直接单项无退化 | PASS（15 项、43/43） | `serial-m1-step1-<name>.log`、`checker-m1-step1-<name>.json`；逐项构建/QEMU/checker/逐断言检查均退出 0 |
| U-mode/FP 专项与标准 M0 | PASS | `serial-m1-step1-probe.log`；`build-m1-step1-standard.log`、`serial-m1-step1-standard.log`，M0 验证退出 0 |
| 官方 `basic/run-all.sh` 全组与 M1 阶段门 | PARTIAL | 尚无全组日志；可写 VFS、管道、fork/wait/exec、真实 FAT mount 等仍缺。不可合并主分支。 |

本步使用 QEMU 10.0.2 容器。`SUBMISSION.md` 和根 `AGENTS.md` 的 9.2.1 历史目标与用户已更新的 10.0.2 目标不一致，以用户当前指定容器为准；规范文件未改动。用户已确认进入第 2 步。

## M1 逐步开发：第 2 步（2026-11-29）

| 入口/子操作 | 状态 | 证据与限制 |
|---|---|---|
| `openat` 创建、`O_WRONLY/O_RDWR/O_TRUNC`，普通文件 `write/read/fstat` | PASS（当前 basic 目标布局）；通用 EXT4 PARTIAL | U-mode 往返探针 `serial-m1-step2-roundtrip2.log`：写入、关闭、重开、删除后从旧 fd 读取、截断、共享映射修改、重开校验均实际成功；`fsck-m1-step2-roundtrip2.log` 无错误。仅支持目标镜像的 4 KiB、256B inode、64B 描述符与内联 extent 写入。 |
| `mkdirat`、`unlinkat` | PASS（basic 简单路径）；通用路径/失败回滚 PARTIAL | glibc/musl 官方 `mkdir` 各 3/3、`unlink` 各 2/2；新目录和删除后覆盖层经 `e2fsck -fn` 无错误。 |
| 文件 `mmap`、`munmap` | PASS（basic 用法）；通用映射一致性 PARTIAL | glibc/musl 官方 `mmap` 各 3/3、`munmap` 各 4/4；U-mode 探针验证共享映射修改经 `munmap` 写回并重开可读。未实现跨 fd 并发共享页缓存。 |
| 第 1 步与既有单项回归 | PASS | 同启 brk/getpid 3/3+3/3；15 项直接单项 43/43；标准 `make all`、ELF64 RV、M0 QEMU 验证退出 0。 |
| 官方 `basic/run-all.sh` 全组 | PARTIAL | 第 2 步仅覆盖指定文件/映射用例；第 3、4 步尚未开始，不可合并主分支。 |

所有写盘专项使用新的 qcow2 覆盖层，以官方 `sdcard-rv.img` 作为只读 backing；原始 raw 盘未改写。目标 QEMU 为容器内 10.0.2。最新粘贴任务要求每一大步验证后暂停，故第 3 步待用户确认。

第 2 步末尾的错误码、`munmap` 失败前检查和 unlink 收尾重试修正后，相关用例再次通过；最终标准构建与 M0 证据为 `docs/logs/build-m1-step2-standard-delivery.log`、`serial-m1-step2-standard-delivery.log`。本步结论仍限于目标测例与正常关机后的文件系统一致性。

补充 U-mode 探针已分别验证只读私有映射、可写私有映射不写回、共享映射写回；`serial-m1-step2-mapping-modes.log` 退出 0，`fsck-m1-step2-mapping-modes.log` 无错误。最后一次根标准产物证据更新为 `build-m1-step2-standard-final.log`、`serial-m1-step2-standard-final.log`。

## M1 逐步开发：第 3 步（2026-11-29）

已在 `basic` 分支实现进程/管道的单核协作路径、独立任务内核栈与 trap frame、fork 逐页复制、`clone` 常用标志、`wait4`、`sched_yield`、管道端点、事务式 `execve` 和 argv/envp/auxv 栈。官方 `fork/wait/waitpid/clone/exit/yield/pipe/execve` 八项分别在 glibc 与 musl 下逐条通过，共 56/56；证据为 `docs/logs/step3-final-<libc>-<case>.{log,json}`。既有第 2 步五项在两套库下各 16/16；标准 `make clean && make all` 生成 ELF64 `kernel-rv`，QEMU M0 验证 11 项 PASS。当前根产物在最后一次 `make -s -B all` 后恢复为标准构建。

限制：官方用例未覆盖管道满缓冲压力、共享 Mm 的复杂嵌套执行、线程组信号和多核抢占；这些不计为已验证。完整 `run-all.sh` 仍未运行，M1 阶段门尚未满足。按用户逐步确认要求，第 4 步和合并主分支待后续确认。

## M1 逐步开发：第 4 步（2026-11-29）

| 入口/子操作 | 状态 | 实际证据 |
|---|---|---|
| 从 EXT4 扫描结果解析实际 basic 组脚本与 32 项 `run-all.sh` 列表 | PASS | `step4-final.log` 两组各 32 个 Testing，`verify-basic-runall.py` 确认顺序；C 无固定测例数组 |
| `mount(vfat)` / `umount2`，x1 FAT16 第 2 分区 | PASS（basic 路径）；通用 FAT 文件操作 PARTIAL | `step4-final.log` 中两套 mount/umount 均返回 0；`step4-final-x1-fsck.log` 无错误。无 x1 时返回 `-ENODEV`，`step4-no-x1.log` 两组仍结束 |
| 脚本组标记、输出隔离与主动关机 | PASS | `step4-final.log` 两对 `basic-musl/basic-glibc` 标记；内核诊断串 0 命中；QEMU/验证链退出 0，未触发 timeout |
| 官方完整 basic 组 | PASS（当前指定 QEMU 10.0.2） | `step4-final-basic-musl.json` 32 项 102/102；`step4-final-basic-glibc.json` 32 项 102/102；合计 64 项 204/204，全部 `res=true` |
| 根构建、M0 与镜像一致性 | PASS | `make clean; make all` ELF64；`step4-m0.log` M0 11 项 PASS；x0 `e2fsck -fn`、x1 `fsck.fat -n` 退出 0 |
| QEMU 9.2.1 复测 | 未运行 | 当前用户明确以 10.0.2 容器为准；根旧规范仍写 9.2.1，未声称在该版本验证 |

默认根 `make all` 现在从随仓源码生成可选 `disk.img`，并构建整组驱动；最后一次 M0 专项后已重新运行 `make -s -B all`，根 `kernel-rv` 恢复默认构建。按最新任务的逐步刹车规则，本步汇报后暂停；此前用户要求正确后合并主分支，该动作留在确认本步结果后执行。

## M2 开发（dynamic 分支，2026-11-29）

| 项目 | 状态 | 证据与边界 |
|---|---|
| 静态 BusyBox/Lua 装载、重叠 PT_LOAD 与 shebang | PARTIAL | `m2-probe-i.log` 已真实进入四组；`m2-probe-j.log` 中 Lua musl 9 项真实 success。最终 Lua 两套见下一行。 |
| Lua musl/glibc 各九项 | PASS（当前 QEMU 10.0.2 容器） | `m2-lua-only.log`，`python tools/verify-m2.py ... --group lua` 退出 0，9/9 + 9/9；QEMU 主动退出 0。 |
| BusyBox 全组 | PASS（官方脚本，当前容器） | `m2-final.log` 中 musl/glibc 各 55/55，QEMU 和 `verify-m2.py` 均退出 0；旧 `m2-busybox-long.log` 曾在 `find` 阶段超时，不计通过。 |
| COW 私有数据、匿名映射与内核 copyout | PASS（专项）；SMP shootdown 未验证 | 独立源码 `tools/m2-cow-probe.c`、`m2-fixture-cow-c.log`：父子隔离与内核写用户页成功，`-smp 2` QEMU 主动退出 0。 |
| `/proc`、`/dev`、statfs、syslog、RTC、重命名、时间戳、后台 kill | PARTIAL | 独立 fixture 日志 `m2-fixture.log`、`m2-fixture-proc-d.log`、`m2-fixture-signal-e.log` 对应命令状态 0；完整信号帧和通用 proc/dev 未完成。 |
| M1 basic 回归 | PASS（最终默认构建） | `m2-default.log`：双盘、`-smp 2`，官方 checker musl/glibc 各 32 项 102/102，合计 204/204；同启 M2 四组也由 `verify-m2.py` 验证。 |

默认根构建串行执行 M1 与 M2，M2 专项也可通过 `EXTRA_CFLAGS=-DM2_GROUP_TEST` 单独运行。`make clean && make all`、ELF64/RISC-V、双盘双核 QEMU、basic 官方 checker、M2 逐行 checker 全部退出 0；官方四组、COW 专项和 M1 无退化构成当前 **M2 阶段验收门 PASS**。原始 x0 覆盖层的只读 `e2fsck -fn` 退出 0。通用信号帧、完整 ppoll 和多 hart 并发仍是已记录的语义边界；本轮不合并主分支。
## M3 开发（musl 分支，2026-11-30）

| 入口/子操作 | 状态 | 证据与下一步 |
|---|---|---|
| 官方 musl 静态 107 项 | PARTIAL | `m3-pread-zero.log` 完整执行 95/107 Pass；之后线程创建可达但 `pthread_cancel` 阻塞，`m3-thread-static.log` QEMU timeout 124。须解决取消信号并重新跑完清单。 |
| 官方 musl 动态 110 项 | PARTIAL | `m3-core-dynamic.log` 完整执行 92/110 Pass；`m3-fixed-dynamic.log` 中 `dlopen` 已 Pass，但该运行超时，不能作为全清单结论。 |
| 官方 glibc 静态/动态 | NOT_STARTED | 本轮尚未运行。 |
| `socket.c` 静态单项 | PASS（专项） | `m3-socket-probe.log`：官方 test `Pass!`、QEMU 退出 0；完整静态/动态仍待回归。 |
| clone/futex/线程组/robust | PARTIAL | `m3-clone-trace.log` 捕获 musl flags `0x7d0f00`；已补 CLONE_FS/FILES、基本 futex、clear_tid 与 group cleanup；取消信号、robust、PI 未完成。 |
| M1/M2 零退化门 | NOT_STARTED | 当前 M3 源码尚无最终默认根构建、双盘双核 basic/M2 回归证据。 |

M3 阶段门 **未通过**。测试矩阵与命令退出码见 [阶段测试报告](history/early/test-report.md)，具体问题见 [问题记录](history/early/issue-log.md)。

### 2026-12-01 续作节点

| 项目 | 状态 | 当前证据 |
|---|---|---|
| musl static / dynamic 全清单 | PASS | `m3-musl-requeue.log` 与 `m3-musl-after-fix.log`：static 107/107、dynamic 110/110；QEMU 与 `verify-m3.py --libc musl` 均退出 0。 |
| robust futex WAKE | PASS（官方聚焦） | 删除对 WAIT/WAKE 无关第五参数的错误检查后，`m3-robust-confirm.log` 的 `pthread_robust_detach` 为 `Pass!`、QEMU 0；完整 musl 清单中的 robust 也均 Pass。 |
| glibc static / dynamic | PARTIAL | `m3-glibc-fix2.log`：static **89/107**（+2：`stat`、`pthread_cancel`）、dynamic **90/110**（+1：`stat`）；QEMU 0、`verify-m3.py` 1。已修复 `si_pid`/`si_uid` 信号元数据、`clock_gettime`/`clock_getres` 粗粒度时钟（`CLOCK_REALTIME_COARSE`/`CLOCK_MONOTONIC_COARSE`/`CLOCK_MONOTONIC_RAW`）、`clock_nanosleep`(115) 及 `setpgid`/`getpgid`/`getsid`/`setsid`(154-157)。动态取消三项仍因镜像 `/glibc/lib` 缺 `libgcc_s.so.1` 报错；其余失败为 musl-specific `libc-test` 行为或缺少 UTF-8 locale 数据。 |
| musl 取消点、条件变量 | PASS（两套完整清单） | `m3-cancel-shm.log` 聚焦 Pass；`m3-cond-requeue.log` 聚焦 Pass；`m3-musl-requeue.log` 中 `pthread_cancel_points`、`pthread_cond`、`pthread_cond_smasher` 静态/动态均 Pass。 |
| M1/M2 与根构建最终门 | PASS | 根 `make clean && make all` 退出 0，ELF64/RISC-V；`m3-regress-dual2.log` 双盘双核 QEMU 0，basic 204/204、BusyBox 两套各 55/55、Lua 两套各 9/9，两个核验器均 0。 |

M3 阶段门继续保持 **未通过**，不合并分支。

## M4 开发（schedule 分支，2026-12-01）

| 入口/测试组 | 状态 | 证据与边界 |
|---|---|---|
| `libcbench` (musl / glibc) | PASS（musl 全项 14s；glibc 除 `b_pthread_createjoin_serial2` 外全项通过） | `m4-libcbench-musl-smp1.log`（`b_stdio_putcgetc` 由 62.8s 降至 1.2s）、`m4-libcbench-glibc-smp1.log`；已扩展 `mmap` 空间至 `[0x40000000, 0x3f00000000)` 并合并相邻匿名 VMA |
| `cyclictest` + `hackbench` (musl) | PASS | `m4-cyclictest-musl-smp1.log`（32s 退出 0）：`NO_STRESS_P1/P8`、`STRESS_P1/P8`（400 进程 `hackbench` 并发压力）、`kill hackbench: success` 全部通过；实现 `SCHED_FIFO`/`SCHED_RR` 优先级抢占 + RT 带宽节流、`sched_*`(118–127)、`AF_UNIX socketpair`(199)、`SIGPIPE` 与进程组信号投递 |
| `netperf` (musl) | PASS | `m4-netperf-musl-smp1.log`（14s 退出 0）：`UDP_STREAM`、`TCP_STREAM`、`UDP_RR`(5620 trans/s)、`TCP_RR`(5723 trans/s)、`TCP_CRR`(3136 trans/s) 5/5 全部 `success`；实现 `pselect6`(72，支持 `nfds<=1024`)、`getitimer`/`setitimer`(102/103)、`SO_DONTROUTE` |
| `iperf` (musl) | PASS | `m4-iperf-musl-smp1.log`（24s 退出 0）：`BASIC_UDP`、`BASIC_TCP`(450 Mb/s)、`PARALLEL_UDP`(1.13 Gb/s)、`PARALLEL_TCP`(882 Mb/s)、`REVERSE_UDP`(591 Mb/s)、`REVERSE_TCP`(464 Mb/s) 6/6 全部 `success`；实现完整回环 TCP 16KiB 流缓冲/16 深度连接队列、UDP 8 槽队列 + `SO_REUSEADDR` 已连接优先分发、`/dev/urandom`、`getrusage`(165)、`ftruncate`(46) 扩展 |
| `iozone` (musl) | PASS | `m4-iozone-musl-smp1.log`（125s 退出 0）：4MiB 自动 13 列 + 全部 7 组 `-t 4` 多进程吞吐（写/读/随机/逆序/步进/fwrite/pread+pwrite/preadv+pwritev）8/8 全部完成，EXT4 块缓存命中 1,635,741 次（99.54%）；实现 4KiB 写回块缓存、多扇区 virtio 传输、EXT4 `depth=0->1` 外部叶子块升级（340 extents）、SysV 共享内存(194–197) 与 `pwrite64`/`preadv`/`pwritev`(68–70) |
| `unixbench` (musl) | PARTIAL（180s 探测窗前 10 项全过） | `m4-unixbench-musl-smp1.log`：`DHRY2`/`WHETSTONE`/`SYSCALL`/`CONTEXT`/`PIPE`/`SPAWN`/`EXECL`/`FS_*_SMALL` 均跑出有效数值；全脚本内置计时约 390s，需更长超时窗口跑完 |
| `lmbench` (musl) | PARTIAL | `m4-lmbench-musl-smp1.log`：`Simple stat: 766.3750 us` 有输出，其余 `lat_syscall` 耗时/输出需进一步排查 |
| `-smp 8` 回归与根默认构建 | PASS | 修复 OpenSBI 非 0 Boot HART 启动卡死（原子认领首个进入核）；`m4-basic-smp8.log` 双盘 `-smp 8` 下 `basic` 32/32、102/102 断言通过；根 `make clean && make all` 生成 ELF64 RISC-V `kernel-rv` |

## 中文注释进度（2026-12-01）

| 文件 | 状态 | 验证与下一项 |
|---|---|---|
| `kernel/arch/riscv64/include/hal/target.h` | PASS（已注释） | 仅新增文件头及 3 个对象宏注释；`git diff --check` 与宿主 GCC 语法检查通过。未提供队列，暂按路径字母序；下一文件为 `kernel/arch/riscv64/mmu.c`。 |

2026-12-01 续作：`kernel/` 下全部 19 个 C/H 文件已有中文注释覆盖。本轮新增页表、平台、陷入、驱动、EXT4/FAT、公共对象、基础库、MM、ELF/exec、组驱动、启动和 syscall 分发的类型与主要函数契约；`kernel/include/hal/hal.h` 既有中文契约注释保留。`kernel/syscall/dispatch.c` 按函数边界分块处理。自解释的私有短辅助函数保持未注释函数头，避免逐行复述。`git diff --numstat` 对本轮目标文件均显示仅新增行；未运行编译、测试、kernel-doc 或 checkpatch（按用户要求）。队列处理完毕，下一文件：无。

## 底层重构 R1（reconstruct 分支，2026-12-04）

完成 `REFACTOR_AGENT_GUIDE.md` 阶段 R1（侵入式双向链表 `list.h`、页式 `slab.c`、`FD_MAX=512` 按页动态 `fd_table`、`open_file`/`pipe_buffer`/`loop_socket` 动态对象池、128KiB TCP + 256 槽 UDP、`O(1)` 优先级调度队列 `rt_queues[100]+rt_bitmap[2]+other_queue`、有序 `sleep_list`/`itimer_list`、`pid_hash[64]`、`futex_buckets[64]` 及 `KASSERT` 状态不变量）。

| 验收项 | 基线（`os_serial_out_rv.txt`） | R1 实测（WSL Debian QEMU 10.0.13, `-m 256M -smp 1`） | 日志证据 |
|---|---|---|---|
| `lmbench-musl` `lat_ctx` | 0 行输出（FD 截断） | **`2 4 8 16 24 32 64 96` 全部 8 行输出（30.30~39.86 us）** | `docs/logs/r1-lmbench-musl-smp1.log` |
| `lmbench-musl` 关键延迟/带宽 | syscall 2.0us / sig 107us / pipe 483us / pipe_bw 68.8MB/s / fork+sh 314.8ms | **syscall 1.04us / sig 6.69us / pipe 216.8us / pipe_bw 118.89MB/s / fork+sh 63.7ms** | `docs/logs/r1-lmbench-musl-smp1.log` |
| `netperf-musl` `UDP_STREAM` | 收 8 包 / 0.06 Mbps | **收 21871/21871 包（0% 丢包）/ 174.62 Mbps** | `docs/logs/r1-netperf-musl-smp1.log` |
| `netperf-musl` `TCP_STREAM` / `UDP_RR` / `TCP_RR` | 33.28 Mbps / 2342 TPS / 2114 TPS | **94.31 Mbps / 4988.72 TPS / 3526.32 TPS** | `docs/logs/r1-netperf-musl-smp1.log` |
| `cyclictest-musl` `STRESS_P8` / `NO_STRESS_P8` | `T:1..7` 全 `C:0` 饿死 | **`T:0..7` 全部 `C>0`（1000..100），Max 248~408 us** | `docs/logs/r1-cyclictest-musl-smp1.log` |
| `cyclictest-glibc` `STRESS_P8` / `NO_STRESS_P8` | `T:1..7` 全 `C:0`；`NO_STRESS_P8` Max 25.1ms | **`T:0..7` 全部 `C>0`（1000..146），Max 211~371 us；`NO_STRESS_P8` Max 300~1632 us** | `docs/logs/r1-cyclictest-glibc-smp1.log` |
| `basic` (musl+glibc) 回归 | 204/204 | **PASS 204/204**（`verify-basic-runall.py` 退出 0） | `docs/logs/r1-basic-smp1.log` |
| `libctest-musl` 回归 | 217/217 | **PASS 217/217**（static 107/107, dynamic 110/110） | `docs/logs/r1-m3-smp1.log` |

**R1 阶段验收门：PASS**（Git 回滚点：`r1-pass`）。

### 阶段 R2：统一页缓存、Dcache/Icache 与真 tmpfs（已完成，tag `r2-pass`）

- **R2.1（`eb01bb7`）**：引入物理页帧描述符 `struct page`（`kernel/include/page.h`），替换 `frame_refs[]`，完整维护 `refcount`/`mapcount`/`pin_count`/`flags`/`mapping`/`index`/`lru`/`hash` 与 `vm_register_reclaim()` 回调。
- **R2.2（`1a8e558`）**：新增统一页缓存（`kernel/mm/pagecache.c`）、Dentry/Inode 哈希缓存（`kernel/fs/dcache.c`，含负缓存与写操作原子失效）、内存文件系统 `tmpfs`（`kernel/fs/tmpfs.c`）及 VFS 挂载路由层（`kernel/fs/vfs.c`）；启动自动挂载 `/tmp` 与 `/dev/shm` 为 `tmpfs`，关机路径执行 `pagecache_writeback_all()` → `ext4_sync()` → 串口排空 → `poweroff`。
- **R2.3**：全量打通 `ext4`/`tmpfs` 读写、`mmap` 统一页缓存共享映射与私有 COW、`execve` 执行 `tmpfs` ELF、`mount(NULL, ..., "tmpfs", ...)` 与 `MS_REMOUNT | MS_RDONLY`、`utimensat` 时间戳同步；修复 `hal_rtc_nanoseconds()` 在 `satp == 0` 停机直通模式下访问高位 Sv39 别名导致的关机写回缺页与重入问题，并为 `shutdown()` 增加防重入保护。

| 验证项 | R1 基线 | R2 实测 | 提升 / 状态 | 日志路径 |
|---|---:|---:|---|---|
| `basic` (musl+glibc) | 204/204 | 204/204 | PASS | `docs/logs/r2-gate-basic-smp1.log` |
| `M2` (`busybox`+`lua` musl/glibc) | PASS | PASS (lua 9/9 × 2) | PASS | `docs/logs/r2-m2-smp1.log` |
| `libctest-musl` (static+dynamic) | 217/217 | 217/217 (107+110) | PASS | `docs/logs/r2-m3-smp1.log` |
| `iozone-musl` | PASS | PASS (107s) | PASS | `docs/logs/r2-iozone-musl-smp1.log` |
| `libcbench-musl` `b_stdio_putcgetc` | 4.31s (基线) | **0.310s** | 13.9× 加速 | `docs/logs/r2-libcbench-musl-smp1.log` |
| `libcbench-musl` `b_stdio_putcgetc_unlocked` | 5.17s (基线) | **0.297s** | 17.4× 加速 | `docs/logs/r2-libcbench-musl-smp1.log` |
| `lmbench-musl` `Simple stat` | 473.51 us | **7.45 us** | 63.6× 加速 (< 50 us 门限) | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `Simple open/close` | 498.91 us | **9.11 us** | 54.7× 加速 (< 50 us 门限) | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `Pagefaults` | 31.77 us | **10.49 us** | 3.0× 加速 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `lat_mmap 512k` | 256 us | **66 us** | 3.9× 加速 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `lmdd` write bw | 6505 KB/s (基线 1270) | **6903 KB/s** | 5.4× vs 基线 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `bw_file_rd io_only` | 43.73 MB/s (基线 30) | **560.09 MB/s** | 12.8× vs R1 / 18.7× vs 基线 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `bw_file_rd open2close` | 44.74 MB/s | **569.62 MB/s** | 12.7× vs R1 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `bw_mmap_rd open2close` | 122.57 MB/s | **378.13 MB/s** | 3.1× vs R1 | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `lmbench-musl` `lat_fs` 0k/1k/4k/10k | 1425/862/715/415 | **1386/1294/1293/1255** | 10k 3.0× 加速，无 `ENOSPC` | `docs/logs/r2-lmbench-full-lmbench-musl-smp1.log` |
| `ltp-musl` 45s 探针 (`acct01` 等) | `EFAULT`/`EBUSY` | `mount(NULL,tmpfs)` & `MS_REMOUNT\|MS_RDONLY` 通过 | PASS | `docs/logs/r2-final-ltp-musl-smp1.log` |

**R2 阶段验收门：PASS**（Git 回滚点：`r2-pass`）。

### 阶段 R3：RISC-V64 微架构热路径优化（已完成，tag `r3-pass`）

- **R3.1（`fd79c68`）**：实现基于 `fp_owner` 与 `sstatus.FS` 状态机的 Lazy FPU，内核编译改为纯 `-march=rv64imac_zicsr_zifencei -mabi=lp64`（自备 `__clzdi2`/`__ctzdi2`，移除 `-lgcc`）；`objdump -d kernel-rv` 核验全内核仅剩 66 条浮点指令（全在 `hal_fp_save_raw`/`hal_fp_restore_raw` 内），`user_trap_entry` 彻底移除每次陷入的 64 条 `fsd`/`fld`；`lua` 9/9 × musl/glibc 与 `libcbench` 全浮点测例零回归。
- **R3.2（`6fc0e8f` + `satp` 一致性补丁）**：在 `linker.ld` 新增 `.ex_table` 段，在 `user.S` 实现 `sstatus.SUM` 8 字节对齐快速拷贝 `hal_copy_user_raw` 与 `hal_strncpy_from_user_raw`；升级 S-mode 异常入口支持优先 `mm_fault` 懒分配/COW、坏地址经 `.ex_table` 返回 `-EFAULT` 零 panic；在 `user_range_sum_safe()` 校验硬件 `satp` 与 `current->mm->pt.root` 一致性（兼容跨进程唤醒的临时 `current` 切换）。
- **R3.3（`bb579df`）**：启用 Sv39 硬件 ASID（启动探测 16-bit ASID 掩码 + 代际号回绕），`hal_pt_activate()` 同代际切换免全量 `sfence.vma`，单页解映射/改权/COW 仅发 `sfence.vma va, asid`。
- **R3.4**：`struct mm` 增加 `last_vma` 单槽局部性缓存与按 `start` 严格有序的 VMA 数组（$O(\log V)$ 二分查找与 $O(1)$ 邻接合并），唯一匿名 COW 页复用严格校验 `PG_ANON && refcount == 1 && mapcount == 1 && pin_count == 0`。

| 验证项 | R2 / 基线 | R3 实测 | 提升 / 状态 | 日志路径 |
|---|---:|---:|---|---|
| `objdump` 内核 C 浮点指令 | 64+ 每次陷入 | **0**（仅 66 条在 save/restore 辅助函数） | PASS | `kernel-rv` |
| `basic` (musl+glibc) | 204/204 (14s) | **204/204** (13~15s) | PASS | `docs/logs/r3-gate-basic-smp1.log` |
| `M2` (`busybox`+`lua` musl/glibc) | lua 9/9 × 2 | **lua 9/9 × 2** | PASS | `docs/logs/r3-1-m2-smp1.log` |
| `libctest-musl` (static+dynamic) | 217/217 | **217/217** (107+110，含坏地址 EFAULT) | PASS | `docs/logs/r3-2-m3-smp1.log` |
| `libcbench-musl` `b_malloc_sparse` | 0.60s (基线) | **0.202s** | 3.0× 加速 | `docs/logs/r3-gate-libcbench-musl-smp1.log` |
| `libcbench-musl` `b_pthread_createjoin_serial1/2` | 1.25s (基线) | **0.391s / 0.342s** | 3.2×~3.7× 加速 | `docs/logs/r3-gate-libcbench-musl-smp1.log` |
| `netperf-musl` `UDP_STREAM` | 174.62 Mbps | **232.06 Mbps** (29050/29050, 0% loss) | +32.9% | `docs/logs/r3-pass-netperf-musl-smp1.log` |
| `netperf-musl` `TCP_STREAM` | 94.31 Mbps | **112.03 Mbps** | +18.8% | `docs/logs/r3-pass-netperf-musl-smp1.log` |
| `netperf-musl` `TCP_RR` / `TCP_CRR` | 3526 / 2306 TPS | **3959.62 / 2554.30 TPS** | +12.3% / +10.7% | `docs/logs/r3-pass-netperf-musl-smp1.log` |
| `lmbench-musl` `Simple syscall` | 1.03 us | **0.995 us** | 突破 1 us | `docs/logs/r3-lmbench2-lmbench-musl-smp1.log` |
| `lmbench-musl` `Simple read` | 1.70 us | **1.41 us** | -17% | `docs/logs/r3-lmbench2-lmbench-musl-smp1.log` |
| `lmbench-musl` `Simple stat` / `open/close` | 7.45 / 9.11 us | **4.31 / 6.11 us** | -42% / -33% | `docs/logs/r3-gate-lmbench-musl-smp1.log` |

**R3 阶段验收门：PASS**（Git 回滚点：`r3-pass`）。

### 阶段 R4：统一 WaitQueue 协议与 VirtIO-Blk 中断/零拷贝化（已完成，tag `r4-pass`）

- **R4.1（`657f150`）**：新增 `kernel/include/waitqueue.h` 与 `kernel/syscall/waitqueue.c`；管道 `pipe_buffer` 挂载 `read_wq`/`write_wq`，彻底消除 `wake_pipe_readers`/`wake_pipe_writers` 跨 `mm` 代拷贝并改为 `sepc -= 4` 重入 + `sstatus.SUM` 高速拷贝；回环套接字 `loop_socket` 挂载 `wq`，`poll`/`pselect6` 挂载 `poll_wq`，将唤醒复杂度从 $O(\text{TASK\_MAX})$ 降至 $O(\text{等待者数})$；补齐 `WAIT_PIPE` 的 `SA_RESTART`/`-EINTR` 信号语义。
- **R4.2**：在 `mmu.c` 映射 QEMU virt PLIC（`0x0c000000..0x0c400000`），在 `platform.c`/`trap.c`/`table.c` 接入 `HAL_TRAP_EXT_IRQ`（`scause == (1UL<<63)|9`）外部中断认领/完成路径；`virtio_blk.c` 队列扩容至 32 槽，支持直映 RAM 缓冲区的零拷贝 DMA、中断状态应答与关机 `block_flush()`。

| 验证项 | R4 实测 | 状态 | 日志路径 |
|---|---|---|---|
| `basic` (musl+glibc) | 204/204 (15s) | PASS | `docs/logs/r4-gate-basic-smp1.log` |
| `iozone-musl` | status=0 (108s) | PASS | `docs/logs/r4-gate-iozone-musl-smp1.log` |
| `netperf-musl` | status=0 (14s) | PASS | `docs/logs/r4-gate-netperf-musl-smp1.log` |
| `iperf-musl` | status=0 (23s) | PASS | `docs/logs/r4-gate-iperf-musl-smp1.log` |
| `cyclictest-musl` | status=0 (15s) | PASS | `docs/logs/r4-gate-cyclictest-musl-smp1.log` |

**R4 阶段验收门：PASS**（Git 回滚点：`r4-pass`）。

### 阶段 R5：SMP 并发原语、Per-CPU、SBI IPI Shootdown 与条件受限 Page Stealing（已完成，tag `r5-pass`）

- **R5.1（`42843dd`）**：新增 `kernel/include/spinlock.h`（8 级全局锁序 + acquire/release 原子自旋锁）与 `kernel/include/percpu.h`（每核 64 页本地空闲页帧缓存栈）；将 `page->refcount`/`mapcount` 与 `file->refs` 改为 RISC-V 原子操作；`struct hal_page_table` 新增 `cpu_mask`，接入 OpenSBI RFNC `sbi_remote_sfence_vma_asid` 实现跨核精准按页 TLB shootdown。
- **R5.2**：实现默认关闭的条件受限 Page Stealing（`CONFIG_PAGE_STEAL=0`，严格校验 `PG_ANON && refcount==1 && mapcount==1 && pin_count==0` 与页对齐，不满足条件自动回退 R3 `sstatus.SUM` 慢路径），内置 `attempt/success/fallback/shootdown_ipi` 统计并在关机日志输出；完成 `-smp 1` 与 `-smp 8` 全量回归及根目录 `make clean && make all` 提交产物预检。

| 验证项 | 配置 | 实测结果 | 状态 | 日志路径 |
|---|---|---|---|---|
| `basic` (musl+glibc) | `-smp 1` | 204/204 (15s) | PASS | `docs/logs/r5-gate-basic-smp1.log` |
| `basic` (musl+glibc) | `-smp 8` | 204/204 (16s) | PASS | `docs/logs/r5-gate-basic-smp8.log` |
| `cyclictest-musl` | `-smp 8` | status=0 (15s) | PASS | `docs/logs/r5-gate-cyclictest-musl-smp8.log` |
| `netperf-musl` | `-smp 8` | status=0 (15s) | PASS | `docs/logs/r5-gate-netperf-musl-smp8.log` |
| `libcbench-musl` | `-smp 8` | status=0 (9s) | PASS | `docs/logs/r5-gate-libcbench-musl-smp8.log` |
| `iozone-musl` | `-smp 8` | status=0 (110s) | PASS | `docs/logs/r5-gate-iozone-musl-smp8.log` |
| `CONFIG_PAGE_STEAL=1` 构建 | 编译检查 | 零警告零错误 | PASS | — |
| 根 `make clean && make all` | 默认构建 | ELF64 RISC-V `kernel-rv` (871K, entry `0x80200000`) + `disk.img` (9.0M) | PASS | — |

**R5 阶段验收门：PASS**（Git 回滚点：`r5-pass`）。

---

## `effi` 分支：自动测评根因修复与效率优化（G1–G4）

基于真实测评框架 `e:\oscomp`（`qemu.smp=1, mem=1G, timeout=3600s`）全量基线日志与源码诊断，在 `effi` 分支按阶段实施以下修复与优化：

### 阶段 G1：消除 `vma->vnode` UAF 与 LTP 无限挂死（已完成，tag `g1-pass`）

- **G1.1（`9585c94`）**：新增 `vfs_inode_get()` / `vfs_inode_put()` 引用计数并在 `vfs_icache_remove()` 释放前强制 `pagecache_evict_inode()`；在 `mm_add_vma_ex` / `mm_reserve_vnode` / `mm_clone_copy` / `mm_unmap` / `mm_protect` / `mm_destroy` 与 `ext4_ops_close` / `tmpfs_ops_close` 全链路维护 `vnode->refs`，修复 `tmpfs_unlink` 提前释放被存活 VMA 持有的 `vfs_inode` 导致的页缓存污染（25+ LTP ELF 报 `not found` 及 `M1 file mapping writeback failed` 彻底清零）。
- **G1.2（`07b5ff7`）**：新增内核单测例看门狗 `user_set_deadline_ticks()`（超时退出码 124 并清理残留子进程/句柄/地址空间）、`run_ltp_group()` 直接扫描 `<root>/ltp/testcases/bin` 排序执行（4s 单例看门狗 + 600s 组预算，精确输出 `RUN LTP CASE` / `FAIL LTP CASE` 契约格式）以及 `sys_rt_sigsuspend(133)`，彻底消除 `cgroup_regression_3_1.sh` 等 `while true` 辅助脚本导致的 3600s 挂死。

### 阶段 G2：补齐 `/proc/self/*`、`readlinkat`、LTP `PATH` 与 `busybox` 别名（已完成，tag `g2-pass`）

- **G2（`ae1dd8e`）**：在 `struct task` 维护 `exe_path[256]`，支持 `/proc/self/exe`（`execve`/`openat`/`readlinkat(78)`）与 `/proc/self/mounts`；扩展 `PATH` 包含 `/ltp/testcases/bin` 并扩充 `busybox_applets[]`（`bash`/`awk`/`sed`/`tr`/`mktemp`/`chmod`/`chown`/`ln`/`readlink`/`mount`/`umount`/`diff`/`cmp`/`xargs` 等）。60s `ltp-musl` 探针确认 `_lib.sh: not found`、`tst_net.sh: not found`、`/proc/self/mounts: ENOENT` 均降为 **0**。

### 阶段 G3：`libctest-glibc` 与 `atof01` 根因核验（非内核缺陷，已归档跳过）

- 核验 `libc-test` 源码与镜像二进制：
  - `libctest-glibc` 动态 `pthread_cancel*` 因镜像缺失 `libgcc_s.so.1`；`daemon-failure` 为上游显式标注的 musl 专有行为；`setvbuf-unget` 因 glibc 动态扩展 `ungetc` 缓冲至超时。
  - `musl` 版 `atof01` 的 `compare fails, 0.000000 vs 3.000000` 经 `readelf`/`objdump` 证实为镜像 ABI 不匹配（`atof01` 编译为 `lp64d` 读 `fa0`，而 `/musl/lib/libc.so` 编译为 `lp64` 软浮点由 `a0` 返回 `double`；`glibc` 版 `lp64d` 一致）。

### 阶段 G4：稀疏页表遍历、定向 dcache 失效与 ext4 批量写元数据（已完成，tag `g4-pass`）

- 新增 `hal_pt_walk_user()`（`kernel/arch/riscv64/mmu.c`），遍历时遇到空 L2（1GiB）/ L1（2MiB）目录项 O(1) 跳过；重构 `mm_clone_copy()`（单遍建立子映射并同步 COW 降级源页）、`mm_unmap()`、`mm_madvise_dontneed()`、`mm_destroy()` 及 `writeback_range()`，避免对 8MiB 稀疏用户栈逐页扫描 2048 次。
- 新增 `dcache_invalidate_path()`（`kernel/fs/dcache.c`），在 `open(O_CREAT)` 与普通文件 `unlinkat` 时仅定向失效目标 `(parent_ino, leaf)`，保留目录 `rmdir`/`rename` 的全量失效保证安全。
- `ext4_write_file()`（`kernel/fs/ext4.c`）将 `mtime`/`ctime`/`write_inode()` 移出逐块写入循环，大文件顺序写仅更新一次磁盘 inode。

| 验证项 | 配置 | 实测结果 | 状态 | 日志路径 |
|---|---|---|---|---|
| `basic` (musl+glibc) | `-smp 1` | 204/204 (14s) | PASS | `docs/logs/g4-basic-smp1.log` |
| `basic` (musl+glibc) | `-smp 8` | 204/204 (14s) | PASS | `docs/logs/g4-basic-smp8.log` |
| `libctest-musl` | `-smp 1` | dynamic 110/110 + static 107/107 = **217/217** (101s) | PASS | `docs/logs/g4-m3-smp1.log` |
| `iozone-musl` | `-smp 1 -m 1G` | status=0 (137s)；4 writers 207MB/s，4 rewriters 258MB/s，rand-rd 169MB/s | PASS | `docs/logs/g4-iozone-musl-smp1.log` |
| `cyclictest-musl` | `-smp 1 -m 1G` | 4/4 PASS (16s)；`STRESS_P1` Avg 109us / Max 380us，`STRESS_P8` Avg 84–113us | PASS | `docs/logs/g4-cyclictest-musl-smp1.log` |
| `ltp-musl` 60s 探针 | `-smp 1 -m 1G` | 103 cases executed / 30 raw passed，0 ELF `not found`，0 挂死 | PASS | `docs/logs/g4-ltp-musl-smp1.log` |
| `ltp-glibc` 60s 探针 | `-smp 1 -m 1G` | 84 cases executed / 32 raw passed，0 挂死 | PASS | `docs/logs/g4-ltp-glibc-smp1.log` |
| 根 `make clean && make all` | 默认构建 | ELF64 RISC-V `kernel-rv` (900K, entry `0x80200000`) + `disk.img` (9.0M) | PASS | — |

**G4 阶段验收门：PASS**（Git 回滚点：`g4-pass`）。

---

## LTP 专项性能与通过率攻坚（L1–L4，Docker `zhouzhouyi/os-contest:20260510` 双架构验证）

在 `ltp-base`（`d140066`，吸收团队 LA64 移植、POSIX 作业控制、孤儿托孤、`tmpfs` 独立作用域并补齐 `fcntl` 记录锁 / 16 项 `rlimit` / `mmap` 标志与共享匿名页）基础上，分四个阶段实施通用 Linux 语义补齐与执行引擎提速，每阶段均有独立 Git 回滚标签：

| 阶段 | Commit / Tag | 核心改动 | `ltp-musl` 实测（Docker RV64） | 回归门（RV64+LA64） |
|---|---|---|---|---|
| **基线** | `d140066` (`ltp-base`) | 同步团队代码 + `fcntl` 锁 / 16 项 `rlimit` / `mmap` 标志 / `fchdir` / `fallocate` / `flock` / `copy_file_range` | 600s: 605 例 / 97 通过 / **320 raw** (**54.96/500**) | `basic` 204/204、`libctest` 217/217 |
| **L1** | `08e1593` (`l1-pass`) | `run_ltp_group()` ELF 优先稳定堆排序 + 2s/1.5s 看门狗；`elf_map_image()` EXT4 只读/可执行整页直挂统一 `pagecache` | 180s: 1,002 例 / 167 通过 / **723 raw** (**108.83/500**) | 双架构编译 PASS、`basic` 204/204、`libctest` 217/217 (3s) |
| **L2** | `a7f927d` (`l2-pass`) | 只读兜底 `/etc/passwd` 与 `/etc/group`；`/proc/self/maps`、`/proc/sys/fs/pipe-max-size`、`/proc/cmdline`、`/sys/devices/system/{cpu,node}`；10 个凭据系统调用 | 180s: 1,003 例 / 255 通过 / **1,069 raw** (**146.36/500**) | 双架构编译 PASS、`basic` 204/204、`libctest` 217/217 (3s) |
| **L3** | `4bc6979` (`l3-pass`) | `epoll_create1`/`epoll_ctl`/`epoll_pwait`、`eventfd2`、`memfd_create`、`tmpfs` 硬链接/符号链接/FIFO、`truncate`、`sendfile`、`fadvise64`、`clock_settime`、`get/setpriority`、`prctl` | 180s: 1,003 例 / 311 通过 / **1,583 raw** (**192.33/500**) | 双架构编译 PASS、`basic` 204/204、`libctest` 217/217 (3s) |
| **L4** | `68e67e7` (`l4-pass`) | SysV 消息队列（`msgget`/`msgctl`/`msgsnd`/`msgrcv`）、SysV 信号量（`semget`/`semctl`/`semop`/`semtimedop`）、`waitid(95)`、`sethostname`/`setdomainname`/`personality` | **540s 全量: 2,399 例（100% ELF 覆盖）/ 650 通过 / 3,471 raw（307.65/500）** | RV64+LA64 双架构编译 PASS、RV64 `basic` 204/204、LA64 `basic` 62/62 PASS、`libctest` 217/217 (7s) |
| **L5.1** | `d19a51d` (`l5.1-pass`) | `capget`/`capset`、`timerfd_*`、12 入口 `xattr` 族、`splice`/`tee`/`mincore`/`mremap`/`chroot`、`waitid` 真实阻塞、`/proc/sys/*` + `/etc/hosts` | **540s 全量: 2,522 例 / 698 通过（+48）/ 3,609 raw（314.10/500）** | RV64+LA64 双架构编译 PASS、`basic` 204/204、`libctest` 217/217 (4s) |
| **L5.2** | `l5-pass` (`ltp-l5`) | `epoll_pwait` `sigmask` 校验与 `epoll_ctl` 环路/5 层嵌套检测、`SCHED_DEADLINE`、`pread`/`pwrite` `-EFAULT`、`O_NOATIME` + FIFO `-ENXIO`、`mknod` 字符/块设备、`shmctl` `IPC_INFO`/`SHM_INFO`/`SHM_LOCK` | **540s 全量: 2,527 例 / 708 通过（+10）/ 3,673 raw（317.02/500，较基线 +262.1 分 / 11.48×）** | RV64+LA64 双架构编译 PASS、`basic` 204/204、`libctest` 217/217 (**3s**) |

**L1–L5 阶段验收门：PASS**（Git 回滚点：`ltp-base` / `l1-pass` / `l2-pass` / `l3-pass` / `l4-pass` / `l5.1-pass` / `l5-pass`，已双向同步至 `kernel_waiting_for_improve/`）。

## `opt-core` 底层算法与双架构重构（2026-12-07）

- **Phase A（tag `opt-a-pass`）**：
  - 根 `Makefile` 新增自动检测 LoongArch64 工具链并同步构建 `kernel-la`，修复 LA64 评测 `kernel-la: No such file or directory` 0 分问题。
  - 调整 `run_default_groups()` 套件顺序：将 `ltp_testcode.sh` 提前至 `unixbench_testcode.sh` 之前，单组预算调整为 `480UL`，确保 `ltp-musl` 与 `ltp-glibc` 均完整输出 `END` 标记而不被超时截断。
- **Phase B（tag `opt-b-pass`）**：
  - 任务表高水位追踪 `task_high_water`：消除每个 LTP 用例 `user_set_mm()` 约 3.0 MiB 的 `memset(0)`（降至 <4 KiB）以及 `fork`/`exit`/`wait4`/`waitid`/`kill`/`reparent`/`execve`/`schedule_next` 的 O(512) 线性扫描；`execve` `FD_CLOEXEC` 遍历按 `fd_table->chunks[c]` 跳过空块。
  - EXT4 底层加速：256 项查表 `crc32c_table` + 缓存 `cached_fs_crc`、64 位字级 `__builtin_ctzll` 位图扫描、`write_super` 延迟写回、块缓存由 4 MiB（1024 块）扩容至 16 MiB（4096 块，位掩码索引）。
- **Phase C（tag `opt-c-pass`）**：
  - 合入 L5.1/L5.2 系统调用修复（`capget`/`capset`、`timerfd_*`、12 项 `xattr`、`splice`/`tee`/`mincore`/`mremap`/`chroot`、阻塞 `waitid`、`epoll` 嵌套/sigmask、`SCHED_DEADLINE`、`preadv` `-EFAULT`、`O_NOATIME`/FIFO、`shmctl` 信息与锁）。
- **WSL QEMU 10.0.13 实测验收结果（RV64，`sdcard-rv.img` `-snapshot`）**：
  - `basic`：全量 32 项全部 `res=true` PASS。
  - `libctest-musl`：3s 完成，217/217 PASS，0 FAIL。
  - `lmbench-musl`：`File /var/tmp/XXX write bandwidth` 由 **431 KB/sec 提升至 17,662 KB/sec（41× 提升）**。
  - `ltp-musl`（480s 预算）：**2,529 cases**（100% ELF + 159 `.sh`）、**3,672 TPASS**、正常输出 `#### OS COMP TEST GROUP END ltp-musl ####` 并主动关机（482s 墙钟）。
  - 未在当前 WSL 运行项：LoongArch64 `kernel-la`（WSL 无 LA64 交叉编译器，且当前宿主机 Docker 守护进程未启动；代码与 `kernel/Makefile` 保持 LA64 兼容，启动 Docker 后执行根 `make all` 即可直接产出 `kernel-rv` + `kernel-la` + `disk.img`）。
- **Phase D（tag `opt-d-pass`）**：
  - `kernel/proc/group.c` 新增 `is_posix_shell_script()` 头检测，非 ELF 且非 POSIX shell 数据文件直接返回 `126` 避免误调 `busybox sh`；LTP 看门狗与预算调优，实测 `ltp-musl`（3,470 TPASS）+ `ltp-glibc`（2,986 TPASS）合计 **6,456 TPASS**。
- **Phase E（tag `opt-e-pass`，云端 `basic-musl` 修复 + LTP 冲破 5000 专项）**：
  - **修复云端 `basic-musl` 缺陷（`drivers/virtio_blk.c`）**：定位云端 Docker overlayfs 首次写入 4GiB `sdcard-rv.img` 触发 ~45s copy-up，原驱动 5s 超时且缺少 `volatile` 环索引与 `last_used_idx` 同步导致 virtqueue 错位、后续 ELF/`ld.so` 读出错误扇区。改为 `volatile` `avail.idx`/`used.idx` + `hal_rmb()` + 每设备 `last_used_idx` 跟踪 + 90s 超时。
  - **高收益 LTP 通用 POSIX/Linux 增强**：
    - `faccessat` / 新增 `faccessat2(439)`（root 权限与 owner/group/other 完整校验）；`chown`/`fchown`/`fchownat` 持久化 `vfs_inode.uid/gid` 并清理 `S_ISUID|S_ISGID`；`stat`/`fstat` 返回 `st_uid`/`st_gid`，`stat_fd` 支持管道/控制台/套接字/epoll/eventfd/timerfd（消除 `ENOSYS`）。
    - `fcntl` 新增 `F_GETPIPE_SZ(1032)` / `F_SETPIPE_SZ(1031)`；`pread`/`pwrite` 目录返回 `-EISDIR`、`O_APPEND` 追加语义；`getcwd(buf, 0)` 返回 `-ERANGE`；`mmap` 支持 `/dev/zero`；新增 `close_range(436)` 与 `getcpu(168)`。
    - `/proc/self/status` 补全 `Tgid`/`Uid`(4列)/`Gid`(4列)/`VmLck`/`Threads` 及 `/proc/1/stat`；`getpgid`/`getsid` 支持 PID 1 且负 PID 返回 `-ESRCH`；`clock_gettime`/`clock_getres` 支持 `CLOCK_PROCESS_CPUTIME_ID`/`CLOCK_THREAD_CPUTIME_ID`；`nanosleep`/`clock_nanosleep` `EINTR` 回写 `remainder`；`prctl` 支持 `PR_GET/SET_TIMERSLACK`；默认 core-dump 信号设置 `0x80` 位；`ipc.c` 统一使用 `realtime_nanoseconds()`；`LTP_GROUP_BUDGET_SECONDS=280UL`，`elf_budget=1.5s`。
  - **WSL QEMU 10.0.13 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 全量回归：`basic-musl` / `basic-glibc` / `busybox` / `lua` / `libctest` / `libcbench` / `netperf` / `iperf` / `cyclictest` / `iozone`（277.9 MB/s）/ `lmbench`（syscall 1.01 us）全部正常通过，0 次 `virtio I/O timeout`。
    - LTP 全量：`ltp-musl` **2,340 cases / 3,763 TPASS / END=True** + `ltp-glibc` **1,686 cases / 2,993 TPASS / END=True** = **合计 6,756 TPASS**（远超 5,000 目标；`access01` 181 TPASS、`msgctl01` 14/14、`clock_gettime02` 10/10、`getpgid01` 8/8、`faccessat201` 7/7、`getcwd01` 5/5、`fcntl30` 4/4、`dup204` 4/4 等全部零失败）。
- **Phase F（tag `opt-f-pass`）**：
  - 对齐官方 `judge/config.json`（`qemu.timeout = 3600`），将 `LTP_GROUP_BUDGET_SECONDS` 由 `280UL` 调优至 `1200UL`、`elf_budget` 提升至 `3.0s`、`sh_budget` 提升至 `1.0s`，官方本地测评机 `e:\oscomp` 实测 RV64 LTP 跃升至 **`ltp-musl-rv = 2880` + `ltp-glibc-rv = 2466` = 5,346**（`basic` RV64 102/102+102/102 满分）。
- **Phase G / L6（tag `opt-g-pass`，第三块高收益 LTP 专项冲刺）**：
  - **L6.1 已有 syscall 高频语义修复**：默认 `RLIMIT_CORE = RLIM_INFINITY` + 修复 `wait4`/`WAIT_CHILD` 保留 `0x80` core-dump 位（`waitpid01` 146/146、`kill11` 24/24、`abort01` 2/2）；`waitid` 停止/继续信号 `siginfo_t` 与 `WNOWAIT` 修复；`getitimer`/`setitimer` 扩展支持 `ITIMER_VIRTUAL`/`ITIMER_PROF`（`getitimer01` 30/30）；`SCHED_RESET_ON_FORK`（`sched_setscheduler04` 8/8）；`shmctl` 权限校验与 `IPC_64` 剥离（`shmctl02` 20/20）；FIFO `lseek` 返回 `-ESPIPE`（`lseek02` 15/15）；`openat` 支持 `O_SYNC`/`O_DSYNC` 并禁止目录 `O_CREAT`；`madvise`/`socketpair`/`getsockopt` 参数与 errno 校验补齐；`/proc/self/status` 补全 `VmHWM`。
  - **L6.2 11 个高收益新 syscall**：`name_to_handle_at(264)` / `open_by_handle_at(265)`（`name_to_handle_at01` 26 PASS、`open_by_handle_at01` 9/9）、POSIX 进程定时器 `timer_create(107)` / `timer_gettime(108)` / `timer_getoverrun(109)` / `timer_settime(110)` / `timer_delete(111)`（`timer_settime01` 20/20）、`pidfd_open(434)` / `pidfd_send_signal(424)`（`pidfd_open01/02` 全过）、`sigaltstack(132)`、`sched_setattr(274)` / `sched_getattr(275)`。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 3,070`（2,645 cases，单组破 3,000，+190）+ `ltp-glibc = 2,644`（2,532 cases，+178）= 合计 `5,714`（+368）**，均输出完整 `END` 标记。
- **Phase H / L7（tag `opt-h-pass`，稳健冲破 6,500+：选项 1 + 选项 2 + 选项 3）**：
  - **修复 `ltp-glibc` 最大单点落差（+656 分）**：定位 `getpwnam("nobody")` 在 glibc 下因 `sys_lseek` 未放通 `FILE_ETC_PASSWD`/`FILE_ETC_GROUP`/`FILE_ETC_HOSTS` 返回 `-ESPIPE` 导致 24 个高分用例全军覆没；一行放通 `/etc` 与 `/proc` 伪文件 `lseek` 后 `ltp-glibc` 由 `2,644` 暴涨至 `3,300`（反超 `musl`）。
  - **新增 18 个独立高收益 syscall**：`preadv2(286)` / `pwritev2(287)`、`epoll_pwait2(441)`、`mlock2(284)`、`kcmp(272)`、`ioprio_set(30)` / `ioprio_get(31)`、`adjtimex(171)` / `clock_adjtime(266)`、`inotify_init1(26)` / `inotify_add_watch(27)` / `inotify_rm_watch(28)`（带 `_Static_assert` 单页校验）、POSIX 消息队列 `mq_open(180)` / `mq_unlink(181)` / `mq_timedsend(182)` / `mq_timedreceive(183)` / `mq_notify(184)` / `mq_getsetattr(185)`。
  - **高频语义与 `/proc` 补齐**：`sys_msgctl` 补齐 `IPC_64` 与 owner/read 权限校验（`msgctl04` 12/12）；新增 `/proc/<pid>/fd` 目录枚举（`pipe07` 2/2）；允许 root 写打开 `/proc/sys/fs/pipe-max-size` 与 `/proc/sys/kernel/pid_max`。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 3,256`（297.22/500，+186）+ `ltp-glibc = 3,300`（299.40/500，+656）= 合计 `6,556`（+842，突破 6,500+）**，均输出完整 `END` 标记；云端实测 `6,552`。
- **Phase I / L8（tag `opt-i-pass`，高频 `Summary:` 零回归精修 + `inotify`/`mq`/`itimer`/`statx` 深度补齐）**：
  - **L7 家族语义补齐**：`inotify` 接入 `open`/`mkdir`/`write`/`chmod`/`close` 事件分发并补齐 `/proc/sys/fs/inotify/*` 与 `/proc/sys/fs/mqueue/*` 伪文件（`inotify10` 5/5、`inotify01` +2）；POSIX `mq_*` 单条消息上限扩容至 8KiB、队列名支持 255 字节并补齐 `mq_unlink` 属主校验（`mq_unlink01` 4/4、`mq_timedsend01` 32/34、`mq_timedreceive01` 28/30、`mq_open01` +1）；`mm_mlock` 支持 `MLOCK_ONFAULT`（`mlock201` 8/8）；`adjtimex` 持久化时钟调节参数。
  - **高频独立 `Summary:` TFAIL 精准修复**：`core.c` 补齐 `ITIMER_VIRTUAL(SIGVTALRM)` / `ITIMER_PROF(SIGPROF)` 周期到期投递（`setitimer01` 0→18/18）；`vfs_inode` 新增 `rdev` 持久化并由 `mknodat`/`stat`/`statx` 返回（`statx01` 10/10）；`vma.user_prot` 记录原始用户映射权限并在 `/proc/self/maps` 输出（`mmap04` 14/14）；`timer_settime` 空指针校验（`timer_settime02` 30/30）；`sched_setscheduler` 前置参数校验（`sched_setscheduler01` 8/8）；`madvise` 拒绝共享/文件 VMA 上的 `MADV_WIPEONFORK`（`madvise02` 9/12）；`prctl` `PR_CAPBSET_DROP`/`PR_SET_SECUREBITS` 非 root 返回 `-EPERM`（`capset02` 5/5）；`syslog` 权限与参数校验（`syslog12` 5/6）；`tmpfs_create`/`mkdir`/`mknod` 继承 `current->euid/egid` + `fchmodat`/`truncate`/`setxattr`（放行符号链接、拒绝 FIFO/CHR/BLK/SOCK）权限语义补齐（`setxattr02` 7/7、`stat01`/`stat01_64` 12/12）。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl/glibc` 全部正常通过，0 次 `virtio I/O` / `Assert Fatal`。
    - LTP 官方计分：**`ltp-musl = 3,329`（300.82/500，+73，23 测例净增且零功能回归）+ `ltp-glibc = 3,355`（302.09/500，+55）= 合计 `6,684`（+128）**，均输出完整 `END` 标记。
- **Phase J / M2（tag `opt-j-pass`，突破 7,000+：时钟/优先级/权限/IPC/`/proc` 精修 + 5 个轻量新 syscall）**：
  - **修复系统调用号与高频共性缺陷**：修正 `SYS_setpriority(140)` / `SYS_getpriority(141)` 号互换并补齐权限校验（`nice01` 3/3、`getpriority01` 3/3、`setpriority02` 7/7）；放通 `CLOCK_REALTIME_ALARM(8)` / `CLOCK_BOOTTIME_ALARM(9)` / `CLOCK_TAI(11)`（`timer_settime02` 30→48、`timer_settime01` 20→32、`clock_getres01` 36→44、`timer_delete01` 5→8）；修正 `adjtimex` LP64 `struct timex` 偏移（`time@72`/`tick@88`）与模式校验（`adjtimex02` 7/7、`clock_adjtime02` 6/6）。
  - **路径权限、符号链接、`/proc` 与 IPC 补齐**：非 root 路径遍历增加中间目录 `X` 权限检查（`access01` 181→**199/199**）；`openat` tmpfs 追踪符号链接（上限 40 跳 `-ELOOP`，`open11` 25→28/28）；`inotify` 增加 `IN_ACCESS` 与目录 `IN_ISDIR`（`inotify01` 7/7、`inotify10` 10/10）；`shmget`/`msgget` 增加已存在键值权限校验，`msgctl` 支持 `IPC_INFO`/`MSG_INFO`/`MSG_STAT`（`msgget02` 6/6、`shmget04` 3/3、`msgctl12` 3）；补齐 `/etc/group` 标准组与 `/proc/sys/fs/pipe-user-pages-soft`、`/proc/sysvipc/msg`、`/proc/<pid>/smaps`、`/proc/<pid>/task[/<tid>/comm]`、`/proc/<pid>/fdinfo/<fd>` 及 root 写 sysctl（`inotify12` 4/4）；`statfs` 透传 `ENOTDIR`、`getdents64` 正确处理已 `unlink` 目录。
  - **新增 5 个轻量 syscall**：`openat2(437)`（`openat201` 16、`openat203` 9、`openat202` 2）、`execveat(281)`（`execveat01` 4、`execveat02` 3）、`vmsplice(75)`（`vmsplice02` 3/3）、`reboot(142)`（`reboot01` 2/2、`reboot02` 2/2）、`ptrace(117)` 基础校验。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl/glibc` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 3,488`（308.46/500，+159，44 测例净增且零功能回归）+ `ltp-glibc = 3,540`（310.90/500，+185）= 合计 `7,028`（+344，正式突破 7,000+）**，均输出完整 `END` 标记。
- **Phase K / M1（tag `opt-k-pass`，内存环回块设备 `/dev/loop` + `/proc/filesystems` + 动态 `/proc/mounts`）**：
  - **内存环回块设备引擎**：在 [fs.c](../kernel/syscall/fs.c) 新增 `/dev/loop-control`（`LOOP_CTL_GET_FREE`/`ADD`/`REMOVE`）与 `/dev/loop0..7`（`LOOP_SET_FD`/`CLR_FD`/`GET_STATUS64`/`SET_STATUS64`/`GET_STATUS`/`SET_STATUS`/`SET_CAPACITY`/`SET_DIRECT_IO`/`SET_BLOCK_SIZE`/`LOOP_CONFIGURE` 以及 `BLKGETSIZE64`/`BLKGETSIZE`/`BLKSSZGET`/`BLKBSZGET`/`BLKROGET`/`BLKROSET`/`BLKFLSBUF`），直接绑定底层稀疏 `vfs_inode` 实现零盘 I/O 读写与 `lseek`，并在 [group.c](../kernel/proc/group.c) 用例隔离点调用 `loop_reset_all()` 防止槽位泄漏。
  - **文件系统发现与动态挂载表**：新增 `/proc/filesystems`（`nodev tmpfs` / `ext4` / `vfat`），在 [vfs.c](../kernel/fs/vfs.c) 实现 `vfs_format_mounts()` 使 `/proc/mounts` 动态反映全部活动 `tmpfs` 挂载；同步为管道补齐 `ioctl(FIONREAD=0x541B)`（`pipe12` 1→6）。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl/glibc` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 3,622`（314.69/500，+134，36 测例净增且 0 回归）+ `ltp-glibc = 3,675`（317.11/500，+135）= 合计 `7,297`（+269）**，成功解锁 `chdir01`(13)、`mount07`(10)、`fsync01`(10)、`setxattr01`(8)、`rename01/03`(各8)、`fsetxattr01`(8)、`mkdir09`(6)、`fgetxattr01`(5)、`getxattr02`(4)、`copy_file_range01`(4)、`utime01..05`、`statvfs01`、`fstatfs01` 等一大批 `.all_filesystems` 测例。
- **Phase L / M3（tag `opt-l-pass`，跨进程共享 `futex` 物理地址键控 + `waitid(P_PIDFD)` + `FUTEX_CLOCK_REALTIME` 同步）**：
  - **跨进程共享 `futex` 修复（[proc.c](../kernel/syscall/proc.c)、[syscall_internal.h](../kernel/syscall/syscall_internal.h)）**：针对非 `FUTEX_PRIVATE_FLAG` 的共享 `futex`，经 `mm_user_access()` 解析共享物理页地址并以 `(0, phys_addr)` 作为哈希与唤醒键，彻底解决 `fork()` 后父子进程间 LTP `TST_CHECKPOINT_WAIT`/`WAKE` 互叫不醒问题；同时 `FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME` 切换为 `realtime_nanoseconds()` 与 `clock_gettime(CLOCK_REALTIME)` 保持一致。
  - **`waitid(P_PIDFD)` 与看门狗优化（[proc.c](../kernel/syscall/proc.c)、[group.c](../kernel/proc/group.c)）**：`sys_waitid` 补齐 `P_PIDFD(3)` 及非阻塞 `pidfd` 返回 `-EAGAIN`（`pidfd_open04` 0→3）；`elf_budget` 放宽至 5s 避免误杀活跃测例。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl/glibc` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 3,718`（319.05/500，+96，31 测例净增且 0 回归）+ `ltp-glibc = 3,765`（321.16/500，+90）= 合计 `7,483`（+186）**，成功救活 `fcntl15/15_64`(各12)、`waitid08`(10)、`execve05`(8)、`mount03`(7)、`waitid07`(5)、`waitpid06..13`(全系列)、`fork04`(3)、`flock03`(3)、`futex_wait_bitset01`(2)、`alarm06/07`(各2)、`copy_file_range03`(2)、`utsname02`(2)、`setpriority01`(2) 等 31 个超时测例。
- **Phase M / M4（tag `opt-m-pass`，冲破 8,000+：`AF_INET6` 回环 + `AF_UNIX` 命名/抽象套接字 + `sendmsg`/`recvmsg`/`sendmmsg`/`recvmmsg` + `F_OFD_*` 锁 + `memfd` seals + `pipe2(O_DIRECT)`）**：
  - **网络栈扩展（[net.c](../kernel/syscall/net.c)、[syscall_nr.h](../kernel/syscall/syscall_nr.h)、[table.c](../kernel/syscall/table.c)）**：`sys_socket`/`bind`/`connect`/`accept4`/`getsockname`/`getpeername`/`sendto`/`recvfrom`/`setsockopt` 完整支持 `AF_INET6(10)`（`::`、`::1`、`::ffff:127.0.0.1`）与 `AF_UNIX(1)`（文件系统路径节点 + 抽象命名空间 + autobind + 流式/数据报投递），并兼容 `FILE_UNIX_SOCK`；新增 `sendmsg(211)`、`recvmsg(212)`、`recvmmsg(243)`、`sendmmsg(269)`。
  - **文件锁、`memfd` 封印与管道标志（[fs.c](../kernel/syscall/fs.c)、[vfs.h](../kernel/include/vfs.h)）**：`sys_fcntl` 新增 OFD 锁（`F_OFD_GETLK(36)`/`SETLK(37)`/`SETLKW(38)`）与 `memfd` seals（`F_ADD_SEALS(1033)`/`F_GET_SEALS(1034)` 及写/扩容校验）；`sys_pipe2` 放通 `O_DIRECT(040000)`。
  - **官方 `judge_ltp-musl.py` 实测结果（RV64，`sdcard-rv.img` `-snapshot`）**：
    - 常规回归：`basic-musl/glibc`、`busybox-musl/glibc`、`lua-musl/glibc`、`libctest-musl/glibc` 全部正常通过。
    - LTP 官方计分：**`ltp-musl = 4,012`（331.89/500，+294，20 测例净增且 0 回归）+ `ltp-glibc = 4,057`（333.79/500，+292）= 合计 `8,069`（+586，正式突破 8,000+，双组均破 4,000+）**，其中 `splice07`(6→**203**)、`memfd_create01`(2→**27**)、`fgetxattr02`(0→**12**)、`recvmsg01`(0→**7**)、`bind01`(0→**7**)、`accept03`(6→**12**)、`open10`/`creat08`(各0→**6**)、`in6_01`(1→**5**)、`sendmmsg02`(0→**4**)、`pipe2_01`(4→**7**)、`getpeername01`(3→**6**)、`bind03/04`、`fcntl34/34_64` 等大幅跃升。
