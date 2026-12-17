#include "core/safe_file_io.h"
#include "core/platform_path.h"

#include <algorithm>
#include <array>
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

// Self-contained FIPS 180-4 SHA-256 (works identically under Rust ON & OFF on macOS/Windows).
std::string sha256Bytes(std::string_view data) {
    static constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffaU, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    auto rotr = [](std::uint32_t x, unsigned n) noexcept -> std::uint32_t {
        return (x >> n) | (x << (32u - n));
    };
    std::array<std::uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    auto processBlock = [&](const std::uint8_t* blk) {
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(blk[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    const std::uint8_t* ptr = reinterpret_cast<const std::uint8_t*>(data.data());
    std::size_t rem = data.size();
    while (rem >= 64) {
        processBlock(ptr);
        ptr += 64;
        rem -= 64;
    }
    std::array<std::uint8_t, 128> tail{};
    if (rem > 0) std::memcpy(tail.data(), ptr, rem);
    tail[rem] = 0x80u;
    const std::size_t padBlocks = (rem + 1 + 8 <= 64) ? 1 : 2;
    const std::uint64_t bitLen = static_cast<std::uint64_t>(data.size()) * 8ULL;
    const std::size_t lenOff = padBlocks * 64 - 8;
    for (int i = 0; i < 8; ++i) {
        tail[lenOff + i] = static_cast<std::uint8_t>((bitLen >> (56 - i * 8)) & 0xFFu);
    }
    processBlock(tail.data());
    if (padBlocks == 2) processBlock(tail.data() + 64);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (std::uint32_t v : h) {
        for (int s = 28; s >= 0; s -= 4) hex.push_back(kHex[(v >> s) & 0xFu]);
    }
    return hex;
}

enum class FileReadStatus { Ok, AccessDenied, IoError };

FileReadStatus readRegularFileExactNoFollow(const std::filesystem::path& path,
                                            std::string& bytesOut,
                                            std::uintmax_t& fstatSizeOut,
                                            std::string& errOut) {
    bytesOut.clear();
    fstatSizeOut = 0;
    errOut.clear();
#ifdef _WIN32
    HANDLE h = ::CreateFileW(
        path.wstring().c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_ACCESS_DENIED) {
            errOut = "无读权限（Win32 ERROR_ACCESS_DENIED）";
            return FileReadStatus::AccessDenied;
        }
        errOut = "打开原件读取失败（Win32 错误码 " + std::to_string(e) + "）";
        return FileReadStatus::IoError;
    }
    struct Guard { HANDLE h; ~Guard() { ::CloseHandle(h); } } g{h};
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        errOut = "读取原件大小失败";
        return FileReadStatus::IoError;
    }
    fstatSizeOut = static_cast<std::uintmax_t>(sz.QuadPart);
    bytesOut.reserve(static_cast<std::size_t>(std::min<std::uintmax_t>(fstatSizeOut, 64ULL << 20)));
    char buf[65536];
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
            errOut = "读取原件失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
            return FileReadStatus::IoError;
        }
        if (got == 0) break;
        bytesOut.append(buf, got);
    }
    if (bytesOut.size() != fstatSizeOut) {
        errOut = "读取原件发生短读或并发大小变化";
        return FileReadStatus::IoError;
    }
    return FileReadStatus::Ok;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        const int saved = errno;
        if (saved == EACCES || saved == EPERM) {
            errOut = std::string("无读权限：") + std::strerror(saved);
            return FileReadStatus::AccessDenied;
        }
        errOut = std::string("打开原件读取失败：") + std::strerror(saved);
        return FileReadStatus::IoError;
    }
    struct Guard { int fd; ~Guard() { ::close(fd); } } g{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        errOut = "fstat 校验原件非普通文件";
        return FileReadStatus::IoError;
    }
    fstatSizeOut = static_cast<std::uintmax_t>(st.st_size);
    bytesOut.reserve(static_cast<std::size_t>(std::min<std::uintmax_t>(fstatSizeOut, 64ULL << 20)));
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            errOut = std::string("读取原件失败：") + std::strerror(errno);
            return FileReadStatus::IoError;
        }
        if (n == 0) break;
        bytesOut.append(buf, static_cast<std::size_t>(n));
    }
    if (bytesOut.size() != fstatSizeOut) {
        errOut = "读取原件发生短读或并发大小变化";
        return FileReadStatus::IoError;
    }
    return FileReadStatus::Ok;
