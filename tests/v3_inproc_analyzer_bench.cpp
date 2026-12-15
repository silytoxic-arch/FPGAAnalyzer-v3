// M0-R1 In-Process C++ Analyzer Benchmark & Evidence Harness
// M0-R1-01: Unified path validation returns the canonical absolute target inside `--sandbox-root`;
//   ALL file deletes, overwrites, CWD switches, and writes strictly operate on THAT returned path,
//   checking hard-link counts, O_NOFOLLOW, error codes, and post-operation state.
// M0-R1-02: `evict` requires a fresh exclusive directory inside sandbox and creates every file with
//   O_CREAT | O_EXCL | O_NOFOLLOW (rejecting pre-existing files, symlinks, and hard-link targets).
// M0-R1-05: Supports full Analyzer config forwarding (--disable, --mandatory-only, --top-module,
//   --include-dir, --define) and `--emit-full-json-dir` writing real product `fpga::report::writeJson`
//   so Scenario E can be compared against independent uncached CLI reference on ALL business fields!
// Built ONLY when -DFPGA_BUILD_BENCHMARKS=ON; never installed or packaged.

#include "analysis/analyzer.h"
#include "analysis/analysis_cache.h"
#include "analysis/function_recursion.h"
#include "core/platform_path.h"
#include "parser/design_parser.h"
#include "report/report_writer.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
constexpr const char* kOwnerMarker = ".fpga_m0_sandbox_owner";

std::uint64_t currentPeakRssBytes() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<std::uint64_t>(pmc.PeakWorkingSetSize);
    }
    return 0;
#else
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#ifdef __APPLE__
        return static_cast<std::uint64_t>(ru.ru_maxrss);
#else
        return static_cast<std::uint64_t>(ru.ru_maxrss) * 1024ULL;
#endif
    }
    return 0;
#endif
}

bool isSymlinkOrReparse(const std::filesystem::path& p) {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec) return false;
    if (std::filesystem::is_symlink(st)) return true;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
#endif
    return false;
}

bool isSameOrAncestor(const std::filesystem::path& candidate, const std::filesystem::path& target) {
    auto itC = candidate.begin();
    auto itT = target.begin();
    for (; itC != candidate.end() && itT != target.end(); ++itC, ++itT) {
        if (*itC != *itT) return false;
    }
    return itC == candidate.end();
}

