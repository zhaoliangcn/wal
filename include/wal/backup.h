#pragma once
// backup.h —— 备份集（离线）的创建 / 校验 / 恢复
//
// ## 它补的是哪一块
//
// `retention.h` 把「备份水位」列为四个回收维度之一，但只能由外部**报告**，
// 而报告的人一直不存在（`retention.h:14-16`：维度 4 仍只有登记接口）。归档侧
// 同样只有 `design-c++17.md §9.2` 的设计要点。本文件提供那个报告的人的最小
// 形态：一个能从 WAL + 页文件拷出**可独立恢复**的备份集、并能校验它的工具层。
//
// ## 定位：M1 只做离线备份
//
// 判据是「备份集能恢复出一个字节一致的库」，不是「备份期间还能写」。理由是
// 页文件**原位覆盖写**（`buffer_pool.h` 的 doublewrite 协议），在线拷页必然
// 要处理「拷到撕裂页」与「staging 与页槽不同批次」两个时序问题；那需要引擎
// 侧的静止窗口，属于 M3。离线的前提由 `DirLock` 结构性保证：源目录被本工具
// 持锁期间，任何 `WalEngine` 都打不开它。
//
// ## 备份集里放什么，不放什么
//
//   <set>/BACKUP.meta                 头部 + 逐段条目（各自带 CRC）
//   <set>/wal/<16 位段号>.wal          只含 valid_bytes 字节（torn 尾已裁掉）
//   <set>/pages.dat                   页文件原样拷贝（含 doublewrite staging 区）
//
// **不放** `wal_manifest.bin` 与 `<seg>.idx`：两者都是缓存不是真相
//（`manifest.h:8-11`、`seg_index.h:16`）。缺了它们，`open()` 回退全量扫描 ——
// 正确，只是慢。而把它们拷进去反而危险：清单是**旧**的，会与备份集的段集合
// 不一致，触发「清单说有、文件没有」的拒绝启动。
//
// **不放** `.wal.lock`：它是运行时锁文件，不是数据。
//
// ## 三条硬约束（每条都有代码出处）
//
// 1. **备份集必须能找到一个检查点**。`recover()` 在没有检查点时显式失败
//    （`checkpoint.h:242-244`），所以一个不含 CHECKPOINT_END 的备份集是
//    「看着完整但打不开」的假备份。创建时默认拒绝；确实只要日志字节流时
//    用 `allow_no_checkpoint` 显式放弃可恢复性。
// 2. **页文件是必需的**。没有页文件的恢复会「成功」，但每一页都读成零页 ——
//    静默丢数据。`allow_without_pages` 同样需要显式声明，且恢复端会拒绝
//    这种备份集。
// 3. **拷贝长度是 `valid_bytes`，不是文件大小**。段尾可能有崩溃留下的半条
//    记录；`valid_bytes` 是引擎自己 `open()` 时会截断到的位置
//    （`segment_manager.cpp:502`），照它拷等于把「恢复后的状态」固化下来。
#include <cstdint>
#include <string>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"

