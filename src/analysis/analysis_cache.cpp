#include "analysis/analysis_cache.h"
#include "analysis/yosys_backend.h"
#include "core/application_info.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "parser/frontend_preprocessor.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fpga::analysis {
namespace {

constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
// M3-B04 / M3-B-R-F02: Bump disk report cache format/semantic schema magic (FPGACACHE5 -> FPGACACHE6)
// and independent key namespace so historical M3-B / M3-B-R cached reports (including any poisoned
// FPGACACHE5 entries created under looser comparison/ROM validation) are strictly isolated read-only
// without modifying or deleting user historical cache files.
constexpr std::string_view kDiskCacheMagic = "FPGACACHE6";
// M3C-P1-06: Bump static disk report semantic generation after GJB10157 R-16-1
// active-branch preprocessing alignment so legacy P1-05 (v15) and earlier disk
// cache entries are strictly isolated read-only without deleting user caches.
constexpr std::string_view kStaticDiskCacheSemanticGeneration =
    "disk-report-v16-m3c-p1-06-r161-pp-active-branch-post-v15";

void hashBytes(std::uint64_t& h, std::string_view data) noexcept {
    for (const unsigned char c : data) {
        h ^= c;
        h *= kFnvPrime;
    }
    h ^= 0xffU;
    h *= kFnvPrime;
}

void hashU64(std::uint64_t& h, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        h ^= (v >> (i * 8)) & 0xffU;
        h *= kFnvPrime;
    }
    h ^= 0xfeU;
    h *= kFnvPrime;
}

std::uint64_t fastChecksum64(std::string_view data) noexcept {
    // 4-lane 64-bit word-striped mixing checksum (~10x faster than byte-wise FNV-1a
    // on multi-megabyte payloads while still covering every byte and exact length).
    constexpr std::uint64_t kMul1 = 0x9e3779b185ebca87ULL;
    constexpr std::uint64_t kMul2 = 0xc2b2ae3d27d4eb4fULL;
    constexpr std::uint64_t kMul3 = 0x165667b19e3779f9ULL;
    constexpr std::uint64_t kMul4 = 0x85ebca77c2b2ae63ULL;
    std::uint64_t s0 = kFnvOffset ^ kMul1;
    std::uint64_t s1 = kFnvOffset ^ kMul2;
    std::uint64_t s2 = kFnvOffset ^ kMul3;
    std::uint64_t s3 = kFnvOffset ^ kMul4;

    const char* p = data.data();
    std::size_t rem = data.size();
    while (rem >= 32) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        s0 = (s0 ^ w0) * kFnvPrime;
        s1 = (s1 ^ w1) * kFnvPrime;
        s2 = (s2 ^ w2) * kFnvPrime;
        s3 = (s3 ^ w3) * kFnvPrime;
        p += 32;
        rem -= 32;
    }
    std::uint64_t h = (s0 ^ (s1 << 13 | s1 >> 51) ^ (s2 << 29 | s2 >> 35) ^ (s3 << 47 | s3 >> 17));
    while (rem >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * kFnvPrime;
        p += 8;
        rem -= 8;
    }
    while (rem > 0) {
        h ^= static_cast<unsigned char>(*p++);
        h *= kFnvPrime;
        --rem;
    }
    h ^= static_cast<std::uint64_t>(data.size());
    h *= kFnvPrime;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return h;
}

void hashHeaderAndKeywordPolicies(std::uint64_t& h, const AnalysisOptions& options) {
    hashBytes(h, options.verilogHeaderPolicy.configurationKnown ? "H1" : "H0");
    for (const auto& req : options.verilogHeaderPolicy.requirements) {
        hashBytes(h, req.keyword);
        hashBytes(h, req.caseSensitive ? "1" : "0");
    }
    hashBytes(h, options.verilogKeywordPolicy.configurationKnown ? "K1" : "K0");
    for (const bool en : options.verilogKeywordPolicy.enabled) {
        hashBytes(h, en ? "1" : "0");
    }
    hashBytes(h, options.enableYosysBackend ? "Y1" : "Y0");
    if (options.yosysPath) {
        hashBytes(h, core::pathToGenericUtf8(options.yosysPath->lexically_normal()));
    } else {
        hashBytes(h, "<auto-yosys>");
    }
}

struct CacheEntry {
    std::uint64_t key{0};
    std::shared_ptr<const CachedFileAnalysis> data;
};

struct CacheStorage {
    mutable std::mutex mutex;
    std::unordered_map<std::string, CacheEntry> entries;
};

CacheStorage& storage() {
    static CacheStorage instance;
    return instance;
}

bool readFileHashAndSize(const std::filesystem::path& path,
                         std::uint64_t& outSize,
                         std::uint64_t& outHash) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::uint64_t h = kFnvOffset;
    std::uint64_t totalBytes = 0;
    char buf[8192];
    while (in) {
        in.read(buf, sizeof(buf));
        const auto got = in.gcount();
        if (got > 0) {
            totalBytes += static_cast<std::uint64_t>(got);
            hashBytes(h, std::string_view(buf, static_cast<std::size_t>(got)));
        }
    }
    if (in.bad()) return false;
    outSize = totalBytes;
    outHash = h;
    return true;
}

