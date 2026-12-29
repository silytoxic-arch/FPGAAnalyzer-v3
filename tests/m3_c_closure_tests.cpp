#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

std::string readText(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void writeText(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
    out.flush();
}

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("fpga_cl_" + tag + "_" + std::to_string(ns));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
#ifndef _WIN32
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, ec)) {
            std::error_code pec;
            std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add, pec);
        }
#endif
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<std::filesystem::path> findRecoverySiblings(const std::filesystem::path& dir,
                                                        const std::string& prefix) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const auto name = e.path().filename().string();
        if (name.find(prefix) != std::string::npos) out.push_back(e.path());
    }
    return out;
}

bool hasAccountingBalance(const fpga::core::BatchWriteSummary& s) {
    return (s.verifiedRestored + s.objectRestoredContentUnverified +
            s.conflictDetected + s.rollbackFailed + s.untouched) == s.totalTargets;
}

// ============================================================================
// C-CL01: Atomic Exclusive Commit & Concurrent Object Creation Protection
// ============================================================================
void testLateBackupMutation() {
    using namespace fpga::core;
    {
        ScopedTempDir tmp("staging_swap");
        const auto file = tmp.path / "base";
        writeText(file, "OLD");
        std::filesystem::path replaced;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint point, const auto&) {
            if (point != TransactionSyncPoint::BeforeCommit) return;
            for (const auto& entry : std::filesystem::directory_iterator(tmp.path)) {
                if (!entry.path().filename().string().starts_with(".base.fpga_tmp_")) continue;
                replaced = entry.path();
                std::filesystem::rename(replaced, tmp.path / "moved");
                writeText(replaced, "EXTERNAL");
                break;
            }
        });
        std::string err;
        check(!atomicWriteFilesBatch({{"base", file, "REPORT"}}, err) &&
              readText(file) == "OLD" && !replaced.empty() && readText(replaced) == "EXTERNAL",
              "do not publish or remove a replacement staging object");
    }
    for (const std::string external : {"NEW", "OLD+append"}) {
        ScopedTempDir tmp("late_change");
        const auto file = tmp.path / "base";
        writeText(file, "OLD");
        bool fired = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint point, const auto& target) {
            if (point != TransactionSyncPoint::AfterCommitBeforeCleanup || target != file) return;
            for (const auto& entry : std::filesystem::directory_iterator(tmp.path)) {
                if (entry.path().filename().string().starts_with(".base.fpga_bak_")) {
                    writeText(entry.path(), external);
                    fired = true;
                }
            }
        });
        BatchWriteSummary summary;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"base", file, "REPORT"}}, err, &summary);
        check(fired && !ok && summary.commitPhaseCompleted && summary.cleanupConflictPreserved == 1,
              "late write must report post-commit conflict");
        check(readText(file) == "REPORT", "keep committed output");
        bool oldFound = false, externalFound = false;
        for (const auto& entry : std::filesystem::directory_iterator(tmp.path)) {
            oldFound |= readText(entry.path()) == "OLD";
            externalFound |= readText(entry.path()) == external;
        }
        check(oldFound && externalFound, "both versions reachable after handles close");
    }
}

void testCl01ConcurrentCreateOnExistingTarget() {
    ScopedTempDir tmp("cl01_existing");
    const auto target = tmp.path / "base.json";
    writeText(target, "OLD_BASELINE_DATA");

    bool injected = false;
    fpga::core::ScopedTransactionSyncHook hook(
        [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
            if (pt == fpga::core::TransactionSyncPoint::AfterBackupBeforeCommit && t == target) {
                writeText(t, "CONCURRENT");
                injected = true;
            }
        });

    std::string err;
    fpga::core::BatchWriteSummary summary;
    const bool ok = fpga::core::atomicWriteFilesBatch({{"base", target, "ANALYZER_NEW"}}, err, &summary);
    check(!ok, "CL01 existing target: concurrent create after backup must fail commit");
    check(injected, "CL01 existing target: sync hook actually fired");
    check(readText(target) == "CONCURRENT", "CL01 existing target: CONCURRENT file preserved byte-for-byte");
    check(summary.conflictDetected >= 1, "CL01 existing target: conflictDetected >= 1");
    check(summary.verifiedRestored == 0, "CL01 existing target: conflicted item must NOT be counted as verifiedRestored");
    check(hasAccountingBalance(summary), "CL01 existing target: 5-bucket summary reconciles to totalTargets");

    bool foundOldRecovery = false;
    for (const auto& p : findRecoverySiblings(tmp.path, ".fpga_")) {
        if (readText(p) == "OLD_BASELINE_DATA") foundOldRecovery = true;
    }
    check(foundOldRecovery, "CL01 existing target: original OLD_BASELINE_DATA preserved in recovery material");
    check(err.find("冲突") != std::string::npos,
          "CL01 existing target: error message explicitly reports conflict");
}

