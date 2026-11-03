# BufferPool 撕页竞态修复方案

状态:方案 B **已实施**（2026-11-03，见文末「九、实施记录」）；方案 C 仍列为后续加固。
对应 design-c++17.md §7.8 / §7.9.5 的已知缺口与 13.2 的遗留风险项。
评审来源:2026-11 全量代码审查(P1 发现)。

## 一、问题定义

### 1.1 竞态窗口

`fetch_page` 返回**裸 `Page*`**,调用方在池锁外直接改页内容:

```
T1(事务线程)                          T2(检查点 worker 线程)
Transaction::update                    create_checkpoint
  → apply_change                         → flush_dirty
    → fetch_page(pin)                      阶段1:池锁内收集脏页,解锁
    → memcpy(page->data + off, img)   ←锁外→ wal.flush(needed_wal)
    → mark_dirty(池锁)                     阶段2:池锁内复核 page_lsn
    → unpin                                   → store_->write(p.id, p.data) ←锁内整页读
```

T1 的逐字节 memcpy 与 T2 的整页读对**同一批字节**并发执行:

- 形式层面:对同一内存位置的并发读写违反 C++ 内存模型,是 UB;
- 实际层面:T2 可能写出**半新半旧的页**(撕裂页)。

生产代码中锁外改页内容的路径**只有一个**:`apply_change`(src/redo.cpp:28-47),
被 `Transaction::update`、恢复期 Redo、运行时 abort、恢复期 Undo 共用。
两个事务线程并发更新**同一页的不同字节区间**时,彼此虽然写的是不同内存位置
(合法),但都在与 T2 的整页读竞争。触发面就是已实现的异步检查点
(`CheckpointManager` worker 调 `flush_dirty`)+ 并发事务。

### 1.2 后果链:为什么撕裂页不是「下次恢复会修好」

直觉上「恢复期 Redo 从 redo_start 全量重放,page_lsn 载入时为 0」能重建任何
撕裂页——**但不总是**,存在一条静默永久损坏路径:

1. T1 在 `append(UPDATE, lsn=L)` **之后**、`memcpy` **中途**被 T2 撞上;
2. 此时 `mark_dirty(L)` 尚未执行,页上 `page_lsn` 仍是旧值 L0 < L;
3. T2 的 WAL-before-page 复核通过(durable ≥ L0),把半成品页写盘;
4. 崩溃。L 的日志记录**可能未落盘**——flush 只保证到 L0,T1 的 flush(L)
   尚未发生;
5. 恢复:Redo 重放不含 L(记录不在盘上);该事务未提交、Undo 也没有它的
   记录可回滚;
6. **memcpy 半途的垃圾字节永久留在恢复后的页上**,无任何报错。

另外两个次要问题顺带存在:

- redo 的 probe(src/redo.cpp:80)在池锁外裸读 `page_lsn`,与 `mark_dirty`
  锁内写构成撕裂读(uint64,实践中无害,形式上仍是 UB);
- 撕裂页本身无校验和,即使被检测到也无法与「合法内容」区分。

### 1.3 现有测试为何没抓住

`bgthread_test.cpp` 的 `test_bg_flush_vs_update` 已经让 flush 线程与 update
线程重叠跑,但**只统计 flush 次数、不校验页内容**——撕裂页不崩进程、不破坏
结构,只是内容错。竞态窗口(一次 ≤4KB memcpy 中途被抢占)极窄,靠时序撞上
的概率低,必须靠内容自校验 + TSAN 才能稳定暴露。

## 二、修复目标与不变量

修复后必须成立:

1. **页内容一致性**:任何时刻被 `flush_dirty` 写盘的页,其内容是某次
   memcpy 完成后的完整状态,绝不可能是 memcpy 中途的混合状态;
2. **形式正确性**:不存在对 `Page::data` / `page_lsn` 的无同步并发访问;
3. **WAL-before-page 不变**:现有两阶段复核逻辑语义不变;
4. **不引入新的锁序**:不产生「池锁 ↔ 新锁」的反序持有。

## 三、方案对比

### 方案 A:页级 latch(每页一把 shared_mutex)

写者(apply_change)在页 excl 锁内 memcpy,flush 在页 shared 锁内写盘。
生产系统的标准做法。

- **致命复杂度:锁序重排**。现状是 flush「池锁 → 需要页锁」、apply 是
  「页锁 → 池锁(mark_dirty)」——直接加页锁构成反序死锁。必须把 flush
  阶段 2 改成「池锁内复核 → 解池锁 → 逐页 shared 锁内**重新复核** page_lsn
  → 写盘」,page_lsn 的写也要移进页锁,两阶段复核的证明要整体重写。