bool readWholeFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(sz));
    if (sz > 0) {
        in.read(out.data(), sz);
        if (!in || in.gcount() != sz) return false;
    }
    return true;
}

// Extracts statically specified `include "file"` / `include <file>` targets from
// Verilog/SystemVerilog source while skipping line/block comments and string literals.
// Sets `hasDynamicInclude = true` when a macro-computed include (`include `MACRO)
// is encountered so callers can conservatively bypass disk cache.
std::vector<std::string> scanVerilogIncludeDirectives(
    std::string_view content, bool& hasDynamicInclude) {
    std::vector<std::string> targets;
    bool inBlockComment = false;
    std::size_t i = 0;
    const std::size_t n = content.size();
    while (i < n) {
        if (inBlockComment) {
            if (i + 1 < n && content[i] == '*' && content[i + 1] == '/') {
                inBlockComment = false;
                i += 2;
            } else {
                ++i;
            }
            continue;
        }
        const char c = content[i];
        if (c == '/' && i + 1 < n && content[i + 1] == '/') {
            i += 2;
            while (i < n && content[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && content[i + 1] == '*') {
            inBlockComment = true;
            i += 2;
            continue;
        }
        if (c == '"') {
            ++i;
            while (i < n && content[i] != '"') {
                if (content[i] == '\\' && i + 1 < n) i += 2;
                else ++i;
            }
            if (i < n) ++i;
            continue;
        }
        if (c == '`') {
            std::size_t j = i + 1;
            while (j < n && (content[j] == ' ' || content[j] == '\t')) ++j;
            const std::size_t wordStart = j;
            while (j < n && (std::isalnum(static_cast<unsigned char>(content[j])) || content[j] == '_')) ++j;
            const std::string_view directive = content.substr(wordStart, j - wordStart);
            if (directive == "include") {
                while (j < n && (content[j] == ' ' || content[j] == '\t')) ++j;
                if (j < n && (content[j] == '"' || content[j] == '<')) {
                    const char closeCh = content[j] == '"' ? '"' : '>';
                    ++j;
                    const std::size_t pathStart = j;
                    while (j < n && content[j] != closeCh && content[j] != '\n' && content[j] != '\r') ++j;
                    if (j < n && content[j] == closeCh && j > pathStart) {
                        targets.emplace_back(content.substr(pathStart, j - pathStart));
                        ++j;
                    } else {
                        hasDynamicInclude = true;
                    }
                } else {
                    // Macro-expanded or malformed include path: cannot prove static deps
                    hasDynamicInclude = true;
                }
                i = j;
                continue;
            }
        }
        ++i;
    }
    return targets;
}

std::optional<std::filesystem::path> resolveIncludeCandidate(
    const std::filesystem::path& includingFile,
    std::string_view includeTarget,
    const std::vector<std::filesystem::path>& includeDirs) {
    const std::filesystem::path rel = core::pathFromUtf8(includeTarget);
    std::error_code ec;
    const auto normalizeResolved = [&](const std::filesystem::path& p) {
        std::error_code absEc;
        const auto abs = std::filesystem::absolute(p, absEc);
        if (!absEc && !abs.empty()) return abs.lexically_normal();
        return p.lexically_normal();
    };
    if (rel.is_absolute()) {
        if (std::filesystem::is_regular_file(rel, ec)) return rel.lexically_normal();
        return std::nullopt;
    }
    // Match vendorpp (yosys_preproc.cpp) & parser/preprocessor.cpp exact include precedence:
    // 1. Current working directory first (`open_native_file(ff, fn)`)
    if (std::filesystem::is_regular_file(rel, ec)) {
        return normalizeResolved(rel);
    }
    // 2. Including file's own parent directory (same-dir local.vh & nested relative includes)
    if (!includingFile.empty() && includingFile.has_parent_path()) {
        const auto localCandidate = includingFile.parent_path() / rel;
        if (std::filesystem::is_regular_file(localCandidate, ec)) {
            return normalizeResolved(localCandidate);
        }
    }
    // 3. Explicit -I include directories in exact CLI order
    for (const auto& dir : includeDirs) {
        const auto candidate = dir / rel;
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return normalizeResolved(candidate);
        }
    }
    return std::nullopt;
}

bool collectRecursiveIncludeDepsFromContent(
    const std::filesystem::path& filePath,
    std::string_view content,
    const std::vector<std::filesystem::path>& includeDirs,
    std::set<std::string>& visitedKeys,
    std::vector<std::filesystem::path>& resolvedOrder,
    std::uint64_t& h,
    int depth) {
    if (depth > 64) return false;
    if (content.find('`') == std::string_view::npos) return true;
    bool hasDynamicInclude = false;
    const auto directives = scanVerilogIncludeDirectives(content, hasDynamicInclude);
    if (hasDynamicInclude) return false;
    for (const auto& target : directives) {
        hashBytes(h, "INC_DIR");
        hashBytes(h, target);
        const auto resolved = resolveIncludeCandidate(filePath, target, includeDirs);
        if (!resolved) {
            // Unresolved include: hash negative resolution state so creating the file later invalidates
            hashBytes(h, "INC_MISSING");
            continue;
        }
        const std::string key = core::pathToGenericUtf8(*resolved);
        hashBytes(h, "INC_HIT");
        hashBytes(h, key);
        if (visitedKeys.insert(key).second) {
            resolvedOrder.push_back(*resolved);
            std::string incContent;
            if (!readWholeFile(*resolved, incContent)) return false;
            if (!collectRecursiveIncludeDepsFromContent(*resolved, incContent, includeDirs,
                                                        visitedKeys, resolvedOrder, h, depth + 1)) {
                return false;
            }
        }
    }
    return true;
}

bool isPotentialHeaderFile(const std::filesystem::path& p) {
    if (Analyzer::languageFromPath(p) != core::HdlLanguage::Unknown) return true;
    auto ext = core::pathToGenericUtf8(p.extension());
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".vh" || ext == ".svh" || ext == ".h" || ext == ".inc" || ext == ".pkg";
}

} // namespace