// Validates sandbox ownership and returns the canonical absolute target path strictly inside
// `sandboxRoot`. Relative `rawTarget` is resolved strictly against `sandboxRoot` (NEVER CWD).
std::optional<std::filesystem::path> validateAndResolveSandboxTarget(
    const std::filesystem::path& sandboxRoot,
    const std::string& expectedToken,
    const std::filesystem::path& rawTarget,
    std::string& errOut,
    bool requireNonEmptyRaw = true,
    bool allowRootItself = false) {
    if (sandboxRoot.empty() || expectedToken.empty()) {
        errOut = "M0-R1-01: mutating/writing mode requires --sandbox-root and --sandbox-token";
        return std::nullopt;
    }
    if (requireNonEmptyRaw && rawTarget.empty()) {
        errOut = "M0-R1-01: empty target path rejected";
        return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::exists(sandboxRoot, ec) || !std::filesystem::is_directory(sandboxRoot, ec) ||
        isSymlinkOrReparse(sandboxRoot)) {
        errOut = "M0-R1-01: invalid or symlink sandbox root";
        return std::nullopt;
    }
    const auto markerPath = sandboxRoot / kOwnerMarker;
    if (!std::filesystem::is_regular_file(markerPath, ec) || isSymlinkOrReparse(markerPath)) {
        errOut = "M0-R1-01: missing or invalid sandbox ownership marker";
        return std::nullopt;
    }
    {
        std::ifstream mf(markerPath, std::ios::binary);
        std::string actual;
        std::getline(mf, actual);
        while (!actual.empty() && (actual.back() == '\r' || actual.back() == '\n')) actual.pop_back();
        if (actual != expectedToken) {
            errOut = "M0-R1-01: sandbox ownership token mismatch";
            return std::nullopt;
        }
    }
    for (const auto& part : rawTarget) {
        if (part == "..") {
            errOut = "M0-R1-01: path traversal '..' rejected";
            return std::nullopt;
        }
    }
    const auto canonRoot = std::filesystem::canonical(sandboxRoot, ec);
    if (ec || canonRoot == canonRoot.root_path()) {
        errOut = "M0-R1-01: cannot canonicalize sandbox root or root is filesystem root";
        return std::nullopt;
    }
    if (const char* homeEnv = std::getenv("HOME"); homeEnv && homeEnv[0] != '\0') {
        std::error_code hec;
        const auto canonHome = std::filesystem::weakly_canonical(fpga::core::pathFromUtf8(homeEnv), hec);
        if (!hec && isSameOrAncestor(canonRoot, canonHome)) {
            errOut = "M0-R1-01: sandbox root equals or is ancestor of HOME";
            return std::nullopt;
        }
    }

    // Resolve relative paths strictly against `canonRoot` (NEVER process CWD!).
    // For absolute paths on macOS where `/var` symlinks to `/private/var`, accept prefix matching
    // either `canonRoot` or `sandboxRoot.lexically_normal()` while still checking every component inside!
    std::filesystem::path absTarget;
    if (!rawTarget.is_absolute()) {
        absTarget = (canonRoot / rawTarget).lexically_normal();
    } else {
        const auto normRaw = rawTarget.lexically_normal();
        const auto normSb = sandboxRoot.lexically_normal();
        const auto relSb = normRaw.lexically_relative(normSb);
        if (!relSb.empty() && relSb.begin() != relSb.end() && *relSb.begin() != "..") {
            absTarget = (canonRoot / relSb).lexically_normal();
        } else {
            absTarget = normRaw;
        }
    }

    const auto relWalk = absTarget.lexically_relative(canonRoot);
    if (relWalk.empty()) {
        errOut = "M0-R1-01: target lexically outside sandbox root";
        return std::nullopt;
    }
    if (!allowRootItself && relWalk == ".") {
        errOut = "M0-R1-01: target cannot equal sandbox root";
        return std::nullopt;
    }
    // Walk every component from canonRoot to absTarget rejecting '..' and symlinks/reparse points
    std::filesystem::path walk = canonRoot;
    for (const auto& part : relWalk) {
        if (part == "..") {
            errOut = "M0-R1-01: target lexically escapes sandbox root";
            return std::nullopt;
        }
        if (part == ".") continue;
        walk /= part;
        if (isSymlinkOrReparse(walk)) {
            errOut = "M0-R1-01: symlink/reparse point rejected at component " + fpga::core::pathToGenericUtf8(walk);
            return std::nullopt;
        }
    }
    const auto canonTarget = std::filesystem::weakly_canonical(absTarget, ec);
    if (ec || !isSameOrAncestor(canonRoot, canonTarget)) {
        errOut = "M0-R1-01: canonical target escapes sandbox root";
        return std::nullopt;
    }
    if (!allowRootItself && canonTarget == canonRoot) {
        errOut = "M0-R1-01: canonical target equals sandbox root";
        return std::nullopt;
    }
    return canonTarget;
}

#ifndef _WIN32
struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int f) : fd(f) {}
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) { if (fd >= 0) ::close(fd); fd = o.fd; o.fd = -1; }
        return *this;
    }
    int get() const { return fd; }
    bool valid() const { return fd >= 0; }
};

