#include "core/safe_file_io.h"
#include "core/platform_path.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <random>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fpga::core {
namespace {

std::atomic<std::uint64_t> g_uniqueSeq{0};

std::string uniqueToken() {
    std::random_device rd;
    const std::uint64_t rnd = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    const std::uint64_t seq = g_uniqueSeq.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    return std::to_string(pid) + "_" + std::to_string(rnd ^ seq);
}

std::string toAsciiLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
    }
    return out;
}

bool hasNonAsciiByte(std::string_view s) {
    for (unsigned char ch : s) {
        if (ch >= 0x80) return true;
    }
    return false;
}

#ifdef _WIN32
std::string stripWin32TrailingDotsSpaces(std::string_view s) {
    while (!s.empty() && (s.back() == '.' || s.back() == ' ')) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

bool isWin32ReservedDeviceName(const std::filesystem::path& p) {
    const std::string utf8 = pathToUtf8(p);
    if (utf8.rfind("\\\\.\\", 0) == 0 || utf8.rfind("//./", 0) == 0 ||
        toAsciiLower(utf8).rfind("\\\\?\\pipe\\", 0) == 0) {
        return true;
    }
    std::string fname = stripWin32TrailingDotsSpaces(pathToUtf8(p.filename()));
    const auto dotPos = fname.find('.');
    if (dotPos != std::string::npos) {
        fname = fname.substr(0, dotPos);
    }
    const std::string low = toAsciiLower(fname);
    if (low == "con" || low == "prn" || low == "aux" || low == "nul") return true;
    if (low.size() == 4 && (low.rfind("com", 0) == 0 || low.rfind("lpt", 0) == 0) &&
        low[3] >= '1' && low[3] <= '9') {
        return true;
    }
    return false;
}
#endif

const char* specialFileTypeLabel(std::filesystem::file_type t) {
    switch (t) {
    case std::filesystem::file_type::directory: return "目录";
    case std::filesystem::file_type::fifo: return "FIFO/命名管道";
    case std::filesystem::file_type::socket: return "Socket";
    case std::filesystem::file_type::block: return "块设备";
    case std::filesystem::file_type::character: return "字符设备";
    case std::filesystem::file_type::unknown: return "未知特殊文件";
    default: return "非普通文件";
    }
}

std::string normalizeRelTailForKey(const std::filesystem::path& tail) {
    std::string s = pathToGenericUtf8(tail.lexically_normal());
#ifdef _WIN32
    s = toAsciiLower(s);
#endif
    return s;
}

// Anchors `input` relative to CWD without collapsing `..` across symlinks,
// walks existing directories resolving symlinks/junctions step-by-step, and splits into:
//   - existingAncestorPath / existingAncestorPhysId
//   - tailComponents (non-existent remaining path segments with `.` and pure non-existent `..` cleaned)
struct AnchoredTarget {
    std::filesystem::path existingAncestorPath;
    std::string existingAncestorPhysId;
    std::vector<std::string> tailComponents;
    bool parentIsNonDirectory{false};
    std::filesystem::path nonDirParentPath;
};

AnchoredTarget resolveTargetAnchorAndTail(const std::filesystem::path& rawPath) {
    AnchoredTarget out;
    if (rawPath.empty()) return out;

    std::error_code ec;
    std::filesystem::path absPath = rawPath;
    if (!absPath.is_absolute()) {
        const auto cwd = std::filesystem::current_path(ec);
        if (!ec && !cwd.empty()) {
            absPath = cwd / absPath;
        }
    }

    // Walk components from root preserving real OS symlink resolution for `..`
    std::filesystem::path cur;
    std::vector<std::string> tail;
    bool enteredMissing = false;

    for (const auto& part : absPath) {
        const std::string s = pathToUtf8(part);
        if (s.empty() || s == ".") continue;

        if (!enteredMissing) {
            if (cur.empty() && part.has_root_name()) {
                cur = part;
                continue;
            }
            if (cur.empty() && (s == "/" || s == "\\")) {
                cur = part;
                continue;
            }
            if (s == "..") {
                std::error_code canEc;
                const auto resolvedCur = std::filesystem::canonical(cur, canEc);
                if (!canEc && !resolvedCur.empty()) {
                    cur = resolvedCur.parent_path();
                } else {
                    cur = cur.parent_path();
                }
                continue;
            }
            const std::filesystem::path next = cur / part;
            std::error_code stEc;
            const auto st = std::filesystem::status(next, stEc);
            if (!stEc && st.type() == std::filesystem::file_type::directory) {
                cur = next;
                continue;
            }
            if (!stEc && st.type() != std::filesystem::file_type::not_found) {
                // `next` exists as a non-directory (regular file, FIFO, socket, etc.).
                // Keep `cur` as existing ancestor directory and record `s` as first tail component!
                enteredMissing = true;
                tail.push_back(s);
                continue;
            }
            // Check symlink_status in case it is a dangling symlink
            std::error_code lsEc;
            const auto lst = std::filesystem::symlink_status(next, lsEc);
            if (!lsEc && lst.type() == std::filesystem::file_type::symlink) {
                enteredMissing = true;
                tail.push_back(s);
                continue;
            }
            // Truly not found: enter missing tail
            enteredMissing = true;
            tail.push_back(s);
        } else {
            if (s == "..") {
                if (!tail.empty()) {
                    // Check if the component being popped was an existing non-directory file!
                    if (tail.size() == 1) {
                        std::error_code chkEc;
                        const auto chkPath = cur / pathFromUtf8(tail.back());
                        const auto chkSt = std::filesystem::status(chkPath, chkEc);
                        if (!chkEc && chkSt.type() != std::filesystem::file_type::not_found &&
                            chkSt.type() != std::filesystem::file_type::directory) {
                            out.parentIsNonDirectory = true;
                            out.nonDirParentPath = chkPath;
                        }
                    }
                    tail.pop_back();
                } else {
                    std::error_code canEc;
                    const auto resolvedCur = std::filesystem::canonical(cur, canEc);
                    cur = (!canEc && !resolvedCur.empty()) ? resolvedCur.parent_path() : cur.parent_path();
                    enteredMissing = false;
                }
            } else {
                // If previous tail had size 1 and that component is an existing non-directory,
                // appending a child under it is an invalid non-directory parent!
                if (tail.size() == 1) {
                    std::error_code chkEc;
                    const auto chkPath = cur / pathFromUtf8(tail[0]);
                    const auto chkSt = std::filesystem::status(chkPath, chkEc);
                    if (!chkEc && chkSt.type() != std::filesystem::file_type::not_found &&
                        chkSt.type() != std::filesystem::file_type::directory) {
                        out.parentIsNonDirectory = true;
                        out.nonDirParentPath = chkPath;
                    }
                }
                tail.push_back(s);
            }
        }
    }

    if (cur.empty()) {
        cur = std::filesystem::current_path(ec);
    }
    out.existingAncestorPath = cur;
    if (const auto ancId = physicalFileIdentityKey(cur)) {
        out.existingAncestorPhysId = *ancId;
    } else {
        out.existingAncestorPhysId = "PATH:" + pathToGenericUtf8(cur);
    }
    out.tailComponents = std::move(tail);
    return out;
}

// Probes whether two filenames `a` and `b` are equivalent under the ACTUAL OS volume semantics
// of existing directory `dir`. Zero files are left behind (RAII cleanup).
// Returns:
//   1  -> equivalent (collision!)
//   0  -> distinct
//  -1  -> unverifiable (caller should fail-closed when checking output conflicts)
int probeFilenameEquivalenceInDir(const std::filesystem::path& dir,
                                  const std::string& a,
                                  const std::string& b,
                                  std::string& detailOut) {
    if (a == b) return 1;
#ifdef _WIN32
    const std::string aStrip = stripWin32TrailingDotsSpaces(a);
    const std::string bStrip = stripWin32TrailingDotsSpaces(b);
    if (toAsciiLower(aStrip) == toAsciiLower(bStrip)) {
        detailOut = "Win32 名称大小写或尾随点/空格等价";
        return 1;
    }
#endif

    // Fast path: if both are pure ASCII, have no Win32 short-name `~` or trailing dot/space,
    // and differ even after ASCII case folding, no POSIX/Windows filesystem folds them together.
    const bool aNonAscii = hasNonAsciiByte(a);
    const bool bNonAscii = hasNonAsciiByte(b);
    const bool potentialWinAlias =
        (a.find('~') != std::string::npos || b.find('~') != std::string::npos ||
         (!a.empty() && (a.back() == '.' || a.back() == ' ')) ||
         (!b.empty() && (b.back() == '.' || b.back() == ' ')));
    if (!aNonAscii && !bNonAscii && !potentialWinAlias && toAsciiLower(a) != toAsciiLower(b)) {
        return 0;
    }

    // Real OS volume probe inside a unique throwaway hidden subdirectory of `dir`.
    const std::filesystem::path probeDir = dir / pathFromUtf8(".fpga_eq_probe_" + uniqueToken());
    std::error_code ec;
    if (!std::filesystem::create_directory(probeDir, ec) || ec) {
        detailOut = "无法在目录 " + pathToUtf8(dir) + " 中验证卷名称等价性：" + ec.message();
        return -1;
    }
    struct ProbeDirGuard {
        std::filesystem::path d;
        ~ProbeDirGuard() {
            std::error_code rmEc;
            std::filesystem::remove_all(d, rmEc);
        }
    } guard{probeDir};

    const std::filesystem::path p1 = probeDir / pathFromUtf8(a);
    const std::filesystem::path p2 = probeDir / pathFromUtf8(b);

#ifdef _WIN32
    HANDLE h1 = ::CreateFileW(p1.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h1 == INVALID_HANDLE_VALUE) {
        detailOut = "卷等价探测创建首文件失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
        return -1;
    }
    ::CloseHandle(h1);

    HANDLE h2 = ::CreateFileW(p2.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h2 == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
            detailOut = "目标卷将两名称视为同一文件（实测 OS CREATE_NEW 冲突）";
            return 1;
        }
        detailOut = "卷等价探测创建次文件失败（Win32 错误码 " + std::to_string(err) + "）";
        return -1;
    }
    ::CloseHandle(h2);
#else
    const int fd1 = ::open(p1.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd1 < 0) {
        detailOut = std::string("卷等价探测创建首文件失败：") + std::strerror(errno);
        return -1;
    }
    ::close(fd1);

    const int fd2 = ::open(p2.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd2 < 0) {
        const int saved = errno;
        if (saved == EEXIST) {
            detailOut = "目标卷将两名称视为同一文件（实测 OS O_EXCL 冲突）";
            return 1;
        }
        detailOut = std::string("卷等价探测创建次文件失败：") + std::strerror(saved);
        return -1;
    }
    ::close(fd2);
#endif

    // Double-check physical identity in case filesystem silently aliased both creates
    const auto id1 = physicalFileIdentityKey(p1);
    const auto id2 = physicalFileIdentityKey(p2);
    if (id1.has_value() && id2.has_value() && *id1 == *id2) {
        detailOut = "目标卷两名称解析至同一物理文件身份";
        return 1;
    }
    return 0;
}

