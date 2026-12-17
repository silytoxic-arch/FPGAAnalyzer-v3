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

bool checkTargetWritablePrecheck(const std::filesystem::path& targetPath,
                                 std::string& errorOut) {
    errorOut.clear();
    if (targetPath.empty()) {
        errorOut = "目标文件路径为空";
        return false;
    }

    std::error_code symEc;
    const auto symStatus = std::filesystem::symlink_status(targetPath, symEc);
    if (symEc && symEc != std::errc::no_such_file_or_directory) {
        errorOut = "无法检查目标文件状态 " + pathToUtf8(targetPath) + "：" + symEc.message();
        return false;
    }
    const bool entryExists = (!symEc && symStatus.type() != std::filesystem::file_type::not_found);

    std::error_code stEc;
    const auto targetStatus = std::filesystem::status(targetPath, stEc);
    if (entryExists && !stEc && targetStatus.type() == std::filesystem::file_type::directory) {
        errorOut = "目标路径是目录，不能作为输出文件覆盖：" + pathToUtf8(targetPath);
        return false;
    }

    const bool targetExists = (!stEc && targetStatus.type() != std::filesystem::file_type::not_found);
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
        // Real OS effective write permission check (catches 0444, 0464 owner-ro/group-rw, ACLs,
        // read-only mounts, and symlinks pointing to read-only files without modifying permissions).
        if (::access(targetPath.c_str(), W_OK) != 0) {
            const int saved = errno;
            errorOut = "拒绝覆盖无有效写权限的目标文件：" + pathToUtf8(targetPath) +
                       "（" + std::strerror(saved) + "）";
            return false;
        }
        // Extra guard for privileged users (e.g. root) when file has zero write bits at all.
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
    const std::filesystem::path parentDir = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::path(".");
    std::filesystem::path ancestor = parentDir;
    while (!ancestor.empty()) {
        std::error_code aEc;
        const auto aSt = std::filesystem::status(ancestor, aEc);
        if (!aEc && aSt.type() != std::filesystem::file_type::not_found) {
            if (aSt.type() != std::filesystem::file_type::directory) {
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
            break;
        }
        if (aEc && aEc != std::errc::no_such_file_or_directory) {
            errorOut = "无法访问输出父目录 " + pathToUtf8(ancestor) + "：" + aEc.message();
            return false;
        }
        const auto up = ancestor.parent_path();
        if (up == ancestor) break;
        ancestor = up;
    }

    return true;
}

namespace {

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
        // Track which directories did not exist so failed batch staging can clean them up cleanly.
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
#endif
    tempPathOut = std::move(tempPath);
    return true;
}

bool replaceTempOntoTarget(const std::filesystem::path& tempPath,
                           const std::filesystem::path& targetPath,
                           std::string& errorOut) {
    errorOut.clear();
    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::InterruptBeforeReplace) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        errorOut = "写入在替换前中断（注入故障：模拟原子提交前中断）";
        return false;
    }
    if (faultMatches(targetPath) && g_injectedFault == AtomicWriteFault::ReplaceFailure) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        errorOut = "原子替换目标文件失败（注入故障：模拟替换失败）";
        return false;
    }
#ifdef _WIN32
    if (!::MoveFileExW(tempPath.wstring().c_str(), targetPath.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD lastErr = ::GetLastError();
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "（Win32 错误码 " + std::to_string(lastErr) + "）";
        return false;
    }
    return true;
#else
    if (::rename(tempPath.c_str(), targetPath.c_str()) != 0) {
        const int saved = errno;
        ::unlink(tempPath.c_str());
        errorOut = "原子替换目标文件失败 " + pathToUtf8(targetPath) +
                   "：" + std::strerror(saved);
        return false;
    }
    return true;
#endif
}

} // namespace

bool atomicWriteFile(const std::filesystem::path& targetPath,
                     std::string_view content,
                     std::string& errorOut) {
    if (!checkTargetWritablePrecheck(targetPath, errorOut)) {
        return false;
    }
    std::filesystem::path tempPath;
    if (!stageTempFilePayload(targetPath, content, tempPath, nullptr, errorOut)) {
        return false;
    }
    return replaceTempOntoTarget(tempPath, targetPath, errorOut);
}

