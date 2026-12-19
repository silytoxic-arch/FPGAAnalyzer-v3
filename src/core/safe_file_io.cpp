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
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <sys/clonefile.h>
#endif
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

// Self-contained FIPS 180-4 streaming SHA-256:
// - macOS: hardware-accelerated CommonCrypto (`CC_SHA256_*`, ARMv8 SHA-2 instructions)
// - Windows: hardware-accelerated Win32 CNG (`BCrypt*`, SHA-NI/AVX2) with scalar fallback
// - Other platforms: pure scalar FIPS 180-4 fallback
// Produces bit-for-bit identical lowercase 64-hex-char digests on every platform under Rust ON & OFF.
class ScalarSha256 {
public:
    void update(const void* data, std::size_t len) {
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        totalBytes_ += len;
        if (bufLen_ > 0) {
            const std::size_t take = std::min<std::size_t>(64 - bufLen_, len);
            std::memcpy(buf_.data() + bufLen_, ptr, take);
            bufLen_ += take;
            ptr += take;
            len -= take;
            if (bufLen_ == 64) {
                processBlock(buf_.data());
                bufLen_ = 0;
            }
        }
        while (len >= 64) {
            processBlock(ptr);
            ptr += 64;
            len -= 64;
        }
        if (len > 0) {
            std::memcpy(buf_.data(), ptr, len);
            bufLen_ = len;
        }
    }

    std::string finalHex() {
        std::array<std::uint8_t, 128> tail{};
        if (bufLen_ > 0) std::memcpy(tail.data(), buf_.data(), bufLen_);
        tail[bufLen_] = 0x80u;
        const std::size_t padBlocks = (bufLen_ + 1 + 8 <= 64) ? 1 : 2;
        const std::uint64_t bitLen = totalBytes_ * 8ULL;
        const std::size_t lenOff = padBlocks * 64 - 8;
        for (int i = 0; i < 8; ++i) {
            tail[lenOff + i] = static_cast<std::uint8_t>((bitLen >> (56 - i * 8)) & 0xFFu);
        }
        processBlock(tail.data());
        if (padBlocks == 2) processBlock(tail.data() + 64);

        static constexpr char kHex[] = "0123456789abcdef";
        std::string hex;
        hex.reserve(64);
        for (std::uint32_t v : h_) {
            for (int s = 28; s >= 0; s -= 4) hex.push_back(kHex[(v >> s) & 0xFu]);
        }
        return hex;
    }

private:
    void processBlock(const std::uint8_t* blk) {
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
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        std::uint32_t e = h_[4], f = h_[5], g = h_[6], hh = h_[7];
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
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += hh;
    }

    std::array<std::uint32_t, 8> h_ = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    std::array<std::uint8_t, 64> buf_{};
    std::size_t bufLen_{0};
    std::uint64_t totalBytes_{0};
};

std::string digestBytesToHex(const std::uint8_t* digest, std::size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        hex.push_back(kHex[(digest[i] >> 4) & 0x0Fu]);
        hex.push_back(kHex[digest[i] & 0x0Fu]);
    }
    return hex;
}

class StreamingSha256 {
public:
    StreamingSha256() {
#ifdef __APPLE__
        CC_SHA256_Init(&ccCtx_);
#elif defined(_WIN32)
        struct CngAlg {
            BCRYPT_ALG_HANDLE h{nullptr};
            DWORD objLen{0};
            CngAlg() {
                if (::BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
                    DWORD got = 0;
                    if (::BCryptGetProperty(h, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen),
                                            sizeof(objLen), &got, 0) != 0 || objLen == 0) {
                        ::BCryptCloseAlgorithmProvider(h, 0);
                        h = nullptr;
                    }
                }
            }
            ~CngAlg() {
                if (h) ::BCryptCloseAlgorithmProvider(h, 0);
            }
        };
        static const CngAlg kAlg;
        if (kAlg.h) {
            hashObj_.resize(kAlg.objLen);
            if (::BCryptCreateHash(kAlg.h, &hHash_, hashObj_.data(),
                                   static_cast<ULONG>(hashObj_.size()), nullptr, 0, 0) == 0) {
                useCng_ = true;
            }
        }
#endif
    }

    ~StreamingSha256() {
#ifdef _WIN32
        if (hHash_) ::BCryptDestroyHash(hHash_);
#endif
    }

    StreamingSha256(const StreamingSha256&) = delete;
    StreamingSha256& operator=(const StreamingSha256&) = delete;

    void update(const void* data, std::size_t len) {
        if (len == 0) return;
#ifdef __APPLE__
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        while (len > 0) {
            const CC_LONG chunk = static_cast<CC_LONG>(std::min<std::size_t>(len, 1U << 30));
            CC_SHA256_Update(&ccCtx_, ptr, chunk);
            ptr += chunk;
            len -= chunk;
        }
#elif defined(_WIN32)
        if (useCng_) {
            const auto* ptr = static_cast<const std::uint8_t*>(data);
            while (len > 0) {
                const ULONG chunk = static_cast<ULONG>(std::min<std::size_t>(len, 1U << 30));
                if (::BCryptHashData(hHash_, const_cast<PUCHAR>(ptr), chunk, 0) != 0) {
                    cngFailed_ = true;
                    break;
                }
                ptr += chunk;
                len -= chunk;
            }
        } else {
            scalar_.update(data, len);
        }
#else
        scalar_.update(data, len);
#endif
    }

    std::string finalHex() {
#ifdef __APPLE__
        std::array<std::uint8_t, CC_SHA256_DIGEST_LENGTH> digest{};
        CC_SHA256_Final(digest.data(), &ccCtx_);
        return digestBytesToHex(digest.data(), digest.size());
#elif defined(_WIN32)
        if (useCng_ && !cngFailed_) {
            std::array<std::uint8_t, 32> digest{};
            if (::BCryptFinishHash(hHash_, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
                return digestBytesToHex(digest.data(), digest.size());
            }
            return {};
        }
        return scalar_.finalHex();
#else
        return scalar_.finalHex();
#endif
    }

private:
#ifdef __APPLE__
    CC_SHA256_CTX ccCtx_{};
#elif defined(_WIN32)
    BCRYPT_HASH_HANDLE hHash_{nullptr};
    std::vector<std::uint8_t> hashObj_;
    bool useCng_{false};
    bool cngFailed_{false};
    ScalarSha256 scalar_;
#else
    ScalarSha256 scalar_;
#endif
};

std::string sha256Bytes(std::string_view data) {
    StreamingSha256 ctx;
    ctx.update(data.data(), data.size());
    return ctx.finalHex();
}

enum class FileReadStatus { Ok, AccessDenied, IoError };