#endif
}

// Atomic EXCLUSIVE move (`src -> dst`) that NEVER overwrites an existing target!
// Sets `isConflictOut = true` when `dst` already exists (concurrently created object!).
bool moveExclusiveNoReplace(const std::filesystem::path& src,
                            const std::filesystem::path& dst,
                            bool& isConflictOut,
                            std::string& errorOut) {
    isConflictOut = false;
    errorOut.clear();
#ifdef _WIN32
    // MoveFileExW WITHOUT MOVEFILE_REPLACE_EXISTING atomically fails if `dst` already exists!
    if (::MoveFileExW(src.wstring().c_str(), dst.wstring().c_str(), MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    const DWORD lastErr = ::GetLastError();
    if (lastErr == ERROR_ALREADY_EXISTS || lastErr == ERROR_FILE_EXISTS) {
        isConflictOut = true;
        errorOut = "原子排他提交检测到目标位置已被并发新建对象占用，拒绝覆盖：" + pathToUtf8(dst);
        return false;
    }
    errorOut = "原子排他移动失败 " + pathToUtf8(dst) + "（Win32 错误码 " + std::to_string(lastErr) + "）";
    return false;
#elif defined(__APPLE__)
    if (::renamex_np(src.c_str(), dst.c_str(), RENAME_EXCL) == 0) {
        return true;
    }
    const int saved = errno;
    if (saved == EEXIST) {
        isConflictOut = true;
        errorOut = "原子排他提交（RENAME_EXCL）检测到目标位置已被并发新建对象占用，拒绝覆盖：" + pathToUtf8(dst);
        return false;
    }
    if (saved == ENOTSUP || saved == EINVAL) {
        errorOut = "当前文件系统不支持 RENAME_EXCL 原子排他提交，安全拒绝以防覆盖并发对象：" + pathToUtf8(dst);
        return false;
    }
    errorOut = "原子排他移动失败 " + pathToUtf8(dst) + "：" + std::strerror(saved);
    return false;
#else
    if (::link(src.c_str(), dst.c_str()) == 0) {
        if (::unlink(src.c_str()) != 0) {
            const int saved = errno;
            errorOut = "排他链接后清理源临时路径失败：" + std::string(std::strerror(saved));
            return false;
        }
        return true;
    }
    const int saved = errno;
    if (saved == EEXIST) {
        isConflictOut = true;
        errorOut = "原子排他提交检测到目标位置已被并发新建对象占用，拒绝覆盖：" + pathToUtf8(dst);
        return false;
    }
    errorOut = "原子排他移动失败 " + pathToUtf8(dst) + "：" + std::strerror(saved);
    return false;
#endif
}

bool commitTempExclusiveOntoTarget(const std::filesystem::path& tempPath,
                                   const std::filesystem::path& targetPath,
                                   bool& isConflictOut,
                                   std::string& errorOut) {
    isConflictOut = false;
    errorOut.clear();
    const AtomicWriteFault inj = detail::queryInjectedAtomicWriteFault(targetPath);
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
    if (!moveExclusiveNoReplace(tempPath, targetPath, isConflictOut, errorOut)) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        return false;
    }
    return true;
}

struct TargetPreSnapshot {
    enum class Kind { NotExisted, RegularFile, Symlink };
    Kind kind{Kind::NotExisted};
    std::optional<std::string> parentDirPhysId;
    std::optional<std::string> linkId;
    std::optional<std::string> physId;
    std::uintmax_t fileSize{0};
    std::filesystem::file_time_type mtime{};
    std::filesystem::perms perms{std::filesystem::perms::unknown};
    std::filesystem::path symlinkTarget;
    bool contentDigestKnown{false};
    std::string contentSha256;
    bool valid{false};
};

std::filesystem::path effectiveParentDir(const std::filesystem::path& p) {
    return p.has_parent_path() ? p.parent_path() : std::filesystem::path(".");
}

bool captureTargetPreSnapshot(const std::filesystem::path& targetPath,
                              TargetPreSnapshot& snapOut,
                              std::string& errorOut) {
    snapOut = {};
    errorOut.clear();
    snapOut.parentDirPhysId = physicalFileIdentityKey(effectiveParentDir(targetPath));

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
        std::error_code szEc, mtEc;
        const auto sz = std::filesystem::file_size(targetPath, szEc);
        if (szEc) {
            errorOut = "无法读取既有目标大小 " + pathToUtf8(targetPath) + "：" + szEc.message();
            return false;
        }
        snapOut.mtime = std::filesystem::last_write_time(targetPath, mtEc);
        snapOut.fileSize = sz;
        snapOut.perms = lst.permissions();
        snapOut.valid = true;
        return true;
    }
    errorOut = std::string("拒绝覆盖非普通文件（") + specialFileTypeLabel(lst.type()) +
               "）：" + pathToUtf8(targetPath);
    return false;
}