namespace wal {

// 在线备份需要引擎与页池的句柄；这里只前置声明，避免 backup.h 把引擎头文件
// 拉进所有包含者（备份格式本身与引擎无关）。
class WalEngine;
class BufferPool;

// 'B','A','K','1'（小端）
constexpr uint32_t kBackupMagic = 0x314B4142u;
constexpr uint16_t kBackupVersion = 1;

// 备份集内的文件名 / 目录名
const char* backup_meta_filename();
const char* backup_wal_dirname();
const char* backup_page_filename();

// 单段在备份集里的条目。
//
// **两个 CRC 各管一段，不能合并**：`crc32c` 覆盖该段被拷贝的全部字节
//（段头 + 记录），用来证明文件内容没变；`entry_crc32c` 覆盖本条目的前 36
// 字节，用来证明 meta 自身没被改。合并成一个字段的后果是写 meta 时把内容
// CRC 覆盖成条目 CRC —— 文件明明完好，verify 却报「段 CRC 不匹配」。
struct BackupSegEntry {
    uint64_t seg_no{0};
    Lsn first_lsn{kNullLsn};
    Lsn last_lsn{kNullLsn};
    uint64_t bytes{0};
    uint32_t crc32c{0};        // 段字节流 CRC32C
    uint32_t entry_crc32c{0};  // 覆盖本条目前 36 字节
};

struct BackupMeta {
    Lsn end_lsn{kNullLsn};        // 备份集覆盖到的最后一条记录
    Lsn checkpoint_lsn{kNullLsn}; // 最后一条可解码 CHECKPOINT_END 的 LSN
    // 创建时是否允许「无检查点 / 无页文件」。恢复端据此判断这个备份集
    // 能不能独立恢复，而不是靠调用方自觉。
    bool allow_no_checkpoint{false};
    bool allow_without_pages{false};
    // 由在线备份（backup_create_online）产出：页文件是在**持写闸门**时
    // 拷的，因此内容**不晚于 end_lsn**（可能更旧，差额由 redo 补齐）。
    // 但它早到哪一刻无法确定（页格式不持久化 page_lsn），所以 PITR 一律
    // 拒绝「更早的目标」——不能证明安全就不能声称安全（见 M4 说明）。
    bool online{false};
    // 增量集：本身不含页、也不保证含检查点，页与检查点都由基线提供。
    // 因此 `restorable()` 对它必须返回 false —— 把增量集当全量恢复会得到
    // 一个「零页 + 半截 WAL」的目录，而且是静默的。
    bool incremental{false};
    // 基线身份三元组。恢复时必须与基线 meta 逐项相等，否则拒绝：
    // `base_end_lsn` + `base_last_seg_no` 定位「从哪续」，`base_page_crc32c`
    // 确定「接在哪个页状态上」——两份 end_lsn 相同的基线可能有不同的页，
    // 只有内容 CRC 能区分它们。
    Lsn base_end_lsn{kNullLsn};
    uint64_t base_last_seg_no{0};
    uint64_t base_page_bytes{0};
    uint32_t base_page_crc32c{0};
    uint64_t page_bytes{0};
    uint32_t page_crc32c{0};
    std::vector<BackupSegEntry> segments;

