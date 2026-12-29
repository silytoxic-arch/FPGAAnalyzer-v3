#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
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

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("fpga_m3c_p0_01_" + tag + "_" + std::to_string(ns) + "_" + std::to_string(++seq));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
#ifndef _WIN32
        for (auto it = std::filesystem::recursive_directory_iterator(
                 path, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); ++it) {
            std::error_code pec;
            std::filesystem::permissions(it->path(), std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add, pec);
        }
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, ec);
#endif
        std::filesystem::remove_all(path, ec);
    }
};

void writeText(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
    out.flush();
}

void overwriteInPlaceSameLen(const std::filesystem::path& p, const std::string& s) {
    std::fstream fs(p, std::ios::binary | std::ios::in | std::ios::out);
    fs.seekp(0);
    fs.write(s.data(), static_cast<std::streamsize>(s.size()));
    fs.flush();
}

std::string readText(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::filesystem::path> listEntries(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        out.push_back(e.path());
    }
    return out;
}

int countTxLeftovers(const std::filesystem::path& dir) {
    int n = 0;
    for (const auto& p : listEntries(dir)) {
        const auto name = p.filename().string();
        if (name.find(".fpga_tmp_") != std::string::npos ||
            name.find(".fpga_bak_") != std::string::npos ||
            name.find(".fpga_snap_") != std::string::npos ||
            name.find(".fpga_orig_") != std::string::npos ||
            name.find(".fpga_sec_") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

bool containsPath(const std::vector<std::string>& paths, const std::filesystem::path& p) {
    const auto needle = fpga::core::pathToUtf8(p);
    return std::find(paths.begin(), paths.end(), needle) != paths.end();
}

bool accountingReconciles(const fpga::core::BatchWriteSummary& s) {
    return (s.verifiedRestored + s.objectRestoredContentUnverified +
            s.conflictDetected + s.rollbackFailed + s.untouched) == s.totalTargets;
}

// 1. Clean commit (new + overwrite + nested dir) leaves ZERO leftovers and verifies committed bytes
void testCleanNewOverwriteZeroLeftovers() {
    using namespace fpga::core;
    ScopedTempDir tmp("clean_mixed");
    const auto existing = tmp.path / "existing.json";
    const auto emptyOrig = tmp.path / "empty.json";
    const auto brandNew = tmp.path / "nested" / "fresh.xml";
    const auto largeOrig = tmp.path / "large.bin";
    writeText(existing, "OLD_EXISTING_CONTENT");
    writeText(emptyOrig, "");
    const std::string largeOld(80 * 1024, 'A');
    const std::string largeNew(80 * 1024, 'B');
    writeText(largeOrig, largeOld);

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({
        {"existing", existing, "NEW_EXISTING_CONTENT"},
        {"empty", emptyOrig, "FILLED_EMPTY"},
        {"fresh", brandNew, "<hierarchy/>"},
        {"large", largeOrig, largeNew},
    }, err, &sum);

    check(ok, "clean mixed batch succeeds: " + err);
    check(sum.commitPhaseCompleted && sum.committedTargetsCount == 4 &&
              sum.committedBytesVerified == 4 && sum.stagedTamperRejected == 0 &&
              sum.corruptedSnapshotDetected == 0 && sum.cleanupVerifiedRemoved == 3 &&
              sum.cleanupConflictPreserved == 0 && sum.cleanupFailed == 0,
          "clean mixed batch summary accounting exact");
    check(readText(existing) == "NEW_EXISTING_CONTENT" &&
              readText(emptyOrig) == "FILLED_EMPTY" &&
              readText(brandNew) == "<hierarchy/>" &&
              readText(largeOrig) == largeNew,
          "clean mixed batch wrote all 4 payloads accurately");
    check(countTxLeftovers(tmp.path) == 0 && countTxLeftovers(tmp.path / "nested") == 0,
          "clean mixed batch leaves 0 tmp/bak/snap/orig/sec leftovers");
}

// 2. Last-target commit failure rolls back mixed new + existing targets cleanly with zero leftovers
void testTailFailureRollbackMixedNewAndExisting() {
    using namespace fpga::core;
    ScopedTempDir tmp("tail_fail");
    const auto f0 = tmp.path / "exist0.json";
    const auto f1 = tmp.path / "new_dir" / "new1.json";
    const auto f2 = tmp.path / "exist2.json";
    const auto f3 = tmp.path / "tail3.json";
    writeText(f0, "ORIG_0");
    writeText(f2, "ORIG_2");
    writeText(f3, "ORIG_3");

    ScopedAtomicWriteFault fault(AtomicWriteFault::ReplaceFailure, f3);
    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({
        {"f0", f0, "NEW_0"},
        {"f1", f1, "NEW_1"},
        {"f2", f2, "NEW_2"},
        {"f3", f3, "NEW_3"},
    }, err, &sum);

    check(!ok && !sum.commitPhaseCompleted, "tail failure aborts batch");
    check(sum.verifiedRestored == 4 && accountingReconciles(sum),
          "tail failure verifies all 4 restored targets");
    check(readText(f0) == "ORIG_0" && !std::filesystem::exists(f1) &&
              !std::filesystem::exists(tmp.path / "new_dir") &&
              readText(f2) == "ORIG_2" && readText(f3) == "ORIG_3",
          "tail failure restores existing targets and deletes newly created file & empty dir");
    check(countTxLeftovers(tmp.path) == 0, "tail failure rollback leaves 0 leftovers");
}

// 3. C-F01: Equal-length in-place tampering of staged temp before commit (first target & last target)
void testCf01EqualLengthStagedTamperRejected() {
    using namespace fpga::core;
    for (const std::size_t tamperIdx : {std::size_t{0}, std::size_t{2}}) {
        ScopedTempDir tmp("cf01_eqlen_" + std::to_string(tamperIdx));
        const auto f0 = tmp.path / "a.json";
        const auto f1 = tmp.path / "new_b.json";
        const auto f2 = tmp.path / "c.json";
        writeText(f0, "ORIG_A");
        writeText(f2, "ORIG_C");

        const auto targetToTamper = (tamperIdx == 0) ? f0 : f2;
        const std::string prefix = (tamperIdx == 0) ? ".a.json.fpga_tmp_" : ".c.json.fpga_tmp_";
        const std::string tamperedPayload = (tamperIdx == 0) ? "TAMPER0" : "TAMPER2";
        bool tampered = false;
        std::filesystem::path tamperedPath;

        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::BeforeCommit || target != targetToTamper) return;
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(prefix)) {
                    overwriteInPlaceSameLen(e, tamperedPayload);
                    tamperedPath = e;
                    tampered = true;
                    break;
                }
            }
        });

        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({
            {"a", f0, "REPORT0"},
            {"b", f1, "REPORT1"},
            {"c", f2, "REPORT2"},
        }, err, &sum);

        check(tampered && !ok, "C-F01 idx=" + std::to_string(tamperIdx) + " equal-length tamper rejects commit");
        check(!sum.commitPhaseCompleted && sum.stagedTamperRejected == 1,
              "C-F01 idx=" + std::to_string(tamperIdx) + " records stagedTamperRejected=1 and commitPhaseCompleted=false");
        check(readText(f0) == "ORIG_A" && !std::filesystem::exists(f1) && readText(f2) == "ORIG_C",
              "C-F01 idx=" + std::to_string(tamperIdx) + " never publishes tampered bytes and restores all targets");
        const bool expectedBuckets = (tamperIdx == 0)
            ? (sum.verifiedRestored == 2 && sum.untouched == 1)
            : (sum.verifiedRestored == 3 && sum.untouched == 0);
        check(expectedBuckets && accountingReconciles(sum),
              "C-F01 idx=" + std::to_string(tamperIdx) + " accurately accounts restored vs untouched targets");
        check(!tamperedPath.empty() && std::filesystem::exists(tamperedPath) &&
                  readText(tamperedPath) == tamperedPayload,
              "C-F01 idx=" + std::to_string(tamperIdx) + " does not blindly delete externally tampered staging file");
    }
}

