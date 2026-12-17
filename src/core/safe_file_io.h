#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::core {

// Returns a stable OS physical identity key for an existing path:
// - POSIX: "I:<st_dev>:<st_ino>"
// - Windows: "W128:<vol>:<hex16>" or "W64:<vol>:<hi>:<lo>"
// Returns std::nullopt if the path does not exist or metadata cannot be read.
[[nodiscard]] std::optional<std::string>
physicalFileIdentityKey(const std::filesystem::path& path);

// Returns a best-effort normalized identity key for a path that may or may not exist:
// - If the path exists, returns physicalFileIdentityKey(path).
// - If it does not exist, resolves the longest existing ancestor directory's physical
//   identity + normalized remaining relative components (handling symlinks/junctions
//   on parent directories without folding `..` over symlinks!).
[[nodiscard]] std::string
targetIdentityKeyForWrite(const std::filesystem::path& path);

// Returns true if `a` and `b` refer to the same physical file or would resolve to the
// same target location upon creation (covering symlinks, hard links, directory aliases,
// case aliases on case-insensitive volumes, and relative/absolute forms).
[[nodiscard]] bool
pathsResolveToSameTarget(const std::filesystem::path& a,
                         const std::filesystem::path& b);

// Checks whether `outputPath` collides with any path in `protectedPaths`.
// If a collision is found, returns the colliding protected path.
[[nodiscard]] std::optional<std::filesystem::path>
findProtectedPathCollision(const std::filesystem::path& outputPath,
                           const std::vector<std::filesystem::path>& protectedPaths);

// Controlled fault-injection mode for unit tests (NEVER exhausts real disk!).
enum class AtomicWriteFault {
    None,
    DiskFullOnWrite,
    ReplaceFailure,
    InterruptBeforeReplace
};

// Scoped fault-injection guard for unit tests only.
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

// M3-C-R02: Non-destructive pre-check of effective write permissions, read-only attributes,
// directory/symlink validity, and writable parent/ancestor directory for `targetPath`.
// Does NOT modify target permissions, create directories, or write any bytes.
[[nodiscard]] bool
checkTargetWritablePrecheck(const std::filesystem::path& targetPath,
                            std::string& errorOut);

// Atomically writes `content` to `targetPath`:
// 1. Runs `checkTargetWritablePrecheck` (effective OS write permission & parent writability).
// 2. Creates a unique temporary file in the same parent directory (`O_CREAT|O_EXCL|O_NOFOLLOW` on POSIX,
//    `CREATE_NEW` on Windows).
// 3. Writes all bytes checking short writes and I/O errors.
// 4. Flushes / syncs / closes checking close errors.
// 5. Atomically replaces `targetPath` (`rename` on POSIX, `MoveFileExW(MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)` on Windows).
// 6. On ANY failure, removes the temporary file so no partial artifact or orphan temp file remains,
//    leaving an existing target byte-for-byte untouched and a non-existent target still absent.
[[nodiscard]] bool
atomicWriteFile(const std::filesystem::path& targetPath,
                std::string_view content,
                std::string& errorOut);

struct StagedFileWrite {
    std::string label;
    std::filesystem::path targetPath;
    std::string content;
};

// M3-C-R02: Multi-target precheck + stage + commit with best-effort rollback on mid-commit failure.
// 1. Pre-checks ALL targets (effective permissions, parent dirs, no cross-target physical aliasing)
//    BEFORE touching any file or creating any directory.
// 2. Stages ALL payloads into unique sibling temp files and fsyncs/closes them BEFORE replacing any target.
// 3. Captures backups of existing targets, then commits replacements; if any mid-commit replacement fails,
//    removes remaining staged temps and restores/removes already-committed targets on a best-effort basis,
//    reporting exact rollback status in `errorOut`.
[[nodiscard]] bool
atomicWriteFilesBatch(const std::vector<StagedFileWrite>& writes,
                      std::string& errorOut);

} // namespace fpga::core