    // 结构上是否足以独立恢复（不看文件是否真的存在）。
    bool restorable() const {
        return incremental == false && allow_without_pages == false &&
               checkpoint_lsn != kNullLsn;
    }
};

struct BackupOptions {
    std::string source_dir;   // 含 *.wal 的目录（WalEngine 的 dir）
    std::string dest_dir;     // 备份集根目录，必须不存在或为空
    std::string page_file;    // 源页文件路径；空 = 不备份页文件
    // 显式放弃两类可恢复性（默认都不允许，见文件头约束 1、2）
    bool allow_no_checkpoint{false};
    bool allow_without_pages{false};
};

struct BackupReport {
    size_t segments{0};
    // 增量备份：基线里已有、本次因此没有重拷的段数。用「省下的段数」而不是
    // 「总段数」是为了让调用方能直接判断这次增量有没有意义（0 就是没有）。
    size_t segments_skipped{0};
    uint64_t records{0};
    uint64_t wal_bytes{0};
    uint64_t page_bytes{0};
    Lsn end_lsn{kNullLsn};
    Lsn checkpoint_lsn{kNullLsn};
    // 不致命但必须让调用方看到的情况。当前只有一条：页文件在 WAL 目录之外，
    // 而 DirLock 只锁 WAL 目录 —— 此时「源已停止写」只能由调用方保证。
    std::vector<std::string> warnings;
};

struct VerifyReport {
    size_t segments{0};
    uint64_t records{0};
    uint64_t wal_bytes{0};
    size_t pages{0};
    size_t staging_slots{0};     // 有效（未作废）的 staging 槽
    size_t pages_repairable{0};  // 原位槽坏了但 staging 有完整镜像
    Lsn end_lsn{kNullLsn};
    Lsn checkpoint_lsn{kNullLsn};
    // 不致命但必须让调用方知道的情况（例如「这个备份集不可独立恢复」）
    std::vector<std::string> warnings;
};

// 创建备份集。
//
// 顺序：校验源 → 取 DirLock（拒绝边写边备）→ 逐段只读扫描 → 拷贝
// valid_bytes 字节 → 拷页文件 → 写 meta（tmp → fsync → rename → fsync_dir）。
// 任一步失败都返回错误，**不留下看似完整的备份集**：meta 最后写，所以
// 「有 meta」等价于「段与页都拷完且已 fsync」。
Result<BackupReport> backup_create(const BackupOptions& opts);

// 校验一个备份集：meta 头部/条目 CRC、逐段字节 CRC、记录级 CRC、LSN 单调与
// 段号连续、页文件头部几何与每槽 CRC、staging 槽 CRC。
//
// 只读：不修改备份集，不需要 DirLock。判据是「不静默接受」——任何不一致都
// 返回错误并指出文件与偏移。
Result<VerifyReport> backup_verify(const std::string& set_dir);

struct RestoreReport {
    std::string dir;
    size_t segments{0};
    uint64_t wal_bytes{0};
    uint64_t page_bytes{0};
};

// 把备份集还原成一个可直接 `WalEngine::open()` 的目录。
//
// 先完整 verify（不校验就恢复等于把损坏扩散到新目录），再拷贝。目标目录
// 必须不存在或为空。不写 manifest / 索引 / 锁文件——理由见文件头。
Result<RestoreReport> backup_restore(const std::string& set_dir,
                                     const std::string& dest_dir,
                                     bool overwrite);

// 读取并校验 meta（不含段文件内容）；供工具与测试单独使用。
Result<BackupMeta> backup_read_meta(const std::string& set_dir);

// ---------------------------------------------------------------------------
// M3：在线备份（引擎不关闭）
// ---------------------------------------------------------------------------
//
// 与 `backup_create` 的差别只有两处，但都影响正确性：
//
//   · 源目录由 `wal.dir()` 给出，**不取 DirLock**（引擎自己持着它）；
//   · 页文件不是「随便什么时候拷都行」的。离线备份可以慢慢拷，因为源已经
//     没有写者；在线备份必须保证拷到的页**不被同时改写**，否则拷到的是
//     撕裂页 —— 尾块 CRC 会让 verify 报错（响亮失败，不会静默），但备份
//     仍然白做。
//
// 做法是：`pool.flush_dirty(wal)` → 取 `append_gate` **独占** → 记录
// `end_lsn = wal.next_lsn()` → `flush(end-1)` → 在当前目录上拷段与页 →
// 放闸门。持闸门期间新事务的 `update/commit` 会阻塞，已 append 未 apply 的
// 在途事务会先跑完，于是**没有页会在拷贝中途被改写**（这才是判据要的东西：
// 不是「页等于 end_lsn」，而是「页不晚于 end_lsn 且不撕裂」）。
//
// `flush_dirty` 与 `flush(end-1)` 不是正确性前提：页比 WAL 旧由 redo 补齐
// （盲重放 + 等长更新幂等）。它们只是把差额压小、并保证段文件里确实有
// `<= end_lsn` 的字节（组提交可能还把它们留在 stripe 里）。
//
// ## 代价与边界（必须让调用方看到）
//
// · **写请求在拷贝期间被阻塞**，时长 ≈ 页文件 + 已封闭段的拷贝时间。这不是
//   InnoDB 那种「拷贝期间仍可写」的实现，别当成它用。
// · 不能在**已经持有写闸门的上下文**里调用（事务体内、检查点内），否则自己
//   等自己。
// · 调用方不得在另一线程同时调用 `pool.flush_dirty()`：那会绕过闸门写页。
//   真发生了只会产出 CRC 不符的页（verify 显式失败），不会静默。
// · 因为页停在 `end_lsn`，这种备份集**只能整份恢复**，不能 PITR 到更早的
//   点；`backup_restore_to_lsn` 会按 meta 里的 online 标志拒绝。
struct OnlineBackupOptions {
    std::string dest_dir;   // 备份集根目录，必须不存在或为空
    std::string page_file;  // 与 pool 使用**同一个**页文件；空 = 不备份页
    bool allow_no_checkpoint{false};
    bool allow_without_pages{false};
};

Result<BackupReport> backup_create_online(WalEngine& wal, BufferPool& pool,
                                          const OnlineBackupOptions& opts);

// ---------------------------------------------------------------------------
// M4：恢复到指定 LSN（PITR）
// ---------------------------------------------------------------------------
//
// ## 语义
//
// `to_lsn` 是**开区间上界**（与 `WalEngine::truncate` 一致）：保留所有
// `lsn < to_lsn` 的记录，删掉 `lsn >= to_lsn` 的。恢复后的库等于
// 「到 to_lsn 为止的所有已提交事务生效，to_lsn 处仍未提交的事务被回滚」。
//
// ## 一条不可验证的前提：页基线
//
// PITR = 页（基线）+ 重放到 to_lsn。**页必须不晚于 to_lsn**，否则重放
// 只能往前加、不能倒退，页上已经有的、to_lsn 之后的改动会留下来 ——
// 结果比要求的「更晚」，且看不出来。
//
// 这条前提**在磁盘上无法验证**：页格式刻意不持久化 page_lsn
// （`buffer_pool.h:86-90`，reserved 恒 0），撕裂可以靠 CRC 发现，而
// 「这一页是哪一刻的内容」没有留下任何证据。
//
// 所以本函数不猜，只用一条**可推导**的规则把风险关死：
//
//   `create_checkpoint()` 的最后一步是 `pool.flush_dirty(wal)`
//   （`checkpoint.cpp:264-268`），即**检查点返回时页文件正好停在
//   checkpoint_lsn 那个状态**；备份集记录了这个 LSN。
//
// 于是 `to_lsn > meta.checkpoint_lsn` 时，页基线（= checkpoint_lsn）
// 严格早于目标，重放 `(checkpoint_lsn, to_lsn)` 必然得到 `to_lsn` 的状态。
// 反过来 `to_lsn <= checkpoint_lsn` 一律拒绝 —— 那时页可能已经含有目标
// 之后的改动，静默返回一个「比要求更新」的库正是本项目红线里的静默损坏。
//
// 代价是：PITR 只能落到**最后一个检查点之后**。更早的时间点需要更老的
// 备份集（或用归档段重建），这是有意的取舍，不是缺口。
struct PitrOptions {
    Lsn to_lsn{kNullLsn};
    bool overwrite{false};
};

struct PitrReport {
    std::string dir;
    Lsn requested_lsn{kNullLsn};
    Lsn applied_until{kNullLsn};   // 截断后 WAL 里的最后一条记录（< to_lsn）
    Lsn checkpoint_lsn{kNullLsn};  // 恢复将要使用的检查点
    size_t segments{0};            // 截断后剩下的段数
    size_t segments_dropped{0};
    uint64_t wal_bytes{0};
    uint64_t page_bytes{0};
    std::vector<std::string> warnings;
};

// 把备份集还原到 to_lsn：verify → restore → open → truncate(to_lsn) → close。
// **零引擎改动**：截断复用 `WalEngine::truncate`，它的段边界处理（截断点
// 落在历史段时把该段变成当前段并裁尾）已经由 checkpoint/回收路径验证过。
//
// 不在这里跑 recover —— 与 restore 同样的分工：物化一步，试恢复另一步
// （`wal_admin recover`）。这样「还原失败」与「还原成功但打不开」是两个
// 不同的信号，而不是糊成一条。
Result<PitrReport> backup_restore_to_lsn(const std::string& set_dir,
                                         const std::string& dest_dir,
                                         const PitrOptions& opts);

// ---------------------------------------------------------------------------
// M5：增量备份（只拷基线之后的 WAL 字节）
// ---------------------------------------------------------------------------
//
// ## 为什么增量不需要拷页（这条是整个设计的支点）
//
// M4 已经把「用重放替代拷贝」这件事做成了：只要页**不晚于**目标，redo 就能
// 把差额补上。增量备份正是同一个论断的另一个用法 —— 恢复时的页由**基线**
// 提供，增量只补 `(base_end_lsn, new_end_lsn]` 的 WAL，重放自然扫到最新。
// 所以增量集里没有 `pages.dat`，体积只与「新增的 WAL」成正比。
//
// 这不是「省一点空间」的优化，它换掉的是唯一无法验证的东西：如果增量也拷页，
// 就会引入第二份「页状态早到哪一刻不可知」的副本，而两份页的先后关系**无法
// 从磁盘上判定**（页格式不持久化 page_lsn，见 M4 说明）。不拷页就没有这个
// 问题：整个增量链只有一份页，且它来自一个已经被 verify 过的全量备份集。
//
// ## 为什么第一段要重拷，而不是从 base_end_lsn 之后追加
//
// 基线时刻，末段被裁到当时的 `valid_bytes`；之后同一段又被写了更多记录。
// 若增量只拷「段号 > base_last_seg_no」的段，`base_end_lsn` 之后、该段末尾
// 之前的记录就永久丢失 —— 而且恢复会「成功」，只是数据缺失。所以增量的段
// 范围是 **`[base_last_seg_no, ...]`，含首段，整段重拷**；恢复时它覆盖基线
// 里的同名段（`copy_prefix` 会删除重建目标，不留旧尾巴）。
//
// 代价是每次增量多拷一个段（默认段容量上限 64MB，实际是小段）。这个代价是
// 必需的，不是浪费：丢掉它换来的是静默数据缺失。
//
// ## 单层：基线必须是完整备份集
//
// 不支持「增量接增量」。理由不是实现难度，而是可验证性：每多一层，就多一份
// 「这一层的页状态是什么」的推理，而这条链上任何一环出错都是静默的。需要
// 更细的恢复点时，先 `backup_restore_incremental` 落到目录、再对它做一次
// 全量备份当新基线 —— 那一步会重新建立一份有页、可独立恢复、可校验的基线。
//
// 同一基线可以产出多份增量（各自覆盖不同的后续区间），但恢复时**只能接一份**
// （段范围重叠，接两份会互相覆盖）。这条约束由 `backup_restore_incremental`
// 每次只接受一个 inc 集来保证。
struct IncrementalOptions {
    std::string source_dir;  // 含 *.wal 的目录（与被基线备份的目录同一份）
    std::string base_set;    // 基线：完整备份集目录（含页面）
    std::string dest_dir;    // 增量集根目录，必须不存在或为空
};

// 创建增量集。要求源目录**已停止写入**（DirLock，与离线备份同）。
//
// 拒绝的情形（每条都会明确报错，不静默降级）：
//   · 基线不是完整备份集（没有页 / 没有检查点 / 本身是增量）
//   · `base_last_seg_no` 不在源目录里（基线依赖的段已被回收）
//   · 源目录段号不连续，或首段不等于 `base_last_seg_no`
//   · 没有新记录（`end_lsn == base.end_lsn`）——空增量没有意义，应报出来
Result<BackupReport> backup_create_incremental(const IncrementalOptions& opts);

struct IncrementalRestoreReport {
    std::string dir;
    size_t base_segments{0};   // 从基线拷来的段
    size_t inc_segments{0};    // 从增量拷来的段
    size_t overwritten{0};     // 被增量覆盖的基线同名段（正常为 1）
    uint64_t wal_bytes{0};
    uint64_t page_bytes{0};
};

// 把「基线 + 增量」落成一个可直接 `open()` 的目录。
//
// 顺序：校验两个 meta 的三元组 → verify 基线 → verify 增量 → 拷基线（段 + 页）
// → 拷增量段（覆盖同名）→ sync_dir。**不在这里跑 recover**，与 restore 的
// 分工一致：物化一步，试恢复另一步。
//
// 三元组不匹配一律拒绝：那是「拿错了基线」，不是可以容错的情形 —— 接错基线
// 得到的库会带着错误的数据且看起来完全正常。
//
// `allow_no_checkpoint` 之类不在参数里：增量不改变基线的可恢复性判定，
// 基线能不能恢复，`backup_restore_incremental` 直接查基线 meta 说了算。
Result<IncrementalRestoreReport> backup_restore_incremental(
    const std::string& inc_set, const std::string& base_set,
    const std::string& dest_dir, bool overwrite);

}  // namespace wal
