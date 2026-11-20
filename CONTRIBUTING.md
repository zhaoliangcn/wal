# 贡献指南

欢迎提交问题、修复与文档改进。这个项目的核心目标是**崩溃一致性**，所以「看起来能跑」不是验收标准；改动必须给出能失败的证据。

## 先读什么

1. [`docs/design-c++17.md`](docs/design-c++17.md)：权威设计与实现状态，逐节标注 `[已实现]` / `[未实现]`。不要假定未标注已实现的能力可用。
2. [`docs/roadmap.md`](docs/roadmap.md)：已知缺口与优先级。
3. [`review-correctness.md`](review-correctness.md) 与 [`review-round2.md`](review-round2.md)：已修复缺陷与判定依据，避免重复踩坑。
4. [`docs/design.md`](docs/design.md) **已废弃**，不要作为依据。

## 开发与验证

语言标准为严格 C++17，不使用 C++20 特性。构建：

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

提交前至少跑一次本地矩阵：

```bash
ci/run_checks.sh          # 全矩阵：Debug/Release × 注入 ON/OFF + ASan
ci/run_checks.sh fast     # 快速：Debug × 注入 ON + ASan
```

按改动范围追加验证：

| 改动 | 必须覆盖 |
|------|----------|
| 写入路径 / 段管理 | `wal_fault_test`、`test_lsn_monotonic_in_file`、`test_durable_lsn_has_no_gaps`，并检查所有故障注入点 |
| 恢复 / 检查点 / Undo | `wal_fuzz_test`、`wal_analysis_test`、`wal_ckpt_test`；新增用例需确认能抓到对应变异 |
| 持久化协议（fsync 顺序、manifest、页刷盘） | `wal_powercut_test`（需 `ENABLE_FAULT_INJECTOR=ON`） |
| BufferPool / 并发 | `wal_buffer_pool_test`、`wal_bgthread_test`；能用 TSAN 时跑 Linux CI 作业 |
| 公开 API 或行为变更 | 更新 `README.md` 与 `docs/design-c++17.md` 对应章节 |

不要批量转换文件行尾；保持与仓库现有文件一致。测试目录必须由前一个用例清理干净，Windows 上先释放引擎与页存储句柄再删目录。

## 测试有效性

- 新断言必须能失败：临时回退修复或做一次变异，确认用例确实报错；没失败说明断言没有鉴别力。
- 时序采样要在**动作发生那一刻**进行，不要在函数返回后看「事后」状态。
- 挂起不是可接受的失败信号；用有界等待与即时断言定位根因。
- 不要吞掉清理错误；「目录没删干净」会让病灶和病因隔一个用例甚至跨进程。

## 提交与 Pull Request

- 一个提交只解决一个逻辑单元；代码与文档更新可以分开提交。
- 提交信息说明动机与判定依据，不要只写「修复 bug」。
- 不要提交构建产物、测试数据目录或本地临时文件。
- PR 请说明：问题背景、根因取证、改动范围、验证命令与结果（含测试计数/失败重放种子）、文档影响。
- 若改动触碰崩溃一致性不变量，请在 PR 中逐条说明不变量如何保持；无法证明时直接标为待讨论。

报告缺陷请使用 [Bug 报告模板](https://github.com/zhaoliangcn/wal/issues/new/choose)。安全漏洞不要公开提交，见 [`SECURITY.md`](SECURITY.md)。参与讨论即表示同意遵守 [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md)。