void testCl01ConcurrentCreateOnNonexistentTarget() {
    ScopedTempDir tmp("cl01_nonexist");
    const auto target = tmp.path / "fresh.json";

    bool injected = false;
    fpga::core::ScopedTransactionSyncHook hook(
        [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
            if (pt == fpga::core::TransactionSyncPoint::BeforeCommit && t == target) {
                writeText(t, "CONCURRENT_FRESH");
                injected = true;
            }
        });

    std::string err;
    fpga::core::BatchWriteSummary summary;
    const bool ok = fpga::core::atomicWriteFilesBatch({{"fresh", target, "ANALYZER_FRESH"}}, err, &summary);
    check(!ok, "CL01 nonexistent target: concurrent create before commit must fail");
    check(injected, "CL01 nonexistent target: sync hook actually fired");
    check(readText(target) == "CONCURRENT_FRESH", "CL01 nonexistent target: CONCURRENT_FRESH preserved");
    check(summary.conflictDetected == 1, "CL01 nonexistent target: conflictDetected == 1");
    check(hasAccountingBalance(summary), "CL01 nonexistent target: 5-bucket summary reconciles");
}

void testCl01MultiTargetFirstMidLastConflicts() {
    for (const std::size_t conflictIdx : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) {
        ScopedTempDir tmp("cl01_multi_" + std::to_string(conflictIdx));
        std::vector<fpga::core::StagedFileWrite> items;
        for (std::size_t i = 0; i < 4; ++i) {
            const auto p = tmp.path / ("out_" + std::to_string(i) + ".json");
            writeText(p, "ORIG_" + std::to_string(i));
            items.push_back({"out_" + std::to_string(i), p, "NEW_PAYLOAD_" + std::to_string(i)});
        }
        const auto conflictPath = items[conflictIdx].targetPath;

        fpga::core::ScopedTransactionSyncHook hook(
            [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
                if (pt == fpga::core::TransactionSyncPoint::BeforeCommit && t == conflictPath) {
                    writeText(t, "CONCURRENT_" + std::to_string(conflictIdx));
                }
            });

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch(items, err, &summary);
        check(!ok, "CL01 4-target conflict at idx=" + std::to_string(conflictIdx) + " fails");
        check(readText(conflictPath) == "CONCURRENT_" + std::to_string(conflictIdx),
              "CL01 4-target conflict at idx=" + std::to_string(conflictIdx) + " preserves CONCURRENT");
        for (std::size_t i = 0; i < 4; ++i) {
            if (i == conflictIdx) continue;
            check(readText(items[i].targetPath) == "ORIG_" + std::to_string(i),
                  "CL01 4-target idx=" + std::to_string(conflictIdx) + " restores non-conflicted target " + std::to_string(i));
        }
        check(summary.conflictDetected >= 1, "CL01 4-target records conflictDetected");
        check(summary.verifiedRestored == 3, "CL01 4-target verifies 3 restored targets");
        check(hasAccountingBalance(summary), "CL01 4-target 5-bucket summary reconciles");
    }
}

void testCl01ParentDirSwapAndValidPositive() {
    // 1. Parent directory swap before commit
    {
        ScopedTempDir tmp("cl01_parent_swap");
        const auto dirA = tmp.path / "sub";
        const auto dirMoved = tmp.path / "sub_old";
        std::filesystem::create_directories(dirA);
        const auto target = dirA / "report.json";
        writeText(target, "OLD_DIR_FILE");

        bool swapped = false;
        fpga::core::ScopedTransactionSyncHook hook(
            [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
                if (pt == fpga::core::TransactionSyncPoint::BeforeCommit && t == target) {
                    std::error_code ec;
                    std::filesystem::rename(dirA, dirMoved, ec);
                    if (!ec) {
                        std::filesystem::create_directories(dirA, ec);
                        writeText(dirA / "report.json", "NEW_DIR_CONCURRENT");
                        swapped = true;
                    }
                }
            });

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch({{"rep", target, "ANALYZER_BODY"}}, err, &summary);
        check(!ok, "CL01 parent dir swap: must reject commit");
        check(swapped, "CL01 parent dir swap: directory swap executed");
        check(readText(dirA / "report.json") == "NEW_DIR_CONCURRENT",
              "CL01 parent dir swap: new directory target untouched");
        check(summary.conflictDetected >= 1, "CL01 parent dir swap: conflict recorded");
    }

    // 2. Valid no-conflict positive (GUI single-target + batch 4-target)
    {
        ScopedTempDir tmp("cl01_positive");
        const auto single = tmp.path / "gui_export.html";
        writeText(single, "PREV");
        std::string err;
        check(fpga::core::atomicWriteFile(single, "GUI_NEW_OK", err), "CL01 positive GUI atomicWriteFile succeeds");
        check(readText(single) == "GUI_NEW_OK", "CL01 positive GUI bytes match");
        check(findRecoverySiblings(tmp.path, ".fpga_").empty(), "CL01 positive cleans up all temp/backup/snap siblings");

        std::vector<fpga::core::StagedFileWrite> batch;
        for (int i = 0; i < 4; ++i) {
            const auto p = tmp.path / ("ok_" + std::to_string(i) + ".json");
            if (i < 2) writeText(p, "OLD_" + std::to_string(i));
            batch.push_back({"ok_" + std::to_string(i), p, "FINAL_" + std::to_string(i)});
        }
        check(fpga::core::atomicWriteFilesBatch(batch, err), "CL01 positive 4-target mixed existing/new batch succeeds");
        for (int i = 0; i < 4; ++i) {
            check(readText(batch[i].targetPath) == "FINAL_" + std::to_string(i), "CL01 positive batch payload verified");
        }
        check(findRecoverySiblings(tmp.path, ".fpga_").empty(), "CL01 positive batch cleans all recovery siblings");
    }
}