std::string_view staticDiskCacheSemanticGeneration() noexcept {
    return kStaticDiskCacheSemanticGeneration;
}

std::uint64_t computeFileCacheKey(
    const core::SourceFile& source,
    const AnalysisOptions& options,
    const parser::FrontendPreprocessorResult* frontend,
    std::size_t inputOrdinal) {
    std::uint64_t h = kFnvOffset;
    hashBytes(h, kStaticDiskCacheSemanticGeneration);
    hashBytes(h, core::pathToGenericUtf8(source.path().lexically_normal()));
    hashBytes(h, source.content());
    hashU64(h, static_cast<std::uint64_t>(source.language()));
    hashU64(h, static_cast<std::uint64_t>(inputOrdinal));
    hashBytes(h, options.standardId);
    if (options.topModule) hashBytes(h, *options.topModule);
    hashBytes(h, options.countOnly ? "1" : "0");
    hashBytes(h, options.mandatoryOnly ? "1" : "0");
    hashU64(h, static_cast<std::uint64_t>(options.fsmOptimizationPriority));
    hashU64(h, static_cast<std::uint64_t>(options.powerOnPolicy.technology));
    hashBytes(h, !options.powerOnPolicy.acceptInitialBlocks ? "u" :
                 (*options.powerOnPolicy.acceptInitialBlocks ? "1" : "0"));
    hashHeaderAndKeywordPolicies(h, options);
    for (const auto& inc : options.includeDirectories) hashBytes(h, core::pathToGenericUtf8(inc));
    for (const auto& def : options.defines) hashBytes(h, def);
    for (const auto& dis : options.disabledRules) hashBytes(h, dis);
    for (const auto& bb : options.blackBoxes) hashBytes(h, bb);
    for (const auto& ex : options.excludePatterns) hashBytes(h, ex);
    for (const auto& ov : options.severityOverrides) {
        hashBytes(h, ov.ruleId);
        hashU64(h, static_cast<std::uint64_t>(ov.severity));
    }

    // Bind actual preprocessed frontend view (cross-file macros, expanded text,
    // source-line origin mappings, included header snapshots, and preprocessor issues)
    // so modifying an earlier macro-defining file or header ALWAYS invalidates this key.
    if (frontend) {
        hashBytes(h, "FE1");
        hashBytes(h, frontend->source.content());
        hashU64(h, static_cast<std::uint64_t>(frontend->initialMacroNames.size()));
        for (const auto& macro : frontend->initialMacroNames) {
            hashBytes(h, macro);
        }
        hashU64(h, static_cast<std::uint64_t>(frontend->includedFiles.size()));
        for (const auto& incPath : frontend->includedFiles) {
            hashBytes(h, core::pathToGenericUtf8(incPath.lexically_normal()));
        }
        hashU64(h, static_cast<std::uint64_t>(frontend->includedSources.size()));
        for (const auto& incSrc : frontend->includedSources) {
            hashBytes(h, core::pathToGenericUtf8(incSrc.path().lexically_normal()));
            hashBytes(h, incSrc.content());
        }
        hashU64(h, static_cast<std::uint64_t>(frontend->ambiguousInputFiles.size()));
        for (const auto& amb : frontend->ambiguousInputFiles) {
            hashBytes(h, core::pathToGenericUtf8(amb.lexically_normal()));
        }
        hashU64(h, static_cast<std::uint64_t>(frontend->origins.size()));
        for (const auto& orig : frontend->origins) {
            hashBytes(h, core::pathToGenericUtf8(orig.file.lexically_normal()));
            hashU64(h, static_cast<std::uint64_t>(orig.line));
        }
        hashU64(h, static_cast<std::uint64_t>(frontend->issues.size()));
        for (const auto& iss : frontend->issues) {
            hashBytes(h, iss.ruleId);
            hashBytes(h, iss.message);
            hashBytes(h, core::pathToGenericUtf8(iss.location.file.lexically_normal()));
            hashU64(h, static_cast<std::uint64_t>(iss.location.line));
            hashU64(h, static_cast<std::uint64_t>(iss.location.column));
        }
    } else {
        hashBytes(h, "FE0");
    }
    return h;
}

IncrementalAnalysisCache& IncrementalAnalysisCache::global() {
    static IncrementalAnalysisCache instance;
    return instance;
}