std::optional<std::filesystem::path> resolveDanglingSymlinkTarget(const std::filesystem::path& p) {
    std::error_code lsEc;
    const auto lst = std::filesystem::symlink_status(p, lsEc);
    if (lsEc || lst.type() != std::filesystem::file_type::symlink) return std::nullopt;
    std::error_code rlEc;
    const auto rawTarget = std::filesystem::read_symlink(p, rlEc);
    if (rlEc || rawTarget.empty()) return std::nullopt;
    if (rawTarget.is_absolute()) return rawTarget;
    return p.parent_path() / rawTarget;
}

bool createUniqueSiblingBackup(const std::filesystem::path& targetPath,
                               std::filesystem::path& backupPathOut,
                               std::string& errorOut) {
    errorOut.clear();
    backupPathOut.clear();

    const AtomicWriteFault inj = detail::queryInjectedAtomicWriteFault(targetPath);
    if (inj == AtomicWriteFault::BackupFailure) {
        errorOut = "创建原件备份失败（测试注入故障：模拟备份失败）";
        return false;
    }
    if (inj == AtomicWriteFault::BackupShortRead) {
        errorOut = "备份校验失败（测试注入故障：模拟原件短读/不完整备份）";
        return false;
    }

    const std::filesystem::path parentDir = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::path(".");
    const std::string baseName = pathToUtf8(targetPath.filename());

    for (int attempt = 0; attempt < 32; ++attempt) {
        const std::filesystem::path cand =
            parentDir / pathFromUtf8("." + baseName + ".fpga_bak_" + uniqueToken());
        std::error_code exEc;
        const auto st = std::filesystem::symlink_status(cand, exEc);
        if (!exEc && st.type() != std::filesystem::file_type::not_found) {
            continue;
        }
#ifdef _WIN32
        // MoveFileExW WITHOUT MOVEFILE_REPLACE_EXISTING fails if `cand` already exists,
        // and moves the file/reparse-point on the same volume without requiring read permission!
        if (::MoveFileExW(targetPath.wstring().c_str(), cand.wstring().c_str(),
                          MOVEFILE_WRITE_THROUGH)) {
            backupPathOut = cand;
            return true;
        }
        const DWORD lastErr = ::GetLastError();
        if (lastErr == ERROR_ALREADY_EXISTS || lastErr == ERROR_FILE_EXISTS) {
            continue;
        }
        errorOut = "无法同卷备份既有目标文件 " + pathToUtf8(targetPath) +
                   "（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
#elif defined(__APPLE__)
        if (::renamex_np(targetPath.c_str(), cand.c_str(), RENAME_EXCL) == 0) {
            backupPathOut = cand;
            return true;
        }
        const int saved = errno;
        if (saved == EEXIST) continue;
        errorOut = "无法同卷备份既有目标文件 " + pathToUtf8(targetPath) +
                   "：" + std::strerror(saved);
        return false;
#else
        if (::rename(targetPath.c_str(), cand.c_str()) == 0) {
            backupPathOut = cand;
            return true;
        }
        const int saved = errno;
        errorOut = "无法同卷备份既有目标文件 " + pathToUtf8(targetPath) +
                   "：" + std::strerror(saved);
        return false;
#endif
    }
    errorOut = "生成唯一备份路径重试耗尽：" + pathToUtf8(parentDir);
    return false;
}

