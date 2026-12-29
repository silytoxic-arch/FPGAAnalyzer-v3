#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fpga::core {

// Returns a stable OS physical identity key for an existing path (following symlinks):
// - POSIX: "I:<st_dev>:<st_ino>"
// - Windows: "W128:<vol>:<hex16>" or "W64:<vol>:<hi>:<lo>"
// Returns std::nullopt if the path does not exist or metadata cannot be read.
[[nodiscard]] std::optional<std::string>
physicalFileIdentityKey(const std::filesystem::path& path);

// Returns a stable OS physical identity key for the directory entry itself (NOT following symlinks):
// - POSIX: lstat -> "L:<st_dev>:<st_ino>"
// - Windows: FILE_FLAG_OPEN_REPARSE_POINT -> "WL128:..." / "WL64:..."
[[nodiscard]] std::optional<std::string>
linkEntryIdentityKey(const std::filesystem::path& path);

// Returns a best-effort normalized identity key for a path that may or may not exist:
// - If the path exists, returns physicalFileIdentityKey(path).
// - If it does not exist, resolves the longest existing ancestor directory's physical
//   identity + normalized remaining relative components (handling symlinks/junctions
//   on parent directories without folding `..` over symlinks!).
[[nodiscard]] std::string
targetIdentityKeyForWrite(const std::filesystem::path& path);

// Returns true if `a` and `b` refer to the same physical file or would resolve to the
// same target location upon creation (covering symlinks, hard links, directory aliases,
// actual volume case/Unicode/NFC semantics, and relative/absolute forms).
[[nodiscard]] bool
pathsResolveToSameTarget(const std::filesystem::path& a,
                         const std::filesystem::path& b);

// M3-C-RF02: Unified conflict check between two output paths BEFORE any directory or file creation.
// Detects:
// 1. Same physical file / symlink / hardlink / dangling-symlink destination collision.
// 2. Parent-child / file-vs-ancestor-directory collision (e.g. `out` vs `out/file.json` in either order,
//    including through symlinked/junctioned ancestors and `..`).
// 3. Uncreated sibling name equivalence under the target directory's ACTUAL OS volume semantics
//    (e.g. `K.xml` vs `K.xml`, `Report` vs `report`, NFC vs NFD on APFS; Win32 case/trailing dot/space/8.3).
// Returns true if a conflict exists (or equivalence cannot be safely disproved — fail-closed)
// and populates `reasonOut`.
[[nodiscard]] bool
checkOutputPathPairConflict(const std::filesystem::path& a,
                            const std::filesystem::path& b,
                            std::string& reasonOut);

// Checks whether `outputPath` collides with any path in `protectedPaths`.
// If a collision is found, returns the colliding protected path.
[[nodiscard]] std::optional<std::filesystem::path>
findProtectedPathCollision(const std::filesystem::path& outputPath,
                           const std::vector<std::filesystem::path>& protectedPaths);

// Controlled fault-injection modes — ONLY active in test builds linking `fpga_test_hooks_test`.
// Production binaries (`fpga_analyzer_cli`, `fpga_analyzer`) link `fpga_test_hooks_prod`, where
// all fault queries unconditionally return None / false with zero fault-injection capability.
enum class AtomicWriteFault {
    None,
    DiskFullOnWrite,
    ReplaceFailure,
    InterruptBeforeReplace,
    BackupFailure,
    BackupShortRead,
    RollbackFailure,
    ConcurrentTargetReplace,
    CleanupFailure
};

// Scoped fault-injection guard for unit tests ONLY (implemented exclusively in `fpga_test_hooks_test`).
class ScopedAtomicWriteFault {
public:
    explicit ScopedAtomicWriteFault(AtomicWriteFault fault,
                                    std::optional<std::filesystem::path> targetMatch = std::nullopt);
    ~ScopedAtomicWriteFault();
    ScopedAtomicWriteFault(const ScopedAtomicWriteFault&) = delete;
    ScopedAtomicWriteFault& operator=(const ScopedAtomicWriteFault&) = delete;

private:
    AtomicWriteFault prevFault_;
    std::optional<std::filesystem::path> prevMatch_;
};

