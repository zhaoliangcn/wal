#pragma once
// archive.h —— 按段归档（WAL 冷存）与 kBackup 水位接入
//
// ## 归档与备份是两种东西
//
//   · 备份（`backup.h`）：一个能**独立恢复**的快照 —— WAL 段 + 页文件。
//   · 归档（本文件）：WAL 段本身的冷存副本，**不含页**，不可独立恢复，
//     但可以按段累积、可以回溯到任意保留点、是「备份基线」的原料。
//
// 把归档做成备份的子集是常见错误：备份是可丢弃的派生品（丢了再备一次），
// 归档是唯一的原始字节流（删了就没有了）。两者的保留策略、校验强度、
// 写入顺序都不同，所以是两个模块。
//
// ## 布局
//
//   <arch>/index.bin              append-only：ArchiveHeader + ArchiveEntry[]
//   <arch>/wal/<16 位十进制段号>.wal   源段的逐字节副本（裁到 valid_bytes）
//
// `wal/` 子目录本身就是一个**合法的 WAL 目录**（缺 manifest / 索引，open()
// 会回退全量扫描重建）。这不是巧合：它让「把归档段装回一个目录再 recover」
// 成为可执行的验证手段，而不只是论文里的说法。
//
// ## 崩溃安全的写入序（顺序本身就是正确性）
//
//   copy → fsync(file) → rename(tmp → final) → fsync(dir) → index append → fsync(index)
//
// 反过来的两种错序后果完全不同：
//
//   · **文件先、索引后**（本实现的顺序）：崩溃只会留下「文件有、索引没有」的
//     孤儿文件。这是良性的 —— 水位没有前进，该段仍被回收保护；下次归档发现
//     该段的源字节与文件字节一致，补一条索引条目即可（adopt）。
//   · 索引先、文件后：崩溃留下「索引说有、文件没有」，而水位已经前进 ⇒
//     该段可能被回收 ⇒ **归档永久缺段且无人知晓**。这是本项目红线里的
//     「静默数据损坏」，所以绝不允许。
//
// `archive_verify` 对这两种情况给出不同结论：前者计入 `orphan_files` 并作为
// warning，后者直接失败。
//
// ## 水位：`kBackup` 维度的真实消费者
//
// 归档完成后推进 `RetentionRegistry::kBackup` 到**第一个未归档段的第一条
// LSN**。语义上这正是「我还需要的最低 LSN」：该段之前的段都已进归档，可以
// 回收；该段本身还只存在于引擎目录里。
//
// 三条必须知道的水位性质：
//
//   1. `advance()` 拒绝倒退（`retention.cpp:45-53`）。所以「索引被删/被截断
//      而 registry 水位还停在旧位置」不会被静默钳制，而是显式失败 —— 那意味
//      着归档集已经不完整，钳制前进会直接删掉从未归档的段。
//   2. 已注册但未报过水位 = 未知，回收一律 blocked（`retention.cpp:147-151`）。
//      所以每次 `archive_run` 结束都会 `advance()` 一次，哪怕这次没归档任何
//      段 —— 否则「归档进程活着但一直没动静」会把回收永久卡死。
//   3. 水位只在**归档完成**后推进。归档未完成时回收必须被挡住，否则归档永远
//      追不上回收。
//
// ## 不做的事（M2 边界）
//
//   · 不压缩。本项目零第三方依赖（CMake 只有 Threads）；zstd 要走可选编译
//     开关，属独立改动。索引里预留 `codec` 字段并要求「未知 codec 显式拒绝」，
//     使将来加压缩时旧工具不会把压缩流当成明文段去扫。
//   · 不加密。密钥管理不在归档工具范围内，自实现 AEAD 的 nonce 复用是灾难级
//     风险（`docs/design-c++17.md §9.2`）。
//   · 不删源段。归档不负责回收，回收仍由 `reclaim_segments` 按水位决定；
//     把两件事合到一个调用里会让「归档成功但回收失败」无法表达。
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"
#include "wal/retention.h"
#include "wal/wal_engine.h"