bool stageTempFilePayload(const std::filesystem::path& targetPath,
                          std::string_view content,
                          std::filesystem::path& tempPathOut,
                          std::vector<std::filesystem::path>* createdDirsOut,
                          std::string& errorOut) {
    errorOut.clear();
    tempPathOut.clear();

    const std::filesystem::path parentDir = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::path(".");
    std::error_code ec;
    if (!parentDir.empty() && !std::filesystem::exists(parentDir, ec)) {
        if (createdDirsOut) {
            std::vector<std::filesystem::path> missingDirs;
            std::filesystem::path cur = parentDir;
            while (!cur.empty()) {
                std::error_code mEc;
                if (std::filesystem::exists(cur, mEc)) break;
                missingDirs.push_back(cur);
                const auto up = cur.parent_path();
                if (up == cur) break;
                cur = up;
            }
            std::filesystem::create_directories(parentDir, ec);
            if (ec) {
                errorOut = "无法创建输出目录 " + pathToUtf8(parentDir) + "：" + ec.message();
                return false;
            }
            for (const auto& d : missingDirs) createdDirsOut->push_back(d);
        } else {
            std::filesystem::create_directories(parentDir, ec);
            if (ec) {
                errorOut = "无法创建输出目录 " + pathToUtf8(parentDir) + "：" + ec.message();
                return false;
            }
        }
    }

    const std::string baseName = pathToUtf8(targetPath.filename());
    std::filesystem::path tempPath;
#ifdef _WIN32
    HANDLE hFile = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tempPath = parentDir / pathFromUtf8("." + baseName + ".fpga_tmp_" + uniqueToken());
        hFile = ::CreateFileW(
            tempPath.wstring().c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hFile != INVALID_HANDLE_VALUE) break;
        const DWORD lastErr = ::GetLastError();
        if (lastErr != ERROR_FILE_EXISTS && lastErr != ERROR_ALREADY_EXISTS) {
            errorOut = "无法在输出目录创建临时文件 " + pathToUtf8(tempPath) +
                       "（Win32 错误码 " + std::to_string(lastErr) + "）";
            return false;
        }
    }
    if (hFile == INVALID_HANDLE_VALUE) {
        errorOut = "创建唯一临时文件重试耗尽：" + pathToUtf8(parentDir);
        return false;
    }

    auto cleanupTemp = [&]() {
        if (hFile != INVALID_HANDLE_VALUE) {
            ::CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
    };

    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::DiskFullOnWrite) {
        cleanupTemp();
        errorOut = "写入临时文件失败（测试注入故障：模拟磁盘空间不足 ENOSPC）";
        return false;
    }

    std::size_t off = 0;
    while (off < content.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - off, 1U << 24));
        DWORD written = 0;
        if (!::WriteFile(hFile, content.data() + off, chunk, &written, nullptr) || written == 0) {
            const DWORD lastErr = ::GetLastError();
            cleanupTemp();
            errorOut = "写入临时文件失败（Win32 错误码 " + std::to_string(lastErr) + "）";
            return false;
        }
        off += static_cast<std::size_t>(written);
    }

    if (!::FlushFileBuffers(hFile)) {
        const DWORD lastErr = ::GetLastError();
        cleanupTemp();
        errorOut = "刷新临时文件缓冲区失败（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
    }
    if (!::CloseHandle(hFile)) {
        const DWORD lastErr = ::GetLastError();
        hFile = INVALID_HANDLE_VALUE;
        cleanupTemp();
        errorOut = "关闭临时文件失败（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
    }
    hFile = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tempPath = parentDir / pathFromUtf8("." + baseName + ".fpga_tmp_" + uniqueToken());
        fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            errorOut = "无法在输出目录创建临时文件 " + pathToUtf8(tempPath) +
                       "：" + std::strerror(errno);
            return false;
        }
    }
    if (fd < 0) {
        errorOut = "创建唯一临时文件重试耗尽：" + pathToUtf8(parentDir);
        return false;
    }

    auto cleanupTemp = [&]() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        ::unlink(tempPath.c_str());
    };

    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::DiskFullOnWrite) {
        cleanupTemp();
        errorOut = "写入临时文件失败（测试注入故障：模拟磁盘空间不足 ENOSPC）";
        return false;
    }

    std::size_t off = 0;
    while (off < content.size()) {
        const ssize_t n = ::write(fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int saved = errno;
            cleanupTemp();
            errorOut = std::string("写入临时文件失败：") + std::strerror(saved);
            return false;
        }
        if (n == 0) {
            cleanupTemp();
            errorOut = "写入临时文件返回 0 字节";
            return false;
        }
        off += static_cast<std::size_t>(n);
    }

    if (::fsync(fd) != 0 && errno != EINVAL && errno != EROFS) {
        const int saved = errno;
        cleanupTemp();
        errorOut = std::string("同步临时文件失败：") + std::strerror(saved);
        return false;
    }
    if (::close(fd) != 0) {
        const int saved = errno;
        fd = -1;
        cleanupTemp();
        errorOut = std::string("关闭临时文件失败：") + std::strerror(saved);
        return false;
    }
    fd = -1;
#endif
    tempPathOut = std::move(tempPath);
    return true;
}

