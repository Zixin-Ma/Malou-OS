# Malou 内核文档

[设计报告 PDF](design-report.pdf)　·　[答辩 PPT](defense/Malou_内核_20261215.pptx)　·　[解说视频 MP4](defense/Malou-RV64-Design-20261215.mp4)

PPT 第 11 页内嵌完整视频，可离线播放。单独下载 MP4 也能观看同一版解说。

| 目的 | 入口 |
|---|---|
| 核对基础版本、增量贡献和 AI 使用情况 | [项目来源与交互记录](ai-usage.md) |
| 从源码构建并启动 RISC-V64 内核 | [构建与运行](build-and-run.md) |
| 了解关键机制，复现专项测试 | [优化与验证](optimization/README.md) |
| 查看串口记录，复算实验结果 | [实验数据](evidence/README.md) |
| 追溯八个开发阶段、架构决策和版本变更 | [开发历程](history/README.md) |
| 查找某一轮测试的配置和未通过项 | [逐轮进度](progress.md) |

**报告与源码**　设计报告依据 GitLab 提交 `575e39d` 编写。第 6.3 节汇总[写时复制与匿名映射](optimization/cow-and-lazy-allocation.md)和 [ELF 装载](optimization/elf-page-cache.md)的验证结果。第 7 章采用希冀平台公布的评测成绩，附录 A.3 可直接跳转到对应的函数定义。

## 材料许可

© 2026 Malou 队伍。本项目的技术文档、设计报告、答辩幻灯片和演示视频采用 [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/deed.zh-hans)。转载时请保留署名和许可链接。发布改编作品时请注明改动并按相同方式共享。第三方素材按原授权使用。

[许可全文](LICENSE) · [项目及源码许可](../README.md)
