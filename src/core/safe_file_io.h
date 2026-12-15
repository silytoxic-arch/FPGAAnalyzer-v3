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

// Atomically writes `content` to `targetPath`:
// 1. Creates a unique temporary file in the same parent directory (`O_CREAT|O_EXCL|O_NOFOLLOW` on POSIX,
//    `CREATE_NEW` on Windows).
// 2. Writes all bytes checking short writes and I/O errors.
// 3. Flushes / syncs / closes checking close errors.
// 4. Atomically replaces `targetPath` (`rename` on POSIX, `MoveFileExW(MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)` on Windows).
// 5. On ANY failure, removes the temporary file so no partial artifact or orphan temp file remains,
//    leaving an existing target byte-for-byte untouched and a non-existent target still absent.
[[nodiscard]] bool
atomicWriteFile(const std::filesystem::path& targetPath,
                std::string_view content,
                std::string& errorOut);

} // namespace fpga::core
