# 实验数据

## 从仓库根目录复算

以下命令使用 Python 3.10 及以上版本的标准库。无需启动虚拟机或下载测试盘。

```sh
(cd docs/evidence && sha256sum -c SHA256SUMS)
python3 -B tools/verification/verify-ltp.py
python3 -B tools/verification/verify-inode.py
python3 -B tools/verification/compare-rv.py --evidence docs/evidence/ltp-rv-20261215-round7
```

[校验清单](SHA256SUMS)覆盖 14 份 CSV 和串口摘录。文件采用 UTF-8 和 LF 换行。若 Git 自动转换了换行，请在 Linux 下使用保留原始换行的副本核验。

## 输入与结果

| 实验 | 数据文件 | 条件与复核方法 |
|---|---|---|
| RV64 内存 | [575e39d](memory-575e39d.txt) · [3d03ad4](memory-serial.txt) | [COW 与匿名映射](../optimization/cow-and-lazy-allocation.md) |
| ELF 装载 | [共享与私有分配计数](elf-map.csv) | [装载器单元验证](../optimization/elf-page-cache.md) |
| tmpfs 回收 | [诊断摘录](tmpfs-serial.txt) · [逐项时间和状态](inode-cases.csv) | [回收对照](../optimization/resource-reclamation.md) |
| 第五轮双 libc LTP | [汇总](baseline-comparison.csv) · [逐例配对](ltp-cases.csv) · [超时变化](timeout-comparison.csv) | [评分与对照](../optimization/ltp-optimization.md) |
| 第七轮双 libc LTP | [汇总](ltp-rv-20261215-round7/summary.csv) · [逐项对照](ltp-rv-20261215-round7/ltp.csv) | [完整性检查](../../tools/verification/compare-rv.py) |

## 复核范围

2026 年 12 月 15 日从内核 `575e39d` 干净构建，在 1、2、8 核上重跑四个专项程序，复核 8 组 ELF 立即装载输入。第七轮脚本复算已保存的单核默认启动和 8 核专项记录。单核新版本的整机数据仅覆盖前 3600 秒。复算结果不能替代平台评测。

2026 年 12 月 14 日在 Ubuntu 22.04（WSL 2）使用 RV64 GCC 11.4.0 构建 `3d03ad4`，运行内存专项和 ELF 单元实验。测试盘散列见[运行指南](../build-and-run.md)。当日复核了第五轮归档的 233 项散列、5,660 对 LTP 结果和 287 条回收抽样。没有重跑官方全量 LTP、basic、libctest 或平台评测。

<details>
<summary>构建产物、字段含义与归档来源</summary>

- 本次构建生成静态 RISC-V ELF64（入口 `0x80200000`）和 9,437,184 字节的 FAT 辅助盘。
- `old_exit / new_exit` 为退出状态，124 表示单项超时。`old_score / new_score` 为空表示未解析，0 表示解析后得零分。`mapped` 为按历史公式折算的本地分项值。
- `start_s / end_s` 为串口采集器的相对秒数。`passed / total` 为评分器记录的断言计数。
- 双 libc 的 `ref` 和 `round5final` 目录提供 RUN、退出码和得分。[LTP 脚本](../../tools/verification/verify-ltp.py)按测试名配对。`prev-short` 和 `next-short` 系列提供串口时间与断言记录，[回收脚本](../../tools/verification/verify-inode.py)核对清单、断言和耗时。
- 早期临时页数据取自 `bjtu-main-69283d0-9f0f321` 批次中的 `baseline-allocation-evidence.txt` 和 `probe-rv/serial.log`。历史记录中的 `docs/logs/` 指原始工作目录。官方镜像、外部评分器与完整日志包需另行准备。

</details>

[返回文档首页](../README.md)
