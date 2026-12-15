#include "core/safe_file_io.h"
#include "core/platform_path.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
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

thread_local AtomicWriteFault g_injectedFault = AtomicWriteFault::None;
thread_local std::optional<std::filesystem::path> g_injectedFaultTarget;

bool faultMatches(const std::filesystem::path& target) {
    if (g_injectedFault == AtomicWriteFault::None) return false;
    if (!g_injectedFaultTarget.has_value()) return true;
    return pathsResolveToSameTarget(target, *g_injectedFaultTarget);
}

std::string normalizeRelTail(const std::filesystem::path& tail) {
    std::string s = pathToGenericUtf8(tail.lexically_normal());
#ifdef _WIN32
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
#endif
    return s;
}

} // namespace

ScopedAtomicWriteFault::ScopedAtomicWriteFault(AtomicWriteFault fault,
                                               std::optional<std::filesystem::path> targetMatch)
    : prevFault_(g_injectedFault), prevMatch_(std::move(g_injectedFaultTarget)) {
    g_injectedFault = fault;
    g_injectedFaultTarget = std::move(targetMatch);
}

ScopedAtomicWriteFault::~ScopedAtomicWriteFault() {
    g_injectedFault = prevFault_;
    g_injectedFaultTarget = std::move(prevMatch_);
}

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

std::string targetIdentityKeyForWrite(const std::filesystem::path& path) {
    if (path.empty()) return "E:";
    // 1. If the target itself already exists (following symlinks to its destination),
    // use its true OS physical identity (catches hard links, symlinks, junctions, case aliases!).
    if (const auto phys = physicalFileIdentityKey(path)) {
        return *phys;
    }
    // 2. If it is a dangling symlink, resolve symlink target once to see where creation would write.
    std::error_code ec;
    const auto absPath = std::filesystem::absolute(path, ec);
    const auto base = ec ? path : absPath;

    // Walk upward to find the longest existing ancestor directory without collapsing `..` across symlinks.
    std::filesystem::path cur = base;
    std::vector<std::filesystem::path> missingParts;
    while (!cur.empty()) {
        if (const auto ancPhys = physicalFileIdentityKey(cur)) {
            std::filesystem::path tail;
            for (auto it = missingParts.rbegin(); it != missingParts.rend(); ++it) {
                tail /= *it;
            }
            return "A:" + *ancPhys + "/" + normalizeRelTail(tail);
        }
        const auto parent = cur.parent_path();
        if (parent == cur) break;
        missingParts.push_back(cur.filename());
        cur = parent;
    }
    return "P:" + normalizeRelTail(base);
}

bool pathsResolveToSameTarget(const std::filesystem::path& a,
                              const std::filesystem::path& b) {
    if (a.empty() || b.empty()) return false;
    return targetIdentityKeyForWrite(a) == targetIdentityKeyForWrite(b);
}

std::optional<std::filesystem::path>
findProtectedPathCollision(const std::filesystem::path& outputPath,
                           const std::vector<std::filesystem::path>& protectedPaths) {
    if (outputPath.empty()) return std::nullopt;
    const std::string outKey = targetIdentityKeyForWrite(outputPath);
    for (const auto& prot : protectedPaths) {
        if (prot.empty()) continue;
        if (targetIdentityKeyForWrite(prot) == outKey) {
            return prot;
        }
    }
    return std::nullopt;
}

bool atomicWriteFile(const std::filesystem::path& targetPath,
                     std::string_view content,
                     std::string& errorOut) {
    errorOut.clear();
    if (targetPath.empty()) {
        errorOut = "目标文件路径为空";
        return false;
    }

    // Determine parent directory (for same-directory atomic temp file & rename).
    std::error_code ec;
    const std::filesystem::path parentDir = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::path(".");
    if (!parentDir.empty() && !std::filesystem::exists(parentDir, ec)) {
        std::filesystem::create_directories(parentDir, ec);
        if (ec) {
            errorOut = "无法创建输出目录 " + pathToUtf8(parentDir) + "：" + ec.message();
            return false;
        }
    }

    // If targetPath is a symlink, refuse to silently follow symlink to an unexpected target
    // unless caller already checked collisions; atomic rename replaces the symlink or target cleanly.
    static std::atomic<std::uint64_t> s_seq{0};
    std::random_device rd;
    const std::uint64_t rnd = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    const std::string baseName = pathToUtf8(targetPath.filename());

    std::filesystem::path tempPath;
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
    HANDLE hFile = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto seq = s_seq.fetch_add(1, std::memory_order_relaxed);
        tempPath = parentDir / pathFromUtf8(
            "." + baseName + ".fpga_tmp_" + std::to_string(pid) + "_" +
            std::to_string(rnd ^ seq));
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

    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::DiskFullOnWrite) {
        cleanupTemp();
        errorOut = "写入临时文件失败（注入故障：模拟磁盘空间不足 ENOSPC）";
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

    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::InterruptBeforeReplace) {
        cleanupTemp();
        errorOut = "写入在替换前中断（注入故障：模拟原子提交前中断）";
        return false;
    }
    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::ReplaceFailure) {
        cleanupTemp();
        errorOut = "原子替换目标文件失败（注入故障：模拟替换失败）";
        return false;
    }

    if (!::MoveFileExW(tempPath.wstring().c_str(), targetPath.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD lastErr = ::GetLastError();
        cleanupTemp();
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
    }
    return true;
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto seq = s_seq.fetch_add(1, std::memory_order_relaxed);
        tempPath = parentDir / pathFromUtf8(
            "." + baseName + ".fpga_tmp_" + std::to_string(pid) + "_" +
            std::to_string(rnd ^ seq));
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

    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::DiskFullOnWrite) {
        cleanupTemp();
        errorOut = "写入临时文件失败（注入故障：模拟磁盘空间不足 ENOSPC）";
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

    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::InterruptBeforeReplace) {
        cleanupTemp();
        errorOut = "写入在替换前中断（注入故障：模拟原子提交前中断）";
        return false;
    }
    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::ReplaceFailure) {
        cleanupTemp();
        errorOut = "原子替换目标文件失败（注入故障：模拟替换失败）";
        return false;
    }

    if (::rename(tempPath.c_str(), targetPath.c_str()) != 0) {
        const int saved = errno;
        cleanupTemp();
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "：" + std::strerror(saved);
        return false;
    }
    return true;
#endif
}

} // namespace fpga::core