// 4. C-F02a: Corrupted visible snapshot alone before commit -> pre-commit safe refusal + target restored
void testCf02PreCommitCorruptedSnapshotSafeRefusal() {
    using namespace fpga::core;
    ScopedTempDir tmp("cf02_pre_snap_corrupt");
    const auto f0 = tmp.path / "a.json";
    const auto f1 = tmp.path / "b.json";
    writeText(f0, "ORIG_A");
    writeText(f1, "ORIG_B");

    bool corrupted = false;
    std::filesystem::path badSnap;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt != TransactionSyncPoint::BeforeCommit || target != f0) return;
        for (const auto& e : listEntries(tmp.path)) {
            if (e.filename().string().starts_with(".a.json.fpga_snap_")) {
                writeText(e, "BAD_SN");
                badSnap = e;
                corrupted = true;
                break;
            }
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "NEW_A"}, {"b", f1, "NEW_B"}}, err, &sum);

    check(corrupted && !ok && !sum.commitPhaseCompleted && sum.committedBytesVerified == 0,
          "C-F02a pre-commit corrupted snapshot safely refuses commit before overwriting any target");
    check(readText(f0) == "ORIG_A" && readText(f1) == "ORIG_B",
          "C-F02a restores both targets cleanly to verified originals");
    check(sum.corruptedSnapshotDetected >= 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
              !containsPath(sum.verifiedOriginalPaths, badSnap),
          "C-F02a flags bad snapshot in corruptedSnapshotPaths and NEVER in verifiedOriginalPaths");
}

