---
name: crash-test
description: 按 docs/design.md 第十章崩溃恢复测试矩阵生成 GTest 崩溃恢复测试用例。用户输入崩溃点名称（如 "写入后 fsync 前"）或 "all" 生成全部 6 个。
---

# 崩溃恢复测试生成器

为 WAL 引擎生成崩溃恢复测试。规范来源：`docs/design.md` 第十章，代码规范遵循 wal-dev skill（C++17）。

## 测试矩阵

| 崩溃点 | FAULT_POINT | 预期行为 |
|--------|-------------|----------|
| WAL 写入前 | `wal_before_write` | 事务失败，无日志 |
| 写入后 fsync 前 | `wal_after_write_before_fsync` | 恢复后事务回滚 |
| fsync 后 commit 返回前 | `wal_after_fsync` | 恢复后事务已提交 |
| 页刷盘过程中 | `page_flush_during` | 通过 WAL Redo 恢复 |
| CHECKPOINT_BEGIN 后 | `checkpoint_begin_after` | 从前一 checkpoint 恢复 |
| WAL 截断过程中 | `truncate_during` | 恢复后数据一致 |

## 生成规则

1. 测试类继承 `::testing::Test`，fixture 中启用 `FaultInjector` 并在 seed 下随机化操作序列。
2. 每个测试：注入故障 → 模拟崩溃 → 调用 `wal_->recover()` → 按上表 `预期行为` 断言（事务存在性、LSN 一致性、pageLSN ≤ durable_lsn）。
3. 验证所有 5 条核心不变量中受本崩溃点影响的部分。
4. 重复运行恢复（幂等性）：`recover(); recover();` 结果必须一致。
5. 输出到 `tests/crash/test_crash_<slug>.cpp`，并同步在 `tests/CMakeLists.txt` 注册目标。