// Walk directory components strictly using openat(..., O_DIRECTORY | O_NOFOLLOW)
// so intermediate directory symlink/reparse swaps after validation are atomically rejected!
ScopedFd openSandboxDirChainFd(const std::filesystem::path& canonRoot,
                               const std::filesystem::path& relDir,
                               std::string& errOut,
                               bool& isSecurityReject) {
    isSecurityReject = false;
    ScopedFd cur(::open(canonRoot.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (!cur.valid()) {
        isSecurityReject = (errno == ELOOP || errno == ENOTDIR);
        errOut = std::string("R1-F08: open sandbox root dir failed: ") + std::strerror(errno);
        return {};
    }
    for (const auto& part : relDir) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            isSecurityReject = true;
            errOut = "R1-F08: '..' component rejected in dir-FD walk";
            return {};
        }
        const std::string comp = fpga::core::pathToUtf8(part);
        ScopedFd next(::openat(cur.get(), comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (!next.valid()) {
            isSecurityReject = (errno == ELOOP || errno == ENOTDIR);
            errOut = std::string("R1-F08: openat(O_DIRECTORY|O_NOFOLLOW) failed at '") + comp + "': " + std::strerror(errno);
            return {};
        }
        cur = std::move(next);
    }
    return cur;
}

bool createExclusiveFileAtFd(int dirFd, const std::string& leafName, std::string_view payload, std::string& errOut) {
    ScopedFd fd(::openat(dirFd, leafName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (!fd.valid()) {
        errOut = std::string("R1-F08: openat(O_CREAT|O_EXCL|O_NOFOLLOW) rejected '") + leafName + "': " + std::strerror(errno);
        return false;
    }
    const ssize_t written = ::write(fd.get(), payload.data(), payload.size());
    const int savedErr = errno;
    if (written != static_cast<ssize_t>(payload.size())) {
        errOut = std::string("R1-F08: write failed: ") + std::strerror(savedErr);
        return false;
    }
    return true;
}
#endif

// Safely overwrite an existing regular file strictly inside sandbox (FD-bound + inode/dev verified!)
bool safeOverwriteSandboxFileBound(const std::filesystem::path& canonRoot,
                                   const std::filesystem::path& absPath,
                                   std::string_view payload,
                                   bool verifyIdentity,
                                   std::uint64_t expectedParentDev,
                                   std::uint64_t expectedParentIno,
                                   std::uint64_t expectedDev,
                                   std::uint64_t expectedIno,
                                   std::string& errOut,
                                   bool& isSecurityReject) {
    isSecurityReject = false;
#ifdef _WIN32
    errOut = "R1-F08: safeOverwriteSandboxFileBound unverified on Windows without native handle/reparse checks";
    return false;
#else
    const auto rel = absPath.lexically_relative(canonRoot);
    const auto relParent = rel.parent_path();
    const std::string leaf = fpga::core::pathToUtf8(rel.filename());
    ScopedFd parentFd = openSandboxDirChainFd(canonRoot, relParent, errOut, isSecurityReject);
    if (!parentFd.valid()) return false;

    if (verifyIdentity) {
        struct stat pSt{};
        if (::fstat(parentFd.get(), &pSt) != 0 ||
            static_cast<std::uint64_t>(pSt.st_dev) != expectedParentDev ||
            static_cast<std::uint64_t>(pSt.st_ino) != expectedParentIno) {
            isSecurityReject = true;
            errOut = "R1-F08: parent directory identity (dev/ino) changed after validation";
            return false;
        }
    }

    ScopedFd fd(::openat(parentFd.get(), leaf.c_str(), O_WRONLY | O_NOFOLLOW));
    if (!fd.valid()) {
        if (errno == ELOOP) isSecurityReject = true;
        errOut = std::string("M0-R1-01: open(O_WRONLY|O_NOFOLLOW) failed: ") + std::strerror(errno);
        return false;
    }
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) {
        errOut = std::string("M0-R1-01: fstat failed: ") + std::strerror(errno);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        isSecurityReject = true;
        errOut = "M0-R1-01: target is not a regular file";
        return false;
    }
    if (st.st_nlink > 1) {
        isSecurityReject = true;
        errOut = "M0-R1-02: refusing to truncate hard-linked file (st_nlink > 1)";
        return false;
    }
    if (verifyIdentity &&
        (static_cast<std::uint64_t>(st.st_dev) != expectedDev ||
         static_cast<std::uint64_t>(st.st_ino) != expectedIno)) {
        isSecurityReject = true;
        errOut = "R1-F08: target file identity (dev/ino) changed after validation (post-validation replacement rejected)";
        return false;
    }
    if (::ftruncate(fd.get(), 0) != 0) {
        errOut = std::string("M0-R1-01: ftruncate failed: ") + std::strerror(errno);
        return false;
    }
    const ssize_t written = ::write(fd.get(), payload.data(), payload.size());
    const int savedErr = errno;
    if (written != static_cast<ssize_t>(payload.size())) {
        errOut = std::string("M0-R1-01: write incomplete: ") + std::strerror(savedErr);
        return false;
    }
    // Verify written content via openat on same parentFd + identity check
    ScopedFd rfd(::openat(parentFd.get(), leaf.c_str(), O_RDONLY | O_NOFOLLOW));
    if (!rfd.valid()) {
        errOut = "R1-F08: post-write verification openat failed";
        return false;
    }
    struct stat rst{};
    if (::fstat(rfd.get(), &rst) != 0 ||
        rst.st_dev != st.st_dev || rst.st_ino != st.st_ino) {
        isSecurityReject = true;
        errOut = "R1-F08: target identity changed during write verification";
        return false;
    }
    std::string readBack(payload.size() + 16, '\0');
    const ssize_t nread = ::read(rfd.get(), readBack.data(), readBack.size());
    if (nread != static_cast<ssize_t>(payload.size()) ||
        std::string_view(readBack.data(), static_cast<std::size_t>(nread)) != payload) {
        errOut = "M0-R1-01: post-write header verification mismatch";
        return false;
    }
    return true;
#endif
}

// Atomically create a brand-new regular file (O_CREAT|O_EXCL|O_NOFOLLOW); refuses existing/symlinks/hardlinks!
bool safeCreateExclusiveSandboxFile(const std::filesystem::path& absPath, std::string_view payload, std::string& errOut) {
#ifdef _WIN32
    if (std::filesystem::exists(absPath) || isSymlinkOrReparse(absPath)) {
        errOut = "M0-R1-02: refusing pre-existing file or reparse point";
        return false;
    }
    std::ofstream out(absPath, std::ios::binary | std::ios::trunc);
    if (!out) { errOut = "M0-R1-02: failed to open new file"; return false; }
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    out.flush();
    if (!out) { errOut = "M0-R1-02: write failed"; return false; }
    return true;
#else
    if (isSymlinkOrReparse(absPath)) {
        errOut = "M0-R1-02: refusing symlink at target file";
        return false;
    }
    const int fd = ::open(absPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        errOut = std::string("M0-R1-02: open(O_CREAT|O_EXCL|O_NOFOLLOW) rejected: ") + std::strerror(errno);
        return false;
    }
    const ssize_t written = ::write(fd, payload.data(), payload.size());
    const int savedErr = errno;
    const int closeRc = ::close(fd);
    if (written != static_cast<ssize_t>(payload.size()) || closeRc != 0) {
        errOut = std::string("M0-R1-02: write/close failed: ") + std::strerror(savedErr);
        return false;
    }
    return true;
#endif
}

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(static_cast<char>(c)); break;
        }
    }
    return out;
}