// 5. C-F02b: Corrupted visible snapshot + concurrent new write to old target (rollback path)
void testCf02CorruptedSnapshotAndConcurrentWriteRollback() {
    using namespace fpga::core;
    for (const bool deleteSnapInstead : {false, true}) {
        ScopedTempDir tmp(deleteSnapInstead ? "cf02_rb_delsnap" : "cf02_rb_corrupt");
        const auto f0 = tmp.path / "a.json";
        const auto f1 = tmp.path / "b.json";
        writeText(f0, "ORIG_DATA");
        writeText(f1, "ORIG_B");

        bool injected = false;
        std::filesystem::path badSnap;
        ScopedAtomicWriteFault fault(AtomicWriteFault::ReplaceFailure, f1);
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterBackupBeforeCommit || target != f0) return;
            for (const auto& e : listEntries(tmp.path)) {
                const auto name = e.filename().string();
                if (name.starts_with(".a.json.fpga_bak_")) {
                    writeText(e, "CONC_NEW!");
                } else if (name.starts_with(".a.json.fpga_snap_")) {
                    badSnap = e;
                    if (deleteSnapInstead) {
                        std::error_code ec;
                        std::filesystem::remove(e, ec);
                    } else {
                        writeText(e, "CORRUPT!!");
                    }
                    injected = true;
                }
            }
        });

        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT_A"}, {"b", f1, "REPORT_B"}}, err, &sum);

        check(injected && !ok && !sum.commitPhaseCompleted,
              "C-F02b rollback path rejects commit");
        check(readText(f0) == "CONC_NEW!" && readText(f1) == "ORIG_B",
              "C-F02b protects concurrent new write CONC_NEW! at f0 and restores untouched f1");
        check(sum.conflictDetected == 1 && sum.verifiedRestored == 1 && accountingReconciles(sum),
              "C-F02b distinguishes conflicted f0 from verifiedRestored f1");
        check(sum.concurrentNewContentPreserved >= 1 && containsPath(sum.preservedConcurrentPaths, f0),
              "C-F02b records preserved concurrent new content path");
        check(sum.corruptedSnapshotDetected >= 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
                  !containsPath(sum.verifiedOriginalPaths, badSnap),
              "C-F02b NEVER labels corrupted/deleted snapshot as verified original");
        check(sum.verifiedOriginalPreserved == 1 && sum.verifiedOriginalPaths.size() == 1,
              "C-F02b reconstructs and read-back-verifies trusted original from redundant store");
        const auto verifiedOrigPath = pathFromUtf8(sum.verifiedOriginalPaths.front());
        check(std::filesystem::exists(verifiedOrigPath) && readText(verifiedOrigPath) == "ORIG_DATA",
              "C-F02b verified original on disk holds exact ORIG_DATA bytes");
        for (const auto& m : sum.preservedRecoveryMaterials) {
            if (m.find(pathToUtf8(badSnap)) != std::string::npos) {
                check(m.find("受损/不可信快照") != std::string::npos &&
                          m.find("保留原始快照") == std::string::npos,
                      "C-F02b diagnostic explicitly marks corrupted snapshot as untrusted, never original");
            }
        }
    }
}