// Streaming SHA-256 of an already-opened OS handle (zero giant heap allocation!).
#ifdef _WIN32
bool streamHashWin32Handle(HANDLE h, std::uintmax_t expectedSize, std::string& shaOut, std::string& errOut) {
    shaOut.clear();
    errOut.clear();
    StreamingSha256 sha;
    std::vector<char> buf(256 * 1024);
    std::uintmax_t total = 0;
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            errOut = "读取文件失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
            return false;
        }
        if (got == 0) break;
        sha.update(buf.data(), got);
        total += static_cast<std::uintmax_t>(got);
    }
    if (total != expectedSize) {
        errOut = "读取文件发生短读或并发大小变化";
        return false;
    }
    shaOut = sha.finalHex();
    if (shaOut.size() != 64) {
        errOut = "计算文件 SHA-256 失败";
        return false;
    }
    return true;
}

std::optional<std::string> physicalIdentityFromWin32Handle(HANDLE h) {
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
}
#else
bool streamHashPosixFd(int fd, std::uintmax_t expectedSize, std::string& shaOut, std::string& errOut) {
    shaOut.clear();
    errOut.clear();
    StreamingSha256 sha;
    std::vector<char> buf(256 * 1024);
    std::uintmax_t total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            errOut = std::string("读取文件失败：") + std::strerror(errno);
            return false;
        }
        if (n == 0) break;
        sha.update(buf.data(), static_cast<std::size_t>(n));
        total += static_cast<std::uintmax_t>(n);
    }
    if (total != expectedSize) {
        errOut = "读取文件发生短读或并发大小变化";
        return false;
    }
    shaOut = sha.finalHex();
    if (shaOut.size() != 64) {
        errOut = "计算文件 SHA-256 失败";
        return false;
    }
    return true;
}

std::string posixPhysIdFromStat(const struct stat& st) {
    return "I:" + std::to_string(static_cast<unsigned long long>(st.st_dev)) +
           ":" + std::to_string(static_cast<unsigned long long>(st.st_ino));
}

bool posixStatTimesEqual(const struct stat& a, const struct stat& b) {
#ifdef __APPLE__
    return a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec &&
           a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec &&
           a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec &&
           a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec;
#else
    return a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
           a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec &&
           a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
#endif
}
#endif

FileReadStatus hashRegularFileStreamingNoFollow(const std::filesystem::path& path,
                                                std::string& shaOut,
                                                std::uintmax_t& fstatSizeOut,
                                                std::string& errOut) {
    shaOut.clear();
    fstatSizeOut = 0;
    errOut.clear();
#ifdef _WIN32
    HANDLE h = ::CreateFileW(
        path.wstring().c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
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
    if (!streamHashWin32Handle(h, fstatSizeOut, shaOut, errOut)) {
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
    if (!streamHashPosixFd(fd, fstatSizeOut, shaOut, errOut)) {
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
        errorOut = "写入在替换前中断（测试注入故障：模拟原子提交前中断）";
        return false;
    }
    if (inj == AtomicWriteFault::ReplaceFailure) {
        errorOut = "原子替换目标文件失败（测试注入故障：模拟替换失败）";
        return false;
    }
    if (!moveExclusiveNoReplace(tempPath, targetPath, isConflictOut, errorOut)) {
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

// Single-pass streaming snapshot capture: reads `targetPath` in 256 KiB chunks, hashes via
// hardware-accelerated StreamingSha256, and writes directly to an exclusive sibling `.fpga_snap_*`
// (preserving owner-only privacy mode 0600 on POSIX, zero giant heap buffer!).
bool captureStableContentDigestAndCopy(const std::filesystem::path& targetPath,
                                       TargetPreSnapshot& snap,
                                       std::filesystem::path& snapCopyPathOut,
                                       std::optional<std::string>& snapCopyPhysIdOut,
                                       std::optional<std::string>& snapCopyLinkIdOut,
                                       std::string& errorOut) {
    snapCopyPathOut.clear();
    snapCopyPhysIdOut.reset();
    snapCopyLinkIdOut.reset();
    snap.contentDigestKnown = false;
    snap.contentSha256.clear();
    if (snap.kind != TargetPreSnapshot::Kind::RegularFile) return true;

    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::BackupShortRead) {
        errorOut = "备份校验失败（测试注入故障：模拟原件短读/不完整备份）";
        return false;
    }

    const std::filesystem::path parentDir = effectiveParentDir(targetPath);
    const std::string baseName = pathToUtf8(targetPath.filename());
    std::filesystem::path snapPath;
    std::uintmax_t readSize = 0;
    StreamingSha256 sha;

#ifdef _WIN32
    HANDLE hSrc = ::CreateFileW(
        targetPath.wstring().c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (hSrc == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_ACCESS_DENIED) {
            snap.contentDigestKnown = false;
            return true;
        }
        errorOut = "采集原件稳定内容快照失败（Win32 错误码 " + std::to_string(e) + "）";
        return false;
    }
    struct HGuard { HANDLE h; ~HGuard() { if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h); } } srcGuard{hSrc};
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(hSrc, &sz) || sz.QuadPart < 0) {
        errorOut = "读取原件大小失败";
        return false;
    }
    const std::uintmax_t expectedSize = static_cast<std::uintmax_t>(sz.QuadPart);

    HANDLE hDst = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 32; ++attempt) {
        snapPath = parentDir / pathFromUtf8("." + baseName + ".fpga_snap_" + uniqueToken());
        hDst = ::CreateFileW(
            snapPath.wstring().c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hDst != INVALID_HANDLE_VALUE) break;
        const DWORD e = ::GetLastError();
        if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) {
            errorOut = "创建原件独立快照副本失败（Win32 错误码 " + std::to_string(e) + "）";
            return false;
        }
    }
    if (hDst == INVALID_HANDLE_VALUE) {
        errorOut = "创建原件独立快照副本重试耗尽";
        return false;
    }
    auto abortSnap = [&]() {
        if (hDst != INVALID_HANDLE_VALUE) {
            ::CloseHandle(hDst);
            hDst = INVALID_HANDLE_VALUE;
        }
        std::error_code rmEc;
        std::filesystem::remove(snapPath, rmEc);
    };

    std::vector<char> buf(256 * 1024);
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(hSrc, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            abortSnap();
            errorOut = "流式读取原件失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
            return false;
        }
        if (got == 0) break;
        sha.update(buf.data(), got);
        DWORD writtenTotal = 0;
        while (writtenTotal < got) {
            DWORD w = 0;
            if (!::WriteFile(hDst, buf.data() + writtenTotal, got - writtenTotal, &w, nullptr) || w == 0) {
                abortSnap();
                errorOut = "写入原件独立快照副本失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
                return false;
            }
            writtenTotal += w;
        }
        readSize += static_cast<std::uintmax_t>(got);
    }
    if (readSize != expectedSize) {
        abortSnap();
        errorOut = "读取原件发生短读或并发大小变化";
        return false;
    }
    if (!::FlushFileBuffers(hDst) || !::CloseHandle(hDst)) {
        hDst = INVALID_HANDLE_VALUE;
        abortSnap();
        errorOut = "同步或关闭原件独立快照副本失败";
        return false;
    }
    hDst = INVALID_HANDLE_VALUE;