- 收益是细粒度并发,但本实现是单进程、页更新是微秒级 memcpy,
  收益兑现不了。

### 方案 B:池内变更 API(推荐)

所有页内容变更收敛到 BufferPool 的一个新方法,在**既有的池锁**内完成
memcpy。不新增锁、不重排锁序、两阶段复核原样保留。

- 临界区增量 = 一次 ≤4KB memcpy。对比 flush_dirty 现状——它本来就在
  池锁内做整批 `store_->write`(最多 256 页 × 4KB 的 pwrite)——增量可忽略;
- 变更面极小:生产代码只动 `apply_change` 一个函数 + redo probe;
- 副产品:同页并发的两个事务更新也被干净串行化(消除「不同字节合法但
  与 flush 竞争」的灰色地带)。

### 方案 C:页校验和(补充手段,不单独采用)

页尾 8 字节存 CRC32C,加载与刷盘时校验。它**不能消除竞态**,只能把
§1.2 的静默损坏变成**显式失败**(恢复期加载即报错)。与 A/B 正交,适合
作为后续纵深防御。注意两点:页格式变更影响旧 `pages.dat` 兼容性;恢复期
「page_lsn=0 + 从 redo_start 全量重放」本身具备修复能力,但恰好修不了
§1.2 那条路径(WAL 记录没落盘的垃圾字节)——校验和正是为这条路径兜底。

### 结论

**B 立即实施;C 列为后续加固;A 不做**(复杂度与单进程实现的收益不匹配)。

## 四、方案 B 详细设计

### 4.1 新 API(buffer_pool.h)

```cpp
// 在池锁内对页做**等长**字节替换并标脏。一次临界区完成:
//   取页(不在缓存则从 PageStore 载入)→ memcpy → mark_dirty 语义。
// 页在整个临界区内不可被驱逐(全程持锁),调用方无需 pin/unpin。
// offset + len 必须 <= kPageSize;len == 0 报错(与 update 的约束一致)。
// lsn 语义与 mark_dirty 完全一致:首次变脏捕获 rec_lsn,page_lsn 取单调最大。
Status apply_bytes(PageId id, uint32_t offset,
                   const std::byte* img, size_t len, Lsn lsn);

// 只读访问器:页在缓存中返回其 page_lsn,不在缓存返回 kNullLsn
// (与「新从盘载入的页 page_lsn 恒为 kNullLsn」语义等价,因为
//  page_lsn 本就不持久化)。替代「fetch 后锁外裸读」的用法。
Result<Lsn> page_lsn(PageId id) const;
```

### 4.2 锁纪律不变量(写进 buffer_pool.h 的类注释)

> **`Page::data` 与 `Page::page_lsn` 的所有访问都必须在 `mutex_` 内。**
> `fetch_page` 返回的 `Page*` 自此**只读**(且仅限单线程场景/测试)。
> 一切内容变更走 `apply_bytes`。这条纪律可被评审与 TSAN 共同验证。

`fetch_page` / `unpin_page` / `mark_dirty` / `snapshot_dpt` / 两阶段
`flush_dirty` 的签名与语义**全部保持不变**——`mark_dirty` 仍对外保留
(DELETE redo 空镜像的特例还用它),测试里单线程的读路径也继续可用。

### 4.3 apply_change 重构(redo.cpp)

```cpp
Status apply_change(BufferPool& pool, const DataChange& c, Lsn lsn,
                    bool undo_action) {
    const auto& img = undo_action ? c.old_value : c.new_value;
    if (img.empty() && !undo_action) {
        // DELETE 的 after-image 为空:保持原语义,只标脏不写内容
        return pool.mark_dirty(c.page_id, lsn);
    }
    if (img.empty()) return Status::Ok();   // undo 无可恢复字节:原为 no-op
    return pool.apply_bytes(c.page_id, c.offset_in_page,
                            img.data(), img.size(), lsn);
}
```

越界检查移入 `apply_bytes`(`offset + len > kPageSize`)。错误消息保持
可定位(带 page/offset/len)。

### 4.4 redo probe 修正(redo.cpp:78-82)

```cpp
// 旧:fetch → 锁外裸读 page_lsn → unpin(撕裂读 + 无谓的载入副作用)
const Result<Lsn> cur = pool.page_lsn(c.value().page_id);
if (!cur.ok()) return Result<RedoResult>::Err(cur.error());
if (cur.value() >= rec.header.lsn) { ++res.skipped; continue; }
```