// ============================================================================
// C-CL02: Rollback Ownership, Open-FD Mutation, External Swap, 0200, Accounting
// ============================================================================
void testCl02OpenFdEqualLengthMutation() {
    ScopedTempDir tmp("cl02_openfd");
    const auto t1 = tmp.path / "t1.json";
    const auto t2 = tmp.path / "t2.json";
    const auto t3 = tmp.path / "t3.json";
    const auto t4 = tmp.path / "t4.json";
    writeText(t1, "OLD");
    writeText(t2, "DATA_2");
    writeText(t3, "DATA_3");
    writeText(t4, "DATA_4");

#ifdef _WIN32
    HANDLE hFd = CreateFileW(t1.c_str(), GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(hFd != INVALID_HANDLE_VALUE, "CL02 open-FD Win32 handle opened with share-delete");
#else
    const int fd = ::open(t1.c_str(), O_RDWR);
    check(fd >= 0, "CL02 open-FD POSIX descriptor opened");
#endif

    bool mutated = false;
    fpga::core::ScopedTransactionSyncHook syncHook(
        [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
            if (pt == fpga::core::TransactionSyncPoint::AfterBackupBeforeCommit && t == t1) {
#ifdef _WIN32
                if (hFd != INVALID_HANDLE_VALUE) {
                    SetFilePointer(hFd, 0, nullptr, FILE_BEGIN);
                    DWORD written = 0;
                    const char* nw = "NEW";
                    WriteFile(hFd, nw, 3, &written, nullptr);
                    FlushFileBuffers(hFd);
                    mutated = (written == 3);
                }
#else
                if (fd >= 0) {
                    const ssize_t n = ::pwrite(fd, "NEW", 3, 0);
                    mutated = (n == 3);
                }
#endif
            }
        });
    fpga::core::ScopedAtomicWriteFault faultHook(fpga::core::AtomicWriteFault::ReplaceFailure, t4);

    std::string err;
    fpga::core::BatchWriteSummary summary;
    const bool ok = fpga::core::atomicWriteFilesBatch(
        {{"t1", t1, "ANALYZER_1"}, {"t2", t2, "ANALYZER_2"},
         {"t3", t3, "ANALYZER_3"}, {"t4", t4, "ANALYZER_4"}},
        err, &summary);

#ifdef _WIN32
    if (hFd != INVALID_HANDLE_VALUE) CloseHandle(hFd);
#else
    if (fd >= 0) ::close(fd);
#endif

    check(!ok, "CL02 open-FD equal-length mutation: batch must fail");
    check(mutated, "CL02 open-FD equal-length mutation: equal-length OLD->NEW write happened");
    check(summary.conflictDetected >= 1, "CL02 open-FD: detects backup content mutation as conflict (never silent verifiedRestored!)");
    check(summary.verifiedRestored <= 3, "CL02 open-FD: mutated t1 NOT counted in verifiedRestored");
    check(hasAccountingBalance(summary), "CL02 open-FD: 5-bucket summary reconciles to 4");
    check(readText(t2) == "DATA_2" && readText(t3) == "DATA_3" && readText(t4) == "DATA_4",
          "CL02 open-FD: unmutated targets t2..t4 cleanly restored");

    // Verify BOTH user's NEW data AND original OLD snapshot are preserved (zero data loss!).
    bool sawNew = (readText(t1) == "NEW");
    bool sawOld = false;
    for (const auto& p : findRecoverySiblings(tmp.path, ".fpga_")) {
        const auto c = readText(p);
        if (c == "NEW") sawNew = true;
        if (c == "OLD") sawOld = true;
    }
    check(sawNew, "CL02 open-FD: user's NEW write is preserved (not erased)");
    check(sawOld, "CL02 open-FD: original OLD snapshot is preserved for recovery");
}

void testCl02ExternalSwapOfCommittedAndNewTargets() {
    // 1. Committed t1 externally replaced before t2 fails -> rollback must NOT overwrite external object
    {
        ScopedTempDir tmp("cl02_swap_committed");
        const auto t1 = tmp.path / "t1.json";
        const auto t2 = tmp.path / "t2.json";
        writeText(t1, "ORIG_1");
        writeText(t2, "ORIG_2");

        fpga::core::ScopedTransactionSyncHook syncHook(
            [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
                if (pt == fpga::core::TransactionSyncPoint::AfterCommitBeforeNext && t == t1) {
                    const auto ext = tmp.path / "ext_tmp";
                    writeText(ext, "EXTERNAL_REPLACED");
                    std::error_code ec;
                    std::filesystem::remove(t1, ec);
                    std::filesystem::rename(ext, t1, ec);
                }
            });
        fpga::core::ScopedAtomicWriteFault faultHook(fpga::core::AtomicWriteFault::ReplaceFailure, t2);

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch({{"t1", t1, "NEW_1"}, {"t2", t2, "NEW_2"}}, err, &summary);
        check(!ok, "CL02 external swap: fails cleanly");
        check(readText(t1) == "EXTERNAL_REPLACED", "CL02 external swap: externally replaced t1 NOT overwritten by rollback");
        check(readText(t2) == "ORIG_2", "CL02 external swap: t2 restored");
        check(summary.conflictDetected == 1, "CL02 external swap: conflictDetected == 1");
        check(summary.verifiedRestored == 1, "CL02 external swap: verifiedRestored == 1");
        check(hasAccountingBalance(summary), "CL02 external swap: 5-bucket summary reconciles");
    }

    // 2. Nonexistent t1 committed, then externally replaced before rollback -> NOT deleted!
    {
        ScopedTempDir tmp("cl02_new_replaced");
        const auto t1 = tmp.path / "new1.json";
        const auto t2 = tmp.path / "new2.json";

        fpga::core::ScopedTransactionSyncHook syncHook(
            [&](fpga::core::TransactionSyncPoint pt, const std::filesystem::path& t) {
                if (pt == fpga::core::TransactionSyncPoint::AfterCommitBeforeNext && t == t1) {
                    const auto ext = tmp.path / "ext2";
                    writeText(ext, "USER_CREATED_LATER");
                    std::error_code ec;
                    std::filesystem::remove(t1, ec);
                    std::filesystem::rename(ext, t1, ec);
                }
            });
        fpga::core::ScopedAtomicWriteFault faultHook(fpga::core::AtomicWriteFault::ReplaceFailure, t2);

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch({{"t1", t1, "GEN_1"}, {"t2", t2, "GEN_2"}}, err, &summary);
        check(!ok, "CL02 nonexistent external swap: fails");
        check(std::filesystem::exists(t1) && readText(t1) == "USER_CREATED_LATER",
              "CL02 nonexistent external swap: external file NOT deleted during rollback");
        check(summary.conflictDetected == 1, "CL02 nonexistent external swap: conflictDetected == 1");
        check(hasAccountingBalance(summary), "CL02 nonexistent external swap: 5-bucket summary reconciles");
    }
}

void testCl02FourTargetFailAtMidAndLastEmptyAndRollbackFail() {
    // 4-target failure at idx=1 (2nd) and idx=3 (4th), with genuine empty file + non-empty files
    for (const std::size_t failIdx : {std::size_t{1}, std::size_t{3}}) {
        ScopedTempDir tmp("cl02_4tgt_" + std::to_string(failIdx));
        const auto t0 = tmp.path / "empty.json";
        const auto t1 = tmp.path / "b.json";
        const auto t2 = tmp.path / "c.json";
        const auto t3 = tmp.path / "d.json";
        writeText(t0, ""); // Genuine empty file!
        writeText(t1, "CONTENT_B");
        writeText(t2, "CONTENT_C");
        writeText(t3, "CONTENT_D");

        fpga::core::ScopedAtomicWriteFault faultHook(
            fpga::core::AtomicWriteFault::ReplaceFailure,
            failIdx == 1 ? t1 : t3);

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch(
            {{"t0", t0, "N0"}, {"t1", t1, "N1"}, {"t2", t2, "N2"}, {"t3", t3, "N3"}}, err, &summary);
        check(!ok, "CL02 4-target fail@" + std::to_string(failIdx) + ": fails");
        check(std::filesystem::exists(t0) && readText(t0).empty(),
              "CL02 4-target fail@" + std::to_string(failIdx) + ": genuine empty file restored empty");
        check(readText(t1) == "CONTENT_B" && readText(t2) == "CONTENT_C" && readText(t3) == "CONTENT_D",
              "CL02 4-target fail@" + std::to_string(failIdx) + ": all non-empty targets restored");
        check(summary.verifiedRestored == 4, "CL02 4-target: all 4 verifiedRestored");
        check(summary.rollbackFailed == 0 && summary.conflictDetected == 0, "CL02 4-target: zero conflict/fail");
        check(hasAccountingBalance(summary), "CL02 4-target: 5-bucket reconciles");
    }

    // Rollback failure itself: sole recovery material MUST remain preserved and accessible!
    {
        ScopedTempDir tmp("cl02_rb_fail");
        const auto t0 = tmp.path / "a.json";
        const auto t1 = tmp.path / "b.json";
        writeText(t0, "PRECIOUS_A");
        writeText(t1, "PRECIOUS_B");

        fpga::core::ScopedAtomicWriteFault commitFault(fpga::core::AtomicWriteFault::ReplaceFailure, t1);
        fpga::core::ScopedRollbackFailureFault rbFault(t0);

        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch({{"a", t0, "NEW_A"}, {"b", t1, "NEW_B"}}, err, &summary);
        check(!ok, "CL02 rollback-fail: batch fails");
        check(summary.rollbackFailed >= 1, "CL02 rollback-fail: rollbackFailed >= 1");
        check(hasAccountingBalance(summary), "CL02 rollback-fail: 5-bucket reconciles");
        bool hasPreciousRecovery = false;
        for (const auto& p : findRecoverySiblings(tmp.path, ".fpga_")) {
            if (readText(p) == "PRECIOUS_A") hasPreciousRecovery = true;
        }
        check(hasPreciousRecovery, "CL02 rollback-fail: PRECIOUS_A recovery material preserved");
    }

    // Unreadable 0200 target on POSIX: object-only restore MUST NOT be miscounted as verifiedRestored!
#ifndef _WIN32
    if (::geteuid() != 0) {
        ScopedTempDir tmp("cl02_0200");
        const auto t0 = tmp.path / "writeonly.json";
        const auto t1 = tmp.path / "second.json";
        writeText(t0, "SECRET_0200");
        writeText(t1, "NORMAL_1");
        check(::chmod(t0.c_str(), 0200) == 0, "CL02 0200: chmod 0200 succeeded");

        fpga::core::ScopedAtomicWriteFault faultHook(fpga::core::AtomicWriteFault::ReplaceFailure, t1);
        std::string err;
        fpga::core::BatchWriteSummary summary;
        const bool ok = fpga::core::atomicWriteFilesBatch({{"t0", t0, "NEW_0"}, {"t1", t1, "NEW_1"}}, err, &summary);
        check(!ok, "CL02 0200: fails cleanly");
        check(summary.objectRestoredContentUnverified == 1,
              "CL02 0200: unreadable target classified as objectRestoredContentUnverified (not verifiedRestored)");
        check(summary.verifiedRestored == 1, "CL02 0200: only readable target t1 counted as verifiedRestored");
        check(hasAccountingBalance(summary), "CL02 0200: 5-bucket summary reconciles");
        ::chmod(t0.c_str(), 0600);
        check(readText(t0) == "SECRET_0200", "CL02 0200: original content still intact after chmod back");
    }
#endif
}

// ============================================================================
// C-CL04: A-7-1 Cross-Thread Determinism & R-7-2 Netlist Loop Determinism
// ============================================================================
void testCl04Determinism() {
    // 1. A-7-1 cross-thread consistency across 4+ files (forces parallel path when default threads >= 2)
    std::vector<fpga::core::SourceFile> sources;
    for (int i = 0; i < 4; ++i) {
        sources.emplace_back(
            "m" + std::to_string(i) + ".v",
            fpga::core::HdlLanguage::Verilog,
            "module m" + std::to_string(i) + "(input a, input b, output reg y, output reg z);\n"
            "  always @* begin\n"
            "    if (a) begin\n"
            "      y = b;\n"
            "      z = b;\n"
            "    end else begin\n"
            "      z = 1'b0;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
    }
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";

    auto runWithThreads = [&](const char* thr) {
#ifdef _WIN32
        _putenv_s("FPGA_ANALYZER_THREADS", thr);
#else
        ::setenv("FPGA_ANALYZER_THREADS", thr, 1);
#endif
        return fpga::analysis::Analyzer(opts).analyzeSources(sources);
    };

    const auto r1 = runWithThreads("1");
    const auto r4 = runWithThreads("4");
#ifdef _WIN32
    _putenv_s("FPGA_ANALYZER_THREADS", "");
#else
    ::unsetenv("FPGA_ANALYZER_THREADS");
#endif
    auto countA71 = [](const fpga::analysis::AnalysisResult& r) {
        std::size_t n = 0;
        for (const auto& v : r.violations) if (v.ruleId == "GJB10157.7.2.3") ++n;
        return n;
    };
    check(countA71(r1) == 4, "CL04 A-7-1 single-thread detects all 4 mixed latch/comb files");
    check(countA71(r4) == countA71(r1), "CL04 A-7-1 multi-thread matches single-thread exactly (zero lost facts)");

    // 2. R-7-2 netlist Tarjan SCC determinism: single-cycle, multi-cycle, acyclic, reordered
    const std::string multiOrder1 = R"({
        "modules": {
            "top": {
                "attributes": { "src": "multi.v:1.1-30.10" },
                "netnames": {
                    "z_sig": { "bits": [2] }, "a_sig": { "bits": [3] },
                    "m_sig": { "bits": [4] }, "b_sig": { "bits": [5] }
                },
                "cells": {
                    "$not$1": { "type": "$not", "attributes": { "src": "multi.v:10.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [2], "Y": [3] } },
                    "$not$2": { "type": "$not", "attributes": { "src": "multi.v:11.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [3], "Y": [2] } },
                    "$not$3": { "type": "$not", "attributes": { "src": "multi.v:20.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [4], "Y": [5] } },
                    "$not$4": { "type": "$not", "attributes": { "src": "multi.v:21.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [5], "Y": [4] } }
                }
            }
        }
    })";
    const std::string multiOrder2 = R"({
        "modules": {
            "top": {
                "attributes": { "src": "multi.v:1.1-30.10" },
                "netnames": {
                    "b_sig": { "bits": [90] }, "m_sig": { "bits": [80] },
                    "a_sig": { "bits": [70] }, "z_sig": { "bits": [60] }
                },
                "cells": {
                    "$not$9": { "type": "$not", "attributes": { "src": "multi.v:21.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [90], "Y": [80] } },
                    "$not$8": { "type": "$not", "attributes": { "src": "multi.v:20.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [80], "Y": [90] } },
                    "$not$7": { "type": "$not", "attributes": { "src": "multi.v:11.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [70], "Y": [60] } },
                    "$not$6": { "type": "$not", "attributes": { "src": "multi.v:10.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [60], "Y": [70] } }
                }
            }
        }
    })";
    auto runNetlist = [&](const std::string& json) {
        fpga::analysis::AnalysisResult res;
        (void)fpga::analysis::analyzeRtlilJson(json, opts, res);
        std::vector<std::string> sigs;
        for (const auto& v : res.violations) {
            if (v.ruleId == "GJB10157.7.2.2") sigs.push_back(v.signal.value_or(""));
        }
        return sigs;
    };
    const auto w1 = runNetlist(multiOrder1);
    const auto w2 = runNetlist(multiOrder2);
    check(w1 == std::vector<std::string>{"m_sig", "z_sig"}, "CL04 R-7-2 multi-cycle reports both canonical feedback-closing witnesses");
    check(w1 == w2, "CL04 R-7-2 reordered JSON & bit IDs yield identical canonical witnesses");
}

// ============================================================================
// C-CL05: All 5 Semantic Rules (Should-Report, Should-Not-Report, Near-Variant)
// ============================================================================
void testCl05SemanticRules() {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    auto analyze = [&](const std::string& code, const std::string& name = "probe.v") {
        return fpga::analysis::Analyzer(opts).analyzeSource({name, fpga::core::HdlLanguage::Verilog, code});
    };
    auto countRule = [](const fpga::analysis::AnalysisResult& r, const std::string& clause) {
        std::size_t n = 0;
        for (const auto& v : r.violations) if (v.ruleId == clause) ++n;
        return n;
    };

    {
        const std::string head = "module m(input a,b,output reg y); reg t; always @(a or b) begin ";
        const std::string tail = " end endmodule";
        check(countRule(analyze(head + "t=a; y=t & b;" + tail), "GJB10157.9.4.9") == 0,
              "blocking temporary is not an external sensitivity input");
        for (const auto* code : {"y=t; t=a;", "t<=a; y=t;", "if (a) t=b; y=t;", "t=t|a; y=t;"}) {
            check(countRule(analyze(head + code + tail), "GJB10157.9.4.9") > 0,
                  "read before definite assignment still requires sensitivity");
        }
        const std::string mod = "module m #(parameter EN=0)(input a,b,output reg y); reg t; always @* begin ";
        check(countRule(analyze(mod + "if (EN) begin t=a; y=t; end else y=b;" + tail),
                        "GJB10157.7.2.1") == 0, "parameter-local temporary has no runtime feedback");
        for (const auto* code : {"if (a) begin t=b; y=t; end else y=b;",
                                "if (EN) begin t=a; y=t; end else y=t;"}) {
            check(countRule(analyze(mod + code + tail), "GJB10157.7.2.1") > 0,
                  "runtime enable or escaping value remains visible");
        }
    }

    // 1. R-10-2 (GJB10157.9.1.2): Unpacked 2D arrays vs packed bit-select vs multi-dim slice
    {
        const auto cleanUnpacked = analyze(
            "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i);\n"
            "  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n"
            "  reg [31:0] pc_q [DEPTH-1:0];\n"
            "  always @(posedge clk) begin\n"
            "    ram_q[i] <= 64'b0;\n"
            "    pc_q[i] <= 32'b0;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(cleanUnpacked, "GJB10157.9.1.2") == 0,
              "CL05 R-10-2 should-not-report: unpacked ram_q[i] (64b) and pc_q[i] (32b)");

        const auto realMismatch = analyze(
            "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i, output reg [7:0] v);\n"
            "  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n"
            "  always @(posedge clk) begin\n"
            "    ram_q[i] <= 16'b0;\n"
            "    v[0] <= 4'b0001;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(realMismatch, "GJB10157.9.1.2") >= 2,
              "CL05 R-10-2 should-report: unpacked 64b<-16b and packed bit-select 1b<-4b");

        const auto nearVariant = analyze(
            "module fifo #(parameter WIDTH=64, parameter DEPTH=4)(input clk, input [1:0] i);\n"
            "  reg [WIDTH-1:0] ram_q [DEPTH-1:0];\n"
            "  always @(posedge clk) begin\n"
            "    ram_q[i][7:0] <= 8'hAA;\n"
            "    ram_q[i][0] <= 1'b1;\n"
            "    ram_q[i][7:0] <= 16'h00AA;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(nearVariant, "GJB10157.9.1.2") == 1,
              "CL05 R-10-2 near-variant: 2D element slice matches 8b/1b and flags 8b<-16b");
    }

    // 2. R-11-3 (GJB10157.9.2.3): Leading-comma ANSI + concat initializer + unknown width
    {
        const auto leadingCommaClean = analyze(
            "module csr_rf #(parameter SUPPORT_SUPER = 0)(\n"
            "     input clk_i\n"
            "    ,input [5:0] exception_i\n"
            "    ,output reg [31:0] val_o\n"
            ");\n"
            "  wire [7:0] medeleg_q = 8'hFF;\n"
            "  wire exc_s = SUPPORT_SUPER ? medeleg_q[{1'b0, exception_i[2:0]}] : 1'b0;\n"
            "  always @* begin\n"
            "    case (exception_i)\n"
            "      6'h10, 6'h11: val_o = {31'b0, exc_s};\n"
            "      default: val_o = 32'b0;\n"
            "    endcase\n"
            "  end\n"
            "endmodule\n");
        check(countRule(leadingCommaClean, "GJB10157.9.2.3") == 0,
              "CL05 R-11-3 should-not-report: leading-comma ANSI + concat initializer keeps 6-bit exception_i");

        const auto realBadWidth = analyze(
            "module csr_rf #(parameter W = 6)(\n"
            "     input clk_i\n"
            "    ,input [W-1:0] exception_i\n"
            "    ,output reg q\n"
            ");\n"
            "  always @* case (exception_i) 4'h1: q = 1'b1; default: q = 1'b0; endcase\n"
            "endmodule\n");
        check(countRule(realBadWidth, "GJB10157.9.2.3") == 1,
              "CL05 R-11-3 should-report: parameterized 6-bit selector vs 4-bit case item");

        const auto unknownSelector = analyze(
            "module m(output reg q);\n"
            "  always @* case (unknown_fn()) 6'h10: q = 1'b1; default: q = 1'b0; endcase\n"
            "endmodule\n");
        check(countRule(unknownSelector, "GJB10157.9.2.3") == 0,
              "CL05 R-11-3 near-variant: unknown selector width is not emitted as proven error");
    }

    // 3. R-9-2 (GJB10157.8.2): Operator precedence `<` > `&`
    {
        const auto precClean = analyze(
            "module m(input clk, input vld, input [23:0] cnt, input [31:0] ppn, input [31:0] flg, output reg [23:0] q, output wire [31:0] pte);\n"
            "  assign pte = (ppn << 12) | flg;\n"
            "  always @(posedge clk) begin\n"
            "    if (!vld & cnt < 24'd100) q <= cnt;\n"
            "    if ((cnt < 24'd100) & vld) q <= cnt;\n"
            "    if (cnt < 24'd100 & vld) q <= cnt;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(precClean, "GJB10157.8.2") == 0,
              "CL05 R-9-2 should-not-report: !vld & cnt < 100 and (a < b) & c and a < b & c");

        const auto parenMismatch = analyze(
            "module m(input clk, input [23:0] a, input [7:0] b, input [23:0] c, output reg q);\n"
            "  always @(posedge clk) if (a < (b & c)) q <= 1'b1;\n"
            "endmodule\n");
        check(countRule(parenMismatch, "GJB10157.8.2") == 1,
              "CL05 R-9-2 should-report: a < (b & c) with 8-bit b and 24-bit c");

        const auto nearVariant = analyze(
            "module m(input clk, input [23:0] a, input [7:0] wide_c, output reg q);\n"
            "  always @(posedge clk) if ((a < 24'd10) & wide_c) q <= 1'b1;\n"
            "endmodule\n");
        check(countRule(nearVariant, "GJB10157.8.2") == 1,
              "CL05 R-9-2 near-variant: 1-bit relational result & 8-bit vector reports mismatch");
    }

    // 4. R-7-2 (GJB10157.7.2.2): Hierarchical $paramod registered vs combinational vs blackbox
    {
        auto runNetlist = [&](const std::string& json) {
            fpga::analysis::AnalysisResult res;
            (void)fpga::analysis::analyzeRtlilJson(json, opts, res);
            return countRule(res, "GJB10157.7.2.2");
        };
        const std::string regFetchJson = R"({
            "modules": {
                "$paramod\\biriscv_fetch\\SUPPORT_MMU=1": {
                    "ports": {
                        "clk_i": { "direction": "input", "bits": [2] },
                        "next_pc_i": { "direction": "input", "bits": [3] },
                        "pc_o": { "direction": "output", "bits": [4] }
                    },
                    "cells": {
                        "$adff$1": { "type": "$adff", "port_directions": { "CLK": "input", "D": "input", "Q": "output" }, "connections": { "CLK": [2], "D": [3], "Q": [4] } }
                    }
                },
                "biriscv_frontend": {
                    "netnames": { "pc_w": { "bits": [10] }, "next_pc_w": { "bits": [11] } },
                    "cells": {
                        "u_fetch": { "type": "$paramod\\biriscv_fetch\\SUPPORT_MMU=1", "port_directions": { "clk_i": "input", "next_pc_i": "input", "pc_o": "output" }, "connections": { "clk_i": [9], "next_pc_i": [11], "pc_o": [10] } },
                        "$not$npc": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        })";
        check(runNetlist(regFetchJson) == 0,
              "CL05 R-7-2 should-not-report: registered $paramod\\biriscv_fetch breaks feedback");

        const std::string combSubJson = R"({
            "modules": {
                "$paramod\\comb_pass\\W=1": {
                    "ports": { "a": { "direction": "input", "bits": [2] }, "y": { "direction": "output", "bits": [3] } },
                    "cells": { "$not$1": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [2], "Y": [3] } } }
                },
                "top": {
                    "netnames": { "sig_x": { "bits": [10] }, "sig_y": { "bits": [11] } },
                    "cells": {
                        "u_comb": { "type": "$paramod\\comb_pass\\W=1", "port_directions": { "a": "input", "y": "output" }, "connections": { "a": [11], "y": [10] } },
                        "$not$fb": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        })";
        check(runNetlist(combSubJson) == 1,
              "CL05 R-7-2 should-report: pure combinational $paramod cross-submodule loop detected");

        const std::string blackboxJson = R"({
            "modules": {
                "vendor_ip": { "attributes": { "blackbox": 1 }, "ports": { "a": { "direction": "input", "bits": [2] }, "y": { "direction": "output", "bits": [3] } }, "cells": {} },
                "top": {
                    "netnames": { "w1": { "bits": [10] }, "w2": { "bits": [11] } },
                    "cells": {
                        "u_ip": { "type": "vendor_ip", "port_directions": { "a": "input", "y": "output" }, "connections": { "a": [11], "y": [10] } },
                        "$not$fb": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        })";
        check(runNetlist(blackboxJson) == 0,
              "CL05 R-7-2 near-variant: blackbox submodule does not fabricate false loop");
    }

    // 5. R-2-10 (GJB10157.5.2.10): Distinguish internal no-load signal vs top-level floating input
    {
        const auto internalOnly = analyze(
            "module top(input a, output q);\n"
            "  reg dead_internal;\n"
            "  always @* dead_internal = a;\n"
            "  assign q = a;\n"
            "endmodule\n");
        bool sawInternalMsg = false, sawWrongTopPortMsg = false;
        for (const auto& v : internalOnly.violations) {
            if (v.ruleId == "GJB10157.5.2.10") {
                if (v.message.find("内部信号") != std::string::npos) sawInternalMsg = true;
                if (v.message.find("顶层的输入管脚") != std::string::npos) sawWrongTopPortMsg = true;
            }
        }
        check(sawInternalMsg && !sawWrongTopPortMsg,
              "CL05 R-2-10 should-report (internal): reports internal unloaded signal, never mislabeled as top input port");

        const auto topFloatingInput = analyze(
            "module top(input used_in, input unused_in, output q);\n"
            "  assign q = used_in;\n"
            "endmodule\n");
        bool sawTopPortMsg = false;
        for (const auto& v : topFloatingInput.violations) {
            if (v.ruleId == "GJB10157.5.2.10" && v.message.find("顶层的输入管脚") != std::string::npos) {
                sawTopPortMsg = true;
            }
        }
        check(sawTopPortMsg, "CL05 R-2-10 should-report (top input): flags floating top-level input port");

        const auto loadedClean = analyze(
            "module top(input a, output q);\n"
            "  reg mid;\n"
            "  always @* mid = a;\n"
            "  assign q = mid;\n"
            "endmodule\n");
        check(countRule(loadedClean, "GJB10157.5.2.10") == 0,
              "CL05 R-2-10 should-not-report: loaded internal signal and used top input are clean");
    }
}

} // namespace

int main() {
    testLateBackupMutation();
    testCl01ConcurrentCreateOnExistingTarget();
    testCl01ConcurrentCreateOnNonexistentTarget();
    testCl01MultiTargetFirstMidLastConflicts();
    testCl01ParentDirSwapAndValidPositive();
    testCl02OpenFdEqualLengthMutation();
    testCl02ExternalSwapOfCommittedAndNewTargets();
    testCl02FourTargetFailAtMidAndLastEmptyAndRollbackFail();
    testCl04Determinism();
    testCl05SemanticRules();

    if (gFailures != 0) {
        std::cerr << "m3_c_closure_tests FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "m3_c_closure_tests PASSED (all CL01/CL02/CL04/CL05 checks green).\n";
    return 0;
}