namespace wal {

// 'A','R','C','1'（小端）
constexpr uint32_t kArchiveMagic = 0x31435241u;
constexpr uint16_t kArchiveVersion = 1;

// 段在归档里的编码方式。当前只有 store；未知值必须显式拒绝。
constexpr uint16_t kArchiveCodecStore = 0;

const char* archive_index_filename();
const char* archive_wal_dirname();

// 索引头部（24B）。`entry_count` 只是提示，读取以文件长度为准 —— 与
// `manifest.h` 同理：追加写时不可能每加一条就去改头部。
#pragma pack(push, 1)
struct ArchiveHeader {
    uint32_t magic;         // 0
    uint16_t version;       // 4
    uint16_t flags;         // 6   保留
    uint32_t entry_count;   // 8   提示值
    uint32_t reserved;      // 12
    uint32_t crc32c;        // 16  覆盖前 16 字节
    uint32_t reserved2;     // 20
};
static_assert(sizeof(ArchiveHeader) == 24, "archive header must be 24 bytes");
static_assert(offsetof(ArchiveHeader, crc32c) == 16, "archive header crc offset");

// 单条索引（52B）。
//
// `crc32c` 与 `entry_crc32c` 是两个不同的东西，不能合并：
//   · `crc32c`        覆盖 `wal/<seg>.wal` 文件的**全部字节**（内容完整性）
//   · `entry_crc32c`  覆盖本条目前 44 字节（索引自身没被改过）
// 合并成一个字段的后果在 M1 上已经踩过：写索引时会把内容 CRC 覆盖成条目
// CRC，文件明明完好却报「段 CRC 不匹配」（`backup.h` 的 `BackupSegEntry`）。
//
// `bytes` 是**落盘**字节数，`raw_bytes` 是**逻辑**字节数（= 源段的
// valid_bytes）。store 时两者相等；加压缩后 `bytes < raw_bytes`，校验必须
// 用 raw_bytes 去比源段扫描结果，否则「压缩后的长度」会被当成段长度。
struct ArchiveEntry {
    uint64_t seg_no{0};       // 0
    Lsn first_lsn{kNullLsn};  // 8
    Lsn last_lsn{kNullLsn};   // 16
    uint64_t bytes{0};        // 24
    uint64_t raw_bytes{0};    // 32
    uint32_t crc32c{0};       // 40
    uint32_t entry_crc32c{0}; // 44  覆盖前 44 字节
    uint16_t codec{0};        // 48
    uint16_t reserved{0};     // 50
};
static_assert(sizeof(ArchiveEntry) == 52, "archive entry must be 52 bytes");
static_assert(offsetof(ArchiveEntry, entry_crc32c) == 44, "archive entry crc offset");
#pragma pack(pop)

struct ArchiveIndex {
    std::vector<ArchiveEntry> entries;   // 按 seg_no 升序（文件里的顺序）
    bool header_created{false};          // 索引文件不存在（新归档目录）
    bool tail_repaired{false};           // 尾部有残缺条目，已忽略
};

struct ArchiveOptions {
    std::string archive_dir;      // 归档根目录（不存在则创建）
    // 本次最多归档多少段。0 = 不限。存在的理由是让「归档只做了一批」这个
    // 中间态可测：回收必须被剩下的段挡住，而这条判据需要一个真实的半完成态。
    size_t max_segments{0};
    // 拷完重新读一遍目标文件、比对 CRC。默认开启：拷贝路径上的静默损坏
    // （坏盘、写缓存丢失）只有重读才能发现。代价是 2× 读。
    bool verify_after_copy{true};
};

struct ArchiveReport {
    size_t segments_archived{0};   // 本次新归档
    size_t segments_adopted{0};    // 文件已在、索引缺条目 → 补条目
    uint64_t bytes{0};             // 本次落盘字节数
    Lsn first_archived_lsn{kNullLsn};
    Lsn last_archived_lsn{kNullLsn};
    Lsn watermark{kNullLsn};       // 归档后推进到的 kBackup 水位
    size_t segments_pending{0};    // 仍未归档的段数（含当前正在写的段）
    std::vector<std::string> warnings;
};

// 把一个引擎目录里**已封闭**的段归档到 `opts.archive_dir`，并推进 kBackup 水位。
//
// 「已封闭」= 不是当前正在写的段（`segment_list()` 的最后一项）。当前段随时
// 可能被追加，读它没有意义；它封闭时自然会被下一次调用收走。
//
// 本函数不取 WAL 目录的 DirLock（引擎正持有它），也不改动引擎目录。它读的
// 都是已封闭段，这些段在封闭后不再被写入。
//
// 失败语义：任何一段校验/拷贝/索引追加失败都返回错误，**已完成的段保持已
// 归档状态**（水位已经推进到它之后），不会回滚 —— 归档是单调累积的。
Result<ArchiveReport> archive_run(WalEngine& wal, RetentionRegistry& registry,
                                 const ArchiveOptions& opts);

struct ArchiveVerifyReport {
    size_t segments{0};
    uint64_t records{0};
    uint64_t bytes{0};
    Lsn first_lsn{kNullLsn};
    Lsn last_lsn{kNullLsn};
    size_t orphan_files{0};   // 有文件、无索引条目（良性崩溃残留）
    std::vector<std::string> warnings;
};

// 只读校验归档集。判据：
//   · 索引头部 / 条目 CRC
//   · 条目声明的文件存在、大小等于 `bytes`、内容 CRC 等于 `crc32c`
//   · 段号 / LSN 单调递增、段号连续（中间缺段 = 归档缺日志，必须失败）
//   · 段头可解析、记录级 CRC、扫描出的 first/last_lsn 与条目一致
//   · 未知 codec 显式拒绝
// 孤儿文件（有文件无条目）不算失败，计入 `orphan_files` 并给出 warning。
Result<ArchiveVerifyReport> archive_verify(const std::string& archive_dir);

// 读取索引（不含段内容）。`tail_repaired` 为 true 表示尾部有残缺条目 ——
// 这是「索引追加到一半崩溃」的预期形态，安全忽略。头部 CRC 不符则失败：
// 那说明是篡改或介质损坏，不是崩溃残留。
Result<ArchiveIndex> archive_read_index(const std::string& archive_dir);

}  // namespace wal
