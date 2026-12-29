#pragma once

#include "analysis/analyzer.h"
#include "core/source.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace fpga::analysis {

struct YosysBackendReport {
    bool available{false};
    bool executed{false};
    bool skipped{false};
    bool cacheHit{false};
    std::string executablePath;
    std::string statusMessage;
    std::size_t modulesElaborated{0};
    std::size_t blackboxModules{0};
    std::size_t netlistFindingsAdded{0};
    double prepareMs{0.0};
    double processMs{0.0};
    double readJsonMs{0.0};
    double parseJsonMs{0.0};
    double netlistMs{0.0};
    double cleanupMs{0.0};
    std::size_t jsonBytes{0};
    std::string netlistSource{"none"};
    bool processSpawned{false};
    std::string parseStatus{"not_run"};
    std::string analysisStatus{"not_run"};
    bool timedOut{false};
    bool cancelled{false};
    bool srcIdentityUnverified{false};
    std::vector<std::string> unverifiedSrcPaths;
    std::string failureCode;
    // M3-B-R01 / M3-B-R-F01: All resolved dependencies (headers, ROM/init files) from fresh synthesis
    // (including Yosys -E deps.d on both Rust ON & OFF) or L2 cache hit.
    std::vector<std::filesystem::path> resolvedDependencies;
    bool depFileEvidenceComplete{false};
    YosysCacheTelemetry cacheTelemetry;
};

struct ParamEnvTraversalStats {
    std::size_t budget{0};
    std::size_t statesProcessed{0};
    std::size_t statesPending{0};
    std::size_t statesEnqueued{0};
    std::size_t statesDeduplicated{0};
    std::size_t statesPrunedIrrelevant{0};
    bool limitExceeded{false};
    std::string stopReason{"not_needed"}; // "not_needed" | "completed" | "budget_exhausted_with_pending"
};

struct VerilogDependencyDiscovery {
    std::vector<std::filesystem::path> dependencies;
    bool incomplete{false};
    std::string incompleteReason;
    bool sawReadmem{false};
    ParamEnvTraversalStats paramEnvStats;
};

// Macro- and conditional-aware dependency discovery (direct/nested/macro `include + $readmemh/$readmemb)
// preserving symlink+`..` kernel semantics. Available in both Rust ON and Rust OFF builds.
// When `alsoDiscoverSourceDirResources` is true, relative `$readmemh`/`$readmemb` paths are checked
// against BOTH `cwd` (invocation directory) AND the real anchored parent directory of source files
// within a single pass — without EVER re-anchoring source files or `-I` directories.
[[nodiscard]] VerilogDependencyDiscovery discoverVerilogDependencies(
    const std::vector<std::filesystem::path>& verilogFiles,
    const std::vector<std::filesystem::path>& includeDirs,
    const std::vector<std::string>& defines,
    const std::filesystem::path& cwd = {},
    std::size_t maxParamEnvStates = 256,
    bool alsoDiscoverSourceDirResources = false);

// Locate a native `yosys` or `yowasp-yosys` executable (optional user hint checked first).
[[nodiscard]] std::optional<std::filesystem::path>
findYosysExecutable(const std::optional<std::filesystem::path>& hint = std::nullopt);

// Analyze a Yosys RTLIL JSON netlist directly (used both by live Yosys execution and unit tests).
[[nodiscard]] YosysBackendReport
analyzeRtlilJson(std::string_view rtlilJson,
                 const AnalysisOptions& options,
                 AnalysisResult& result);

// Optionally invoke Yosys to elaborate Verilog/SystemVerilog sources to RTLIL JSON
// and augment `result` with netlist-verified findings (latches, elaborated widths,
// reset mixing/polarity, memory bounds, combinational loops, and multi-drivers).
[[nodiscard]] YosysBackendReport
runYosysNetlistEnhancement(std::span<const core::SourceFile> sources,
                           const AnalysisOptions& options,
                           AnalysisResult& result);

// Read-only L2 cache fast-path precomputation that can overlap concurrently with
// standard rule evaluation (never spawns Yosys, never acquires blocking locks, and
// never mutates `AnalysisResult`). Finalization merges the precomputed findings in
// exact sequential order after standard rules complete.
struct YosysPrecomputedL2Hit {
    YosysBackendReport report;
    std::vector<std::filesystem::path> knownFiles;
    std::shared_ptr<void> opaqueRawFindings;
    double precomputeElapsedMs{0.0};
};

[[nodiscard]] std::optional<YosysPrecomputedL2Hit>
tryPrecomputeYosysL2Hit(std::span<const core::SourceFile> sources,
                        const AnalysisOptions& options,
                        bool hasVerilogModulesInStructure);

[[nodiscard]] YosysBackendReport
finalizeYosysPrecomputedL2Hit(YosysPrecomputedL2Hit precomputed,
                              const AnalysisOptions& options,
                              AnalysisResult& result);

} // namespace fpga::analysis