bool replaceTempOntoTarget(const std::filesystem::path& tempPath,
                           const std::filesystem::path& targetPath,
                           bool isRollback,
                           std::string& errorOut) {
    errorOut.clear();
    const AtomicWriteFault inj = detail::queryInjectedAtomicWriteFault(targetPath);
    if (!isRollback) {
        if (inj == AtomicWriteFault::InterruptBeforeReplace) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            errorOut = "写入在替换前中断（测试注入故障：模拟原子提交前中断）";
            return false;
        }
        if (inj == AtomicWriteFault::ReplaceFailure) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            errorOut = "原子替换目标文件失败（测试注入故障：模拟替换失败）";
            return false;
        }
    } else if (detail::queryInjectedRollbackFailure(targetPath)) {
        // NEVER remove `tempPath` (the sole backup!) on rollback failure!
        errorOut = "恢复原件失败（测试注入故障：模拟回退替换失败）";
        return false;
    }

#ifdef _WIN32
    if (!::MoveFileExW(tempPath.wstring().c_str(), targetPath.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD lastErr = ::GetLastError();
        if (!isRollback) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
        }
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
    }
    return true;
#else
    if (::rename(tempPath.c_str(), targetPath.c_str()) != 0) {
        const int saved = errno;
        if (!isRollback) {
            ::unlink(tempPath.c_str());
        }
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "：" + std::strerror(saved);
        return false;
    }
    return true;
#endif
}

struct TargetPreSnapshot {
    enum class Kind { NotExisted, RegularFile, Symlink };
    Kind kind{Kind::NotExisted};
    std::optional<std::string> linkId;
    std::optional<std::string> physId;
    std::uintmax_t fileSize{0};
    std::filesystem::perms perms{std::filesystem::perms::unknown};
    std::filesystem::path symlinkTarget;
    bool valid{false};
};

bool captureTargetPreSnapshot(const std::filesystem::path& targetPath,
                              TargetPreSnapshot& snapOut,
                              std::string& errorOut) {
    snapOut = {};
    errorOut.clear();
    std::error_code lsEc;
    const auto lst = std::filesystem::symlink_status(targetPath, lsEc);
    if (lsEc && lsEc != std::errc::no_such_file_or_directory) {
        errorOut = "无法获取目标文件前快照 " + pathToUtf8(targetPath) + "：" + lsEc.message();
        return false;
    }
    if (lsEc == std::errc::no_such_file_or_directory ||
        lst.type() == std::filesystem::file_type::not_found) {
        snapOut.kind = TargetPreSnapshot::Kind::NotExisted;
        snapOut.valid = true;
        return true;
    }
    if (lst.type() == std::filesystem::file_type::symlink) {
        snapOut.kind = TargetPreSnapshot::Kind::Symlink;
        snapOut.linkId = linkEntryIdentityKey(targetPath);
        snapOut.physId = physicalFileIdentityKey(targetPath);
        std::error_code rlEc;
        snapOut.symlinkTarget = std::filesystem::read_symlink(targetPath, rlEc);
        if (rlEc) {
            errorOut = "无法读取符号链接目标 " + pathToUtf8(targetPath) + "：" + rlEc.message();
            return false;
        }
        snapOut.valid = true;
        return true;
    }
    if (lst.type() == std::filesystem::file_type::regular) {
        snapOut.kind = TargetPreSnapshot::Kind::RegularFile;
        snapOut.linkId = linkEntryIdentityKey(targetPath);
        snapOut.physId = physicalFileIdentityKey(targetPath);
        if (!snapOut.physId.has_value()) {
            errorOut = "无法读取既有目标物理身份 " + pathToUtf8(targetPath);
            return false;
        }
        std::error_code szEc;
        const auto sz = std::filesystem::file_size(targetPath, szEc);
        if (szEc) {
            errorOut = "无法读取既有目标大小 " + pathToUtf8(targetPath) + "：" + szEc.message();
            return false;
        }
        snapOut.fileSize = sz;
        snapOut.perms = lst.permissions();
        snapOut.valid = true;
        return true;
    }
    errorOut = std::string("拒绝覆盖非普通文件（") + specialFileTypeLabel(lst.type()) +
               "）：" + pathToUtf8(targetPath);
    return false;
}

bool verifyNoConcurrentChange(const std::filesystem::path& targetPath,
                              const TargetPreSnapshot& snap,
                              std::string& errorOut) {
    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::ConcurrentTargetReplace) {
        errorOut = "写前复核检测到目标已被并发替换（测试注入故障）：" + pathToUtf8(targetPath);
        return false;
    }
    TargetPreSnapshot now;
    if (!captureTargetPreSnapshot(targetPath, now, errorOut)) {
        return false;
    }
    if (now.kind != snap.kind) {
        errorOut = "写前复核检测到目标状态已并发变化，拒绝覆盖新对象：" + pathToUtf8(targetPath);
        return false;
    }
    if (snap.kind == TargetPreSnapshot::Kind::RegularFile) {
        if (now.physId != snap.physId || now.linkId != snap.linkId) {
            errorOut = "写前复核检测到目标物理身份已并发变化，拒绝覆盖新对象：" + pathToUtf8(targetPath);
            return false;
        }
    } else if (snap.kind == TargetPreSnapshot::Kind::Symlink) {
        if (now.linkId != snap.linkId || now.symlinkTarget != snap.symlinkTarget) {
            errorOut = "写前复核检测到符号链接目标已并发变化，拒绝覆盖新对象：" + pathToUtf8(targetPath);
            return false;
        }
    }
    return true;
}

bool verifyRestoredTarget(const std::filesystem::path& targetPath,
                          const TargetPreSnapshot& snap,
                          std::string& errorOut) {
    TargetPreSnapshot now;
    if (!captureTargetPreSnapshot(targetPath, now, errorOut)) {
        return false;
    }
    if (now.kind != snap.kind) {
        errorOut = "回退后类型不匹配";
        return false;
    }
    if (snap.kind == TargetPreSnapshot::Kind::NotExisted) {
        return true;
    }
    if (snap.kind == TargetPreSnapshot::Kind::Symlink) {
        if (now.symlinkTarget != snap.symlinkTarget) {
            errorOut = "回退后符号链接目标不匹配";
            return false;
        }
        return true;
    }
    if (now.physId != snap.physId || now.fileSize != snap.fileSize || now.perms != snap.perms) {
        errorOut = "回退后物理身份/大小/权限不匹配";
        return false;
    }
    return true;
}

} // namespace

