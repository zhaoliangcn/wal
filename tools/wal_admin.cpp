// wal_admin.cpp —— 备份 / 归档 / 校验 / 恢复 / 试恢复 的命令行入口
//
// 每个子命令对应一个库 API，**不做任何库外逻辑**：参数解析 → 调库 → 打印
// 计数。判据在 tests/*_test.cpp 里，测的是同一套 API，所以「CLI 通过、库不
// 通过」这类分叉在这里不可能发生。
//
// 退出码：0 = 成功；1 = 操作失败（错误写在 stderr）；2 = 用法错误。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "wal/archive.h"
#include "wal/backup.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/retention.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  wal_admin backup  --src DIR --dst SET [--pages FILE]\n"
                 "                    [--allow-no-checkpoint] [--allow-no-pages]\n"
                 "  wal_admin verify  --set SET\n"
                 "  wal_admin restore --set SET --dst DIR [--overwrite]\n"
                 "                    [--to-lsn N]\n"
                 "  wal_admin recover --dir DIR [--pages FILE]\n"
                 "  wal_admin incremental --wal DIR --base SET --to INC\n"
                 "  wal_admin restore-incremental --set INC --base SET --dst DIR\n"
                 "                    [--overwrite]\n"
                 "  wal_admin archive --wal DIR --to ARCH [--max N] [--no-readback]\n"
                 "  wal_admin archive-verify --set ARCH\n"
                 "\n"
                 "  backup   从已关闭的 WAL 目录创建备份集（源被占用会拒绝）\n"
                 "  verify   校验备份集：meta / 段 CRC / 记录 CRC / 页槽 CRC\n"
                 "  restore  先校验再把备份集还原成可直接 open() 的目录\n"
                 "           --to-lsn N      只保留 lsn < N 的记录（PITR；要求\n"
                 "                           N 晚于备份集的检查点，见 design 9.5）\n"
                 "  recover  在还原后的目录上跑一次完整恢复（试恢复，证明可用）\n"
                 "  incremental     以 SET 为基线做增量：只拷基线末段及其后的 WAL\n"
                 "                  （不含页，页由基线提供、redo 补齐）\n"
                 "  restore-incremental  先把 SET 当基线落到 DIR，再把增量段覆盖进去\n"
                 "                  （不跑 recover；用 recover 子命令试恢复）\n"
                 "  archive  把已封闭的段归档到 ARCH，并报告 kBackup 水位\n"
                 "           （ARCH 目录会加独占锁，不能并发两次归档）\n"
                 "  archive-verify 校验归档集：索引 CRC / 段 CRC / LSN 与段号连续性\n"
                 "\n"
                 "  注意：在线备份没有 CLI 入口 —— backup_create_online() 需要已\n"
                 "  打开的引擎句柄，外部进程给不出。本工具的 backup 是离线备份。\n"
                 "\n"
                 "  注意：CLI 的 archive 是**离线**归档。水位只存在于进程内的\n"
                 "  RetentionRegistry 中，命令退出即消失；在线持续归档需要在持有\n"
                 "  同一 registry 的进程里调用 archive_run()。\n");
}

const char* arg_value(int argc, char** argv, const char* key) {
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], key) == 0) return argv[i + 1];
    }
    return nullptr;
}

bool has_flag(int argc, char** argv, const char* key) {
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], key) == 0) return true;
    }
    return false;
}