bool atomicWriteFilesBatch(const std::vector<StagedFileWrite>& writes,
                           std::string& errorOut) {
    errorOut.clear();
    if (writes.empty()) return true;

    // Phase 1: Unified non-destructive pre-check across ALL targets BEFORE creating any dirs or files.
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string preErr;
        if (!checkTargetWritablePrecheck(writes[i].targetPath, preErr)) {
            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + preErr;
            return false;
        }
        for (std::size_t j = i + 1; j < writes.size(); ++j) {
            if (pathsResolveToSameTarget(writes[i].targetPath, writes[j].targetPath)) {
                errorOut = "多目标输出路径冲突：" + writes[i].label + " 与 " + writes[j].label +
                           " 指向同一物理目标（" + pathToUtf8(writes[i].targetPath) + "）";
                return false;
            }
        }
    }

    // Phase 2: Stage ALL payloads into sibling temp files BEFORE committing ANY target.
    struct StagedItem {
        std::filesystem::path tempPath;
        bool existedBefore{false};
        bool wasSymlink{false};
        std::filesystem::path symlinkTarget;
        std::string origBytes;
        std::filesystem::perms origPerms{std::filesystem::perms::unknown};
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
        for (const auto& d : createdDirs) {
            std::error_code rmEc;
            std::filesystem::remove(d, rmEc); // removes only if empty
        }
    };

    for (std::size_t i = 0; i < writes.size(); ++i) {
        // Capture pre-commit state for rollback if a later target fails during commit
        std::error_code lsec;
        const auto lst = std::filesystem::symlink_status(writes[i].targetPath, lsec);
        if (!lsec && lst.type() != std::filesystem::file_type::not_found) {
            staged[i].existedBefore = true;
            if (lst.type() == std::filesystem::file_type::symlink) {
                staged[i].wasSymlink = true;
                std::error_code rlEc;
                staged[i].symlinkTarget = std::filesystem::read_symlink(writes[i].targetPath, rlEc);
            } else if (lst.type() == std::filesystem::file_type::regular) {
                staged[i].origPerms = lst.permissions();
                std::ifstream ifs(writes[i].targetPath, std::ios::binary);
                if (ifs) {
                    staged[i].origBytes.assign(
                        std::istreambuf_iterator<char>(ifs),
                        std::istreambuf_iterator<char>());
                }
            }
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

    // Phase 3: Commit all staged temp files; if ANY commit fails mid-batch, roll back prior commits.
    for (std::size_t i = 0; i < writes.size(); ++i) {
        std::string repErr;
        if (!replaceTempOntoTarget(staged[i].tempPath, writes[i].targetPath, repErr)) {
            staged[i].tempPath.clear();
            cleanupUncommittedTemps();

            // Best-effort rollback of already-committed targets [0 .. i-1]
            std::size_t rollbackOkCount = 0;
            std::size_t rollbackFailCount = 0;
            // Temporarily disable injected fault during rollback so recovery writes can actually execute
            ScopedAtomicWriteFault clearFaultForRollback(AtomicWriteFault::None);
            for (std::size_t k = i; k > 0; --k) {
                const std::size_t idx = k - 1;
                if (!staged[idx].committed) continue;
                bool rbOk = false;
                if (!staged[idx].existedBefore) {
                    std::error_code rmEc;
                    std::filesystem::remove(writes[idx].targetPath, rmEc);
                    rbOk = !rmEc;
                } else if (staged[idx].wasSymlink && !staged[idx].symlinkTarget.empty()) {
                    std::error_code rmEc, slEc;
                    std::filesystem::remove(writes[idx].targetPath, rmEc);
                    std::filesystem::create_symlink(staged[idx].symlinkTarget, writes[idx].targetPath, slEc);
                    rbOk = !rmEc && !slEc;
                } else {
                    std::string rbErr;
                    std::filesystem::path rbTmp;
                    if (stageTempFilePayload(writes[idx].targetPath, staged[idx].origBytes, rbTmp, nullptr, rbErr) &&
                        replaceTempOntoTarget(rbTmp, writes[idx].targetPath, rbErr)) {
                        if (staged[idx].origPerms != std::filesystem::perms::unknown) {
                            std::error_code pEc;
                            std::filesystem::permissions(writes[idx].targetPath, staged[idx].origPerms,
                                                         std::filesystem::perm_options::replace, pEc);
                        }
                        rbOk = true;
                    }
                }
                if (rbOk) ++rollbackOkCount;
                else ++rollbackFailCount;
            }
            cleanupCreatedEmptyDirs();

            errorOut = (writes[i].label.empty() ? "" : (writes[i].label + "：")) + repErr +
                       "（多目标提交中途回退：已恢复 " + std::to_string(rollbackOkCount) +
                       " 项，回退失败 " + std::to_string(rollbackFailCount) + " 项）";
            return false;
        }
        staged[i].committed = true;
        staged[i].tempPath.clear();
    }
    return true;
}

} // namespace fpga::core