bool verifyParentDirUnchanged(const std::filesystem::path& targetPath,
                              const TargetPreSnapshot& snap,
                              std::string& errorOut) {
    if (!snap.parentDirPhysId.has_value()) return true;
    const auto curParentId = physicalFileIdentityKey(effectiveParentDir(targetPath));
    if (!curParentId.has_value() || *curParentId != *snap.parentDirPhysId) {
        errorOut = "检测到输出父目录已被并发替换或重定向，拒绝继续危险操作：" + pathToUtf8(effectiveParentDir(targetPath));
        return false;
    }
    return true;
}

bool captureStableContentDigestAndCopy(const std::filesystem::path& targetPath,
                                       TargetPreSnapshot& snap,
                                       std::filesystem::path& snapCopyPathOut,
                                       std::string& errorOut) {
    snapCopyPathOut.clear();
    snap.contentDigestKnown = false;
    snap.contentSha256.clear();
    if (snap.kind != TargetPreSnapshot::Kind::RegularFile) return true;

    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::BackupShortRead) {
        errorOut = "备份校验失败（测试注入故障：模拟原件短读/不完整备份）";
        return false;
    }

    std::string bytes;
    std::uintmax_t readSize = 0;
    std::string readErr;
    const FileReadStatus rs = readRegularFileExactNoFollow(targetPath, bytes, readSize, readErr);
    if (rs == FileReadStatus::AccessDenied) {
        // Unreadable existing file (e.g. 0200 / NTFS Deny-Read): do NOT escalate perms or treat as empty!
        // Mark contentDigestKnown = false so rollback explicitly distinguishes object-only restore.
        snap.contentDigestKnown = false;
        return true;
    }
    if (rs != FileReadStatus::Ok) {
        errorOut = "采集原件稳定内容快照失败：" + readErr;
        return false;
    }

    // Re-check identity, size, and mtime after read to detect concurrent mutation during capture!
    TargetPreSnapshot postRead;
    std::string postErr;
    if (!captureTargetPreSnapshot(targetPath, postRead, postErr) ||
        postRead.kind != TargetPreSnapshot::Kind::RegularFile ||
        postRead.physId != snap.physId ||
        postRead.linkId != snap.linkId ||
        postRead.fileSize != readSize ||
        postRead.fileSize != snap.fileSize ||
        postRead.mtime != snap.mtime) {
        errorOut = "检测到原件在快照采集期间被外部并发修改，拒绝冒认稳定快照：" + pathToUtf8(targetPath);
        return false;
    }

    snap.contentSha256 = sha256Bytes(bytes);
    snap.contentDigestKnown = true;

    // Stage an independent sibling snapshot copy (`.fpga_snap_*`) so even if an external open FD
    // later mutates the renamed backup inode (OLD -> NEW), BOTH OLD and NEW remain preserved!
    const std::filesystem::path parentDir = effectiveParentDir(targetPath);
    const std::string baseName = pathToUtf8(targetPath.filename());
    const std::filesystem::path snapFakeTarget = parentDir / pathFromUtf8(baseName + ".fpga_snap_holder");
    std::string copyErr;
    std::filesystem::path stagedCopy;
    if (!stageTempFilePayload(snapFakeTarget, bytes, stagedCopy, nullptr, copyErr)) {
        errorOut = "创建原件独立快照副本失败：" + copyErr;
        return false;
    }
    const std::filesystem::path snapPath = parentDir / pathFromUtf8("." + baseName + ".fpga_snap_" + uniqueToken());
    bool isConf = false;
    if (!moveExclusiveNoReplace(stagedCopy, snapPath, isConf, copyErr)) {
        std::error_code rmEc;
        std::filesystem::remove(stagedCopy, rmEc);
        errorOut = "落盘原件独立快照副本失败：" + copyErr;
        return false;
    }
    snapCopyPathOut = snapPath;
    return true;
}