std::optional<std::string> physicalFileIdentityKey(const std::filesystem::path& path) {
    if (path.empty()) return std::nullopt;
#ifdef _WIN32
    const std::wstring wide = path.wstring();
    if (wide.empty()) return std::nullopt;
    HANDLE h = ::CreateFileW(
        wide.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    struct Guard {
        HANDLE handle;
        ~Guard() { ::CloseHandle(handle); }
    } guard{h};

    FILE_ID_INFO fid{};
    if (::GetFileInformationByHandleEx(h, FileIdInfo, &fid, sizeof(fid))) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string key = "W128:" + std::to_string(static_cast<unsigned long long>(fid.VolumeSerialNumber)) + ":";
        key.reserve(key.size() + 32);
        for (unsigned char b : fid.FileId.Identifier) {
            key.push_back(kHex[(b >> 4) & 0x0Fu]);
            key.push_back(kHex[b & 0x0Fu]);
        }
        return key;
    }
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (::GetFileInformationByHandle(h, &bhfi)) {
        return "W64:" + std::to_string(static_cast<unsigned long>(bhfi.dwVolumeSerialNumber)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexHigh)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexLow));
    }
    return std::nullopt;
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0) {
        return "I:" + std::to_string(static_cast<unsigned long long>(st.st_dev)) +
               ":" + std::to_string(static_cast<unsigned long long>(st.st_ino));
    }
    return std::nullopt;
#endif
}

std::optional<std::string> linkEntryIdentityKey(const std::filesystem::path& path) {
    if (path.empty()) return std::nullopt;
#ifdef _WIN32
    const std::wstring wide = path.wstring();
    if (wide.empty()) return std::nullopt;
    HANDLE h = ::CreateFileW(
        wide.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    struct Guard {
        HANDLE handle;
        ~Guard() { ::CloseHandle(handle); }
    } guard{h};

    FILE_ID_INFO fid{};
    if (::GetFileInformationByHandleEx(h, FileIdInfo, &fid, sizeof(fid))) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string key = "WL128:" + std::to_string(static_cast<unsigned long long>(fid.VolumeSerialNumber)) + ":";
        key.reserve(key.size() + 32);
        for (unsigned char b : fid.FileId.Identifier) {
            key.push_back(kHex[(b >> 4) & 0x0Fu]);
            key.push_back(kHex[b & 0x0Fu]);
        }
        return key;
    }
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (::GetFileInformationByHandle(h, &bhfi)) {
        return "WL64:" + std::to_string(static_cast<unsigned long>(bhfi.dwVolumeSerialNumber)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexHigh)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexLow));
    }
    return std::nullopt;
#else
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
        return "L:" + std::to_string(static_cast<unsigned long long>(st.st_dev)) +
               ":" + std::to_string(static_cast<unsigned long long>(st.st_ino));
    }
    return std::nullopt;
#endif
}

std::string targetIdentityKeyForWrite(const std::filesystem::path& path) {
    if (path.empty()) return "E:";
    if (const auto phys = physicalFileIdentityKey(path)) {
        return *phys;
    }
    if (const auto danglingTarget = resolveDanglingSymlinkTarget(path)) {
        const auto anc = resolveTargetAnchorAndTail(*danglingTarget);
        std::filesystem::path tail;
        for (const auto& c : anc.tailComponents) tail /= pathFromUtf8(c);
        return "A:" + anc.existingAncestorPhysId + "/" + normalizeRelTailForKey(tail);
    }
    const auto anc = resolveTargetAnchorAndTail(path);
    std::filesystem::path tail;
    for (const auto& c : anc.tailComponents) tail /= pathFromUtf8(c);
    return "A:" + anc.existingAncestorPhysId + "/" + normalizeRelTailForKey(tail);
}

bool checkOutputPathPairConflict(const std::filesystem::path& a,
                                 const std::filesystem::path& b,
                                 std::string& reasonOut) {
    reasonOut.clear();
    if (a.empty() || b.empty()) return false;

    // 1. Direct existing physical identity OR symlink-entry identity collision
    const auto physA = physicalFileIdentityKey(a);
    const auto physB = physicalFileIdentityKey(b);
    if (physA.has_value() && physB.has_value() && *physA == *physB) {
        reasonOut = "两输出路径指向同一物理文件（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
        return true;
    }
    const auto linkA = linkEntryIdentityKey(a);
    const auto linkB = linkEntryIdentityKey(b);
    if (linkA.has_value() && linkB.has_value() && *linkA == *linkB) {
        reasonOut = "两输出路径指向同一目录项/符号链接（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
        return true;
    }

    // O(1) fast path: if BOTH paths resolve to distinct existing regular files (neither is a directory),
    // they cannot be volume-name-equivalent and neither can be an ancestor directory of the other.
    if (physA.has_value() && physB.has_value()) {
        std::error_code ecA, ecB;
        const auto stA = std::filesystem::status(a, ecA);
        const auto stB = std::filesystem::status(b, ecB);
        if (!ecA && stA.type() == std::filesystem::file_type::regular &&
            !ecB && stB.type() == std::filesystem::file_type::regular) {
            return false;
        }
    }

    // Also resolve dangling symlinks to their effective destinations
    const auto effA = resolveDanglingSymlinkTarget(a).value_or(a);
    const auto effB = resolveDanglingSymlinkTarget(b).value_or(b);

    const auto ancA = resolveTargetAnchorAndTail(effA);
    const auto ancB = resolveTargetAnchorAndTail(effB);

    if (ancA.parentIsNonDirectory) {
        reasonOut = "输出父路径不是有效目录：" + pathToUtf8(ancA.nonDirParentPath);
        return true;
    }
    if (ancB.parentIsNonDirectory) {
        reasonOut = "输出父路径不是有效目录：" + pathToUtf8(ancB.nonDirParentPath);
        return true;
    }

    // 2. Check whether an existing target A equals an existing ancestor directory of B (or vice versa)
    auto isAncestorDirOf = [](const std::optional<std::string>& targetId,
                              const std::filesystem::path& candidateAncestorDir) {
        if (!targetId.has_value()) return false;
        std::filesystem::path cur = candidateAncestorDir;
        for (int depth = 0; depth < 128 && !cur.empty(); ++depth) {
            if (const auto id = physicalFileIdentityKey(cur); id.has_value() && *id == *targetId) {
                return true;
            }
            const auto up = cur.parent_path();
            if (up == cur) break;
            cur = up;
        }
        return false;
    };
    if (isAncestorDirOf(physA, ancB.existingAncestorPath) ||
        isAncestorDirOf(physB, ancA.existingAncestorPath)) {
        reasonOut = "文件与父目录路径冲突（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
        return true;
    }

    // 3. Same existing ancestor directory: check component-by-component prefix / volume equivalence!
    if (ancA.existingAncestorPhysId == ancB.existingAncestorPhysId) {
        const std::size_t minLen = std::min(ancA.tailComponents.size(), ancB.tailComponents.size());
        if (minLen == 0) {
            reasonOut = "文件与目录路径冲突（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
            return true;
        }
        bool allPrefixMatch = true;
        std::string eqDetail;
        for (std::size_t k = 0; k < minLen; ++k) {
            const int eq = probeFilenameEquivalenceInDir(
                ancA.existingAncestorPath, ancA.tailComponents[k], ancB.tailComponents[k], eqDetail);
            if (eq < 0) {
                reasonOut = "无法排除潜在输出别名冲突（fail-closed）：" + eqDetail;
                return true;
            }
            if (eq == 0) {
                allPrefixMatch = false;
                break;
            }
        }
        if (allPrefixMatch) {
            if (ancA.tailComponents.size() == ancB.tailComponents.size()) {
                reasonOut = "多目标输出路径冲突（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) +
                            (eqDetail.empty() ? "）" : ("，" + eqDetail + "）"));
            } else {
                reasonOut = "多目标文件与父目录路径冲突（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
            }
            return true;
        }
    }

    // 4. Also check if `a` and `b` are directly in the same existing parent dir as a non-dangling symlink vs target
    if (a != effA || b != effB) {
        const auto rawAncA = resolveTargetAnchorAndTail(a);
        const auto rawAncB = resolveTargetAnchorAndTail(b);
        if (rawAncA.existingAncestorPhysId == rawAncB.existingAncestorPhysId &&
            !rawAncA.tailComponents.empty() && !rawAncB.tailComponents.empty()) {
            const std::size_t minLen = std::min(rawAncA.tailComponents.size(), rawAncB.tailComponents.size());
            bool allMatch = true;
            std::string eqDetail;
            for (std::size_t k = 0; k < minLen; ++k) {
                const int eq = probeFilenameEquivalenceInDir(
                    rawAncA.existingAncestorPath, rawAncA.tailComponents[k], rawAncB.tailComponents[k], eqDetail);
                if (eq < 0) {
                    reasonOut = "无法排除潜在链接输出冲突（fail-closed）：" + eqDetail;
                    return true;
                }
                if (eq == 0) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                reasonOut = "符号链接输出路径冲突（" + pathToUtf8(a) + " 与 " + pathToUtf8(b) + "）";
                return true;
            }
        }
    }

    return false;
}

