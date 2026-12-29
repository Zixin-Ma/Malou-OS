# 架构决策记录

从比赛历史版本 [509340a](https://gitlab.eduxiji.net/T2026100049913341/oskernel2026-malou-v1/-/commit/509340af8c133ac98f1b38a9a7e77346897a7b91) 恢复。每项记录当时的问题、备选方案与取舍。[返回开发历程](../README.md)

- [ADR-0001　M0 最小内核边界](0001-m0-kernel-boundaries.md)
- [ADR-0002　M1 先建立真实只读打开对象](0002-m1-readonly-open-file.md)
- [ADR-0003　公共内核只依赖语义化 HAL](0003-rv64-hal-boundary.md)
- [ADR-0004　串行用户程序返回内核驱动](0004-m1-serial-user-return.md)
- [ADR-0005　在目标 EXT4 布局上直接维护写入元数据](0005-m1-ext4-writes.md)
- [ADR-0006　单核协作任务与先复制地址空间](0006-m1-cooperative-processes.md)
- [ADR-0007　真实脚本列表、组输出与辅助 FAT 卷](0007-basic-script-and-fat-volume.md)
- [ADR-0008　M2 写时复制与真实脚本执行](0008-m2-cow-and-script-execution.md)
- [ADR-0009　M3 动态装载、任务共享与回环网络边界](0009-m3-libctest-loader-and-task-sharing.md)