// Optional independent rollback-failure guard so tests can trigger commit failure on target B
// while simultaneously injecting rollback failure on target A (test-only build unit).
class ScopedRollbackFailureFault {
public:
    explicit ScopedRollbackFailureFault(std::optional<std::filesystem::path> targetMatch = std::nullopt);
    ~ScopedRollbackFailureFault();
    ScopedRollbackFailureFault(const ScopedRollbackFailureFault&) = delete;
    ScopedRollbackFailureFault& operator=(const ScopedRollbackFailureFault&) = delete;

private:
    bool prevEnabled_;
    std::optional<std::filesystem::path> prevMatch_;
};

// M3-C-RF03: Controlled directory-enumeration fault modes for testing `directory_iterator` error
// handling (start failure, after-first, middle, last-increment where `it == end && ec != 0`).
// ONLY active in test builds linking `fpga_test_hooks_test`.
enum class DirEnumFaultMode {
    None,
    StartFailure,
    FailAfterStep,      // fails increment after N entries (stepIndex == targetStep)
    FailOnLastIncrement // fails on the final increment that transitions iterator to end
};

class ScopedDirEnumFault {
public:
    explicit ScopedDirEnumFault(DirEnumFaultMode mode,
                                std::optional<std::filesystem::path> dirMatch = std::nullopt,
                                std::size_t targetStep = 1);
    ~ScopedDirEnumFault();
    ScopedDirEnumFault(const ScopedDirEnumFault&) = delete;
    ScopedDirEnumFault& operator=(const ScopedDirEnumFault&) = delete;

private:
    DirEnumFaultMode prevMode_;
    std::optional<std::filesystem::path> prevMatch_;
    std::size_t prevStep_;
};

// M3-C-CL01 / C-CL02 / C-CR01: Deterministic transaction synchronization points (TEST BUILDS ONLY).
// Production binaries link `fpga_test_hooks_prod` where `notifyTransactionSyncPoint` is a no-op.
enum class TransactionSyncPoint {
    BeforeBackup,
    AfterBackupBeforeVerify,
    AfterBackupBeforeCommit,
    BeforeCommit,
    AfterCommitBeforeNext,
    AfterCommitBeforeCleanup,
    BeforeRollbackItem,
    AfterRollbackVerifyBeforeDelete
};

class ScopedTransactionSyncHook {
public:
    using Callback = std::function<void(TransactionSyncPoint, const std::filesystem::path&)>;
    explicit ScopedTransactionSyncHook(Callback cb);
    ~ScopedTransactionSyncHook();
    ScopedTransactionSyncHook(const ScopedTransactionSyncHook&) = delete;
    ScopedTransactionSyncHook& operator=(const ScopedTransactionSyncHook&) = delete;

private:
    Callback prevCallback_;
};

namespace detail {
[[nodiscard]] AtomicWriteFault queryInjectedAtomicWriteFault(const std::filesystem::path& targetPath);
[[nodiscard]] bool queryInjectedRollbackFailure(const std::filesystem::path& targetPath);
void notifyTransactionSyncPoint(TransactionSyncPoint point, const std::filesystem::path& targetPath);
[[nodiscard]] bool queryInjectedDirEnumStartFault(const std::filesystem::path& dirPath, std::error_code& ecOut);
[[nodiscard]] bool queryInjectedDirEnumIncrementFault(const std::filesystem::path& dirPath,
                                                      std::size_t completedEntries,
                                                      bool iteratorReachedEnd,
                                                      std::error_code& ecOut);
} // namespace detail

// M3-C-R02 / M3-C-RF02: Non-destructive pre-check of target type (rejects directories, FIFOs,
// sockets, block/char devices, Win32 pipes/devices, and unknown types without blocking or opening
// special files), effective write permissions, read-only attributes, and writable parent/ancestor
// directory for `targetPath`. Does NOT modify target permissions, create directories, or write bytes.
[[nodiscard]] bool
checkTargetWritablePrecheck(const std::filesystem::path& targetPath,
                            std::string& errorOut);