bool pathsResolveToSameTarget(const std::filesystem::path& a,
                              const std::filesystem::path& b) {
    if (a.empty() || b.empty()) return false;
    const auto physA = physicalFileIdentityKey(a);
    const auto physB = physicalFileIdentityKey(b);
    if (physA.has_value() && physB.has_value()) {
        return *physA == *physB;
    }
    const auto linkA = linkEntryIdentityKey(a);
    const auto linkB = linkEntryIdentityKey(b);
    if (linkA.has_value() && linkB.has_value() && *linkA == *linkB) {
        return true;
    }
    const auto ancA = resolveTargetAnchorAndTail(resolveDanglingSymlinkTarget(a).value_or(a));
    const auto ancB = resolveTargetAnchorAndTail(resolveDanglingSymlinkTarget(b).value_or(b));
    if (ancA.existingAncestorPhysId != ancB.existingAncestorPhysId ||
        ancA.tailComponents.size() != ancB.tailComponents.size()) {
        return false;
    }
    std::string detail;
    for (std::size_t k = 0; k < ancA.tailComponents.size(); ++k) {
        if (probeFilenameEquivalenceInDir(ancA.existingAncestorPath, ancA.tailComponents[k],
                                          ancB.tailComponents[k], detail) <= 0) {
            return false;
        }
    }
    return true;
}

std::optional<std::filesystem::path>
findProtectedPathCollision(const std::filesystem::path& outputPath,
                           const std::vector<std::filesystem::path>& protectedPaths) {
    if (outputPath.empty() || protectedPaths.empty()) return std::nullopt;
    const auto outPhys = physicalFileIdentityKey(outputPath);
    const auto outLink = linkEntryIdentityKey(outputPath);

    bool outIsDir = false;
    if (outPhys.has_value()) {
        std::error_code stEc;
        const auto st = std::filesystem::status(outputPath, stEc);
        outIsDir = (!stEc && st.type() == std::filesystem::file_type::directory);
    }

    // Hoist anchor resolution ONCE outside the loop so O(N) protected paths stay O(1) per entry.
    const auto outAnc = resolveTargetAnchorAndTail(outputPath);
    const std::optional<std::string> nonDirParentPhys =
        outAnc.parentIsNonDirectory ? physicalFileIdentityKey(outAnc.nonDirParentPath) : std::nullopt;

    for (const auto& prot : protectedPaths) {
        if (prot.empty()) continue;
        const auto protPhys = physicalFileIdentityKey(prot);
        if (outPhys.has_value() && protPhys.has_value() && *protPhys == *outPhys) {
            return prot;
        }
        if (nonDirParentPhys.has_value() && protPhys.has_value() && *protPhys == *nonDirParentPhys) {
            return prot;
        }
        if (outLink.has_value()) {
            if (const auto protLink = linkEntryIdentityKey(prot); protLink.has_value() && *protLink == *outLink) {
                return prot;
            }
        }
        // Fast path:
        // - If `outputPath` exists as a non-directory and `prot` exists with a distinct physical ID,
        //   they cannot collide or have a parent-child relationship.
        // - If `outputPath` does NOT exist at all (neither regular/dir nor symlink) and `prot` DOES exist,
        //   real OS lookup (`physicalFileIdentityKey(outputPath)`) already proved `outputPath` is not an
        //   OS-equivalent alias of `prot`, and `nonDirParentPhys` already handled `prot/child`.
        if (protPhys.has_value() && !outIsDir && (outPhys.has_value() || !outLink.has_value())) {
            continue;
        }
        // Slow path only for directories, dangling symlinks, or non-existent protected targets.
        std::string conflictReason;
        if (checkOutputPathPairConflict(outputPath, prot, conflictReason)) {
            return prot;
        }
    }
    return std::nullopt;
}