行为等价性:旧代码 fetch 会把页载入缓存再读到 kNullLsn;新代码对不在
缓存的页直接返回 kNullLsn → 同样进入 apply 分支。差异仅在容量压力的
时机(载入被推迟到 apply_bytes 内),redo 的判定结果不变。

### 4.5 与 WAL-before-page 的交互

不变。`apply_bytes` 在池锁内推进 `page_lsn`;flush 阶段 2 的复核
(「锁内重验 page_lsn ≤ durable,否则重试」)看到的依然是互斥后的值。
新的保证是:**复核通过后写出的字节,必然是复核所对应的那个完整状态**
——这正是 §1.2 路径被切断的位置(memcpy 与整页读不再重叠)。

## 五、实施步骤

| # | 内容 | 文件 | 预估 |
|---|------|------|------|
| 1 | 新增 `apply_bytes` / `page_lsn` + 锁纪律注释 | `include/wal/buffer_pool.h`, `src/buffer_pool.cpp` | 0.5h |
| 2 | `apply_change` 重构 + probe 改用 `page_lsn()` | `src/redo.cpp` | 0.5h |
| 3 | 测试迁移:`buffer_pool_test` 的 `put_text` helper 改调 `apply_bytes`(`get_text` 单线程读,保留);其余测试的 fetch+memcpy helper 同样收口 | `tests/buffer_pool_test.cpp` 等 | 0.5h |
| 4 | **内容完整性压力测试**:强化 `test_bg_flush_vs_update` —— 每线程写自己的 16 字节槽位(magic + 单调 seq),flush 线程周期 `flush_dirty` **并读回校验**;结束断言全部槽位无撕裂、seq 连续 | `tests/bgthread_test.cpp` | 1h |
| 5 | TSAN 构建(`ENABLE_TSAN=ON`)跑 bufferpool / txn / ckpt / bgthread / lock;修复前先在现版本上跑一次,确认 TSAN 能在该测试上报 data race(证明测试有效) | — | 0.5h |
| 6 | 全量 ctest + 故障注入构建(fault / ckpt / recovery)+ `test_reclaim...` 回归 | — | 0.5h |
| 7 | 文档:§7.8 补锁纪律不变量,§7.9.5 补「复核针对内容」的说明,§13.4 归档 | `docs/design-c++17.md` | 0.5h |

合计约 4 小时。

## 六、测试设计细节(步骤 4)

```
4 个写线程 × 各自槽位(每线程 16B:thread_id(1B) + seq(8B) + 填充)
  └─ 循环 10K 次:apply_bytes(自己的槽位, seq++)
1 个 flush 线程:每 200µs flush_dirty + 读回整页校验
  └─ 每个槽位必须是某个完整 (magic, seq) —— 撕裂立即断言失败
结束断言:所有槽位的最终 seq == 各线程写入次数(无丢失)
```

- 确定性说明:竞态窗口是 memcpy 中途的抢占,无法确定性复现;
  本测试的价值在 **TSAN 下的必然暴露**(数据竞争不依赖时序命中)+
  长时间压测的内容校验兜底;
- 读回校验用 `page_lsn()`/新增只读途径或直接读 `Page::data`(校验线程
  与写线程仍在竞争——校验读取失败可重读三次再判失败,避免校验自身
  误报;TSAN 阶段则以 sanitizer 报告为准)。

## 七、风险与回滚

| 风险 | 评估 | 缓解 |
|------|------|------|
| 池锁临界区变宽(memcpy) | 可忽略:flush 本就在锁内整批 pwrite | `test_bg_concurrent` 吞吐回归 |
| API 变更波及测试 helper | 机械修改,行为不变 | 全量 ctest |
| `apply_bytes` 容量耗尽错误路径 | 与 `fetch_page` 同语义,调用方(apply_change)已处理「日志已写、页未改」的既有语义 | 不新增语义 |
| 回滚 | 改动集中在 3 个文件,`git revert` 即可 | — |

## 八、后续加固(另立任务)

1. **页校验和**(方案 C):把 §1.2 类静默损坏变成恢复期显式失败;
   需定义页格式版本与旧文件兼容策略;
2. **`Page*` 收口**:长期看 `fetch_page` 应返回不可变视图或句柄,
   彻底消除「裸指针 + 约定」的纪律依赖;
3. `enable_tsan` 加入 CI 常规矩阵(当前只有本地构建选项,且 Windows 目标不支持,
   只能在 Linux runner 上验证)。