// 6. C-F02c: Corrupted visible snapshot + concurrent new write to old target (post-commit cleanup path + >64KiB APFS path)
void testCf02CorruptedSnapshotAndConcurrentWritePostCommit() {
    using namespace fpga::core;
    for (const bool largeFile : {false, true}) {
        ScopedTempDir tmp(largeFile ? "cf02_post_large" : "cf02_post_small");
        const auto f0 = tmp.path / "data.bin";
        const std::string origData = largeFile ? std::string(80 * 1024, 'O') : std::string("ORIG_DATA");
        const std::string concNew  = largeFile ? std::string(80 * 1024, 'N') : std::string("CONC_NEW!");
        const std::string badBytes = largeFile ? std::string(80 * 1024, 'X') : std::string("CORRUPT!!");
        const std::string commitPayload = largeFile ? std::string(80 * 1024, 'C') : std::string("COMMITTED");
        writeText(f0, origData);

        bool injected = false;
        std::filesystem::path bakPath, badSnap;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterCommitBeforeCleanup || target != f0) return;
            for (const auto& e : listEntries(tmp.path)) {
                const auto name = e.filename().string();
                if (name.starts_with(".data.bin.fpga_bak_")) {
                    bakPath = e;
                    writeText(e, concNew);
                } else if (name.starts_with(".data.bin.fpga_snap_")) {
                    badSnap = e;
                    writeText(e, badBytes);
                    injected = true;
                }
            }
        });

        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"data", f0, commitPayload}}, err, &sum);

        check(injected && !ok, "C-F02c post-commit reports cleanup conflict failure");
        check(sum.commitPhaseCompleted && sum.committedTargetsCount == 1 && sum.committedBytesVerified == 1,
              "C-F02c distinguishes completed verified commit from cleanup/recovery failure");
        check(readText(f0) == commitPayload, "C-F02c keeps committed payload intact (no rollback)");
        check(!bakPath.empty() && readText(bakPath) == concNew &&
                  containsPath(sum.preservedConcurrentPaths, bakPath),
              "C-F02c protects concurrent new write in backup file");
        check(sum.corruptedSnapshotDetected == 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
                  !containsPath(sum.verifiedOriginalPaths, badSnap),
              "C-F02c NEVER mislabels corrupted snapshot as original");
        check(sum.verifiedOriginalPreserved == 1 && sum.verifiedOriginalPaths.size() == 1,
              "C-F02c materializes and verifies trusted original on disk");
        const auto verifiedOrig = pathFromUtf8(sum.verifiedOriginalPaths.front());
        check(readText(verifiedOrig) == origData,
              "C-F02c verified original file matches exact original bytes (including >64KiB APFS path)");
    }
}

// 7. Post-commit cleanup when backup is untouched OLD but visible snapshot was corrupted
void testCf02PostCommitSnapshotOnlyCorrupted() {
    using namespace fpga::core;
    ScopedTempDir tmp("cf02_post_snap_only");
    const auto f0 = tmp.path / "a.json";
    writeText(f0, "ORIG_A");

    bool injected = false;
    std::filesystem::path badSnap;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt != TransactionSyncPoint::AfterCommitBeforeCleanup || target != f0) return;
        for (const auto& e : listEntries(tmp.path)) {
            if (e.filename().string().starts_with(".a.json.fpga_snap_")) {
                badSnap = e;
                writeText(e, "TAMPER");
                injected = true;
                break;
            }
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "COMMITTED_A"}}, err, &sum);

    check(injected && !ok && sum.commitPhaseCompleted && sum.committedBytesVerified == 1,
          "C-F02 post-commit corrupted snapshot reports cleanup conflict while commit succeeded");
    check(readText(f0) == "COMMITTED_A", "committed target stays intact");
    check(sum.corruptedSnapshotDetected == 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
              std::filesystem::exists(badSnap) && readText(badSnap) == "TAMPER",
          "corrupted snapshot is flagged and not blindly unlinked");
}

// 8. Concurrent write to target during rollback (BeforeRollbackItem) preserves concurrent write + verified original
void testCf02ConcurrentWriteDuringRollbackWithCorruptedSnapshot() {
    using namespace fpga::core;
    ScopedTempDir tmp("cf02_rb_mid_conc");
    const auto f0 = tmp.path / "a.json";
    const auto f1 = tmp.path / "b.json";
    writeText(f0, "ORIG_A");
    writeText(f1, "ORIG_B");

    bool injected = false;
    std::filesystem::path badSnap;
    ScopedAtomicWriteFault fault(AtomicWriteFault::ReplaceFailure, f1);
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt != TransactionSyncPoint::BeforeRollbackItem || target != f0) return;
        // Target f0 was already committed with REPORT_A; now an external writer overwrites f0
        // with EXT_WIN AND corrupts visible snapshot!
        writeText(f0, "EXT_WIN");
        for (const auto& e : listEntries(tmp.path)) {
            if (e.filename().string().starts_with(".a.json.fpga_snap_")) {
                badSnap = e;
                writeText(e, "BAD_SN");
                injected = true;
            }
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT_A"}, {"b", f1, "REPORT_B"}}, err, &sum);

    check(injected && !ok && !sum.commitPhaseCompleted, "mid-rollback concurrent write fails cleanly");
    check(readText(f0) == "EXT_WIN" && readText(f1) == "ORIG_B",
          "mid-rollback concurrent write EXT_WIN at f0 is preserved and f1 restored");
    check(sum.conflictDetected == 1 && sum.verifiedRestored == 1 && accountingReconciles(sum),
          "mid-rollback accounting separates conflict vs verifiedRestored");
    check(sum.corruptedSnapshotDetected == 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
              !containsPath(sum.verifiedOriginalPaths, badSnap),
          "mid-rollback flags corrupted snapshot accurately");
    check(sum.verifiedOriginalPreserved == 1 && !sum.verifiedOriginalPaths.empty() &&
              readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == "ORIG_A",
          "mid-rollback verifies backupPath holds ORIG_A as trusted original");
}

