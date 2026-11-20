## 摘要

<!-- 动机、根因与改动范围。若修复缺陷，请给出能证明根因的取证路径。 -->

## 变更类型

- [ ] 缺陷修复
- [ ] 新功能
- [ ] 性能改进
- [ ] 测试 / CI
- [ ] 文档
- [ ] 重构

## 根因与判定依据

<!-- 引用源文件位置、失败用例、fuzz seed 或断电点。不要只写「修复了 XX」。 -->

## 验证

```text
# 构建与测试命令
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

<!-- 粘贴关键结果：测试计数、失败重放 seed、ASan/UBSan/TSAN 告警、powercut 断电点数。 -->

## 不变量影响

- [ ] 不改变提交持久化语义（`commit()` 返回前 COMMIT 已 fsync）
- [ ] 不改变 WAL-before-page 与 `page_lsn` / recLSN 语义
- [ ] 不改变 LSN 单调、段文件格式与 CRC 覆盖范围
- [ ] 不改变恢复期写入互斥规则
- [ ] 已说明对保留策略水位的影响（若有）

## 清单

- [ ] 一个提交只包含一个逻辑单元，已清理临时文件与生成产物
- [ ] 新增断言已通过变异/回退确认能够失败
- [ ] 恢复或写入路径改动已跑 `wal_fuzz_test`，失败可用 seed 重放
- [ ] 持久化协议改动已跑 `wal_powercut_test`
- [ ] 公开行为或限制变化已同步 `README.md` 与 `docs/design-c++17.md`
- [ ] 未批量转换文件行尾，diff 只包含本次改动