std::optional<CachedFileAnalysis> IncrementalAnalysisCache::lookup(
    const std::filesystem::path& file, std::uint64_t key) const {
    const std::string normKey = core::pathToGenericUtf8(file.lexically_normal());
    std::shared_ptr<const CachedFileAnalysis> found;
    {
        auto& st = storage();
        std::lock_guard lock(st.mutex);
        const auto it = st.entries.find(normKey);
        if (it == st.entries.end() || it->second.key != key) return std::nullopt;
        found = it->second.data;
    }
    if (!found) return std::nullopt;
    return *found;
}

void IncrementalAnalysisCache::store(
    const std::filesystem::path& file, std::uint64_t key,
    const CachedFileAnalysis& entry) {
    const std::string normKey = core::pathToGenericUtf8(file.lexically_normal());
    auto owned = std::make_shared<CachedFileAnalysis>(entry);
    auto& st = storage();
    std::lock_guard lock(st.mutex);
    if (st.entries.size() > 2048) st.entries.clear();
    st.entries[normKey] = CacheEntry{key, std::move(owned)};
}

void IncrementalAnalysisCache::clear() {
    auto& st = storage();
    std::lock_guard lock(st.mutex);
    st.entries.clear();
}

std::size_t IncrementalAnalysisCache::size() const {
    auto& st = storage();
    std::lock_guard lock(st.mutex);
    return st.entries.size();
}

namespace {

// M3-B-PATCH-02: Syntactically strip redundant `.` segments WITHOUT collapsing `..` across symlinks.
std::filesystem::path cleanDotOnlyPreservingDotDot(const std::filesystem::path& p) {
    if (p.empty()) return p;
    std::filesystem::path out;
    bool hasAny = false;
    for (const auto& part : p) {
        if (part.empty() || part == ".") continue;
        out /= part;
        hasAny = true;
    }
    return hasAny ? out : std::filesystem::path(".");
}

std::filesystem::path anchorPathToBase(const std::filesystem::path& base,
                                       const std::filesystem::path& p) {
    if (p.empty()) return p;
    if (p.is_absolute() || base.empty()) return cleanDotOnlyPreservingDotDot(p);
    return cleanDotOnlyPreservingDotDot(base / p);
}

bool hashFileContents(std::uint64_t& h, const std::filesystem::path& path) {
    std::uint64_t sz = 0, fileHash = 0;
    if (!readFileHashAndSize(path, sz, fileHash)) return false;
    hashBytes(h, core::pathToGenericUtf8(cleanDotOnlyPreservingDotDot(path)));
    hashU64(h, sz);
    hashU64(h, fileHash);
    return true;
}

std::string hexFingerprint(std::uint64_t fp) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << fp;
    return ss.str();
}

std::filesystem::path diskCacheFilePath(const std::filesystem::path& cacheDir,
                                        std::uint64_t fingerprint,
                                        std::string_view format) {
    return cacheDir / (hexFingerprint(fingerprint) + "_" + std::string(format) + ".cache");
}

} // namespace

std::vector<DiskCacheDependency> buildDiskCacheDependencies(
    const std::vector<std::filesystem::path>& dependencyPaths) {
    std::vector<DiskCacheDependency> deps;
    std::set<std::string> seen;
    std::error_code cwdEc;
    const auto invocationCwd = std::filesystem::current_path(cwdEc);
    for (const auto& p : dependencyPaths) {
        const auto anchored = anchorPathToBase(invocationCwd, p);
        const std::string key = core::pathToGenericUtf8(anchored);
        if (key.empty() || !seen.insert(key).second) continue;
        std::uint64_t sz = 0, fileHash = 0;
        if (!readFileHashAndSize(anchored, sz, fileHash)) continue;
        deps.push_back({key, sz, fileHash});
    }
    return deps;
}