// ============================================================================
// M3C-P0-01-R2: Post-Rename Late Writes via Already-Opened Staged FDs
// ============================================================================
#ifndef _WIN32
void testR2LateWriteOpenStagedFdAfterCommitBeforeNext() {
    using namespace fpga::core;
    ScopedTempDir tmp("r2_late_after_next");
    const auto f0 = tmp.path / "a.json";
    const auto f1 = tmp.path / "b.json";
    writeText(f0, "ORIG_A");
    writeText(f1, "ORIG_B");

    int stagedFd = -1;
    bool lateWrote = false;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt == TransactionSyncPoint::BeforeCommit && target == f0) {
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(".a.json.fpga_tmp_")) {
                    stagedFd = ::open(e.c_str(), O_RDWR);
                    break;
                }
            }
        } else if (pt == TransactionSyncPoint::AfterCommitBeforeNext && target == f0 && stagedFd >= 0) {
            lateWrote = (::pwrite(stagedFd, "LATE_A0", 7, 0) == 7);
            ::close(stagedFd);
            stagedFd = -1;
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT0"}, {"b", f1, "REPORT1"}}, err, &sum);
    if (stagedFd >= 0) ::close(stagedFd);

    check(lateWrote && !ok && !sum.commitPhaseCompleted,
          "R2-1 late write at AfterCommitBeforeNext aborts batch before committing f1");
    check(readText(f0) == "LATE_A0" && readText(f1) == "ORIG_B",
          "R2-1 preserves concurrent LATE_A0 at f0 and restores untouched f1 to ORIG_B");
    check(sum.committedBytesVerified == 0 && sum.conflictDetected == 1 &&
              sum.verifiedRestored == 1 && accountingReconciles(sum),
          "R2-1 accounting separates conflicted f0 from restored f1 with 0 committedBytesVerified");
    check(sum.concurrentNewContentPreserved >= 1 && containsPath(sum.preservedConcurrentPaths, f0),
          "R2-1 records preserved concurrent output f0");
    check(sum.verifiedOriginalPreserved == 1 && !sum.verifiedOriginalPaths.empty() &&
              readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == "ORIG_A",
          "R2-1 preserves readable verified original ORIG_A on disk");
}

void testR2LateWriteOpenStagedFdAfterCommitBeforeCleanup() {
    using namespace fpga::core;
    ScopedTempDir tmp("r2_late_before_cleanup");
    const auto f0 = tmp.path / "a.json";
    const auto f1 = tmp.path / "b.json";
    writeText(f0, "ORIG_A");
    writeText(f1, "ORIG_B");

    int stagedFd = -1;
    bool lateWrote = false;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt == TransactionSyncPoint::BeforeCommit && target == f0) {
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(".a.json.fpga_tmp_")) {
                    stagedFd = ::open(e.c_str(), O_RDWR);
                    break;
                }
            }
        } else if (pt == TransactionSyncPoint::AfterCommitBeforeCleanup && target == f0 && stagedFd >= 0) {
            lateWrote = (::pwrite(stagedFd, "LATE_A0", 7, 0) == 7);
            ::close(stagedFd);
            stagedFd = -1;
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT0"}, {"b", f1, "REPORT1"}}, err, &sum);
    if (stagedFd >= 0) ::close(stagedFd);

    check(lateWrote && !ok && sum.commitPhaseCompleted,
          "R2-2 late write at AfterCommitBeforeCleanup(f0) fails honestly instead of returning ok");
    check(sum.committedBytesVerified == 1 && sum.cleanupConflictPreserved == 1 &&
              sum.cleanupVerifiedRemoved == 1,
          "R2-2 reports exact 1/2 verified committed bytes and preserves f0 recovery material");
    check(readText(f0) == "LATE_A0" && readText(f1) == "REPORT1",
          "R2-2 protects concurrent LATE_A0 at f0 and keeps valid committed f1");
    check(sum.concurrentNewContentPreserved >= 1 && containsPath(sum.preservedConcurrentPaths, f0),
          "R2-2 records concurrent LATE_A0 path");
    check(sum.verifiedOriginalPreserved == 1 && !sum.verifiedOriginalPaths.empty() &&
              readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == "ORIG_A",
          "R2-2 does NOT release f0 original recovery material; ORIG_A verified on disk");
}