int cmd_backup(int argc, char** argv) {
    const char* src = arg_value(argc, argv, "--src");
    const char* dst = arg_value(argc, argv, "--dst");
    if (!src || !dst) {
        usage();
        return 2;
    }
    BackupOptions opts;
    opts.source_dir = src;
    opts.dest_dir = dst;
    if (const char* pages = arg_value(argc, argv, "--pages")) opts.page_file = pages;
    opts.allow_no_checkpoint = has_flag(argc, argv, "--allow-no-checkpoint");
    opts.allow_without_pages = has_flag(argc, argv, "--allow-no-pages");

    const Result<BackupReport> rep = backup_create(opts);
    if (!rep.ok()) {
        std::fprintf(stderr, "backup failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf(
        "backup ok: %zu segments, %llu records, %llu wal bytes, %llu page bytes\n"
        "  end_lsn=%llu checkpoint_lsn=%llu\n",
        rep.value().segments,
        static_cast<unsigned long long>(rep.value().records),
        static_cast<unsigned long long>(rep.value().wal_bytes),
        static_cast<unsigned long long>(rep.value().page_bytes),
        static_cast<unsigned long long>(rep.value().end_lsn),
        static_cast<unsigned long long>(rep.value().checkpoint_lsn));
    for (const std::string& w : rep.value().warnings) {
        std::printf("  warning: %s\n", w.c_str());
    }
    return 0;
}

int cmd_incremental(int argc, char** argv) {
    const char* wal = arg_value(argc, argv, "--wal");
    const char* base = arg_value(argc, argv, "--base");
    const char* to = arg_value(argc, argv, "--to");
    if (!wal || !base || !to) {
        usage();
        return 2;
    }
    IncrementalOptions opts;
    opts.source_dir = wal;
    opts.base_set = base;
    opts.dest_dir = to;
    const Result<BackupReport> rep = backup_create_incremental(opts);
    if (!rep.ok()) {
        std::fprintf(stderr, "incremental backup failed: %s\n",
                     rep.error().c_str());
        return 1;
    }
    std::printf(
        "incremental ok: %zu segments (%zu skipped as already in the base), "
        "%llu records, %llu wal bytes\n"
        "  end_lsn=%llu\n",
        rep.value().segments, rep.value().segments_skipped,
        static_cast<unsigned long long>(rep.value().records),
        static_cast<unsigned long long>(rep.value().wal_bytes),
        static_cast<unsigned long long>(rep.value().end_lsn));
    for (const std::string& w : rep.value().warnings) {
        std::printf("  warning: %s\n", w.c_str());
    }
    return 0;
}

int cmd_restore_incremental(int argc, char** argv) {
    const char* set = arg_value(argc, argv, "--set");
    const char* base = arg_value(argc, argv, "--base");
    const char* dst = arg_value(argc, argv, "--dst");
    if (!set || !base || !dst) {
        usage();
        return 2;
    }
    const Result<IncrementalRestoreReport> rep = backup_restore_incremental(
        set, base, dst, has_flag(argc, argv, "--overwrite"));
    if (!rep.ok()) {
        std::fprintf(stderr, "restore-incremental failed: %s\n",
                     rep.error().c_str());
        return 1;
    }
    std::printf(
        "restore-incremental ok: base_segments=%zu inc_segments=%zu "
        "overwritten=%zu\n"
        "  wal_bytes=%llu page_bytes=%llu -> %s\n",
        rep.value().base_segments, rep.value().inc_segments,
        rep.value().overwritten,
        static_cast<unsigned long long>(rep.value().wal_bytes),
        static_cast<unsigned long long>(rep.value().page_bytes),
        rep.value().dir.c_str());
    return 0;
}

int cmd_verify(int argc, char** argv) {
    const char* set = arg_value(argc, argv, "--set");
    if (!set) {
        usage();
        return 2;
    }
    const Result<VerifyReport> rep = backup_verify(set);
    if (!rep.ok()) {
        std::fprintf(stderr, "verify failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf(
        "verify ok: %zu segments, %llu records, %llu wal bytes\n"
        "  pages=%zu staging_slots=%zu repairable=%zu\n"
        "  end_lsn=%llu checkpoint_lsn=%llu\n",
        rep.value().segments,
        static_cast<unsigned long long>(rep.value().records),
        static_cast<unsigned long long>(rep.value().wal_bytes),
        rep.value().pages, rep.value().staging_slots,
        rep.value().pages_repairable,
        static_cast<unsigned long long>(rep.value().end_lsn),
        static_cast<unsigned long long>(rep.value().checkpoint_lsn));
    for (const std::string& w : rep.value().warnings) {
        std::printf("  warning: %s\n", w.c_str());
    }
    return 0;
}

int cmd_restore(int argc, char** argv) {
    const char* set = arg_value(argc, argv, "--set");
    const char* dst = arg_value(argc, argv, "--dst");
    if (!set || !dst) {
        usage();
        return 2;
    }
    if (const char* target = arg_value(argc, argv, "--to-lsn")) {
        char* endp = nullptr;
        const unsigned long long v = std::strtoull(target, &endp, 10);
        if (endp == target || *endp != '\0') {
            std::fprintf(stderr, "bad --to-lsn: %s\n", target);
            return 2;
        }
        PitrOptions po;
        po.to_lsn = static_cast<Lsn>(v);
        po.overwrite = has_flag(argc, argv, "--overwrite");
        const Result<PitrReport> rep = backup_restore_to_lsn(set, dst, po);
        if (!rep.ok()) {
            std::fprintf(stderr, "pitr restore failed: %s\n", rep.error().c_str());
            return 1;
        }
        std::printf(
            "pitr ok: target=%llu applied_until=%llu checkpoint=%llu "
            "segments=%zu (dropped %zu) -> %s\n",
            static_cast<unsigned long long>(rep.value().requested_lsn),
            static_cast<unsigned long long>(rep.value().applied_until),
            static_cast<unsigned long long>(rep.value().checkpoint_lsn),
            rep.value().segments, rep.value().segments_dropped,
            rep.value().dir.c_str());
        for (const std::string& w : rep.value().warnings) {
            std::fprintf(stderr, "warning: %s\n", w.c_str());
        }
        return 0;
    }

    const Result<RestoreReport> rep =
        backup_restore(set, dst, has_flag(argc, argv, "--overwrite"));
    if (!rep.ok()) {
        std::fprintf(stderr, "restore failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf("restore ok: %zu segments, %llu wal bytes, %llu page bytes -> %s\n",
                rep.value().segments,
                static_cast<unsigned long long>(rep.value().wal_bytes),
                static_cast<unsigned long long>(rep.value().page_bytes),
                rep.value().dir.c_str());
    return 0;
}

int cmd_recover(int argc, char** argv) {
    const char* dir = arg_value(argc, argv, "--dir");
    if (!dir) {
        usage();
        return 2;
    }
    std::string pages;
    if (const char* p = arg_value(argc, argv, "--pages")) {
        pages = p;
    } else {
        pages = std::string(dir) + "/" + backup_page_filename();
    }

    WalEngine wal(WalOptions{dir, 0});
    const Status opened = wal.open();
    if (!opened.ok()) {
        std::fprintf(stderr, "open failed: %s\n", opened.error().c_str());
        return 1;
    }
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(pages)), BufferPoolOptions{256});
    const Result<RecoveryReport> rep = recover(wal, pool);
    if (!rep.ok()) {
        std::fprintf(stderr, "recover failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf(
        "recover ok: analysis_start=%llu used_checkpoint=%d active=%zu dpt=%zu\n"
        "  redo: applied=%zu skipped=%zu\n"
        "  undo: records_undone=%zu clrs=%zu txns_aborted=%zu\n",
        static_cast<unsigned long long>(rep.value().analysis_start),
        rep.value().used_checkpoint ? 1 : 0, rep.value().active_at_start,
        rep.value().dpt_pages_at_start, rep.value().redo.applied,
        rep.value().redo.skipped, rep.value().undo.records_undone,
        rep.value().undo.clrs_written, rep.value().undo.txns_aborted);
    return 0;
}

int cmd_archive(int argc, char** argv) {
    const char* wal_dir_arg = arg_value(argc, argv, "--wal");
    const char* to = arg_value(argc, argv, "--to");
    if (!wal_dir_arg || !to) {
        usage();
        return 2;
    }
    ArchiveOptions opts;
    opts.archive_dir = to;
    if (const char* m = arg_value(argc, argv, "--max")) {
        opts.max_segments = static_cast<size_t>(std::strtoull(m, nullptr, 10));
    }
    opts.verify_after_copy = !has_flag(argc, argv, "--no-readback");

    // 归档必须通过引擎打开目录：段清单与 LSN 边界以引擎为准，文件级扫描
    // 会漏掉 manifest 已记录、但目录里被手工动过的段。
    WalEngine wal(WalOptions{wal_dir_arg, 0});
    const Status opened = wal.open();
    if (!opened.ok()) {
        std::fprintf(stderr, "open failed: %s\n", opened.error().c_str());
        return 1;
    }
    RetentionRegistry registry;   // 进程内水位：本命令退出即消失（见 usage）
    const Result<ArchiveReport> rep = archive_run(wal, registry, opts);
    if (!rep.ok()) {
        std::fprintf(stderr, "archive failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf(
        "archive ok: archived=%zu adopted=%zu bytes=%llu\n"
        "  lsn [%llu, %llu] watermark=%llu pending=%zu\n",
        rep.value().segments_archived, rep.value().segments_adopted,
        static_cast<unsigned long long>(rep.value().bytes),
        static_cast<unsigned long long>(rep.value().first_archived_lsn),
        static_cast<unsigned long long>(rep.value().last_archived_lsn),
        static_cast<unsigned long long>(rep.value().watermark),
        rep.value().segments_pending);
    for (const std::string& w : rep.value().warnings) {
        std::printf("  warning: %s\n", w.c_str());
    }
    return 0;
}

int cmd_archive_verify(int argc, char** argv) {
    const char* set = arg_value(argc, argv, "--set");
    if (!set) {
        usage();
        return 2;
    }
    const Result<ArchiveVerifyReport> rep = archive_verify(set);
    if (!rep.ok()) {
        std::fprintf(stderr, "archive-verify failed: %s\n", rep.error().c_str());
        return 1;
    }
    std::printf(
        "archive-verify ok: %zu segments, %llu records, %llu bytes\n"
        "  lsn [%llu, %llu] orphans=%zu\n",
        rep.value().segments,
        static_cast<unsigned long long>(rep.value().records),
        static_cast<unsigned long long>(rep.value().bytes),
        static_cast<unsigned long long>(rep.value().first_lsn),
        static_cast<unsigned long long>(rep.value().last_lsn),
        rep.value().orphan_files);
    for (const std::string& w : rep.value().warnings) {
        std::printf("  warning: %s\n", w.c_str());
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "backup") return cmd_backup(argc, argv);
    if (cmd == "incremental") return cmd_incremental(argc, argv);
    if (cmd == "restore-incremental") return cmd_restore_incremental(argc, argv);
    if (cmd == "verify") return cmd_verify(argc, argv);
    if (cmd == "restore") return cmd_restore(argc, argv);
    if (cmd == "recover") return cmd_recover(argc, argv);
    if (cmd == "archive") return cmd_archive(argc, argv);
    if (cmd == "archive-verify") return cmd_archive_verify(argc, argv);
    usage();
    return 2;
}