std::optional<std::uint64_t> computeProjectDiskFingerprint(
    const std::vector<std::filesystem::path>& inputs,
    const AnalysisOptions& options,
    std::string_view format,
    std::string_view failOn,
    bool failOnRegression,
    const std::optional<std::filesystem::path>& baselinePath,
    const std::optional<std::filesystem::path>& compareReportPath,
    bool requireCompleteAnalysis) {
    std::uint64_t h = kFnvOffset;
    const auto info = application_info();
    std::error_code cwdEc;
    const auto invocationCwd = std::filesystem::current_path(cwdEc);
    if (cwdEc || invocationCwd.empty()) return std::nullopt;
    // M3C-P1-02 (C-F03): Bind static disk cache fingerprint to current semantic generation
    // so historical C3-R2 (v13) and earlier cached reports are strictly isolated read-only
    // without modifying, deleting, or clearing user cache files.
    hashBytes(h, kStaticDiskCacheSemanticGeneration);
    hashBytes(h, kDiskCacheMagic);
    hashBytes(h, info.version);
    hashBytes(h, format);
    hashBytes(h, failOn);
    hashBytes(h, failOnRegression ? "1" : "0");
    hashBytes(h, requireCompleteAnalysis ? "S1" : "S0");
    hashBytes(h, options.standardId);
    hashBytes(h, core::pathToGenericUtf8(cleanDotOnlyPreservingDotDot(invocationCwd)));
    if (options.projectRoot && !options.projectRoot->empty()) {
        hashBytes(h, core::pathToGenericUtf8(anchorPathToBase(invocationCwd, *options.projectRoot)));
    } else {
        hashBytes(h, core::pathToGenericUtf8(cleanDotOnlyPreservingDotDot(invocationCwd)));
    }
    if (options.topModule) hashBytes(h, *options.topModule);
    hashBytes(h, options.countOnly ? "1" : "0");
    hashBytes(h, options.mandatoryOnly ? "1" : "0");
    hashU64(h, static_cast<std::uint64_t>(options.fsmOptimizationPriority));
    hashU64(h, static_cast<std::uint64_t>(options.powerOnPolicy.technology));
    hashBytes(h, !options.powerOnPolicy.acceptInitialBlocks ? "u" :
                 (*options.powerOnPolicy.acceptInitialBlocks ? "1" : "0"));
    hashHeaderAndKeywordPolicies(h, options);
    for (const auto& d : options.defines) hashBytes(h, d);
    for (const auto& dis : options.disabledRules) hashBytes(h, dis);
    for (const auto& bb : options.blackBoxes) hashBytes(h, bb);
    for (const auto& ex : options.excludePatterns) hashBytes(h, ex);
    for (const auto& ov : options.severityOverrides) {
        hashBytes(h, ov.ruleId);
        hashU64(h, static_cast<std::uint64_t>(ov.severity));
    }
    for (const auto& w : options.waivers) {
        hashBytes(h, w.ruleId);
        hashBytes(h, w.filePattern);
        hashBytes(h, w.reason);
        hashBytes(h, w.author);
        hashBytes(h, w.approver);
        hashBytes(h, w.createdAt);
        if (w.line) hashU64(h, static_cast<std::uint64_t>(*w.line));
        if (w.signal) hashBytes(h, *w.signal);
    }

    // Collect & hash all HDL inputs in exact deterministic order.
    // M3-B02 / M3-B04: Never use skip_permission_denied; any unreadable dir/subdir or
    // vanished entry forces a safe cache miss so Analyzer reports the exact error.
    auto scanDirStrictCache = [](const std::filesystem::path& rootDir,
                                 const auto& pred,
                                 std::vector<std::filesystem::path>& outList) -> bool {
        std::vector<std::filesystem::path> stack{rootDir};
        while (!stack.empty()) {
            const auto cur = std::move(stack.back());
            stack.pop_back();
            std::error_code openEc;
            std::filesystem::directory_iterator it(cur, openEc);
            if (openEc) return false;
            const std::filesystem::directory_iterator end;
            while (it != end) {
                const auto p = it->path();
                std::error_code symEc;
                const auto symSt = it->symlink_status(symEc);
                if (symEc) return false;
                if (std::filesystem::is_directory(symSt)) {
                    stack.push_back(p);
                } else {
                    std::error_code stEc;
                    const auto st = it->status(stEc);
                    if (stEc) return false;
                    if (std::filesystem::is_regular_file(st) && pred(p)) {
                        outList.push_back(p);
                    }
                }
                std::error_code incEc;
                it.increment(incEc);
                if (incEc) return false;
            }
        }
        return true;
    };

    std::vector<std::filesystem::path> anchoredIncludeDirs;
    anchoredIncludeDirs.reserve(options.includeDirectories.size());
    for (const auto& incDir : options.includeDirectories) {
        anchoredIncludeDirs.push_back(anchorPathToBase(invocationCwd, incDir));
    }

    std::vector<std::filesystem::path> files;
    std::set<std::filesystem::path> seen;
    std::error_code ec;
    for (const auto& input : inputs) {
        const auto anchoredInput = anchorPathToBase(invocationCwd, input);
        const auto st = std::filesystem::status(anchoredInput, ec);
        if (ec) return std::nullopt;
        if (std::filesystem::is_regular_file(st)) {
            if (Analyzer::languageFromPath(anchoredInput) != core::HdlLanguage::Unknown && seen.insert(anchoredInput).second) {
                hashBytes(h, core::pathToGenericUtf8(input));
                files.push_back(anchoredInput);
            }
        } else if (std::filesystem::is_directory(st)) {
            hashBytes(h, core::pathToGenericUtf8(input));
            std::vector<std::filesystem::path> dirFiles;
            if (!scanDirStrictCache(anchoredInput, [](const std::filesystem::path& p) {
                    return Analyzer::languageFromPath(p) != core::HdlLanguage::Unknown;
                }, dirFiles)) {
                return std::nullopt;
            }
            std::ranges::sort(dirFiles);
            for (const auto& f : dirFiles) {
                const auto anchoredF = cleanDotOnlyPreservingDotDot(f);
                if (seen.insert(anchoredF).second) files.push_back(anchoredF);
            }
        } else {
            return std::nullopt;
        }
    }
    if (files.empty()) return std::nullopt;
    hashU64(h, static_cast<std::uint64_t>(files.size()));
    std::set<std::string> visitedIncludes;
    std::vector<std::filesystem::path> resolvedIncludes;
    std::vector<std::filesystem::path> allVerilogFiles;
    std::vector<std::filesystem::path> depScanVerilogFiles;
    bool anyVerilogHasReadmem = false;
    for (const auto& f : files) {
        std::string content;
        if (!readWholeFile(f, content)) return std::nullopt;
        hashBytes(h, core::pathToGenericUtf8(f));
        hashU64(h, static_cast<std::uint64_t>(content.size()));
        hashU64(h, fastChecksum64(content));
        const auto lang = Analyzer::languageFromPath(f);
        if (lang == core::HdlLanguage::Verilog || lang == core::HdlLanguage::SystemVerilog) {
            allVerilogFiles.push_back(f);
            const bool hasRm = (content.find("$readmem") != std::string::npos);
            if (hasRm) anyVerilogHasReadmem = true;
            if (hasRm || content.find("`include") != std::string::npos) {
                depScanVerilogFiles.push_back(f);
            }
            if (!collectRecursiveIncludeDepsFromContent(f, content, anchoredIncludeDirs,
                                                        visitedIncludes, resolvedIncludes, h, 0)) {
                // Dynamic/macro-computed include or unreadable include: safe cache miss
                return std::nullopt;
            }
        }
    }
    // Hash content of every recursively resolved include dependency (same-dir + nested)
    hashU64(h, static_cast<std::uint64_t>(resolvedIncludes.size()));
    for (const auto& dep : resolvedIncludes) {
        if (!hashFileContents(h, dep)) return std::nullopt;
    }
    // M3-B-R01 / M3-B-R-F01 / M3-B-PATCH-02: Single-pass anchored discovery & hashing of
    // macro-expanded includes and literal/parameter/localparam/override/concat $readmemh/$readmemb
    // ROM/init files (checking BOTH invocationCwd and source parent dirs without re-anchoring sources).
    const auto& scanSet = anyVerilogHasReadmem ? allVerilogFiles : depScanVerilogFiles;
    if (!scanSet.empty()) {
        const auto vDisc = discoverVerilogDependencies(
            scanSet, anchoredIncludeDirs, options.defines, invocationCwd, 256,
            /*alsoDiscoverSourceDirResources=*/true);
        if (vDisc.incomplete) return std::nullopt;
        hashU64(h, static_cast<std::uint64_t>(vDisc.dependencies.size()));
        for (const auto& dep : vDisc.dependencies) {
            if (!hashFileContents(h, dep)) return std::nullopt;
        }
    }

    // Hash headers in include directories so -I header additions/edits/permission errors always invalidate cache
    for (const auto& incDir : anchoredIncludeDirs) {
        hashBytes(h, core::pathToGenericUtf8(incDir));
        std::error_code incEc;
        const auto incSt = std::filesystem::status(incDir, incEc);
        if (incEc) return std::nullopt;
        if (!std::filesystem::is_directory(incSt)) continue;
        std::vector<std::filesystem::path> headers;
        if (!scanDirStrictCache(incDir, [](const std::filesystem::path& p) {
                return isPotentialHeaderFile(p);
            }, headers)) {
            return std::nullopt;
        }
        std::ranges::sort(headers);
        for (const auto& hf : headers) {
            if (!hashFileContents(h, hf)) return std::nullopt;
        }
    }

    for (const auto& cf : options.constraintFiles) {
        if (!hashFileContents(h, anchorPathToBase(invocationCwd, cf))) return std::nullopt;
    }
    if (baselinePath && !hashFileContents(h, anchorPathToBase(invocationCwd, *baselinePath))) return std::nullopt;
    if (compareReportPath && !hashFileContents(h, anchorPathToBase(invocationCwd, *compareReportPath))) return std::nullopt;

    return h;
}

