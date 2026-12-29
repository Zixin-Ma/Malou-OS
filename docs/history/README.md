# 开发历程

[项目来源与 AI 使用](../ai-usage.md) · [逐轮进度](../progress.md) · [架构决策](adr/README.md) · [GitLab 提交历史](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commits/main)

## 开发阶段

| 阶段 | 主要工作 | 比赛主线提交 |
|---|---|---|
| [1　引导与真实磁盘](01-boot-and-disk.md) | 固件入口、扫描测试盘与关机 | [04a74c7](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/04a74c703c0ed37489cce86114dbe7132002e9b4) |
| [2　用户态与基础系统调用](02-user-mode-and-basic.md) | 用户态 ELF、基础系统调用和辅助卷 | [ae693ea](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/ae693ea64228955e483a9f354798c1906719ffff)、[13febbf](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/13febbf1a8fcd596e0a6f6c4c9f45cd482276c73) |
| [3　程序兼容与性能组](03-program-compatibility.md) | BusyBox、Lua、写时复制和动态装载 | [1c71c0c](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/1c71c0cc73a05639d577815a81a1ff5b62041e65)、[509340a](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/509340af8c133ac98f1b38a9a7e77346897a7b91) |
| [4　对象模型与缓存重构](04-object-model-and-cache.md) | 页管理、统一页缓存、tmpfs 与分配器重构 | [2a6bbd4](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/2a6bbd4293cc18a6eaa17879fd2c95116f099a52) |
| [5　架构热路径、等待与多核](05-architecture-wait-and-smp.md) | ASID、等待队列和 RV64 浮点上下文 | [2a6bbd4](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/2a6bbd4293cc18a6eaa17879fd2c95116f099a52)、[fbe36b2](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/fbe36b23c61768b08fedbf7f2840af7e28f06231)、[50fe82c](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/50fe82c20eae9ad97841b2fbea58bf0f358562ac) |
| [6　评测根因与稀疏地址空间](06-evaluation-root-causes.md) | LTP 会话清理、跨架构合入和稀疏页表遍历 | [b80c1c2](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/b80c1c2b8f109d79159f25bda980d791b7532a7e)、[0cca993](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/0cca9936cba9c55d19f5dafcf0b1dab75f7cc3a9) |
| [7　LTP 覆盖与执行效率](07-ltp-and-execution-efficiency.md) | ELF 文件页复用、LTP 执行和错误语义 | [0cca993](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/0cca9936cba9c55d19f5dafcf0b1dab75f7cc3a9)、[315b281](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/315b281c358dc0393739df1dd47d58fb26ad9800) |
| [8　错误语义与网络、文件扩展](08-error-semantics-and-extensions.md) | 网络协议栈、文件锁与扩展接口 | [315b281](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/315b281c358dc0393739df1dd47d58fb26ad9800)、[56d6034](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/56d6034f6e82ce77aa993860eed986b593859ad5) |

<details>
<summary>查看原始开发编号与主线提交的对应关系</summary>

原稿中的 33 个编号有 30 个不在比赛主线历史中。上表按相同技术主题列出可查的提交，无法确认逐个等价。

| 阶段 | 原稿编号 |
|---|---|
| 1 | `04a74c7` |
| 2 | `ae693ea`、`13febbf` |
| 3 | `86c9372`、`7dd1b72`、`68db598` |
| 4 | `f3f72a5`、`bdef448`、`eb01bb7`、`1a8e558` |
| 5 | `fd79c68`、`6fc0e8f`、`bb579df`、`657f150`、`bf667d1`、`42843dd` |
| 6 | `9585c94`、`07b5ff7`、`ae1dd8e`、`f76bc42` |
| 7 | `08e1593`、`a7f927d`、`4bc6979`、`68e67e7`、`e4f3b3d`、`d41e748` |
| 8 | `dd0bd7d`、`b50b0ef`、`50dbfb6`、`ac80148`、`a8fb044`、`a1773f4`、`07416b8` |

</details>

## 版本变更

| 日期 | 主线版本 | 变化与复核 |
|---|---|---|
| 2026-12-10 | [7516856](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/7516856345ec9a6988c7c87bfef2fc67df5163e0) | 整理注释与八篇阶段记录，作为后续 LTP 对照起点。 |
| 2026-12-13 | [79c21cd](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/79c21cd3ddeeacefd55dea35301b0ffe743bb761) | 挂载传播、IPC 和等待语义。见[双 libc 对照](../optimization/ltp-optimization.md)。 |
| 2026-12-13 | [5d33d05](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/5d33d05d34572d3ef9367f2876bb5fc36869826b) | 回退到 7516856 对应的文件树，排查评测差异。 |
| 2026-12-14 | [3bbb94f](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/3bbb94f05ab30fe5a20e792025d17bad27a617db) | 恢复 79c21cd 的完整文件树。正式报告引用此版。 |
| 2026-12-14 | [3d03ad4](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/3d03ad4dd4f7cbbbdef6b0e480bd6585c957120c) | 按 inode 回收 tmpfs 页，调整组预算和退出标记。见[回收对照](../optimization/resource-reclamation.md)。 |
| 2026-12-14 | [d8062ff](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/d8062ff46b13326d31ac74a653eb61f025b406d1) | 新增[设计报告](../design-report.pdf)，内核与上一版一致。 |

<details>
<summary>用 Git 核对回退、恢复和报告提交</summary>

在具有完整历史的比赛仓库中执行。三个 diff 均应返回 0。

```sh
git log --oneline --reverse d8062ff
git diff --exit-code 7516856 5d33d05
git diff --exit-code 79c21cd 3bbb94f
git diff --exit-code 3d03ad4 d8062ff -- kernel Makefile
```

</details>

## 早期记录

[设计方案](early/design.md) · [M1 计划](early/m1-plan.md) · [需求追踪](early/traceability.md) · [HAL 重构](early/hal-refactor.md) · [问题记录](early/issue-log.md) · [测试报告](early/test-report.md)

[返回文档首页](../README.md)