// Atomically writes `content` to `targetPath`:
// 1. Runs `checkTargetWritablePrecheck` (special-file guard, effective OS write perms, parent writability).
// 2. Snapshots pre-commit target identity and rejects concurrent target replacement right before commit.
// 3. Stages payload into a unique sibling temp file (`O_CREAT|O_EXCL|O_NOFOLLOW` / `CREATE_NEW`),
//    verifies complete write, fsyncs/flushes, and closes checking errors.
// 4. Atomically replaces `targetPath` (`rename` / `MoveFileExW`).
// 5. On ANY failure, removes the temporary file so no partial artifact or orphan temp file remains.
[[nodiscard]] bool
atomicWriteFile(const std::filesystem::path& targetPath,
                std::string_view content,
                std::string& errorOut);

struct StagedFileWrite {
    std::string label;
    std::filesystem::path targetPath;
    std::string content;
};

// M3-C-RF01 / M3-C-RF02: Multi-target precheck + stage + same-volume backup + commit + verified rollback.
// 1. Phase 1: Pre-checks ALL targets (special files, effective perms, parent dirs) AND pairwise conflicts
//    (same physical file, parent-child directory/file conflicts, real-volume uncreated sibling equivalence)
//    BEFORE creating any directory or temp file.
// 2. Phase 2: Stages ALL payloads into unique sibling temp files and snapshots pre-commit target identity.
// 3. Phase 3a: Verifies no concurrent replacement and creates reliable same-volume backups of ALL existing
//    targets BEFORE overwriting ANY target (preserving unreadable 0200 files, hardlink inodes, symlinks,
//    permissions, and ACLs without treating failed reads as empty files). Any backup failure aborts cleanly
//    with zero targets committed.
// 4. Phase 3b: Commits all replacements; on mid-batch failure, rolls back in reverse order, verifies every
//    restored target's identity/type/size/perms/link, NEVER deletes an unverified sole backup, and reports
//    exact recovery counts plus preserved backup locations on rollback failure.
// Self-contained FIPS 180-4 SHA-256 hex digest (hardware-accelerated on macOS CommonCrypto / Win32 CNG
// with scalar fallback; identical output across all platforms and Rust ON/OFF).
[[nodiscard]] std::string sha256HexBytes(std::string_view data);

struct BatchWriteSummary {
    std::size_t totalTargets{0};
    // Rollback 5-bucket accounting (reconciles to totalTargets when rollback runs):
    std::size_t verifiedRestored{0};
    std::size_t objectRestoredContentUnverified{0};
    std::size_t conflictDetected{0};
    std::size_t rollbackFailed{0};
    std::size_t untouched{0};
    // C-CR01: Explicit commit vs post-commit cleanup lifecycle state (never conflated with rollback):
    bool commitPhaseCompleted{false};
    std::size_t committedTargetsCount{0};
    std::vector<std::string> committedTargetPaths;
    std::size_t cleanupVerifiedRemoved{0};
    std::size_t cleanupConflictPreserved{0};
    std::size_t cleanupUnverifiedPreserved{0};
    std::size_t cleanupFailed{0};
    // M3C-P0-01 (C-F01 / C-F02): Read-back verified commit, recovery, and snapshot integrity accounting:
    std::size_t committedBytesVerified{0};
    std::size_t stagedTamperRejected{0};
    std::size_t corruptedSnapshotDetected{0};
    std::size_t verifiedOriginalPreserved{0};
    std::size_t concurrentNewContentPreserved{0};
    std::vector<std::string> verifiedOriginalPaths;
    std::vector<std::string> corruptedSnapshotPaths;
    std::vector<std::string> preservedConcurrentPaths;
    std::vector<std::string> preservedRecoveryMaterials;
    std::vector<std::string> cleanupWarnings;
};

[[nodiscard]] bool
atomicWriteFilesBatch(const std::vector<StagedFileWrite>& writes,
                      std::string& errorOut,
                      BatchWriteSummary* summaryOut = nullptr);

} // namespace fpga::core