void testR2CrossTargetLateWriteAlreadyCleanedItem() {
    using namespace fpga::core;
    ScopedTempDir tmp("r2_cross_target_cleaned");
    const auto f0 = tmp.path / "a.json";
    const auto f1 = tmp.path / "b.json";
    writeText(f0, "ORIG_A");
    writeText(f1, "ORIG_B");

    int stagedFd = -1;
    bool lateWrote = false;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt == TransactionSyncPoint::BeforeCommit && target == f0) {
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(".a.json.fpga_tmp_")) {
                    stagedFd = ::open(e.c_str(), O_RDWR);
                    break;
                }
            }
        } else if (pt == TransactionSyncPoint::AfterCommitBeforeCleanup && target == f1 && stagedFd >= 0) {
            // f0 already passed Phase 4a cleanup; now mutate f0 via open staged FD during f1's cleanup!
            lateWrote = (::pwrite(stagedFd, "LATE_A0", 7, 0) == 7);
            ::close(stagedFd);
            stagedFd = -1;
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT0"}, {"b", f1, "REPORT1"}}, err, &sum);
    if (stagedFd >= 0) ::close(stagedFd);

    check(lateWrote && !ok && sum.commitPhaseCompleted,
          "R2-3 cross-target late write to already-cleaned f0 caught by final whole-batch read-back gate");
    check(sum.committedBytesVerified == 1 && sum.cleanupConflictPreserved == 1,
          "R2-3 accurately decrements committedBytesVerified to 1 and records cleanupConflictPreserved");
    check(readText(f0) == "LATE_A0" && readText(f1) == "REPORT1",
          "R2-3 protects concurrent LATE_A0 at f0 and keeps valid committed f1");
    check(sum.concurrentNewContentPreserved >= 1 && containsPath(sum.preservedConcurrentPaths, f0),
          "R2-3 records preserved concurrent path for already-processed f0");
    check(sum.verifiedOriginalPreserved == 1 && !sum.verifiedOriginalPaths.empty() &&
              readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == "ORIG_A",
          "R2-3 reconstructs & read-back-verifies trusted ORIG_A from redundant store after backup removal");
}

void testR2LateWriteNewTargetAfterCommitBeforeNextAndCleanup() {
    using namespace fpga::core;
    // (a) Single newly created target late-written at AfterCommitBeforeNext
    {
        ScopedTempDir tmp("r2_new_after_next");
        const auto fNew = tmp.path / "fresh.json";
        int stagedFd = -1;
        bool lateWrote = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt == TransactionSyncPoint::BeforeCommit && target == fNew) {
                for (const auto& e : listEntries(tmp.path)) {
                    if (e.filename().string().starts_with(".fresh.json.fpga_tmp_")) {
                        stagedFd = ::open(e.c_str(), O_RDWR);
                        break;
                    }
                }
            } else if (pt == TransactionSyncPoint::AfterCommitBeforeNext && target == fNew && stagedFd >= 0) {
                lateWrote = (::pwrite(stagedFd, "LATE_NW", 7, 0) == 7);
                ::close(stagedFd);
                stagedFd = -1;
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"fresh", fNew, "NEWDATA"}}, err, &sum);
        if (stagedFd >= 0) ::close(stagedFd);

        check(lateWrote && !ok && !sum.commitPhaseCompleted && sum.committedBytesVerified == 0,
              "R2-4a new target late write at AfterCommitBeforeNext refuses false success");
        check(readText(fNew) == "LATE_NW" && sum.conflictDetected == 1 &&
                  sum.concurrentNewContentPreserved >= 1 && containsPath(sum.preservedConcurrentPaths, fNew),
              "R2-4a protects concurrent LATE_NW at new target without blind deletion");
    }

    // (b) Mixed existing + new target where new target is late-written at AfterCommitBeforeCleanup
    {
        ScopedTempDir tmp("r2_new_before_cleanup");
        const auto fExist = tmp.path / "exist.json";
        const auto fNew = tmp.path / "fresh.json";
        writeText(fExist, "ORIG_EX");
        int stagedFd = -1;
        bool lateWrote = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt == TransactionSyncPoint::BeforeCommit && target == fNew) {
                for (const auto& e : listEntries(tmp.path)) {
                    if (e.filename().string().starts_with(".fresh.json.fpga_tmp_")) {
                        stagedFd = ::open(e.c_str(), O_RDWR);
                        break;
                    }
                }
            } else if (pt == TransactionSyncPoint::AfterCommitBeforeCleanup && target == fNew && stagedFd >= 0) {
                lateWrote = (::pwrite(stagedFd, "LATE_NW", 7, 0) == 7);
                ::close(stagedFd);
                stagedFd = -1;
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"exist", fExist, "COMMITX"}, {"fresh", fNew, "NEWDATA"}}, err, &sum);
        if (stagedFd >= 0) ::close(stagedFd);

        check(lateWrote && !ok && sum.commitPhaseCompleted,
              "R2-4b new target late write at AfterCommitBeforeCleanup refuses false success");
        check(sum.committedBytesVerified == 1 && sum.cleanupConflictPreserved == 1,
              "R2-4b counts only untouched fExist as committedBytesVerified=1");
        check(readText(fExist) == "COMMITX" && readText(fNew) == "LATE_NW" &&
                  containsPath(sum.preservedConcurrentPaths, fNew),
              "R2-4b keeps valid fExist and protects concurrent LATE_NW at fNew");
    }
}