DiskCacheLookupResult tryLoadDiskReportCacheDetailed(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format) {
    DiskCacheLookupResult res;
    const auto path = diskCacheFilePath(cacheDir, fingerprint, format);
    res.cacheFilePath = core::pathToUtf8(path);

    std::error_code symEc;
    const auto symSt = std::filesystem::symlink_status(path, symEc);
    if (symEc) {
        if (symEc == std::errc::no_such_file_or_directory) {
            res.outcome = DiskCacheLookupOutcome::Miss;
            res.reason = "entry_not_found";
        } else {
            res.outcome = DiskCacheLookupOutcome::CorruptFallback;
            res.reason = "entry_stat_failed";
        }
        return res;
    }
    if (!std::filesystem::exists(symSt)) {
        res.outcome = DiskCacheLookupOutcome::Miss;
        res.reason = "entry_not_found";
        return res;
    }
    if (!std::filesystem::is_regular_file(symSt)) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "entry_not_regular_file";
        return res;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "entry_open_failed";
        return res;
    }

    std::string magic, fpLine, rcLine, compLine, metaLine, sizeLine, hashLine, depCountLine;
    if (!std::getline(in, magic) || magic != kDiskCacheMagic) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "magic_mismatch";
        return res;
    }
    if (!std::getline(in, fpLine) || fpLine != hexFingerprint(fingerprint)) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "fingerprint_mismatch";
        return res;
    }
    if (!std::getline(in, rcLine) || !std::getline(in, compLine) || !std::getline(in, metaLine) ||
        !std::getline(in, sizeLine) || !std::getline(in, hashLine) || !std::getline(in, depCountLine)) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "truncated_header";
        return res;
    }

    // M3-B04: Only strictly complete cached reports may be reused!
    if (compLine != "complete") {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "non_complete_entry";
        return res;
    }
    const auto commaPos = metaLine.find(',');
    if (commaPos == std::string::npos) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "malformed_meta";
        return res;
    }

    DiskReportCacheEntry entry;
    entry.cacheFilePath = res.cacheFilePath;
    entry.completenessStatus = compLine;
    entry.eligibleForProjectGate = (metaLine.substr(0, commaPos) == "1");
    entry.hasGateViolation = (metaLine.substr(commaPos + 1) == "1");
    std::uint64_t expectedBytes = 0;
    std::size_t depCount = 0;
    try {
        entry.exitCode = std::stoi(rcLine);
        expectedBytes = std::stoull(sizeLine);
        depCount = static_cast<std::size_t>(std::stoull(depCountLine));
    } catch (...) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "malformed_numeric_header";
        return res;
    }
    if (depCount > 65536) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "excessive_dep_count";
        return res;
    }

    entry.dependencies.reserve(depCount);
    for (std::size_t i = 0; i < depCount; ++i) {
        std::string depLine;
        if (!std::getline(in, depLine)) {
            res.outcome = DiskCacheLookupOutcome::CorruptFallback;
            res.reason = "truncated_dep_table";
            return res;
        }
        const auto tab1 = depLine.find('\t');
        const auto tab2 = tab1 == std::string::npos ? std::string::npos : depLine.find('\t', tab1 + 1);
        if (tab1 == std::string::npos || tab2 == std::string::npos) {
            res.outcome = DiskCacheLookupOutcome::CorruptFallback;
            res.reason = "malformed_dep_line";
            return res;
        }
        DiskCacheDependency dep;
        try {
            dep.byteSize = std::stoull(depLine.substr(0, tab1));
            dep.contentHash = std::stoull(depLine.substr(tab1 + 1, tab2 - tab1 - 1), nullptr, 16);
        } catch (...) {
            res.outcome = DiskCacheLookupOutcome::CorruptFallback;
            res.reason = "malformed_dep_numbers";
            return res;
        }
        dep.normalizedPath = depLine.substr(tab2 + 1);
        // Re-verify live dependency integrity on disk
        std::uint64_t liveSize = 0, liveHash = 0;
        if (!readFileHashAndSize(core::pathFromUtf8(dep.normalizedPath), liveSize, liveHash)) {
            res.outcome = DiskCacheLookupOutcome::DependencyInvalidated;
            res.reason = "dependency_unreadable:" + dep.normalizedPath;
            return res;
        }
        if (liveSize != dep.byteSize || liveHash != dep.contentHash) {
            res.outcome = DiskCacheLookupOutcome::DependencyInvalidated;
            res.reason = "dependency_changed:" + dep.normalizedPath;
            return res;
        }
        entry.dependencies.push_back(std::move(dep));
    }

    const auto payloadStart = in.tellg();
    in.seekg(0, std::ios::end);
    const auto fileEnd = in.tellg();
    if (payloadStart < 0 || fileEnd < payloadStart) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "payload_seek_failed";
        return res;
    }
    const auto remaining = static_cast<std::uint64_t>(fileEnd - payloadStart);
    if (remaining != expectedBytes) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "payload_size_mismatch";
        return res;
    }

    in.seekg(payloadStart);
    entry.payload.resize(static_cast<std::size_t>(expectedBytes));
    if (expectedBytes > 0) {
        in.read(entry.payload.data(), static_cast<std::streamsize>(expectedBytes));
        if (!in || static_cast<std::uint64_t>(in.gcount()) != expectedBytes) {
            res.outcome = DiskCacheLookupOutcome::CorruptFallback;
            res.reason = "payload_read_failed";
            return res;
        }
    }

    // Strict payload integrity checksum verification
    if (hexFingerprint(fastChecksum64(entry.payload)) != hashLine) {
        res.outcome = DiskCacheLookupOutcome::CorruptFallback;
        res.reason = "payload_checksum_mismatch";
        return res;
    }

    res.outcome = DiskCacheLookupOutcome::Hit;
    res.reason = "verified_static_disk_hit";
    res.entry = std::move(entry);
    return res;
}