std::string normalizeRelPath(const std::filesystem::path& p, const std::filesystem::path& projRoot) {
    std::error_code ec;
    const auto normP = std::filesystem::weakly_canonical(p, ec);
    const auto useP = ec ? p.lexically_normal() : normP;
    if (!projRoot.empty()) {
        std::error_code rec;
        const auto normR = std::filesystem::weakly_canonical(projRoot, rec);
        const auto useR = rec ? projRoot.lexically_normal() : normR;
        const auto rel = useP.lexically_relative(useR);
        const auto relStr = fpga::core::pathToGenericUtf8(rel);
        if (!relStr.empty() && !relStr.starts_with("..")) return relStr;
    }
    return fpga::core::pathToGenericUtf8(useP);
}

std::string violationsDigest(const fpga::analysis::AnalysisResult& r,
                             const std::filesystem::path& projRoot) {
    std::vector<std::string> items;
    items.reserve(r.violations.size());
    for (const auto& v : r.violations) {
        std::ostringstream os;
        os << v.ruleId << '\x1f'
           << static_cast<int>(v.severity) << '\x1f'
           << normalizeRelPath(v.file, projRoot) << '\x1f'
           << v.line << '\x1f' << v.column << '\x1f'
           << v.module.value_or("") << '\x1f'
           << v.signal.value_or("") << '\x1f'
           << v.message << '\x1f'
           << v.description << '\x1f'
           << v.recommendation;
        items.push_back(os.str());
    }
    std::sort(items.begin(), items.end());
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::string_view sv) {
        for (unsigned char c : sv) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        h ^= 0xffU;
        h *= 1099511628211ULL;
    };
    for (const auto& it : items) mix(it);
    mix("ERR:" + std::to_string(r.errors.size()));
    for (const auto& e : r.errors) mix(e);
    mix("DU:" + std::to_string(r.designUnits));
    mix("FA:" + std::to_string(r.filesAnalyzed));
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << h;
    return ss.str();
}

void printResultJson(const std::string& label, int runIdx, double wallMs,
                     const fpga::analysis::AnalysisResult& r,
                     const std::filesystem::path& projRoot,
                     const std::string& fullJsonPath = "",
                     const std::string& resolvedTarget = "") {
    std::error_code ec;
    const auto curCwd = fpga::core::pathToGenericUtf8(std::filesystem::current_path(ec));
    std::cout << std::fixed << std::setprecision(4)
              << "{\"label\":\"" << jsonEscape(label) << "\""
              << ",\"run\":" << runIdx
              << ",\"wall_ms\":" << wallMs
              << ",\"total_ms\":" << r.timings.totalMs
              << ",\"preprocess_ms\":" << r.timings.preprocessMs
              << ",\"parse_and_file_rules_ms\":" << r.timings.parseAndFileRulesMs
              << ",\"standard_rules_ms\":" << r.timings.standardRulesMs
              << ",\"rtl_ir_build_ms\":" << r.timings.standardRtlIrBuildMs
              << ",\"rtl_ir_rules_ms\":" << r.timings.standardRtlIrRulesMs
              << ",\"yosys_ms\":" << r.timings.yosysMs
              << ",\"yosys_prepare_ms\":" << r.timings.yosysPrepareMs
              << ",\"yosys_process_ms\":" << r.timings.yosysProcessMs
              << ",\"yosys_read_json_ms\":" << r.timings.yosysReadJsonMs
              << ",\"yosys_parse_json_ms\":" << r.timings.yosysParseJsonMs
              << ",\"yosys_netlist_ms\":" << r.timings.yosysNetlistMs
              << ",\"yosys_cleanup_ms\":" << r.timings.yosysCleanupMs
              << ",\"yosys_json_bytes\":" << r.timings.yosysJsonBytes
              << ",\"yosys_cache_hit\":" << (r.timings.yosysCacheHit ? "true" : "false")
              << ",\"yosys_executed\":" << (r.yosysBackendExecuted ? "true" : "false")
              << ",\"yosys_netlist_source\":\"" << jsonEscape(r.yosysNetlistSource) << "\""
              << ",\"yosys_process_spawned\":" << (r.yosysProcessSpawned ? "true" : "false")
              << ",\"yosys_cache_outcome\":\"" << jsonEscape(r.yosysCache.outcome) << "\""
              << ",\"yosys_cache_reason\":\"" << jsonEscape(r.yosysCache.reason) << "\""
              << ",\"yosys_status\":\"" << jsonEscape(r.yosysBackendStatus) << "\""
              << ",\"file_cache_hits\":" << r.cacheHits
              << ",\"file_cache_misses\":" << r.cacheMisses
              << ",\"files_analyzed\":" << r.filesAnalyzed
              << ",\"design_units\":" << r.designUnits
              << ",\"violations\":" << r.violations.size()
              << ",\"errors\":" << r.errors.size()
              << ",\"violations_digest\":\"" << violationsDigest(r, projRoot) << "\""
              << ",\"peak_rss_bytes\":" << currentPeakRssBytes()
              << ",\"actual_cwd\":\"" << jsonEscape(curCwd) << "\"";
    if (!fullJsonPath.empty()) {
        std::cout << ",\"full_json_path\":\"" << jsonEscape(fullJsonPath) << "\"";
    }
    if (!resolvedTarget.empty()) {
        std::cout << ",\"resolved_target\":\"" << jsonEscape(resolvedTarget) << "\"";
    }
    std::cout << "}\n";
}

} // namespace