void testR2CombinedLateWriteAndCorruptedSnapshotPreservesOriginal() {
    using namespace fpga::core;
    ScopedTempDir tmp("r2_combined_cf01_cf02");
    const auto f0 = tmp.path / "a.json";
    writeText(f0, "ORIG_A");

    int stagedFd = -1;
    bool injected = false;
    std::filesystem::path badSnap;
    ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
        if (pt == TransactionSyncPoint::BeforeCommit && target == f0) {
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(".a.json.fpga_tmp_")) {
                    stagedFd = ::open(e.c_str(), O_RDWR);
                    break;
                }
            }
        } else if (pt == TransactionSyncPoint::AfterCommitBeforeCleanup && target == f0 && stagedFd >= 0) {
            (void)::pwrite(stagedFd, "LATE_A0", 7, 0);
            ::close(stagedFd);
            stagedFd = -1;
            for (const auto& e : listEntries(tmp.path)) {
                const auto name = e.filename().string();
                if (name.starts_with(".a.json.fpga_bak_")) writeText(e, "BAKNEW");
                if (name.starts_with(".a.json.fpga_snap_")) {
                    badSnap = e;
                    writeText(e, "BADSNP");
                    injected = true;
                }
            }
        }
    });

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({{"a", f0, "REPORT0"}}, err, &sum);
    if (stagedFd >= 0) ::close(stagedFd);

    check(injected && !ok && sum.committedBytesVerified == 0 && sum.cleanupConflictPreserved == 1,
          "R2-5 combined late-write + corrupted snapshot + backup mutation reports honest failure");
    check(readText(f0) == "LATE_A0" && containsPath(sum.preservedConcurrentPaths, f0),
          "R2-5 protects concurrent LATE_A0 at formal output");
    check(sum.corruptedSnapshotDetected == 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
              !containsPath(sum.verifiedOriginalPaths, badSnap),
          "R2-5 never labels corrupted snapshot as original");
    check(sum.verifiedOriginalPreserved == 1 && sum.verifiedOriginalPaths.size() == 1 &&
              readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == "ORIG_A",
          "R2-5 still reconstructs and read-back-verifies ORIG_A on disk");
}
#endif