#else
    const int srcFd = ::open(targetPath.c_str(), O_RDONLY | O_NOFOLLOW);
    if (srcFd < 0) {
        const int saved = errno;
        if (saved == EACCES || saved == EPERM) {
            snap.contentDigestKnown = false;
            return true;
        }
        errorOut = std::string("采集原件稳定内容快照失败：") + std::strerror(saved);
        return false;
    }
    struct FdGuard { int fd; ~FdGuard() { if (fd >= 0) ::close(fd); } } srcGuard{srcFd};
    struct stat srcSt{};
    if (::fstat(srcFd, &srcSt) != 0 || !S_ISREG(srcSt.st_mode)) {
        errorOut = "fstat 校验原件非普通文件";
        return false;
    }
    const std::uintmax_t expectedSize = static_cast<std::uintmax_t>(srcSt.st_size);

    bool clonedFastPath = false;
#ifdef __APPLE__
    // APFS CoW fast path: `clonefile` creates a brand-new independent inode (isolated from any
    // subsequent open-FD writes to the original inode!) in O(1) without duplicating megabytes of
    // blocks, while we still compute the full FIPS 180-4 SHA-256 via hardware CC_SHA256, restrict
    // perms to 0600, fsync, and fall back to streaming copy on non-APFS volumes.
    if (expectedSize >= 65536) {
        for (int attempt = 0; attempt < 32; ++attempt) {
            snapPath = parentDir / pathFromUtf8("." + baseName + ".fpga_snap_" + uniqueToken());
            if (::clonefile(targetPath.c_str(), snapPath.c_str(), CLONE_NOFOLLOW) == 0) {
                const int snapFd = ::open(snapPath.c_str(), O_RDONLY | O_NOFOLLOW);
                if (snapFd >= 0) {
                    struct FdGuard sg{snapFd};
                    struct stat snapSt{};
                    if (::fstat(snapFd, &snapSt) == 0 && S_ISREG(snapSt.st_mode) &&
                        static_cast<std::uintmax_t>(snapSt.st_size) == expectedSize &&
                        ::fchmod(snapFd, 0600) == 0) {
                        std::string cloneHashErr;
                        std::string cloneSha;
                        if (streamHashPosixFd(snapFd, expectedSize, cloneSha, cloneHashErr) &&
                            (::fsync(snapFd) == 0 || errno == EINVAL || errno == EROFS)) {
                            readSize = expectedSize;
                            snap.contentSha256 = std::move(cloneSha);
                            clonedFastPath = true;
                        }
                    }
                }
                if (!clonedFastPath) {
                    ::unlink(snapPath.c_str());
                }
                break;
            }
            if (errno != EEXIST) {
                break; // non-APFS or unsupported -> fall back seamlessly to streaming copy
            }
        }
    }
#endif

    if (!clonedFastPath) {
        int dstFd = -1;
        // Preserve privacy: restrict snapshot copy strictly to owner (0600) so private files never widen perms.
        const mode_t snapMode = 0600;
        for (int attempt = 0; attempt < 32; ++attempt) {
            snapPath = parentDir / pathFromUtf8("." + baseName + ".fpga_snap_" + uniqueToken());
            dstFd = ::open(snapPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, snapMode);
            if (dstFd >= 0) break;
            if (errno != EEXIST) {
                errorOut = std::string("创建原件独立快照副本失败：") + std::strerror(errno);
                return false;
            }
        }
        if (dstFd < 0) {
            errorOut = "创建原件独立快照副本重试耗尽";
            return false;
        }
        auto abortSnap = [&]() {
            if (dstFd >= 0) {
                ::close(dstFd);
                dstFd = -1;
            }
            ::unlink(snapPath.c_str());
        };

        std::vector<char> buf(256 * 1024);
        for (;;) {
            const ssize_t n = ::read(srcFd, buf.data(), buf.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                abortSnap();
                errorOut = std::string("流式读取原件失败：") + std::strerror(errno);
                return false;
            }
            if (n == 0) break;
            sha.update(buf.data(), static_cast<std::size_t>(n));
            std::size_t off = 0;
            while (off < static_cast<std::size_t>(n)) {
                const ssize_t w = ::write(dstFd, buf.data() + off, static_cast<std::size_t>(n) - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    abortSnap();
                    errorOut = std::string("写入原件独立快照副本失败：") + std::strerror(errno);
                    return false;
                }
                if (w == 0) {
                    abortSnap();
                    errorOut = "写入原件独立快照副本返回 0 字节";
                    return false;
                }
                off += static_cast<std::size_t>(w);
            }
            readSize += static_cast<std::uintmax_t>(n);
        }
        if (readSize != expectedSize) {
            abortSnap();
            errorOut = "读取原件发生短读或并发大小变化";
            return false;
        }
        if ((::fsync(dstFd) != 0 && errno != EINVAL && errno != EROFS) || ::close(dstFd) != 0) {
            dstFd = -1;
            abortSnap();
            errorOut = "同步或关闭原件独立快照副本失败";
            return false;
        }
        dstFd = -1;
    }
#endif

    // Re-check identity, size, and mtime after streaming read to detect concurrent mutation during capture!
    TargetPreSnapshot postRead;
    std::string postErr;
    if (!captureTargetPreSnapshot(targetPath, postRead, postErr) ||
        postRead.kind != TargetPreSnapshot::Kind::RegularFile ||
        postRead.physId != snap.physId ||
        postRead.linkId != snap.linkId ||
        postRead.fileSize != readSize ||
        postRead.fileSize != snap.fileSize ||
        postRead.mtime != snap.mtime) {
        std::error_code rmEc;
        std::filesystem::remove(snapPath, rmEc);
        errorOut = "检测到原件在快照采集期间被外部并发修改，拒绝冒认稳定快照：" + pathToUtf8(targetPath);
        return false;
    }

    if (snap.contentSha256.empty()) {
        snap.contentSha256 = sha.finalHex();
    }
    if (snap.contentSha256.size() != 64) {
        std::error_code rmEc;
        std::filesystem::remove(snapPath, rmEc);
        errorOut = "计算原件 SHA-256 摘要失败";
        return false;
    }
    snap.contentDigestKnown = true;
    snapCopyPathOut = snapPath;
    snapCopyPhysIdOut = physicalFileIdentityKey(snapPath);
    snapCopyLinkIdOut = linkEntryIdentityKey(snapPath);
    return true;
}