std::optional<DiskReportCacheEntry> tryLoadDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format) {
    auto detailed = tryLoadDiskReportCacheDetailed(cacheDir, fingerprint, format);
    if (detailed.outcome == DiskCacheLookupOutcome::Hit && detailed.entry) {
        return std::move(detailed.entry);
    }
    return std::nullopt;
}

bool trySaveDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format,
    const DiskReportCacheEntry& entry,
    std::string* outCacheFilePath,
    std::string* outError) {
    // M3-B04: Never persist non-complete reports to disk cache!
    if (entry.completenessStatus != "complete") {
        if (outError) *outError = "non_complete_report";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    if (ec) {
        if (outError) *outError = "create_cache_dir_failed:" + ec.message();
        return false;
    }

    const auto targetPath = diskCacheFilePath(cacheDir, fingerprint, format);
    if (outCacheFilePath) *outCacheFilePath = core::pathToUtf8(targetPath);
    std::ostringstream buf;
    buf << kDiskCacheMagic << '\n'
        << hexFingerprint(fingerprint) << '\n'
        << entry.exitCode << '\n'
        << entry.completenessStatus << '\n'
        << (entry.eligibleForProjectGate ? "1" : "0") << ',' << (entry.hasGateViolation ? "1" : "0") << '\n'
        << entry.payload.size() << '\n'
        << hexFingerprint(fastChecksum64(entry.payload)) << '\n'
        << entry.dependencies.size() << '\n';
    for (const auto& dep : entry.dependencies) {
        buf << dep.byteSize << '\t' << hexFingerprint(dep.contentHash) << '\t' << dep.normalizedPath << '\n';
    }
    buf.write(entry.payload.data(), static_cast<std::streamsize>(entry.payload.size()));
    std::string writeErr;
    if (!core::atomicWriteFile(targetPath, buf.str(), writeErr)) {
        if (outError) *outError = writeErr;
        return false;
    }
    return true;
}

void saveDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format,
    const DiskReportCacheEntry& entry) {
    (void)trySaveDiskReportCache(cacheDir, fingerprint, format, entry);
}