bool checkTargetWritablePrecheck(const std::filesystem::path& targetPath,
                                 std::string& errorOut) {
    errorOut.clear();
    if (targetPath.empty()) {
        errorOut = "目标文件路径为空";
        return false;
    }

#ifdef _WIN32
    if (isWin32ReservedDeviceName(targetPath)) {
        errorOut = "目标路径为 Windows 保留设备或管道名称，禁止作为普通文件导出：" + pathToUtf8(targetPath);
        return false;
    }
#endif

    // Check anchored parent validity first (catches `existing_file/child.json` without creating anything)
    const auto anc = resolveTargetAnchorAndTail(targetPath);
    if (anc.parentIsNonDirectory) {
        errorOut = "输出父路径不是有效目录：" + pathToUtf8(anc.nonDirParentPath);
        return false;
    }

    // Non-blocking symlink_status check FIRST (never opens FIFOs, sockets, or devices!)
    std::error_code symEc;
    const auto symStatus = std::filesystem::symlink_status(targetPath, symEc);
    if (symEc && symEc != std::errc::no_such_file_or_directory) {
        errorOut = "无法检查目标文件状态 " + pathToUtf8(targetPath) + "：" + symEc.message();
        return false;
    }
    const bool entryExists = (!symEc && symStatus.type() != std::filesystem::file_type::not_found);
    if (entryExists &&
        symStatus.type() != std::filesystem::file_type::regular &&
        symStatus.type() != std::filesystem::file_type::symlink) {
        errorOut = std::string("拒绝覆盖非普通文件（类型：") + specialFileTypeLabel(symStatus.type()) +
                   "）：" + pathToUtf8(targetPath);
        return false;
    }

    std::error_code stEc;
    const auto targetStatus = std::filesystem::status(targetPath, stEc);
    const bool targetExists = (!stEc && targetStatus.type() != std::filesystem::file_type::not_found);
    if (targetExists && targetStatus.type() != std::filesystem::file_type::regular) {
        errorOut = std::string("目标路径解析为非普通文件（类型：") + specialFileTypeLabel(targetStatus.type()) +
                   "），禁止覆盖：" + pathToUtf8(targetPath);
        return false;
    }

    if (targetExists) {
#ifdef _WIN32
        const std::wstring wide = targetPath.wstring();
        const DWORD attrs = ::GetFileAttributesW(wide.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                errorOut = "目标路径是目录，不能作为输出文件覆盖：" + pathToUtf8(targetPath);
                return false;
            }
            if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                errorOut = "拒绝覆盖只读目标文件：" + pathToUtf8(targetPath);
                return false;
            }
        }
        // Check file type non-destructively (rejects pipes/char devices without writing)
        HANDLE hMeta = ::CreateFileW(
            wide.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (hMeta != INVALID_HANDLE_VALUE) {
            const DWORD ftype = ::GetFileType(hMeta);
            ::CloseHandle(hMeta);
            if (ftype != FILE_TYPE_DISK) {
                errorOut = "目标路径不是普通磁盘文件（Win32 文件类型 " + std::to_string(ftype) +
                           "），禁止覆盖：" + pathToUtf8(targetPath);
                return false;
            }
        }
        // Non-destructive effective ACL write check (does not truncate or alter metadata/permissions)
        HANDLE h = ::CreateFileW(
            wide.c_str(),
            FILE_WRITE_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD lastErr = ::GetLastError();
            if (lastErr == ERROR_ACCESS_DENIED || lastErr == ERROR_SHARING_VIOLATION ||
                lastErr == ERROR_WRITE_PROTECT) {
                errorOut = "拒绝覆盖无有效写权限的目标文件：" + pathToUtf8(targetPath) +
                           "（Win32 错误码 " + std::to_string(lastErr) + "）";
                return false;
            }
        } else {
            ::CloseHandle(h);
        }
#else
        if (::access(targetPath.c_str(), W_OK) != 0) {
            const int saved = errno;
            errorOut = "拒绝覆盖无有效写权限的目标文件：" + pathToUtf8(targetPath) +
                       "（" + std::strerror(saved) + "）";
            return false;
        }
        if (targetStatus.type() == std::filesystem::file_type::regular) {
            const auto perms = targetStatus.permissions();
            const bool anyWritePerm =
                (perms & (std::filesystem::perms::owner_write |
                          std::filesystem::perms::group_write |
                          std::filesystem::perms::others_write)) != std::filesystem::perms::none;
            if (!anyWritePerm) {
                errorOut = "拒绝覆盖只读目标文件：" + pathToUtf8(targetPath);
                return false;
            }
        }
#endif
    }

    // Check nearest existing parent/ancestor directory writability (needed for sibling temp file & rename).
    const std::filesystem::path ancestor = anc.existingAncestorPath;
    if (!ancestor.empty()) {
        std::error_code aEc;
        const auto aSt = std::filesystem::status(ancestor, aEc);
        if (aEc || aSt.type() != std::filesystem::file_type::directory) {
            errorOut = "输出父路径不是有效目录：" + pathToUtf8(ancestor);
            return false;
        }
#ifdef _WIN32
        HANDLE hDir = ::CreateFileW(
            ancestor.wstring().c_str(),
            FILE_ADD_FILE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (hDir == INVALID_HANDLE_VALUE) {
            const DWORD lastErr = ::GetLastError();
            if (lastErr == ERROR_ACCESS_DENIED || lastErr == ERROR_WRITE_PROTECT) {
                errorOut = "输出父目录不可写：" + pathToUtf8(ancestor) +
                           "（Win32 错误码 " + std::to_string(lastErr) + "）";
                return false;
            }
        } else {
            ::CloseHandle(hDir);
        }
#else
        if (::access(ancestor.c_str(), W_OK | X_OK) != 0) {
            const int saved = errno;
            errorOut = "输出父目录不可写：" + pathToUtf8(ancestor) +
                       "（" + std::strerror(saved) + "）";
            return false;
        }
#endif
    }

    return true;
}

bool atomicWriteFile(const std::filesystem::path& targetPath,
                     std::string_view content,
                     std::string& errorOut) {
    if (!checkTargetWritablePrecheck(targetPath, errorOut)) {
        return false;
    }
    TargetPreSnapshot snap;
    if (!captureTargetPreSnapshot(targetPath, snap, errorOut)) {
        return false;
    }
    std::filesystem::path tempPath;
    if (!stageTempFilePayload(targetPath, content, tempPath, nullptr, errorOut)) {
        return false;
    }
    if (!verifyNoConcurrentChange(targetPath, snap, errorOut)) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        return false;
    }
    return replaceTempOntoTarget(tempPath, targetPath, /*isRollback=*/false, errorOut);
}