// M3C-P1-04: Verify large-payload (>= 4 MiB) parallel pre-commit verification AND APFS
// second-CoW-clone anonymous unlinkedFd recovery path preserve identical C-F01 / C-F02 safety.
void testLargePayloadParallelAndUnlinkedRecovery() {
    using namespace fpga::core;
    const std::size_t kSize = 5U * 1024U * 1024U; // 5 MiB (> 4 MiB parallel threshold & > 64 KiB APFS CoW)
    std::string origPayload(kSize, 'O');
    std::string newPayload(kSize, 'N');
    std::string concPayload(kSize, 'C');
    origPayload[0] = 'S'; origPayload[kSize - 1] = 'E';
    newPayload[0] = 's';  newPayload[kSize - 1] = 'e';
    concPayload[0] = 'X'; concPayload[kSize - 1] = 'Y';

    // 1. Clean 5 MiB overwrite leaves 0 leftovers and exact bytes
    {
        ScopedTempDir tmp("large_clean_5m");
        const auto f = tmp.path / "big.json";
        writeText(f, origPayload);
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"big", f, newPayload}}, err, &sum);
        check(ok && sum.commitPhaseCompleted && sum.committedBytesVerified == 1 &&
                  sum.cleanupVerifiedRemoved == 1 && countTxLeftovers(tmp.path) == 0 &&
                  readText(f) == newPayload,
              "M3C-P1-04 5 MiB clean overwrite succeeds with 0 leftovers");
    }

    // 2. C-F01: Equal-length staged tamper on 5 MiB payload rejected before commit
    {
        ScopedTempDir tmp("large_cf01_5m");
        const auto f = tmp.path / "big.json";
        writeText(f, origPayload);
        bool tampered = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::BeforeCommit || target != f) return;
            for (const auto& e : listEntries(tmp.path)) {
                if (e.filename().string().starts_with(".big.json.fpga_tmp_")) {
                    overwriteInPlaceSameLen(e, "TAMPERED");
                    tampered = true;
                    break;
                }
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"big", f, newPayload}}, err, &sum);
        check(tampered && !ok && !sum.commitPhaseCompleted && sum.stagedTamperRejected == 1 &&
                  readText(f) == origPayload,
              "M3C-P1-04 5 MiB equal-length staged tamper rejected and original restored");
    }

    // 3. C-F02: Corrupted visible snapshot + concurrent write to backup on 5 MiB file reconstructs
    //    exact 5 MiB original from redundant unlinked CoW FD without mislabeling corrupted snapshot!
    {
        ScopedTempDir tmp("large_cf02_5m");
        const auto f = tmp.path / "big.json";
        writeText(f, origPayload);
        bool injected = false;
        std::filesystem::path badSnap;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterCommitBeforeCleanup || target != f) return;
            for (const auto& e : listEntries(tmp.path)) {
                const auto name = e.filename().string();
                if (name.starts_with(".big.json.fpga_bak_")) {
                    writeText(e, concPayload);
                } else if (name.starts_with(".big.json.fpga_snap_")) {
                    badSnap = e;
                    writeText(e, "CORRUPTED_5M_SNAP");
                    injected = true;
                }
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"big", f, newPayload}}, err, &sum);
        check(injected && !ok && sum.commitPhaseCompleted && sum.cleanupConflictPreserved == 1,
              "M3C-P1-04 5 MiB post-commit backup+snapshot conflict fails honestly");
        check(sum.corruptedSnapshotDetected == 1 && containsPath(sum.corruptedSnapshotPaths, badSnap) &&
                  !containsPath(sum.verifiedOriginalPaths, badSnap),
              "M3C-P1-04 5 MiB flags bad snapshot and never labels it original");
        check(sum.verifiedOriginalPreserved == 1 && sum.verifiedOriginalPaths.size() == 1 &&
                  readText(pathFromUtf8(sum.verifiedOriginalPaths.front())) == origPayload,
              "M3C-P1-04 5 MiB reconstructs exact original bytes from redundant unlinked store");
        check(sum.concurrentNewContentPreserved == 1 && !sum.preservedConcurrentPaths.empty() &&
                  readText(pathFromUtf8(sum.preservedConcurrentPaths.front())) == concPayload,
              "M3C-P1-04 5 MiB preserves concurrent new bytes intact");
    }
}

} // namespace

int main() {
    testCleanNewOverwriteZeroLeftovers();
    testTailFailureRollbackMixedNewAndExisting();
    testCf01EqualLengthStagedTamperRejected();
    testCf02PreCommitCorruptedSnapshotSafeRefusal();
    testCf02CorruptedSnapshotAndConcurrentWriteRollback();
    testCf02CorruptedSnapshotAndConcurrentWritePostCommit();
    testCf02PostCommitSnapshotOnlyCorrupted();
    testCf02ConcurrentWriteDuringRollbackWithCorruptedSnapshot();
#ifndef _WIN32
    testR2LateWriteOpenStagedFdAfterCommitBeforeNext();
    testR2LateWriteOpenStagedFdAfterCommitBeforeCleanup();
    testR2CrossTargetLateWriteAlreadyCleanedItem();
    testR2LateWriteNewTargetAfterCommitBeforeNextAndCleanup();
    testR2CombinedLateWriteAndCorruptedSnapshotPreservesOriginal();
#endif
    testLargePayloadParallelAndUnlinkedRecovery();

    if (gFailures == 0) {
        std::cout << "ALL M3C-P0-01 C-F01/C-F02 FILE TRANSACTION TESTS PASSED!\n";
    }
    return gFailures == 0 ? 0 : 1;
}
