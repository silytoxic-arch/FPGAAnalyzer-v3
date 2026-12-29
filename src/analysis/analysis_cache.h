#pragma once

#include "analysis/analyzer.h"
#include "core/source.h"
#include "parser/design_parser.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::parser { struct FrontendPreprocessorResult; }

namespace fpga::analysis {

struct CachedFileAnalysis {
    AnalysisResult result;
    std::vector<parser::DesignUnitInfo> bound;
    std::optional<core::SourceFile> preprocessedVhdl;
};

struct DiskCacheDependency {
    std::string normalizedPath;
    std::uint64_t byteSize{0};
    std::uint64_t contentHash{0};
};

struct DiskReportCacheEntry {
    int exitCode{0};
    std::string completenessStatus{"complete"};
    bool eligibleForProjectGate{true};
    bool hasGateViolation{false};
    std::string cacheFilePath;
    std::string payload;
    std::vector<DiskCacheDependency> dependencies;
};

// Computes a deterministic 64-bit FNV-1a fingerprint over source content,
// actual preprocessed frontend view (cross-file macros, expanded text, origins,
// included headers), source input ordinal, and all file-level analysis options.
[[nodiscard]] std::uint64_t computeFileCacheKey(
    const core::SourceFile& source,
    const AnalysisOptions& options,
    const parser::FrontendPreprocessorResult* frontend = nullptr,
    std::size_t inputOrdinal = 0);

// Builds live file-hash dependency records for all resolved include/asset files so
// cached reports can verify dependency integrity and enforce write protection on load.
[[nodiscard]] std::vector<DiskCacheDependency> buildDiskCacheDependencies(
    const std::vector<std::filesystem::path>& dependencyPaths);

struct ProtectedDependencyDiscovery {
    std::vector<std::filesystem::path> protectedFiles;
    std::vector<std::filesystem::path> resolvedDependencies;
    bool incomplete{false};
    std::string incompleteReason;
};

// M3-B-R01 & M3-B-R04: Unified input + dependency discovery for write protection.
// - Explicit file inputs are always protected.
// - Directory inputs protect discovered HDL files (NOT arbitrary non-HDL report files like result.json).
// - Discovers direct, nested, macro-expanded `include headers (-I and local/CWD) and $readmemh/$readmemb
//   ROM/initialization files regardless of file extension, preserving symlink+`..` resolution.
[[nodiscard]] ProtectedDependencyDiscovery discoverProtectedInputsAndDependencies(
    const std::vector<std::filesystem::path>& inputs,
    const AnalysisOptions& options);

// Returns the semantic generation tag bound into static disk report cache fingerprints.
[[nodiscard]] std::string_view staticDiskCacheSemanticGeneration() noexcept;

// Computes a deterministic 64-bit fingerprint over all project HDL inputs,
// recursively resolved include headers (same-directory + -I directories),
// constraints, waivers, baseline/comparison files, all options (including
// Yosys/header/keyword policies), and report format.
// Returns std::nullopt when dependencies cannot be reliably resolved (e.g.
// macro-computed `include paths), forcing a safe cache miss.
[[nodiscard]] std::optional<std::uint64_t> computeProjectDiskFingerprint(
    const std::vector<std::filesystem::path>& inputs,
    const AnalysisOptions& options,
    std::string_view format,
    std::string_view failOn,
    bool failOnRegression,
    const std::optional<std::filesystem::path>& baselinePath,
    const std::optional<std::filesystem::path>& compareReportPath,
    bool requireCompleteAnalysis = false);

enum class DiskCacheLookupOutcome {
    Hit,
    Miss,
    DependencyInvalidated,
    CorruptFallback,
};

struct DiskCacheLookupResult {
    DiskCacheLookupOutcome outcome{DiskCacheLookupOutcome::Miss};
    std::string reason;
    std::string cacheFilePath;
    std::optional<DiskReportCacheEntry> entry;
};

[[nodiscard]] DiskCacheLookupResult tryLoadDiskReportCacheDetailed(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format);

[[nodiscard]] std::optional<DiskReportCacheEntry> tryLoadDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format);

[[nodiscard]] bool trySaveDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format,
    const DiskReportCacheEntry& entry,
    std::string* outCacheFilePath = nullptr,
    std::string* outError = nullptr);

void saveDiskReportCache(
    const std::filesystem::path& cacheDir,
    std::uint64_t fingerprint,
    std::string_view format,
    const DiskReportCacheEntry& entry);

// Thread-safe in-memory per-file cache for instantaneous re-analysis when only a subset
// of files in a large FPGA project changes (e.g., GUI interactive editing / re-run).
class IncrementalAnalysisCache {
public:
    static IncrementalAnalysisCache& global();

    [[nodiscard]] std::optional<CachedFileAnalysis> lookup(
        const std::filesystem::path& file, std::uint64_t key) const;

    void store(const std::filesystem::path& file, std::uint64_t key,
               const CachedFileAnalysis& entry);

    void clear();
    [[nodiscard]] std::size_t size() const;

private:
    IncrementalAnalysisCache() = default;
};

} // namespace fpga::analysis