bool verifyFileContentSha256(const std::filesystem::path& path,
                             const std::string& expectedSha256,
                             std::string& detailOut) {
    std::string actual;
    std::uintmax_t sz = 0;
    std::string readErr;
    const FileReadStatus rs = hashRegularFileStreamingNoFollow(path, actual, sz, readErr);
    if (rs != FileReadStatus::Ok) {
        detailOut = "无法校验内容指纹：" + readErr;
        return false;
    }
    if (actual != expectedSha256) {
        detailOut = "内容 SHA-256 已被外部修改（预期 " + expectedSha256.substr(0, 12) +
                    "，实际 " + actual.substr(0, 12) + "）";
        return false;
    }
    return true;
}

// Fast metadata/identity pre-check right before moving target -> backup.
// Full streaming SHA-256 verification runs immediately after moving into backupPath
// (eliminating redundant back-to-back full-file reads while catching any pre/during-move mutation!).
bool verifyNoConcurrentChangeBeforeBackup(const std::filesystem::path& targetPath,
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
        if (now.physId != snap.physId || now.linkId != snap.linkId ||
            now.fileSize != snap.fileSize || now.mtime != snap.mtime) {
            errorOut = "写前复核检测到目标物理身份、大小或修改时间已并发变化，拒绝覆盖新对象：" + pathToUtf8(targetPath);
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

// Ownership-verified removal for transaction-owned sibling artifacts (temp files / redundant snapshots).
// NEVER blindly unlinks a same-name path if parent dir or entry identity changed!
bool safeRemoveOwnedSibling(const std::filesystem::path& path,
                            const std::optional<std::string>& expectedPhysId,
                            const std::optional<std::string>& expectedLinkId,
                            const std::optional<std::string>& expectedParentPhysId,
                            std::string& errOut) {
    errOut.clear();
    if (path.empty()) return true;
    const std::filesystem::path parentDir = effectiveParentDir(path);
    if (expectedParentPhysId.has_value()) {
        const auto curParent = physicalFileIdentityKey(parentDir);
        if (!curParent.has_value() || *curParent != *expectedParentPhysId) {
            errOut = "父目录物理身份变更，拒绝清理同名对象：" + pathToUtf8(path);
            return false;
        }
    }
    const auto curLink = linkEntryIdentityKey(path);
    if (!expectedLinkId || !expectedParentPhysId || !curLink) {
        std::error_code ec;
        (void)std::filesystem::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory) return true;
        errOut = "无法确认临时文件归属，拒绝清理：" + pathToUtf8(path);
        return false;
    }
    if (expectedLinkId.has_value() && *curLink != *expectedLinkId) {
        errOut = "目录项身份不匹配（已被外部替换），拒绝盲删：" + pathToUtf8(path);
        return false;
    }
    if (expectedPhysId.has_value()) {
        const auto curPhys = physicalFileIdentityKey(path);
        if (!curPhys.has_value() || *curPhys != *expectedPhysId) {
            errOut = "文件物理身份不匹配（已被外部替换），拒绝盲删：" + pathToUtf8(path);
            return false;
        }
    }
    std::error_code rmEc;
    std::filesystem::remove(path, rmEc);
    if (rmEc) {
        errOut = "移除本事务临时对象失败：" + pathToUtf8(path) + "（" + rmEc.message() + "）";
        return false;
    }
    return true;
}

enum class SafeBackupCleanupResult {
    VerifiedRemoved,
    ConflictPreserved,
    UnverifiedPreserved,
    Failed
};

// C-CR01 core: Ownership- and content-verified post-commit backup cleanup.
// - Windows: opens backup with `dwShareMode = 0` (exclusive lock) BEFORE verifying identity & SHA-256
//   and deleting via `FileDispositionInfo` on that exact exclusive handle. If ANY external process holds
//   an open handle (`ERROR_SHARING_VIOLATION`) or modified content (`OLD -> NEW`), refuses deletion and
//   preserves BOTH backup (`NEW`) and snapshot (`OLD`).
// - POSIX: verifies parent dir FD, `fstatat`/`openat(O_NOFOLLOW)` identity/size/perms, streams SHA-256,
//   re-checks `fstat` mtime/ctime/size immediately before `unlinkat(parentDirFd, name, 0)`. If modified
//   or replaced, refuses `unlinkat` and preserves BOTH backup (`NEW`) and snapshot (`OLD`).
//   (POSIX platform boundary: unlike Win32 `dwShareMode=0`, POSIX provides no kernel primitive to
//    atomically block an arbitrary pre-existing open writable FD between final fstat and unlinkat.)
SafeBackupCleanupResult safeVerifyAndRemoveCommittedBackup(const std::filesystem::path& targetPath,
                                                           const std::filesystem::path& backupPath,
                                                           const std::optional<std::string>& backupPhysId,
                                                           const std::optional<std::string>& backupLinkId,
                                                           const TargetPreSnapshot& snap,
                                                           std::string& detailOut) {
    detailOut.clear();
    if (detail::queryInjectedAtomicWriteFault(targetPath) == AtomicWriteFault::CleanupFailure) {
        detailOut = "测试注入故障：提交后清理备份失败";
        return SafeBackupCleanupResult::Failed;
    }
    if (!verifyParentDirUnchanged(targetPath, snap, detailOut)) {
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    if (!snap.parentDirPhysId || !backupLinkId || backupLinkId != snap.linkId) {
        detailOut = "缺少可信的备份或父目录身份，保留恢复材料";
        return SafeBackupCleanupResult::UnverifiedPreserved;
    }
    if (snap.kind == TargetPreSnapshot::Kind::Symlink) {
        const auto curLink = linkEntryIdentityKey(backupPath);
        if (!curLink.has_value() || (backupLinkId.has_value() && *curLink != *backupLinkId)) {
            detailOut = "提交后清理检测到符号链接备份对象身份变化，拒绝盲删";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        std::error_code rlEc;
        const auto curTarget = std::filesystem::read_symlink(backupPath, rlEc);
        if (rlEc || curTarget != snap.symlinkTarget) {
            detailOut = "提交后清理检测到符号链接备份目标变化，拒绝盲删";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        std::error_code rmEc;
        std::filesystem::remove(backupPath, rmEc);
        if (rmEc) {
            detailOut = "提交后清理符号链接备份失败：" + rmEc.message();
            return SafeBackupCleanupResult::Failed;
        }
        return SafeBackupCleanupResult::VerifiedRemoved;
    }

    // File size and timestamps alone cannot certify an unreadable original.
    if (!snap.contentDigestKnown) {
        detailOut = "原件不可读，无法验证最终内容，保留备份供恢复";
        return SafeBackupCleanupResult::UnverifiedPreserved;
    }
    // RegularFile backup cleanup
#ifdef _WIN32
    const std::wstring bakWide = backupPath.wstring();
    const auto curLink = linkEntryIdentityKey(backupPath);
    if (!curLink.has_value() || (backupLinkId.has_value() && *curLink != *backupLinkId)) {
        detailOut = "提交后清理检测到备份目录项身份变化（已被替换），拒绝盲删";
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    // Acquire EXCLUSIVE handle (`dwShareMode = 0`): rejects cleanup if ANY external process
    // still holds an open read/write/delete handle to the original inode!
    const DWORD desiredAccess = GENERIC_READ | DELETE;
    HANDLE h = ::CreateFileW(
        bakWide.c_str(),
        desiredAccess,
        0, // EXCLUSIVE: fails with ERROR_SHARING_VIOLATION if any external handle is open!
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_SHARING_VIOLATION) {
            detailOut = "提交后清理检测到外部进程仍持有原件句柄（Win32 ERROR_SHARING_VIOLATION），保留备份与快照以防丢失外部写入";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        if (e == ERROR_ACCESS_DENIED) {
            detailOut = "提交后清理检测到备份权限/ACL 已变化（Win32 ERROR_ACCESS_DENIED），保留备份与快照";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        detailOut = "提交后清理无法以独占方式打开备份（Win32 错误码 " + std::to_string(e) + "），保留备份与快照";
        return SafeBackupCleanupResult::UnverifiedPreserved;
    }
    struct HGuard { HANDLE h; ~HGuard() { ::CloseHandle(h); } } g{h};

    const auto curPhys = physicalIdentityFromWin32Handle(h);
    if (!curPhys.has_value() || (backupPhysId.has_value() && *curPhys != *backupPhysId) ||
        (snap.physId.has_value() && *curPhys != *snap.physId)) {
        detailOut = "提交后清理检测到备份物理身份不匹配，拒绝盲删";
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0 ||
        static_cast<std::uintmax_t>(sz.QuadPart) != snap.fileSize) {
        detailOut = "提交后清理检测到备份文件大小已变化（存在外部写入），保留备份与快照";
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    if (snap.contentDigestKnown) {
        std::string actualSha;
        std::string hashErr;
        if (!streamHashWin32Handle(h, snap.fileSize, actualSha, hashErr)) {
            detailOut = "提交后清理校验备份摘要失败：" + hashErr;
            return SafeBackupCleanupResult::UnverifiedPreserved;
        }
        if (actualSha != snap.contentSha256) {
            detailOut = "提交后清理检测到原件备份已被外部句柄改写（SHA-256 预期 " +
                        snap.contentSha256.substr(0, 12) + "，实际 " + actualSha.substr(0, 12) +
                        "），保留外部新内容与原始快照";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
    }

    // Verified untouched while holding exclusive dwShareMode=0 handle -> atomically mark delete-on-close!
    FILE_DISPOSITION_INFO disp{};
    disp.DeleteFile = TRUE;
    if (!::SetFileInformationByHandle(h, FileDispositionInfo, &disp, sizeof(disp))) {
        detailOut = "提交后清理标记删除备份失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
        return SafeBackupCleanupResult::Failed;
    }
    return SafeBackupCleanupResult::VerifiedRemoved;
#else
    const std::filesystem::path parentDir = effectiveParentDir(backupPath);
    const std::string bakName = pathToUtf8(backupPath.filename());
    const int dirFd = ::open(parentDir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirFd < 0) {
        detailOut = std::string("提交后清理无法打开父目录进行安全核验：") + std::strerror(errno);
        return SafeBackupCleanupResult::UnverifiedPreserved;
    }
    struct DirGuard { int fd; ~DirGuard() { ::close(fd); } } dirGuard{dirFd};

    struct stat dirSt{};
    if (::fstat(dirFd, &dirSt) != 0 ||
        (snap.parentDirPhysId.has_value() && posixPhysIdFromStat(dirSt) != *snap.parentDirPhysId)) {
        detailOut = "提交后清理检测到父目录句柄物理身份变化，拒绝盲删";
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    struct stat stBefore{};
    if (::fstatat(dirFd, bakName.c_str(), &stBefore, AT_SYMLINK_NOFOLLOW) != 0) {
        detailOut = std::string("提交后清理无法检查备份元数据：") + std::strerror(errno);
        return SafeBackupCleanupResult::UnverifiedPreserved;
    }
    if (!S_ISREG(stBefore.st_mode)) {
        detailOut = "提交后清理检测到备份位置已非普通文件，拒绝盲删";
        return SafeBackupCleanupResult::ConflictPreserved;
    }
    const std::string curPhys = posixPhysIdFromStat(stBefore);
    if ((backupPhysId.has_value() && curPhys != *backupPhysId) ||
        (snap.physId.has_value() && curPhys != *snap.physId)) {
        detailOut = "提交后清理检测到备份 inode 已被外部替换，拒绝盲删";
        return SafeBackupCleanupResult::ConflictPreserved;
    }
    if (static_cast<std::uintmax_t>(stBefore.st_size) != snap.fileSize) {
        detailOut = "提交后清理检测到备份文件大小已被外部修改（预期 " + std::to_string(snap.fileSize) +
                    "，实际 " + std::to_string(stBefore.st_size) + "），保留备份与快照";
        return SafeBackupCleanupResult::ConflictPreserved;
    }

    {
        const int bakFd = ::openat(dirFd, bakName.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (bakFd < 0) {
            detailOut = std::string("提交后清理无法打开可读原件备份（可能权限已变更）：") + std::strerror(errno);
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        struct FdGuard { int fd; ~FdGuard() { ::close(fd); } } bakGuard{bakFd};

        struct stat stOpen{};
        if (::fstat(bakFd, &stOpen) != 0 || !S_ISREG(stOpen.st_mode) ||
            posixPhysIdFromStat(stOpen) != curPhys ||
            static_cast<std::uintmax_t>(stOpen.st_size) != snap.fileSize) {
            detailOut = "提交后清理打开备份后发现身份或大小变化，拒绝盲删";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        std::string actualSha;
        std::string hashErr;
        if (!streamHashPosixFd(bakFd, snap.fileSize, actualSha, hashErr)) {
            detailOut = "提交后清理校验备份摘要失败：" + hashErr;
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        if (actualSha != snap.contentSha256) {
            detailOut = "提交后清理检测到原件备份已被外部句柄改写（SHA-256 预期 " +
                        snap.contentSha256.substr(0, 12) + "，实际 " + actualSha.substr(0, 12) +
                        "），保留外部新内容与原始快照";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        struct stat stAfter{};
        if (::fstat(bakFd, &stAfter) != 0 ||
            static_cast<std::uintmax_t>(stAfter.st_size) != snap.fileSize ||
            !posixStatTimesEqual(stOpen, stAfter)) {
            detailOut = "提交后清理在核验期间检测到备份时间戳/大小并发变化，保留备份与快照";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        // A handle pins an inode, not its name. Check both after the potentially
        // long hash operation. POSIX has no conditional unlink by inode.
        struct stat named{};
        if (::fstatat(dirFd, bakName.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0 ||
            named.st_dev != stAfter.st_dev || named.st_ino != stAfter.st_ino ||
            named.st_size != stAfter.st_size || !posixStatTimesEqual(named, stAfter) ||
            static_cast<std::filesystem::perms>(named.st_mode & 07777) != snap.perms) {
            detailOut = "清理前备份路径、内容或权限变化，保留备份与快照";
            return SafeBackupCleanupResult::ConflictPreserved;
        }
        if (::unlinkat(dirFd, bakName.c_str(), 0) != 0) {
            detailOut = std::string("提交后清理移除已核验备份失败：") + std::strerror(errno);
            return SafeBackupCleanupResult::Failed;
        }
        return SafeBackupCleanupResult::VerifiedRemoved;
    }
#endif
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

std::string sha256HexBytes(std::string_view data) {
    return sha256Bytes(data);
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
        std::string payloadSha256; // computed lazily on rollback (zero SHA-256 cost on clean NEW-file writes!)
        std::filesystem::path backupPath;
        std::optional<std::string> backupPhysId;
        std::optional<std::string> backupLinkId;
        std::filesystem::path snapshotCopyPath;
        std::optional<std::string> snapCopyPhysId;
        std::optional<std::string> snapCopyLinkId;
        TargetPreSnapshot snap;
        bool backedUp{false};
        bool committed{false};
        bool conflictTriggeredOnSelf{false};
    };
    std::vector<StagedItem> staged(writes.size());
    std::vector<std::filesystem::path> createdDirs;
    std::vector<std::optional<std::string>> createdDirPhysIds;

    auto ensurePayloadSha256 = [&](std::size_t idx) -> const std::string& {
        if (staged[idx].payloadSha256.empty()) {
            staged[idx].payloadSha256 = sha256Bytes(writes[idx].content);
        }
        return staged[idx].payloadSha256;
    };

    auto recordCreatedDirsPhysIds = [&]() {
        while (createdDirPhysIds.size() < createdDirs.size()) {
            createdDirPhysIds.push_back(physicalFileIdentityKey(createdDirs[createdDirPhysIds.size()]));
        }
    };

    auto cleanupUncommittedTemps = [&]() {
        for (auto& s : staged) {
            if (!s.committed && !s.tempPath.empty()) {
                std::string rmErr;
                if (!safeRemoveOwnedSibling(s.tempPath, s.tempPhysId, s.tempLinkId, s.snap.parentDirPhysId, rmErr)) {
                    localSummary.cleanupWarnings.push_back(rmErr);
                }
                s.tempPath.clear();
            }
        }
    };
    auto cleanupAllSnapshotCopies = [&]() {
        for (auto& s : staged) {
            if (!s.snapshotCopyPath.empty()) {
                std::string rmErr;
                if (!safeRemoveOwnedSibling(s.snapshotCopyPath, s.snapCopyPhysId, s.snapCopyLinkId,
                                            s.snap.parentDirPhysId, rmErr)) {
                    localSummary.cleanupWarnings.push_back(rmErr);
                }
                s.snapshotCopyPath.clear();
            }
        }
    };
    auto cleanupCreatedEmptyDirs = [&]() {
        recordCreatedDirsPhysIds();
        for (std::size_t k = createdDirs.size(); k > 0; --k) {
            const std::size_t di = k - 1;
            const auto curId = physicalFileIdentityKey(createdDirs[di]);
            if (createdDirPhysIds[di].has_value() && (!curId.has_value() || *curId != *createdDirPhysIds[di])) {
                localSummary.cleanupWarnings.push_back(
                    "新建目录物理身份已变更，跳过清理：" + pathToUtf8(createdDirs[di]));
                continue;
            }
            std::error_code rmEc;
            std::filesystem::remove(createdDirs[di], rmEc); // removes only if empty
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
            recordCreatedDirsPhysIds();
            cleanupUncommittedTemps();
            cleanupAllSnapshotCopies();
            cleanupCreatedEmptyDirs();
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + stageErr;
            localSummary.untouched = writes.size();
            return finish(false);
        }
        recordCreatedDirsPhysIds();
        // Record parent directory identity AFTER ensuring parent directory exists
        if (!staged[i].snap.parentDirPhysId.has_value()) {
            staged[i].snap.parentDirPhysId = physicalFileIdentityKey(effectiveParentDir(writes[i].targetPath));
        }
        staged[i].tempPhysId = physicalFileIdentityKey(staged[i].tempPath);
        staged[i].tempLinkId = linkEntryIdentityKey(staged[i].tempPath);

        if (staged[i].snap.kind == TargetPreSnapshot::Kind::RegularFile) {
            std::string digErr;
            if (!captureStableContentDigestAndCopy(writes[i].targetPath, staged[i].snap,
                                                   staged[i].snapshotCopyPath,
                                                   staged[i].snapCopyPhysId,
                                                   staged[i].snapCopyLinkId,
                                                   digErr)) {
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

        // Re-verify ownership right before removing our committed temp object during rollback
        // (closes AfterRollbackVerifyBeforeDelete check-then-delete race!).
        auto safeRemoveCommittedTarget = [&](std::size_t idx, bool& isConflictOut, std::string& rmErrOut) -> bool {
            isConflictOut = false;
            rmErrOut.clear();
            detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterRollbackVerifyBeforeDelete, writes[idx].targetPath);
            if (!verifyParentDirUnchanged(writes[idx].targetPath, staged[idx].snap, rmErrOut)) {
                isConflictOut = true;
                return false;
            }
            if (!targetMatchesOwnedTemp(writes[idx].targetPath, staged[idx].tempPhysId,
                                        staged[idx].tempLinkId, ensurePayloadSha256(idx), rmErrOut)) {
                isConflictOut = true;
                return false;
            }
#ifdef _WIN32
            HANDLE h = ::CreateFileW(
                writes[idx].targetPath.wstring().c_str(),
                GENERIC_READ | DELETE,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                const DWORD e = ::GetLastError();
                if (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED) {
                    isConflictOut = true;
                    rmErrOut = "回退删除已提交对象遇并发句柄占用或权限变化（Win32 错误码 " + std::to_string(e) + "）";
                } else {
                    rmErrOut = "回退打开已提交对象失败（Win32 错误码 " + std::to_string(e) + "）";
                }
                return false;
            }
            struct HGuard { HANDLE h; ~HGuard() { ::CloseHandle(h); } } g{h};
            const auto curPhys = physicalIdentityFromWin32Handle(h);
            if (!curPhys.has_value() || !staged[idx].tempPhysId.has_value() || *curPhys != *staged[idx].tempPhysId) {
                isConflictOut = true;
                rmErrOut = "回退删除前物理身份变化，拒绝盲删";
                return false;
            }
            std::string actualSha;
            if (!streamHashWin32Handle(h, writes[idx].content.size(), actualSha, rmErrOut) ||
                actualSha != ensurePayloadSha256(idx)) {
                isConflictOut = true;
                rmErrOut = "回退删除前内容已被外部修改，拒绝盲删";
                return false;
            }
            FILE_DISPOSITION_INFO disp{};
            disp.DeleteFile = TRUE;
            if (!::SetFileInformationByHandle(h, FileDispositionInfo, &disp, sizeof(disp))) {
                rmErrOut = "回退标记删除已提交对象失败（Win32 错误码 " + std::to_string(::GetLastError()) + "）";
                return false;
            }
            return true;
#else
            const std::filesystem::path parentDir = effectiveParentDir(writes[idx].targetPath);
            const std::string fname = pathToUtf8(writes[idx].targetPath.filename());
            const int dirFd = ::open(parentDir.c_str(), O_RDONLY | O_DIRECTORY);
            if (dirFd < 0) {
                rmErrOut = std::string("回退打开父目录失败：") + std::strerror(errno);
                return false;
            }
            struct DirGuard { int fd; ~DirGuard() { ::close(fd); } } dirGuard{dirFd};
            struct stat dirSt{};
            if (::fstat(dirFd, &dirSt) != 0 ||
                (staged[idx].snap.parentDirPhysId.has_value() &&
                 posixPhysIdFromStat(dirSt) != *staged[idx].snap.parentDirPhysId)) {
                isConflictOut = true;
                rmErrOut = "回退删除前父目录身份变更，拒绝盲删";
                return false;
            }
            const int fd = ::openat(dirFd, fname.c_str(), O_RDONLY | O_NOFOLLOW);
            if (fd < 0) {
                isConflictOut = true;
                rmErrOut = std::string("回退删除前无法核验目标文件：") + std::strerror(errno);
                return false;
            }
            struct FdGuard { int fd; ~FdGuard() { ::close(fd); } } fdGuard{fd};
            struct stat st{};
            if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                !staged[idx].tempPhysId.has_value() ||
                posixPhysIdFromStat(st) != *staged[idx].tempPhysId) {
                isConflictOut = true;
                rmErrOut = "回退删除前目标 inode 已被外部替换，拒绝盲删";
                return false;
            }
            std::string actualSha;
            if (!streamHashPosixFd(fd, writes[idx].content.size(), actualSha, rmErrOut) ||
                actualSha != ensurePayloadSha256(idx)) {
                isConflictOut = true;
                rmErrOut = "回退删除前目标内容已被外部改写，拒绝盲删";
                return false;
            }
            if (::unlinkat(dirFd, fname.c_str(), 0) != 0) {
                rmErrOut = std::string("回退 unlinkat 失败：") + std::strerror(errno);
                return false;
            }
            return true;
#endif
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
                        std::string rmErr;
                        if (!safeRemoveOwnedSibling(staged[idx].snapshotCopyPath, staged[idx].snapCopyPhysId,
                                                    staged[idx].snapCopyLinkId, staged[idx].snap.parentDirPhysId, rmErr)) {
                            localSummary.cleanupWarnings.push_back(rmErr);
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
                                            staged[idx].tempLinkId, ensurePayloadSha256(idx), ownErr)) {
                    ++localSummary.conflictDetected;
                    localSummary.preservedRecoveryMaterials.push_back(
                        pathToUtf8(writes[idx].targetPath) + " [已提交对象被外部替换，保留外部文件未删除]");
                    continue;
                }
                bool rmConf = false;
                std::string rmErr;
                if (!safeRemoveCommittedTarget(idx, rmConf, rmErr)) {
                    if (rmConf) {
                        ++localSummary.conflictDetected;
                        localSummary.preservedRecoveryMaterials.push_back(
                            pathToUtf8(writes[idx].targetPath) + " [" + rmErr + "]");
                    } else {
                        ++localSummary.rollbackFailed;
                    }
                    continue;
                }
                staged[idx].committed = false;
                std::string verErr;
                if (verifyRestoredTarget(writes[idx].targetPath, staged[idx].snap, false, verErr)) {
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
                                            staged[idx].tempLinkId, ensurePayloadSha256(idx), ownErr)) {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "已提交目标被外部替换，保留双方数据");
                    continue;
                }
            } else {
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
                bool rmConf = false;
                std::string rmErr;
                if (!safeRemoveCommittedTarget(idx, rmConf, rmErr)) {
                    if (rmConf) {
                        ++localSummary.conflictDetected;
                        preserveBackupAndSnap(idx, rmErr);
                    } else {
                        ++localSummary.rollbackFailed;
                        preserveBackupAndSnap(idx, "移除已提交临时对象失败：" + rmErr);
                    }
                    continue;
                }
                staged[idx].committed = false;
            }

            if (backupExternallyMutated) {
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
                    if (!staged[idx].snapshotCopyPath.empty()) {
                        std::string rmErr;
                        if (!safeRemoveOwnedSibling(staged[idx].snapshotCopyPath, staged[idx].snapCopyPhysId,
                                                    staged[idx].snapCopyLinkId, staged[idx].snap.parentDirPhysId, rmErr)) {
                            localSummary.cleanupWarnings.push_back(rmErr);
                        }
                        staged[idx].snapshotCopyPath.clear();
                    }
                } else {
                    ++localSummary.conflictDetected;
                    preserveBackupAndSnap(idx, "回退后内容指纹不匹配，保留原始快照");
                }
            }
        }
    };

    // Phase 3a: Re-verify pre-commit identity & parent dir, move ALL existing targets to unique
    // same-volume backups, and verify the moved backup's identity & content digest BEFORE any commit!
    for (std::size_t i = 0; i < writes.size(); ++i) {
        detail::notifyTransactionSyncPoint(TransactionSyncPoint::BeforeBackup, writes[i].targetPath);
        std::string concErr;
        if (!verifyNoConcurrentChangeBeforeBackup(writes[i].targetPath, staged[i].snap, concErr)) {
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
            staged[i].backupPhysId = physicalFileIdentityKey(staged[i].backupPath);
            staged[i].backupLinkId = linkEntryIdentityKey(staged[i].backupPath);

            detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterBackupBeforeVerify, writes[i].targetPath);

            // Verify actual moved backup object matches our pre-snapshot identity & streaming SHA-256!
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
        // Keep the original staged identity until cleanup. A replaced staging
        // path belongs to someone else and must neither be published nor deleted.
        const auto& item = staged[i];
        const bool owned = item.tempPhysId && item.tempLinkId &&
            physicalFileIdentityKey(item.tempPath) == item.tempPhysId &&
            linkEntryIdentityKey(item.tempPath) == item.tempLinkId;
        if (!owned) {
            isConflict = true;
            repErr = "暂存对象已被替换或无法确认，拒绝提交：" + pathToUtf8(item.tempPath);
        }
        if (!owned || !commitTempExclusiveOntoTarget(item.tempPath, writes[i].targetPath, isConflict, repErr)) {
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
        ++localSummary.committedTargetsCount;
        localSummary.committedTargetPaths.push_back(pathToUtf8(writes[i].targetPath));
        detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterCommitBeforeNext, writes[i].targetPath);
    }
    localSummary.commitPhaseCompleted = true;

    // Phase 4 (C-CR01): Ownership- and content-verified post-commit cleanup.
    // NEVER blindly unlink a backup or snapshot if an external open FD wrote `NEW` to the backup inode
    // (or still holds a handle on Windows `ERROR_SHARING_VIOLATION`) or if parent dir/identity changed!
    // Already-committed formal targets remain intact (NOT rolled back); both backup (`NEW`) and snapshot
    // (`OLD`) are preserved on disk and surfaced via explicit Commit + Cleanup accounting with exit code 2.
    std::vector<std::string> cleanupIssues;
    for (std::size_t i = 0; i < writes.size(); ++i) {
        auto& s = staged[i];
        if (!s.backedUp || s.backupPath.empty()) {
            // No backup existed (originally NotExisted); remove any snapshot if somehow present
            if (!s.snapshotCopyPath.empty()) {
                std::string rmErr;
                if (!safeRemoveOwnedSibling(s.snapshotCopyPath, s.snapCopyPhysId, s.snapCopyLinkId,
                                            s.snap.parentDirPhysId, rmErr)) {
                    localSummary.cleanupWarnings.push_back(rmErr);
                }
                s.snapshotCopyPath.clear();
            }
            continue;
        }

        detail::notifyTransactionSyncPoint(TransactionSyncPoint::AfterCommitBeforeCleanup, writes[i].targetPath);

        std::string cleanDetail;
        const SafeBackupCleanupResult cr = safeVerifyAndRemoveCommittedBackup(
            writes[i].targetPath, s.backupPath, s.backupPhysId, s.backupLinkId, s.snap, cleanDetail);

        if (cr == SafeBackupCleanupResult::VerifiedRemoved) {
            ++localSummary.cleanupVerifiedRemoved;
            s.backupPath.clear();
            s.backedUp = false;
            // Backup verified untouched & removed -> now safely remove redundant snapshot copy
            if (!s.snapshotCopyPath.empty()) {
                std::string rmErr;
                if (!safeRemoveOwnedSibling(s.snapshotCopyPath, s.snapCopyPhysId, s.snapCopyLinkId,
                                            s.snap.parentDirPhysId, rmErr)) {
                    ++localSummary.cleanupFailed;
                    localSummary.preservedRecoveryMaterials.push_back(
                        pathToUtf8(writes[i].targetPath) + " [冗余快照清理失败] <- " +
                        pathToUtf8(s.snapshotCopyPath));
                    cleanupIssues.push_back((writes[i].label.empty() ? pathToUtf8(writes[i].targetPath) : writes[i].label) +
                                            "：" + rmErr);
                } else {
                    s.snapshotCopyPath.clear();
                }
            }
        } else {
            // Preserve BOTH backupPath (holds external NEW or unverified inode) AND snapshotCopyPath (holds OLD)!
            const char* tag = "清理异常";
            if (cr == SafeBackupCleanupResult::ConflictPreserved) {
                ++localSummary.cleanupConflictPreserved;
                tag = "提交后外部写入/并发冲突";
            } else if (cr == SafeBackupCleanupResult::UnverifiedPreserved) {
                ++localSummary.cleanupUnverifiedPreserved;
                tag = "提交后清理无法安全确认";
            } else {
                ++localSummary.cleanupFailed;
                tag = "提交后清理失败";
            }
            localSummary.preservedRecoveryMaterials.push_back(
                pathToUtf8(writes[i].targetPath) + " [" + tag + "，保留原件/外部新内容备份] <- " +
                pathToUtf8(s.backupPath));
            if (!s.snapshotCopyPath.empty()) {
                localSummary.preservedRecoveryMaterials.push_back(
                    pathToUtf8(writes[i].targetPath) + " [" + tag + "，保留原始快照] <- " +
                    pathToUtf8(s.snapshotCopyPath));
            }
            cleanupIssues.push_back(
                (writes[i].label.empty() ? pathToUtf8(writes[i].targetPath) : writes[i].label) +
                "：" + cleanDetail);
        }
    }

    if (localSummary.cleanupConflictPreserved == 0 &&
        localSummary.cleanupUnverifiedPreserved == 0 &&
        localSummary.cleanupFailed == 0) {
        return finish(true);
    }

    // Commit succeeded, cleanup detected external mutation/conflict or failure -> DO NOT claim rollback!
    std::string committedList;
    for (std::size_t i = 0; i < localSummary.committedTargetPaths.size(); ++i) {
        if (i > 0) committedList += " | ";
        committedList += localSummary.committedTargetPaths[i];
    }
    std::string issueSummary;
    for (std::size_t i = 0; i < cleanupIssues.size(); ++i) {
        if (i > 0) issueSummary += "；";
        issueSummary += cleanupIssues[i];
    }
    errorOut = "全部 " + std::to_string(localSummary.committedTargetsCount) + "/" +
               std::to_string(localSummary.totalTargets) +
               " 个输出目标已正式提交（未回退已提交文件：" + committedList +
               "），但提交后清理原件备份阶段检测到异常：" + issueSummary +
               "（提交状态：已提交 " + std::to_string(localSummary.committedTargetsCount) +
               " 项；回退对账：已验证恢复 0 项，仅对象归位且内容未确认 0 项，并发冲突 0 项，回退失败 0 项，未触及 0 项；"
               "清理状态：已核验清理 " + std::to_string(localSummary.cleanupVerifiedRemoved) +
               " 项，冲突保留 " + std::to_string(localSummary.cleanupConflictPreserved) +
               " 项，无法确认保留 " + std::to_string(localSummary.cleanupUnverifiedPreserved) +
               " 项，清理失败 " + std::to_string(localSummary.cleanupFailed) + " 项";
    if (!localSummary.preservedRecoveryMaterials.empty()) {
        errorOut += "；保留恢复材料路径（含外部新写入及原始快照）：";
        for (std::size_t p = 0; p < localSummary.preservedRecoveryMaterials.size(); ++p) {
            if (p > 0) errorOut += " | ";
            errorOut += localSummary.preservedRecoveryMaterials[p];
        }
    }
    errorOut += "）";
    return finish(false);
}

} // namespace fpga::core