int main(int argc, char** argv) {
    using namespace fpga::analysis;
    std::string mode = "repeat";
    std::vector<std::filesystem::path> inputs;
    AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    int repeats = 2;
    std::string mutateTarget;
    std::string mutateDir;
    std::filesystem::path sandboxRoot;
    std::string sandboxToken;
    std::filesystem::path emitJsonDir;
    int testPostValidateWaitMs = 0;
    std::filesystem::path testReadyFile;

    for (int i = 1; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a == "--mode" && i + 1 < argc) mode = argv[++i];
        else if (a == "--repeats" && i + 1 < argc) repeats = std::stoi(argv[++i]);
        else if (a == "--yosys") opts.enableYosysBackend = true;
        else if (a == "--yosys-path" && i + 1 < argc) {
            opts.enableYosysBackend = true;
            opts.yosysPath = fpga::core::pathFromUtf8(argv[++i]);
        } else if (a == "--yosys-cache-dir" && i + 1 < argc) {
            opts.yosysCacheDir = fpga::core::pathFromUtf8(argv[++i]);
        } else if (a == "--refresh-yosys-cache") {
            opts.refreshYosysCache = true;
        } else if (a == "--incremental-cache") opts.enableIncrementalCache = true;
        else if (a == "--standard" && i + 1 < argc) {
            const std::string stdArg(argv[++i]);
            if (stdArg == "gjb10157" || stdArg == "GJB10157-2021") opts.standardId = "GJB10157-2021";
            else if (stdArg == "gjb9765" || stdArg == "GJB9765-2020") opts.standardId = "GJB9765-2020";
            else opts.standardId = stdArg;
        }
        else if (a == "--include-dir" && i + 1 < argc) opts.includeDirectories.push_back(fpga::core::pathFromUtf8(argv[++i]));
        else if (a == "--define" && i + 1 < argc) opts.defines.emplace_back(argv[++i]);
        else if (a == "--disable" && i + 1 < argc) opts.disabledRules.emplace_back(argv[++i]);
        else if (a == "--mandatory-only") opts.mandatoryOnly = true;
        else if (a == "--top-module" && i + 1 < argc) opts.topModule = std::string(argv[++i]);
        else if (a == "--mutate-file" && i + 1 < argc) mutateTarget = argv[++i];
        else if (a == "--mutate-cwd" && i + 1 < argc) mutateDir = argv[++i];
        else if (a == "--sandbox-root" && i + 1 < argc) sandboxRoot = fpga::core::pathFromUtf8(argv[++i]);
        else if (a == "--sandbox-token" && i + 1 < argc) sandboxToken = argv[++i];
        else if (a == "--emit-full-json-dir" && i + 1 < argc) emitJsonDir = fpga::core::pathFromUtf8(argv[++i]);
        else if (a == "--test-post-validate-wait-ms" && i + 1 < argc) testPostValidateWaitMs = std::stoi(argv[++i]);
        else if (a == "--test-ready-file" && i + 1 < argc) testReadyFile = fpga::core::pathFromUtf8(argv[++i]);
        else if (!a.empty() && a[0] != '-') inputs.push_back(fpga::core::pathFromUtf8(a));
        else {
            std::cerr << "[CLI ERROR] Unknown or incomplete option: " << a << "\n";
            return 2;
        }
    }

    std::filesystem::path projRoot;
    if (!inputs.empty()) {
        std::error_code ec;
        projRoot = std::filesystem::is_directory(inputs.front(), ec) ? inputs.front() : inputs.front().parent_path();
    }

    std::optional<std::filesystem::path> validatedJsonDir;
    if (!emitJsonDir.empty()) {
        std::string jerr;
        validatedJsonDir = validateAndResolveSandboxTarget(sandboxRoot, sandboxToken, emitJsonDir, jerr, true, true);
        if (!validatedJsonDir) {
            std::cerr << "[SAFETY REJECTED] emit-full-json-dir: " << jerr << "\n";
            return 3;
        }
        std::error_code ec;
        std::filesystem::create_directories(*validatedJsonDir, ec);
        if (ec) {
            std::cerr << "[IO ERROR] cannot create emit-full-json-dir\n";
            return 4;
        }
    }

    auto maybeEmitJson = [&](int runIdx, const AnalysisResult& res) -> std::string {
        if (!validatedJsonDir) return "";
        const auto jf = *validatedJsonDir / ("run_" + std::to_string(runIdx) + ".json");
        std::ostringstream os;
        fpga::report::writeJson(res, os);
        std::string werr;
        if (!safeCreateExclusiveSandboxFile(jf, os.str(), werr)) {
            std::cerr << "[SAFETY REJECTED] emit JSON failed: " << werr << "\n";
            std::exit(3);
        }
        return fpga::core::pathToGenericUtf8(jf);
    };

    if (mode == "repeat") {
        const Analyzer analyzer(opts);
        for (int r = 0; r <= repeats; ++r) {
            const auto t0 = Clock::now();
            const auto res = analyzer.analyzePaths(inputs);
            const double wms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            const std::string jp = maybeEmitJson(r, res);
            printResultJson(r == 0 ? "first" : "repeat", r, wms, res, projRoot, jp);
        }
        return 0;
    }

    if (mode == "mutate-rom" || mode == "mutate-header" || mode == "mutate-cwd") {
        std::string safetyErr;
        const auto rawPath = (mode == "mutate-cwd")
            ? fpga::core::pathFromUtf8(mutateDir)
            : fpga::core::pathFromUtf8(mutateTarget);
        const auto validatedTarget = validateAndResolveSandboxTarget(sandboxRoot, sandboxToken, rawPath, safetyErr);
        if (!validatedTarget) {
            std::cerr << "[SAFETY REJECTED] " << safetyErr << "\n";
            return 3;
        }
        const std::string resolvedStr = fpga::core::pathToGenericUtf8(*validatedTarget);
        std::error_code rootEc;
        const auto canonRoot = std::filesystem::canonical(sandboxRoot, rootEc);

        // R1-F08: Capture pre-operation object identity (dev/ino) of parent & target immediately after validation
        bool hasPreIdentity = false;
        std::uint64_t preParentDev = 0, preParentIno = 0, preTargetDev = 0, preTargetIno = 0;
#ifndef _WIN32
        {
            struct stat pSt{}, tSt{};
            const auto parentPath = validatedTarget->parent_path();
            if (::lstat(parentPath.c_str(), &pSt) == 0 && ::lstat(validatedTarget->c_str(), &tSt) == 0) {
                preParentDev = static_cast<std::uint64_t>(pSt.st_dev);
                preParentIno = static_cast<std::uint64_t>(pSt.st_ino);
                preTargetDev = static_cast<std::uint64_t>(tSt.st_dev);
                preTargetIno = static_cast<std::uint64_t>(tSt.st_ino);
                hasPreIdentity = true;
            }
        }
#endif

        const Analyzer analyzer(opts);
        {
            const auto t0 = Clock::now();
            const auto res = analyzer.analyzePaths(inputs);
            printResultJson("before_mutation", 0,
                            std::chrono::duration<double, std::milli>(Clock::now() - t0).count(),
                            res, projRoot, "", resolvedStr);
        }

        // Controlled R1-F08 test-only synchronization window to test post-validation target/dir replacement
        if (testPostValidateWaitMs > 0) {
            if (!testReadyFile.empty()) {
                std::string rerr;
                const auto vReady = validateAndResolveSandboxTarget(sandboxRoot, sandboxToken, testReadyFile, rerr);
                if (!vReady) {
                    std::cerr << "[SAFETY REJECTED] test-ready-file: " << rerr << "\n";
                    return 3;
                }
                std::string cerr;
                if (!safeCreateExclusiveSandboxFile(*vReady, "READY\n", cerr)) {
                    std::cerr << "[SAFETY REJECTED] test-ready-file write: " << cerr << "\n";
                    return 3;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(testPostValidateWaitMs));
        }

        // ALL actual mutations strictly use FD-bound operations + identity verification (NEVER raw `mutateTarget`!)
        if (mode == "mutate-rom") {
#ifndef _WIN32
            const auto rel = validatedTarget->lexically_relative(canonRoot);
            const auto relParent = rel.parent_path();
            const std::string leaf = fpga::core::pathToUtf8(rel.filename());
            std::string derr;
            bool secReject = false;
            ScopedFd parentFd = openSandboxDirChainFd(canonRoot, relParent, derr, secReject);
            if (!parentFd.valid()) {
                std::cerr << (secReject ? "[SAFETY REJECTED] " : "[OP FAILED] ") << derr << "\n";
                return secReject ? 3 : 4;
            }
            if (hasPreIdentity) {
                struct stat pSt{};
                if (::fstat(parentFd.get(), &pSt) != 0 ||
                    static_cast<std::uint64_t>(pSt.st_dev) != preParentDev ||
                    static_cast<std::uint64_t>(pSt.st_ino) != preParentIno) {
                    std::cerr << "[SAFETY REJECTED] R1-F08: parent directory identity changed after validation\n";
                    return 3;
                }
            }
            struct stat curSt{};
            if (::fstatat(parentFd.get(), leaf.c_str(), &curSt, AT_SYMLINK_NOFOLLOW) != 0) {
                std::cerr << "[OP FAILED] M0-R1-01: ROM target does not exist or is not a regular file: " << resolvedStr << "\n";
                return 4;
            }
            if (S_ISLNK(curSt.st_mode)) {
                std::cerr << "[SAFETY REJECTED] R1-F08: ROM target became symlink before unlinkat\n";
                return 3;
            }
            if (!S_ISREG(curSt.st_mode)) {
                std::cerr << "[OP FAILED] M0-R1-01: ROM target is not a regular file: " << resolvedStr << "\n";
                return 4;
            }
            if (hasPreIdentity &&
                (static_cast<std::uint64_t>(curSt.st_dev) != preTargetDev ||
                 static_cast<std::uint64_t>(curSt.st_ino) != preTargetIno)) {
                std::cerr << "[SAFETY REJECTED] R1-F08: ROM target identity (dev/ino) changed after validation\n";
                return 3;
            }
            if (::unlinkat(parentFd.get(), leaf.c_str(), 0) != 0) {
                std::cerr << "[OP FAILED] R1-F08: unlinkat failed: " << std::strerror(errno) << "\n";
                return 4;
            }
            struct stat postSt{};
            if (::fstatat(parentFd.get(), leaf.c_str(), &postSt, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) {
                std::cerr << "[OP FAILED] M0-R1-01: post-unlink verification failed for ROM target: " << resolvedStr << "\n";
                return 4;
            }
#else
            std::cerr << "[OP FAILED] R1-F08: FD-bound mutate-rom unverified on Windows\n";
            return 4;
#endif
        } else if (mode == "mutate-header") {
            std::string werr;
            bool secReject = false;
            const std::string newContent = "localparam HDR_VAL = 8'hFF;\n";
            if (!safeOverwriteSandboxFileBound(canonRoot, *validatedTarget, newContent,
                                               hasPreIdentity, preParentDev, preParentIno,
                                               preTargetDev, preTargetIno, werr, secReject)) {
                std::cerr << (secReject ? "[SAFETY REJECTED] " : "[OP FAILED] ") << werr << "\n";
                return secReject ? 3 : 4;
            }
        } else if (mode == "mutate-cwd") {
#ifndef _WIN32
            const auto rel = validatedTarget->lexically_relative(canonRoot);
            std::string derr;
            bool secReject = false;
            ScopedFd dirFd = openSandboxDirChainFd(canonRoot, rel, derr, secReject);
            if (!dirFd.valid()) {
                std::cerr << (secReject ? "[SAFETY REJECTED] " : "[OP FAILED] ")
                          << "M0-R1-01: CWD target is not a valid directory: " << resolvedStr << " (" << derr << ")\n";
                return secReject ? 3 : 4;
            }
            struct stat dSt{};
            if (::fstat(dirFd.get(), &dSt) != 0 || !S_ISDIR(dSt.st_mode)) {
                std::cerr << "[OP FAILED] R1-F08: fstat on CWD fd failed\n";
                return 4;
            }
            if (hasPreIdentity &&
                (static_cast<std::uint64_t>(dSt.st_dev) != preTargetDev ||
                 static_cast<std::uint64_t>(dSt.st_ino) != preTargetIno)) {
                std::cerr << "[SAFETY REJECTED] R1-F08: CWD directory identity (dev/ino) changed after validation\n";
                return 3;
            }
            if (::fchdir(dirFd.get()) != 0) {
                std::cerr << "[OP FAILED] R1-F08: fchdir failed: " << std::strerror(errno) << "\n";
                return 4;
            }
            std::error_code ec;
            const auto actualCwd = std::filesystem::canonical(std::filesystem::current_path(ec), ec);
            const auto expectedCwd = std::filesystem::canonical(*validatedTarget, ec);
            if (ec || actualCwd != expectedCwd) {
                std::cerr << "[OP FAILED] M0-R1-01: post-switch CWD verification failed\n";
                return 4;
            }
#else
            std::cerr << "[OP FAILED] R1-F08: FD-bound mutate-cwd unverified on Windows\n";
            return 4;
#endif
        }

        {
            const auto t0 = Clock::now();
            const auto res = analyzer.analyzePaths(inputs);
            printResultJson("after_mutation", 1,
                            std::chrono::duration<double, std::milli>(Clock::now() - t0).count(),
                            res, projRoot, "", resolvedStr);
        }
        return 0;
    }

    if (mode == "evict") {
        std::string safetyErr;
        const auto validatedRoot = validateAndResolveSandboxTarget(
            sandboxRoot, sandboxToken, fpga::core::pathFromUtf8(mutateDir), safetyErr);
        if (!validatedRoot) {
            std::cerr << "[SAFETY REJECTED] " << safetyErr << "\n";
            return 3;
        }
        // R1-F08: evict MUST atomically create a brand-new exclusive directory via mkdirat!
        // Rejects ANY pre-existing path: existing empty dir, non-empty dir, preplaced file, or symlink!
#ifndef _WIN32
        std::error_code rootEc;
        const auto canonRoot = std::filesystem::canonical(sandboxRoot, rootEc);
        const auto relEvict = validatedRoot->lexically_relative(canonRoot);
        const auto relParent = relEvict.parent_path();
        const std::string leafDir = fpga::core::pathToUtf8(relEvict.filename());
        std::string derr;
        bool secReject = false;
        ScopedFd parentFd = openSandboxDirChainFd(canonRoot, relParent, derr, secReject);
        if (!parentFd.valid()) {
            std::cerr << (secReject ? "[SAFETY REJECTED] " : "[OP FAILED] ") << derr << "\n";
            return secReject ? 3 : 4;
        }
        if (::mkdirat(parentFd.get(), leafDir.c_str(), 0700) != 0) {
            const int err = errno;
            if (err == EEXIST || err == ELOOP || err == ENOTDIR) {
                std::cerr << "[SAFETY REJECTED] R1-F08: evict target already exists (empty dir, non-empty dir, file, or symlink rejected): "
                          << std::strerror(err) << "\n";
                return 3;
            }
            std::cerr << "[OP FAILED] R1-F08: mkdirat failed for evict dir: " << std::strerror(err) << "\n";
            return 4;
        }
        ScopedFd evictFd(::openat(parentFd.get(), leafDir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (!evictFd.valid()) {
            std::cerr << "[SAFETY REJECTED] R1-F08: openat newly created evict dir failed: " << std::strerror(errno) << "\n";
            return 3;
        }
        const Analyzer analyzer(opts);
        std::vector<std::filesystem::path> projFiles;
        for (int idx = 0; idx < 18; ++idx) {
            const std::string fname = "proj_" + std::to_string(idx) + ".v";
            const auto f = *validatedRoot / fname;
            std::ostringstream content;
            content << "module m_ev_" << idx << "(input wire clk, input wire [7:0] d, output reg [7:0] q);\n"
                    << "  always @(posedge clk) q <= d ^ 8'd" << (idx + 1) << ";\n"
                    << "endmodule\n";
            std::string ferr;
            if (!createExclusiveFileAtFd(evictFd.get(), fname, content.str(), ferr)) {
                std::cerr << "[SAFETY REJECTED] " << ferr << "\n";
                return 3;
            }
            projFiles.push_back(f);
            const auto t0 = Clock::now();
            const auto res = analyzer.analyzePaths({f});
            printResultJson("evict_fill_" + std::to_string(idx), idx,
                            std::chrono::duration<double, std::milli>(Clock::now() - t0).count(),
                            res, *validatedRoot);
        }
        for (int idx : {0, 17}) {
            const auto t0 = Clock::now();
            const auto res = analyzer.analyzePaths({projFiles[static_cast<std::size_t>(idx)]});
            printResultJson("evict_recheck_" + std::to_string(idx), idx,
                            std::chrono::duration<double, std::milli>(Clock::now() - t0).count(),
                            res, *validatedRoot);
        }
        return 0;
#else
        std::cerr << "[OP FAILED] R1-F08: FD-bound evict unverified on Windows\n";
        return 4;
#endif
    }

    std::cerr << "[CLI ERROR] Unknown mode: " << mode << "\n";
    return 2;
}