ProtectedDependencyDiscovery discoverProtectedInputsAndDependencies(
    const std::vector<std::filesystem::path>& inputs,
    const AnalysisOptions& options) {
    ProtectedDependencyDiscovery out;
    std::set<std::string> seenProt;
    std::set<std::string> seenDep;
    auto addProt = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        const std::string key = core::pathToGenericUtf8(p);
        if (seenProt.insert(key).second) out.protectedFiles.push_back(p);
    };
    auto addDep = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        const std::string key = core::pathToGenericUtf8(p);
        if (seenDep.insert(key).second) out.resolvedDependencies.push_back(p);
        addProt(p);
    };

    std::vector<std::filesystem::path> verilogFiles;
    std::set<std::string> seenVerilog;
    auto maybeAddVerilog = [&](const std::filesystem::path& p) {
        const auto lang = Analyzer::languageFromPath(p);
        if (lang == core::HdlLanguage::Verilog || lang == core::HdlLanguage::SystemVerilog) {
            const std::string key = core::pathToGenericUtf8(p);
            if (seenVerilog.insert(key).second) verilogFiles.push_back(p);
        }
    };

    std::error_code cwdEc;
    const auto invocationCwd = std::filesystem::current_path(cwdEc);
    if (cwdEc || invocationCwd.empty()) {
        out.incomplete = true;
        out.incompleteReason = "invocation_cwd_unavailable";
        return out;
    }

    std::vector<std::filesystem::path> anchoredIncludeDirs;
    anchoredIncludeDirs.reserve(options.includeDirectories.size());
    for (const auto& incDir : options.includeDirectories) {
        anchoredIncludeDirs.push_back(anchorPathToBase(invocationCwd, incDir));
    }

    for (const auto& rawIn : inputs) {
        if (rawIn.empty()) continue;
        const auto in = anchorPathToBase(invocationCwd, rawIn);
        std::error_code ec;
        const auto st = std::filesystem::status(in, ec);
        if (ec) {
            addProt(in);
            if (ec != std::errc::no_such_file_or_directory) {
                out.incomplete = true;
                if (out.incompleteReason.empty()) {
                    out.incompleteReason = "input_status_failed:" + core::pathToGenericUtf8(in);
                }
            }
            continue;
        }
        if (std::filesystem::is_directory(st)) {
            // M3-B-R04: For directory inputs, protect discovered HDL files (NOT arbitrary report files
            // such as result.json). Config/waiver/compare/baseline/dependency files are protected explicitly!
            std::vector<std::filesystem::path> stack{in};
            while (!stack.empty()) {
                const auto cur = std::move(stack.back());
                stack.pop_back();
                std::error_code openEc;
                std::filesystem::directory_iterator it(cur, openEc);
                if (openEc) {
                    out.incomplete = true;
                    out.incompleteReason = "directory_scan_failed";
                    continue;
                }
                const std::filesystem::directory_iterator end;
                while (it != end) {
                    const auto p = cleanDotOnlyPreservingDotDot(it->path());
                    std::error_code symEc;
                    const auto symSt = it->symlink_status(symEc);
                    if (symEc) {
                        out.incomplete = true;
                        out.incompleteReason = "directory_scan_failed";
                    } else if (std::filesystem::is_directory(symSt)) {
                        stack.push_back(p);
                    } else {
                        std::error_code stEc;
                        const auto entrySt = it->status(stEc);
                        if (!stEc && std::filesystem::is_regular_file(entrySt) &&
                            Analyzer::languageFromPath(p) != core::HdlLanguage::Unknown) {
                            addProt(p);
                            maybeAddVerilog(p);
                        }
                    }
                    std::error_code incEc;
                    it.increment(incEc);
                    if (incEc) {
                        out.incomplete = true;
                        out.incompleteReason = "directory_scan_failed";
                        break;
                    }
                }
            }
        } else {
            addProt(in);
            maybeAddVerilog(in);
        }
    }

    for (const auto& cf : options.constraintFiles) addProt(anchorPathToBase(invocationCwd, cf));

    // M3-B-PATCH-02: Single-pass anchored dependency discovery! Every Verilog file and `-I` dir is
    // anchored once to `invocationCwd` (never double-prefixed when checking source-relative ROMs).
    if (!verilogFiles.empty()) {
        const auto vDisc = discoverVerilogDependencies(
            verilogFiles, anchoredIncludeDirs, options.defines, invocationCwd, 256,
            /*alsoDiscoverSourceDirResources=*/true);
        if (vDisc.incomplete) {
            out.incomplete = true;
            out.incompleteReason = vDisc.incompleteReason;
        }
        for (const auto& dep : vDisc.dependencies) {
            addDep(dep);
        }
    }
    return out;
}

} // namespace fpga::analysis