## 九、实施记录(2026-11-03)

### 9.1 落地内容

| 步骤 | 结果 | 说明 |
|---|---|---|
| 1 | 完成 | `apply_bytes` / `page_lsn` 见 [buffer_pool.h](file:///d:/share/wal/include/wal/buffer_pool.h);实现落在 [buffer_pool.cpp](file:///d:/share/wal/src/buffer_pool.cpp),同时把「取页」抽成 `acquire_locked`(不 pin)、把标脏抽成 `mark_dirty_locked`,供 `fetch_page`/`mark_dirty`/`apply_bytes` 共用,避免三份逻辑各自漂移 |
| 2 | 完成 | [redo.cpp](file:///d:/share/wal/src/redo.cpp) 的 `apply_change` 改为单次 `pool.apply_bytes(...)`;redo 幂等探测改用 `pool.page_lsn()`,不再 fetch + 锁外裸读 |
| 3 | 完成 | `buffer_pool_test` 的 `put_text`、`redo_test` 的 `set_text` 改调 `apply_bytes`;`get_text` 等单线程只读路径保留 `fetch_page` |
| 4 | 完成 | [bgthread_test.cpp](file:///d:/share/wal/tests/bgthread_test.cpp) 重写 `test_bg_flush_vs_update`:4 写线程 × 各自 16B 槽位(tag + 单调 seq + 由 seq 派生的填充),校验点放在 `MemStore::write`(即池锁内取得的落盘快照),天然无竞争;新增 `test_torn_detector_selfcheck` 负对照 |
| 5 | **受阻**(见 9.3) | TSAN 在本机不可用,改以「临时还原旧缺陷 → 观察新测试是否报警」的等效验证 |
| 6 | 完成 | `build` 与 `build_fi`(`WAL_ENABLE_FAULT_INJECTION=ON`)各 15/15 ctest 通过 |
| 7 | 完成 | [design-c++17.md](file:///d:/share/wal/docs/design-c++17.md) §7.8 补「锁纪律」子节、§7.9.5 补「复核针对内容」、§13.4 归档 P1 行 + 后续加固清单 |

### 9.2 压测实测数据

```
[bg_flush_vs_update] updates_ok=8000 updates_err=0 commit_err=0
                     flushes=1995 giveup=0 writes=1444 torn=0 rewound=0
```

两处关键调参(不写下来下次一定会踩):
- **去掉 LockManager**:行锁会把同页更新完全串行化,竞态面被抹平,测试退化成
  自证清白;
- **写线程每轮 `sleep_for(20µs)`**:否则 `page_lsn` 持续推高,`flush_dirty` 的
  两阶段复核每次都不通过、重试到上限(`giveup` 上升),**一张页也不会落盘**,
  校验器无从采样。

### 9.3 步骤 5 为何受阻,以及采用了什么替代

TSAN 无法运行:`cl.exe` 不支持 `-fsanitize=thread`;本机 `clang` 5.0 直接报
`error: unsupported option 'thread' for target 'x86_64-pc-windows-msvc'`;
WSL Ubuntu 多次调用(90s/100s/300s 超时)均无响应。**结论:该验证只能在
Linux runner 上做,已写入 §13.4 后续加固第 ③ 项。**

替代验证(负对照实验):把 `apply_change` 临时改回修复前的
fetch → 锁外 memcpy → mark_dirty,重跑 `wal_bgthread_test` 三次:

```
run 1 torn=0 rewound=0   run 2 torn=0 rewound=0   run 3 torn=0 rewound=0
```

即**内容撕裂在 MSVC Debug 下没有被时序命中**——这与 §1.3 的判断一致(撕裂窗口
是一次 memcpy 中途的抢占,概率极低,靠时序撞不可靠)。因此本测试的价值锚点是:
- `test_torn_detector_selfcheck` 已证明校验器对手工构造的撕裂(tag/seq 与填充
  来自两次不同写入)与 seq 倒退**都能报警**,检测器不是空转;
- 修复的正确性主要由**代码层面的互斥论证**保证(§4.5),而非由该压测证伪旧缺陷。

实验结束后 `apply_change` 已恢复为正式修复版本,全量回归复测通过。

### 9.4 遗留

- 方案 C(页校验和)、`fetch_page` 返回不可变视图、`ENABLE_TSAN` 进 CI:
  见 §八 与 design §13.4;
- `tests/bgthread_test.cpp:298` 的 `warning C4840`(`CHECK_MSG` 把 `std::string`
  传给 `%s`)是既有代码,本轮未触碰。

