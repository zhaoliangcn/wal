// wal_admin.cpp —— 备份 / 校验 / 恢复 / 试恢复 的命令行入口
//
// 四个子命令各自对应 backup.h 的一个 API，**不做任何库外逻辑**：
// 参数解析 → 调库 → 打印计数。判据在 tests/backup_test.cpp 里，测的是同一
// 套 API，所以「CLI 通过、库不通过」这类分叉在这里不可能发生。
//
// 退出码：0 = 成功；1 = 操作失败（错误写在 stderr）；2 = 用法错误。
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "wal/backup.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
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
                 "  wal_admin recover --dir DIR [--pages FILE]\n"
                 "\n"
                 "  backup   从已关闭的 WAL 目录创建备份集（源被占用会拒绝）\n"
                 "  verify   校验备份集：meta / 段 CRC / 记录 CRC / 页槽 CRC\n"
                 "  restore  先校验再把备份集还原成可直接 open() 的目录\n"
                 "  recover  在还原后的目录上跑一次完整恢复（试恢复，证明可用）\n");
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

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "backup") return cmd_backup(argc, argv);
    if (cmd == "verify") return cmd_verify(argc, argv);
    if (cmd == "restore") return cmd_restore(argc, argv);
    if (cmd == "recover") return cmd_recover(argc, argv);
    usage();
    return 2;
}
