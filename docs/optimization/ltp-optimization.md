# 双运行库 LTP 验证

## 第七轮记录复算

在根目录执行 `python3 -B tools/verification/compare-rv.py --evidence docs/evidence/ltp-rv-20261215-round7`。脚本按运行模式和 libc 重算[汇总表](../evidence/ltp-rv-20261215-round7/summary.csv)，检查历史 glibc 缺失的 2,084 个名称是否都有记录。单核新版本的默认启动数据只采到 3,600 秒，不能与完整运行直接比较整机分数。

## 第五轮历史对照

[开发记录](../progress.md)中的第五轮完整目录实验比较基线 `7516856` 与 `round5final`。后者对应 `79c21cd`，回退后由 `3bbb94f` 恢复，两个提交的文件树相同。之后的 `3d03ad4` 改了 tmpfs 回收、整组预算和输出分行，采用[独立抽样](resource-reclamation.md)验证，未把旧版全量数值移作新版成绩。

## 复算已有结果

```sh
python3 -B tools/verification/verify-ltp.py
```

| 版本 | 运行库 | 启动 / 解析 | 原始分 | 超时 124 | 运行时间 |
|---|---|---:|---:|---:|---:|
| 7516856 | glibc | 2840 / 2839 | 4055 | 225 | 966 s |
| 3bbb94f | glibc | 2840 / 2839 | 7715 | 61 | 1010 s |
| 7516856 | musl | 2820 / 2820 | 4004 | 229 | 912 s |
| 3bbb94f | musl | 2820 / 2820 | 7663 | 59 | 954 s |

[逐项配对](../evidence/ltp-cases.csv)保留名称、原始退出码和评分器得分。glibc 中 `cpuset_memory_pressure` 的标记连行，未被独立解析，分数字段留空，汇总不加分。0 表示解析后得零分。脚本检查顺序对应、组内名称唯一、未解析名单及[超时变化](../evidence/timeout-comparison.csv)，然后与[分组汇总](../evidence/baseline-comparison.csv)逐行比较。

历史评分器对每套运行库使用 `500 × log10(1 + 9 × 原始分 / 10000)`。两套分别折算再求和，基线为 665.2519，第五轮为 898.7288。挂载传播、命名空间、等待行为和用例时限均发生变化。两组实际耗时也增加，分数变化不能解释为执行速度提升。

## 如何重新采样

准备两个版本的独立源码目录，按[运行环境](../build-and-run.md)核对镜像哈希。每套单独启动 QEMU 9.2.1，1 vCPU，1 GiB，默认 BIOS、UTC、snapshot、x0 与 x1。原实验为每套 1200 秒组预算，外层超时 3600 秒。第五轮脚本单项 2.5 秒，ELF 单项 9 秒。以下为历史构建方式，每个工作副本选择一条。

```sh
make -j8 all EXTRA_CFLAGS='-DM4_GROUP_TEST -DM4_FILTER=\"ltp\" -DM4_GLIBC_ONLY'
make -j8 all EXTRA_CFLAGS='-DM4_GROUP_TEST -DM4_FILTER=\"ltp\" -DM4_MUSL_ONLY'
```

分别按启动命令采集串口，在下一次构建前保存内核、命令、起止时间、标准错误和 QEMU 退出码。使用与镜像配套的赛事评分器生成 `result.groups.json` 与 `result.rank.json`，读取真实断言。启动和结束标记相同只能说明执行流程完整。请保留非零退出状态，不能用状态 0 代替断言分。

## 核对原始归档

带有原始数据的验证目录含 `ref-glibc`、`ref-musl`、`round5final-glibc`、`round5final-musl` 四个子目录。每个目录包含 `serial.log`、`exit`、`stderr` 和两份评分 JSON。脚本读取 RUN、结束状态和原评分结果，并核对保存的 5660 对数据。

```sh
python3 -B tools/verification/verify-ltp.py --archive "$ARCHIVE"
```

重新收集时使用 `--archive "$ARCHIVE" --export 新目录` 生成独立 CSV。归档解析用于核验该组实验的固定输入和版本，其他测试盘、版本或清单需要重新建立预期值。