bool verifyFileContentSha256(const std::filesystem::path& path,
                             const std::string& expectedSha256,
                             std::string& detailOut) {
    std::string bytes;
    std::uintmax_t sz = 0;
    std::string readErr;
    const FileReadStatus rs = readRegularFileExactNoFollow(path, bytes, sz, readErr);
    if (rs != FileReadStatus::Ok) {
        detailOut = "无法校验内容指纹：" + readErr;
        return false;
    }
    const std::string actual = sha256Bytes(bytes);
    if (actual != expectedSha256) {
        detailOut = "内容 SHA-256 已被外部修改（预期 " + expectedSha256.substr(0, 12) +
                    "，实际 " + actual.substr(0, 12) + "）";
        return false;
    }
    return true;
}

bool verifyNoConcurrentChange(const std::filesystem::path& targetPath,
                              const TargetPreSnapshot& snap,
                              std::string& errorOut) {
    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::ConcurrentTargetReplace) {
        errorOut = "写前复核检测到目标已被并发替换（测试注入故障）：" + pathToUtf8(targetPath);
        return false;
    }
    if (!verifyParentDirUnchanged(targetPath, snap, errorOut)) {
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
        if (now.physId != snap.physId || now.linkId != snap.linkId || now.fileSize != snap.fileSize) {
            errorOut = "写前复核检测到目标物理身份或大小已并发变化，拒绝覆盖新对象：" + pathToUtf8(targetPath);
            return false;
        }
        if (snap.contentDigestKnown) {
            std::string shaErr;
            if (!verifyFileContentSha256(targetPath, snap.contentSha256, shaErr)) {
                errorOut = "写前复核检测到原件内容已并发修改：" + shaErr;
                return false;
            }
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
                          bool verifyContentDigest,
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
    if (verifyContentDigest && snap.contentDigestKnown) {
        if (!verifyFileContentSha256(targetPath, snap.contentSha256, errorOut)) {
            return false;
        }
    }
    return true;
}

bool targetMatchesOwnedTemp(const std::filesystem::path& targetPath,
                            const std::optional<std::string>& ownedPhysId,
                            const std::optional<std::string>& ownedLinkId,
                            const std::string& ownedPayloadSha256,
                            std::string& detailOut) {
    const auto curPhys = physicalFileIdentityKey(targetPath);
    const auto curLink = linkEntryIdentityKey(targetPath);
    if (!ownedPhysId.has_value() || !curPhys.has_value() || *curPhys != *ownedPhysId) {
        detailOut = "目标物理身份不属于本事务提交对象（已被外部替换）";
        return false;
    }
    if (ownedLinkId.has_value() && curLink.has_value() && *curLink != *ownedLinkId) {
        detailOut = "目标目录项不属于本事务提交对象（已被外部替换）";
        return false;
    }
    return verifyFileContentSha256(targetPath, ownedPayloadSha256, detailOut);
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
    StagedFileWrite single{"目标文件", targetPath, std::string(content)};
    return atomicWriteFilesBatch({std::move(single)}, errorOut, nullptr);
}

bool atomicWriteFilesBatch(const std::vector<StagedFileWrite>& writes,
                           std::string& errorOut,
                           BatchWriteSummary* summaryOut) {
    errorOut.clear();
    BatchWriteSummary localSummary{};
    localSummary.totalTargets = writes.size();
    auto finish = [&](bool ok) {
        if (summaryOut) *summaryOut = localSummary;
        return ok;
    };
    if (writes.empty()) return finish(true);

    // Phase 1: Unified non-destructive pre-check across ALL targets AND all target pairs
    // BEFORE creating any directory, temp file, snapshot, or backup.
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string preErr;
        if (!checkTargetWritablePrecheck(writes[i].targetPath, preErr)) {
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + preErr;
            localSummary.untouched = writes.size();
            return finish(false);
        }
        for (std::size_t j = i + 1; j < writes.size(); ++j) {
            std::string conflictReason;
            if (checkOutputPathPairConflict(writes[i].targetPath, writes[j].targetPath, conflictReason)) {
                errorOut = "多目标输出路径冲突（" + writes[i].label + " 与 " + writes[j].label +
                           "）：" + conflictReason;
                localSummary.untouched = writes.size();
                return finish(false);
            }
        }
    }

    // Phase 2: Snapshot pre-commit identity, capture stable readable content digest + sibling copy,
    // and stage ALL payloads into unique sibling temp files BEFORE touching ANY target.
    struct StagedItem {
        std::filesystem::path tempPath;
        std::optional<std::string> tempPhysId;
        std::optional<std::string> tempLinkId;
        std::string payloadSha256;
        std::filesystem::path backupPath;
        std::filesystem::path snapshotCopyPath;
        TargetPreSnapshot snap;
        bool backedUp{false};
        bool committed{false};
        bool conflictTriggeredOnSelf{false};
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
    auto cleanupAllSnapshotCopies = [&]() {
        for (auto& s : staged) {
            if (!s.snapshotCopyPath.empty()) {
                std::error_code rmEc;
                std::filesystem::remove(s.snapshotCopyPath, rmEc);
                if (rmEc) {
                    localSummary.cleanupWarnings.push_back(
                        "清理临时快照副本失败：" + pathToUtf8(s.snapshotCopyPath) + "（" + rmEc.message() + "）");
                }
                s.snapshotCopyPath.clear();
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
            cleanupAllSnapshotCopies();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + snapErr;
            localSummary.untouched = writes.size();
            return finish(false);
        }
        std::string stageErr;
        if (!stageTempFilePayload(writes[i].targetPath, writes[i].content, staged[i].tempPath,
                                  &createdDirs, stageErr)) {
            cleanupUncommittedTemps();
            cleanupAllSnapshotCopies();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + stageErr;
            localSummary.untouched = writes.size();
            return finish(false);
        }
        // Record parent directory identity AFTER ensuring parent directory exists
        if (!staged[i].snap.parentDirPhysId.has_value()) {
            staged[i].snap.parentDirPhysId = physicalFileIdentityKey(effectiveParentDir(writes[i].targetPath));
        }
        staged[i].tempPhysId = physicalFileIdentityKey(staged[i].tempPath);
        staged[i].tempLinkId = linkEntryIdentityKey(staged[i].tempPath);
        staged[i].payloadSha256 = sha256Bytes(writes[i].content);

        if (staged[i].snap.kind == TargetPreSnapshot::Kind::RegularFile) {
            std::string digErr;
            if (!captureStableContentDigestAndCopy(writes[i].targetPath, staged[i].snap,
                                                   staged[i].snapshotCopyPath, digErr)) {
                cleanupUncommittedTemps();
                cleanupAllSnapshotCopies();
                cleanupCreatedEmptyDirs();
                errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + digErr;
                localSummary.untouched = writes.size();
                return finish(false);
            }
        }
    }

    auto formatAccounting = [&]() -> std::string {
        std::string msg = "（事务回退对账：已验证恢复 " + std::to_string(localSummary.verifiedRestored) +
                          " 项，仅对象归位且内容未确认 " + std::to_string(localSummary.objectRestoredContentUnverified) +
                          " 项，并发冲突 " + std::to_string(localSummary.conflictDetected) +
                          " 项，回退失败 " + std::to_string(localSummary.rollbackFailed) +
                          " 项，未触及 " + std::to_string(localSummary.untouched) +
                          " 项，合计 " + std::to_string(localSummary.totalTargets) + " 项";
        if (!localSummary.preservedRecoveryMaterials.empty()) {
            msg += "；保留备份/恢复材料：";
            for (std::size_t p = 0; p < localSummary.preservedRecoveryMaterials.size(); ++p) {
                if (p > 0) msg += " | ";
                msg += localSummary.preservedRecoveryMaterials[p];
            }
        }
        if (!localSummary.cleanupWarnings.empty()) {
            msg += "；清理提示：";
            for (std::size_t w = 0; w < localSummary.cleanupWarnings.size(); ++w) {
                if (w > 0) msg += " | ";
                msg += localSummary.cleanupWarnings[w];
            }
        }
        msg += "）";
        return msg;
    };

    // Ownership-verified reverse rollback across ALL writes[0..n-1] so accounting always reconciles to totalTargets!
    auto rollbackAllItems = [&]() {
        localSummary.verifiedRestored = 0;
        localSummary.objectRestoredContentUnverified = 0;
        localSummary.conflictDetected = 0;
        localSummary.rollbackFailed = 0;
        localSummary.untouched = 0;
        localSummary.preservedRecoveryMaterials.clear();

        auto preserveBackupAndSnap = [&](std::size_t idx, const std::string& note) {
            if (!staged[idx].backupPath.empty()) {
                localSummary.preservedRecoveryMaterials.push_back(
                    pathToUtf8(writes[idx].targetPath) + " [" + note + "] <- 保留备份：" +
                    pathToUtf8(staged[idx].backupPath));
            }
            if (!staged[idx].snapshotCopyPath.empty()) {
                localSummary.preservedRecoveryMaterials.push_back(
                    pathToUtf8(writes[idx].targetPath) + " [" + note + "] <- 保留原始快照：" +
                    pathToUtf8(staged[idx].snapshotCopyPath));
            }
        };

        for (std::size_t k = writes.size(); k > 0; --k) {
            const std::size_t idx = k - 1;
            const bool touched = staged[idx].committed || staged[idx].backedUp;
            if (!touched) {
                if (staged[idx].conflictTriggeredOnSelf) {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "提交并发冲突");
                } else {
                    ++localSummary.untouched;
                    if (!staged[idx].snapshotCopyPath.empty()) {
                        std::error_code rmEc;
                        std::filesystem::remove(staged[idx].snapshotCopyPath, rmEc);
                        if (rmEc) {
                            localSummary.cleanupWarnings.push_back(
                                "清理未触及目标快照失败：" + pathToUtf8(staged[idx].snapshotCopyPath));
                        }
                        staged[idx].snapshotCopyPath.clear();
                    }
                }
                continue;
            }

            detail::notifyTransactionSyncPoint(TransactionSyncPoint::BeforeRollbackItem, writes[idx].targetPath);

            // 1. Check parent directory identity before ANY destructive rollback operation!
            std::string parentErr;
            if (!verifyParentDirUnchanged(writes[idx].targetPath, staged[idx].snap, parentErr)) {
                ++localSummary.conflictDetected;
                preserveBackupAndSnap(idx, "父目录变更");
                continue;
            }

            // 2. Originally NotExisted target
            if (staged[idx].snap.kind == TargetPreSnapshot::Kind::NotExisted) {
                if (!staged[idx].committed) {
                    // Never committed by us; if someone else created a file there, NEVER delete it!
                    if (staged[idx].conflictTriggeredOnSelf) {
                        ++localSummary.conflictDetected;
                    } else {
                        ++localSummary.untouched;
                    }
                    continue;
                }
                if (detail::queryInjectedRollbackFailure(writes[idx].targetPath)) {
                    ++localSummary.rollbackFailed;
                    continue;
                }
                std::string ownErr;
                if (!targetMatchesOwnedTemp(writes[idx].targetPath, staged[idx].tempPhysId,
                                            staged[idx].tempLinkId, staged[idx].payloadSha256, ownErr)) {
                    // External process replaced our committed object -> DO NOT delete their file!
                    ++localSummary.conflictDetected;
                    localSummary.preservedRecoveryMaterials.push_back(
                        pathToUtf8(writes[idx].targetPath) + " [已提交对象被外部替换，保留外部文件未删除]");
                    continue;
                }
                std::error_code rmEc;
                std::filesystem::remove(writes[idx].targetPath, rmEc);
                std::string verErr;
                if (!rmEc && verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, false, verErr)) {
                    ++localSummary.verifiedRestored;
                } else {
                    ++localSummary.rollbackFailed;
                }
                continue;
            }

            // 3. Originally RegularFile or Symlink
            if (!staged[idx].backedUp || staged[idx].backupPath.empty()) {
                ++localSummary.rollbackFailed;
                preserveBackupAndSnap(idx, "缺少备份");
                continue;
            }

            // 3a. Verify whether targetPath currently holds ONLY our committed temp (if committed) or is vacant!
            if (staged[idx].committed) {
                std::string ownErr;
                if (!targetMatchesOwnedTemp(writes[idx].targetPath, staged[idx].tempPhysId,
                                            staged[idx].tempLinkId, staged[idx].payloadSha256, ownErr)) {
                    // External process replaced the committed file -> DO NOT overwrite! Keep backup & snapshot!
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "已提交目标被外部替换，保留双方数据");
                    continue;
                }
            } else {
                // Not committed by us: if targetPath now exists, an external concurrent process created it!
                std::error_code lsEc;
                const auto curSt = std::filesystem::symlink_status(writes[idx].targetPath, lsEc);
                if (!lsEc && curSt.type() != std::filesystem::file_type::not_found) {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "目标位置存在并发新对象，保留双方数据");
                    continue;
                }
            }

            // 3b. Check whether our backup inode was mutated externally via an open FD (OLD -> NEW)!
            bool backupExternallyMutated = false;
            if (staged[idx].snap.kind == TargetPreSnapshot::Kind::RegularFile &&
                staged[idx].snap.contentDigestKnown) {
                std::string shaErr;
                if (!verifyFileContentSha256(staged[idx].backupPath, staged[idx].snap.contentSha256, shaErr)) {
                    backupExternallyMutated = true;
                }
            }

            if (detail::queryInjectedRollbackFailure(writes[idx].targetPath)) {
                ++localSummary.rollbackFailed;
                preserveBackupAndSnap(idx, "回退失败");
                continue;
            }

            // 3c. Remove ONLY our verified committed temp file to vacate the slot for exclusive restore
            if (staged[idx].committed) {
                std::error_code rmEc;
                std::filesystem::remove(writes[idx].targetPath, rmEc);
                if (rmEc) {
                    ++localSummary.rollbackFailed;
                    preserveBackupAndSnap(idx, "移除已提交临时对象失败");
                    continue;
                }
                staged[idx].committed = false;
            }

            if (backupExternallyMutated) {
                // External open FD modified OLD -> NEW on the original inode!
                // NEVER force OLD over user's NEW! Put the externally-modified inode back via exclusive move
                // (preserving NEW), keep snapshotCopyPath (OLD) intact on disk, and record ConflictDetected!
                bool restConf = false;
                std::string restErr;
                if (moveExclusiveNoReplace(staged[idx].backupPath, writes[idx].targetPath, restConf, restErr)) {
                    staged[idx].backupPath.clear();
                    staged[idx].backedUp = false;
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "原件在事务期间被外部句柄改写，已保留外部新内容并保留原始快照");
                } else {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "原件被外部句柄改写且归位遇并发对象，双方均已保留");
                }
                continue;
            }

            // 3d. Exclusive restore of unmodified backupPath -> targetPath (NEVER overwrites a concurrent object!)
            bool restConf = false;
            std::string restErr;
            if (!moveExclusiveNoReplace(staged[idx].backupPath, writes[idx].targetPath, restConf, restErr)) {
                if (restConf) {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "回退归位遇并发新对象，保留双方数据");
                } else {
                    ++localSummary.rollbackFailed;
                    preserveBackupAndSnap(idx, "回退归位失败");
                }
                continue;
            }

            // 3e. Verify restored target identity + content SHA-256 (if readable)
            std::string verErr;
            if (staged[idx].snap.kind == TargetPreSnapshot::Kind::RegularFile &&
                !staged[idx].snap.contentDigestKnown) {
                // Unreadable original (e.g. 0200 / NTFS Deny-Read): verify object identity/size/perms ONLY,
                // and explicitly classify as `objectRestoredContentUnverified` (NEVER `verifiedRestored`!)
                if (verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, /*verifyContentDigest=*/false, verErr)) {
                    staged[idx].backupPath.clear();
                    staged[idx].backedUp = false;
                    ++localSummary.objectRestoredContentUnverified;
                } else {
                    ++localSummary.rollbackFailed;
                    preserveBackupAndSnap(idx, "不可读原件归位核验失败");
                }
            } else {
                if (verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, /*verifyContentDigest=*/true, verErr)) {
                    staged[idx].backupPath.clear();
                    staged[idx].backedUp = false;
                    ++localSummary.verifiedRestored;
                    // Original verified restored byte-for-byte; safe to clean up redundant snapshot copy
                    if (!staged[idx].snapshotCopyPath.empty()) {
                        std::error_code rmEc;
                        std::filesystem::remove(staged[idx].snapshotCopyPath, rmEc);
                        if (rmEc) {
                            localSummary.cleanupWarnings.push_back(
                                "清理冗余快照副本失败：" + pathToUtf8(staged[idx].snapshotCopyPath));
                        }
                        staged[idx].snapshotCopyPath.clear();
                    }
                } else {
                    // Content changed right during/after restore! Keep snapshotCopyPath!
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "回退后内容指纹不匹配，保留原始快照");
                }
            }
        }
    };

    // Phase 3a: Re-verify pre-commit identity & parent dir, move ALL existing targets to unique
    // same-volume backups, and verify the moved backup's identity & content digest BEFORE any commit!
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string concErr;
        if (!verifyNoConcurrentChange(writes[i].targetPath, staged[i].snap, concErr)) {
            staged[i].conflictTriggeredOnSelf = true;
            cleanupUncommittedTemps();
            rollbackAllItems();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + concErr + formatAccounting();
            return finish(false);
        }
        if (staged[i].snap.kind != TargetPreSnapshot::Kind::NotExisted) {
            std::string bakErr;
            if (!createUniqueSiblingBackup(writes[i].targetPath, staged[i].backupPath, bakErr)) {
                cleanupUncommittedTemps();
                rollbackAllItems();
                cleanupCreatedEmptyDirs();
                errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + bakErr + formatAccounting();
                return finish(false);
            }
            staged[i].backedUp = true;

            // Verify actual moved backup object matches our pre-snapshot identity!
            std::string verBakErr;
            if (!verifyRestoredTarget(staged[i].backupPath, staged[i].snap, /*verifyContentDigest=*/true, verBakErr)) {
                cleanupUncommittedTemps();
                rollbackAllItems();
                cleanupCreatedEmptyDirs();
                errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) +
                           "移至备份后校验原件身份/内容发现外部变更：" + verBakErr + formatAccounting();
                return finish(false);
            }
            detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterBackupBeforeCommit, writes[i].targetPath);
        }
    }

    // Phase 3b: Commit ALL staged temp files using ATOMIC EXCLUSIVE MOVE (NEVER overwrites concurrent objects!).
    for (std::size_t i = 0; i < writes.size(); ++i) {
        detail::notifyTransactionSyncPoint(TransactionSyncPoint::BeforeCommit, writes[i].targetPath);

        std::string parentErr;
        if (!verifyParentDirUnchanged(writes[i].targetPath, staged[i].snap, parentErr)) {
            staged[i].conflictTriggeredOnSelf = true;
            cleanupUncommittedTemps();
            rollbackAllItems();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + parentErr + formatAccounting();
            return finish(false);
        }

        bool isConflict = false;
        std::string repErr;
        if (!commitTempExclusiveOntoTarget(staged[i].tempPath, writes[i].targetPath, isConflict, repErr)) {
            staged[i].tempPath.clear();
            if (isConflict) {
                staged[i].conflictTriggeredOnSelf = true;
            }
            cleanupUncommittedTemps();
            rollbackAllItems();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + repErr + formatAccounting();
            return finish(false);
        }
        staged[i].committed = true;
        staged[i].tempPath.clear();
        detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterCommitBeforeNext, writes[i].targetPath);
    }

    // All targets committed atomically and exclusively! Clean up temporary backups & snapshot copies.
    for (auto& s : staged) {
        if (s.backedUp && !s.backupPath.empty()) {
            std::error_code rmEc;
            std::filesystem::remove(s.backupPath, rmEc);
            if (rmEc) {
                localSummary.cleanupWarnings.push_back(
                    "提交成功后清理原件备份失败：" + pathToUtf8(s.backupPath) + "（" + rmEc.message() + "）");
            }
            s.backupPath.clear();
            s.backedUp = false;
        }
    }
    cleanupAllSnapshotCopies();
    return finish(true);
}

} // namespace fpga::core