bool atomicWriteFilesBatch(const std::vector<StagedFileWrite>& writes,
                           std::string& errorOut) {
    errorOut.clear();
    if (writes.empty()) return true;

    // Phase 1: Unified non-destructive pre-check across ALL targets AND all target pairs
    // BEFORE creating any directory, temp file, or backup.
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string preErr;
        if (!checkTargetWritablePrecheck(writes[i].targetPath, preErr)) {
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + preErr;
            return false;
        }
        for (std::size_t j = i + 1; j < writes.size(); ++j) {
            std::string conflictReason;
            if (checkOutputPathPairConflict(writes[i].targetPath, writes[j].targetPath, conflictReason)) {
                errorOut = "多目标输出路径冲突（" + writes[i].label + " 与 " + writes[j].label +
                           "）：" + conflictReason;
                return false;
            }
        }
    }

    // Phase 2: Snapshot pre-commit identity & stage ALL payloads into sibling temp files
    // BEFORE moving or overwriting ANY existing target.
    struct StagedItem {
        std::filesystem::path tempPath;
        std::filesystem::path backupPath;
        TargetPreSnapshot snap;
        bool backedUp{false};
        bool committed{false};
    };
    std::vector<StagedItem> staged(writes.size());
    std::vector<std::filesystem::path> createdDirs;

    auto cleanupUncommittedTemps = [&]() {
        for (auto& s : staged) {
            if (!s.committed && !s.tempPath.empty()) {
                std::error_code rmEc;
                std::filesystem::remove(s.tempPath, rmEc);
                s.tempPath.clear();
            }
        }
    };
    auto cleanupCreatedEmptyDirs = [&]() {
        for (auto it = createdDirs.rbegin(); it != createdDirs.rend(); ++it) {
            std::error_code rmEc;
            std::filesystem::remove(*it, rmEc); // removes only if empty
        }
    };

    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string snapErr;
        if (!captureTargetPreSnapshot(writes[i].targetPath, staged[i].snap, snapErr)) {
            cleanupUncommittedTemps();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + snapErr;
            return false;
        }
        std::string stageErr;
        if (!stageTempFilePayload(writes[i].targetPath, writes[i].content, staged[i].tempPath,
                                  &createdDirs, stageErr)) {
            cleanupUncommittedTemps();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + stageErr;
            return false;
        }
    }

    // Rollback helper for Phase 3a/3b: restores backed-up & committed items in reverse order,
    // verifies every restoration, NEVER deletes an unverified sole backup, and returns exact counts.
    auto rollbackFrom = [&](std::size_t maxCount,
                            std::size_t& okCountOut,
                            std::size_t& failCountOut,
                            std::vector<std::string>& preservedBackupsOut) {
        okCountOut = 0;
        failCountOut = 0;
        preservedBackupsOut.clear();
        for (std::size_t k = maxCount; k > 0; --k) {
            const std::size_t idx = k - 1;
            const bool touched = staged[idx].committed || staged[idx].backedUp;
            if (!touched) continue;

            bool rbOk = false;
            std::string rbDetail;
            if (staged[idx].snap.kind == TargetPreSnapshot::Kind::NotExisted) {
                if (detail::queryInjectedRollbackFailure(writes[idx].targetPath)) {
                    rbOk = false;
                    rbDetail = "测试注入回退删除失败";
                } else {
                    std::error_code rmEc;
                    std::filesystem::remove(writes[idx].targetPath, rmEc);
                    rbOk = !rmEc && verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, rbDetail);
                }
            } else if (staged[idx].backedUp && !staged[idx].backupPath.empty()) {
                if (replaceTempOntoTarget(staged[idx].backupPath, writes[idx].targetPath, /*isRollback=*/true, rbDetail) &&
                    verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, rbDetail)) {
                    staged[idx].backupPath.clear();
                    staged[idx].backedUp = false;
                    rbOk = true;
                } else {
                    rbOk = false;
                    // CRITICAL RF01 INVARIANT: NEVER delete sole backup when rollback fails or is unverified!
                    if (!staged[idx].backupPath.empty()) {
                        preservedBackupsOut.push_back(
                            pathToUtf8(writes[idx].targetPath) + " <- 保留备份：" +
                            pathToUtf8(staged[idx].backupPath));
                    }
                }
            } else {
                rbOk = false;
                rbDetail = "缺少可靠原件备份";
            }

            if (rbOk) ++okCountOut;
            else ++failCountOut;
        }
    };

    // Phase 3a: Re-verify pre-commit identity AND create reliable same-volume backups of ALL
    // existing targets BEFORE overwriting ANY target!
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string concErr;
        if (!verifyNoConcurrentChange(writes[i].targetPath, staged[i].snap, concErr)) {
            cleanupUncommittedTemps();
            std::size_t rbOk = 0, rbFail = 0;
            std::vector<std::string> preserved;
            rollbackFrom(i, rbOk, rbFail, preserved);
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + concErr;
            if (rbOk > 0 || rbFail > 0) {
                errorOut += "（写前恢复：已恢复 " + std::to_string(rbOk) +
                            " 项，回退失败 " + std::to_string(rbFail) + " 项）";
            }
            for (const auto& p : preserved) errorOut += "；" + p;
            return false;
        }
        if (staged[i].snap.kind != TargetPreSnapshot::Kind::NotExisted) {
            std::string bakErr;
            if (!createUniqueSiblingBackup(writes[i].targetPath, staged[i].backupPath, bakErr)) {
                cleanupUncommittedTemps();
                std::size_t rbOk = 0, rbFail = 0;
                std::vector<std::string> preserved;
                rollbackFrom(i, rbOk, rbFail, preserved);
                cleanupCreatedEmptyDirs();
                errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + bakErr;
                if (rbOk > 0 || rbFail > 0) {
                    errorOut += "（备份中止回退：已恢复 " + std::to_string(rbOk) +
                                " 项，回退失败 " + std::to_string(rbFail) + " 项）";
                }
                for (const auto& p : preserved) errorOut += "；" + p;
                return false;
            }
            staged[i].backedUp = true;
        }
    }

    // Phase 3b: Commit all staged temp files; if ANY commit fails mid-batch, roll back ALL
    // backed-up and committed targets in reverse order and verify every single restoration.
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string repErr;
        if (!replaceTempOntoTarget(staged[i].tempPath, writes[i].targetPath, /*isRollback=*/false, repErr)) {
            staged[i].tempPath.clear();
            cleanupUncommittedTemps();

            std::size_t rbOk = 0, rbFail = 0;
            std::vector<std::string> preserved;
            // Roll back ALL items (both already-committed [0..i-1] AND backed-up [i..n-1]!)
            rollbackFrom(writes.size(), rbOk, rbFail, preserved);
            cleanupCreatedEmptyDirs();

            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + repErr +
                       "（多目标提交中途回退：已恢复 " + std::to_string(rbOk) +
                       " 项，回退失败 " + std::to_string(rbFail) + " 项";
            if (!preserved.empty()) {
                errorOut += "；未确认恢复的原件备份已安全保留，可手工移回：";
                for (std::size_t p = 0; p < preserved.size(); ++p) {
                    if (p > 0) errorOut += " | ";
                    errorOut += preserved[p];
                }
            }
            errorOut += "）";
            return false;
        }
        staged[i].committed = true;
        staged[i].tempPath.clear();
    }

    // All targets committed cleanly! Now remove the temporary same-volume backups.
    for (auto& s : staged) {
        if (s.backedUp && !s.backupPath.empty()) {
            std::error_code rmEc;
            std::filesystem::remove(s.backupPath, rmEc);
            s.backupPath.clear();
            s.backedUp = false;
        }
    }
    return true;
}

} // namespace fpga::core
