#pragma once

#include "analysis/violation.h"
#include "analysis/completeness.h"
#include "analysis/report_diff.h"
#include "analysis/waiver_store.h"
#include "analysis/line_statistics.h"
#include "analysis/verilog_header_policy.h"
#include "analysis/verilog_keyword_names.h"
#include "analysis/power_on_policy.h"
#include "core/source.h"
#include "database/design_database.h"
#include "parser/design_parser.h"

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::parser { struct FrontendPreprocessorResult; struct VhdlProjectTypeContext; }

namespace fpga::analysis {

struct RuleSeverityOverride {
    std::string ruleId;
    Severity severity{Severity::Warning};
    bool operator==(const RuleSeverityOverride&) const = default;
};

enum class StandardRuleState { Passed, Violated, ProjectContextRequired, ManualReviewRequired };

// Product applicability context, not a recovered native FSM admission gate.
enum class FsmOptimizationPriority { Unspecified, Area, Speed };

[[nodiscard]] inline std::optional<FsmOptimizationPriority>
parseFsmOptimizationPriority(std::string_view value) {
    if (value == "unspecified") return FsmOptimizationPriority::Unspecified;
    if (value == "area") return FsmOptimizationPriority::Area;
    if (value == "speed") return FsmOptimizationPriority::Speed;
    return std::nullopt;
}

struct StandardRuleAssessment {
    std::string clauseId;
    StandardRuleState state{StandardRuleState::ManualReviewRequired};
    bool incomplete{false};
    std::string incompleteReasonCode;
    std::string incompleteDetail;
};

struct RuleIncompleteNote {
    std::string reasonCode;
    std::string detail;
};

struct CdcCrossingSummary {
    std::string moduleName;
    std::string sourceClock;
    std::string destinationClock;
    std::string signalName;
    std::string status; // "synchronized", "synchronous-constraint", "unsynchronized", "comb-in-cdc", "stage1-feedback"
    core::SourceLocation location;
};

struct FsmEdgeSummary {
    std::string fromState;
    std::string toState;
    std::size_t hammingDistance{0};
    std::string condition;
};

struct FsmDiagramSummary {
    std::string moduleName;
    std::string stateSignal;
    std::vector<std::string> states;
    std::vector<std::string> initialStates;
    std::vector<std::string> unreachableStates;
    std::vector<std::string> deadlockStates;
    std::vector<FsmEdgeSummary> transitions;
    bool hasSafeAttribute{false};
    core::SourceLocation location;
};

struct ModuleComplexitySummary {
    std::string moduleName;
    std::size_t registerCount{0};
    std::size_t combAssignCount{0};
    std::size_t clockCount{0};
    std::size_t resetCount{0};
    std::size_t instanceCount{0};
    std::size_t fsmCount{0};
    std::size_t cdcRiskCount{0};
    std::size_t maxBranchDepth{0};
    core::SourceLocation location;
};

struct AnalysisOptions {
    std::vector<std::string> disabledRules;
    std::vector<std::string> blackBoxes;
    std::vector<std::string> excludePatterns;
    std::vector<std::filesystem::path> includeDirectories;
    std::vector<std::string> defines;
    std::vector<RuleSeverityOverride> severityOverrides;
    std::string standardId;
    std::optional<std::string> topModule;
    FsmOptimizationPriority fsmOptimizationPriority{FsmOptimizationPriority::Unspecified};
    PowerOnPolicy powerOnPolicy;
    bool countOnly{false};
    VerilogHeaderPolicy verilogHeaderPolicy;
    VerilogKeywordPolicy verilogKeywordPolicy;
    std::vector<std::filesystem::path> constraintFiles;
    std::vector<StructuredWaiver> waivers;
    bool mandatoryOnly{false};
    bool enableIncrementalCache{false};
    bool enableYosysBackend{false};
    std::optional<std::filesystem::path> yosysPath;
    // M1 Persistent L2 Yosys RTLIL JSON cache (explicit opt-in, default OFF).
    std::optional<std::filesystem::path> yosysCacheDir;
    bool disableYosysCache{false};
    bool refreshYosysCache{false};
    std::uint64_t yosysCacheMaxTotalBytes{2ULL * 1024ULL * 1024ULL * 1024ULL};
    std::uint64_t yosysCacheMaxEntryBytes{256ULL * 1024ULL * 1024ULL};
    std::uint64_t yosysCacheLockTimeoutMs{30000ULL};
    // M3-B: Cooperative cancellation token, Yosys monotonic timeout (0 = explicit unlimited),
    // and explicit project root for cross-version file identity.
    std::shared_ptr<std::atomic<bool>> cancelToken;
    // M3-C-R06: Read-only observational stage marker (0=Idle, 1=Preprocess, 2=ParseAndFileRules,
    // 3=StandardRules, 4=Yosys, 5=Done). Never alters execution, scheduling, or ownership.
    std::shared_ptr<std::atomic<int>> activeStageToken;
    std::uint64_t yosysTimeoutMs{300000ULL};
    std::optional<std::filesystem::path> projectRoot;

    void reportActiveStage(int stage) const noexcept {
        if (activeStageToken) activeStageToken->store(stage, std::memory_order_release);
    }

    [[nodiscard]] bool isCancelled() const noexcept {
        return cancelToken && cancelToken->load(std::memory_order_acquire);
    }
};

struct YosysCacheTelemetry {
    bool enabled{false};
    std::string mode{"disabled"};      // "disabled", "normal", "refresh"
    std::string outcome{"disabled"};   // "disabled", "hit", "miss_committed", "miss_learned_hint",
                                       // "stale_resynthesized_committed", "corrupt_fallback_committed",
                                       // "refresh_committed", "bypassed", "skipped_budget",
                                       // "write_failed", "synthesis_failed", "unsupported_rust_off"
    std::string reason;
    std::string synthKeySha256;
    std::string toolKeySha256;
    std::string payloadSha256;
    std::size_t dependencyCount{0};
    std::size_t negativeProbeCount{0};
    std::size_t toolProbeSpawns{0};
    std::size_t synthesisSpawns{0};
    std::uint64_t readBytes{0};
    std::uint64_t writtenBytes{0};
    std::uint64_t totalCacheBytes{0};
    std::uint64_t evictedEntries{0};
    double lookupMs{0.0};
    double depVerifyMs{0.0};
    double hashMs{0.0};
    double lockWaitMs{0.0};
    double readMs{0.0};
    double writeMs{0.0};
};

struct AnalysisTimingStats {
    double preprocessMs{0.0};
    double parseAndFileRulesMs{0.0};
    double standardRulesMs{0.0};
    double standardRtlIrBuildMs{0.0};
    double standardRtlIrRulesMs{0.0};
    double yosysMs{0.0};
    double yosysPrepareMs{0.0};
    double yosysProcessMs{0.0};
    double yosysReadJsonMs{0.0};
    double yosysParseJsonMs{0.0};
    double yosysNetlistMs{0.0};
    double yosysCleanupMs{0.0};
    double yosysCacheLookupMs{0.0};
    double yosysCacheDepVerifyMs{0.0};
    double yosysCacheHashMs{0.0};
    double yosysCacheLockWaitMs{0.0};
    double yosysCacheReadMs{0.0};
    double yosysCacheWriteMs{0.0};
    std::size_t yosysJsonBytes{0};
    bool yosysCacheHit{false};
    double totalMs{0.0};
};

struct AnalysisResult {
    std::vector<core::SourceFile> sourceSnapshots;
    std::vector<std::filesystem::path> resolvedIncludes;
    // M3-B-R01: Resolved ROM/init files ($readmemh/$readmemb) and Yosys real dependencies
    // (populated from live analysis, preprocessor, AND Yosys L2 cache hits).
    std::vector<std::filesystem::path> resolvedAssetFiles;
    bool dependencyDiscoveryIncomplete{false};
    std::string dependencyDiscoveryIncompleteReason;
    bool yosysDepFileEvidenceComplete{false};
    // M3-B-R02: Rule selection configuration recorded for historical report comparability.
    bool mandatoryOnly{false};
    std::vector<std::string> disabledRules;
    LineStatistics lineStatistics;
    AnalysisTimingStats timings;
    std::size_t filesAnalyzed{0};
    std::size_t designUnits{0};
    std::vector<parser::DesignUnitInfo> structure;
    std::vector<Violation> violations;
    std::vector<WaivedViolation> waivedViolations;
    std::vector<CdcCrossingSummary> cdcCrossings;
    std::vector<FsmDiagramSummary> fsmDiagrams;
    std::vector<ModuleComplexitySummary> moduleMetrics;
    std::optional<ReportComparison> comparison;
    std::vector<std::string> errors;
    std::size_t suppressedViolations{0};
    std::size_t baselinedViolations{0};
    std::size_t cacheHits{0};
    std::size_t cacheMisses{0};
    bool yosysBackendRequested{false};
    bool yosysBackendExecuted{false};
    std::string yosysBackendState{"not-requested"};
    std::string yosysBackendStatus;
    std::string yosysNetlistSource{"none"};       // "none", "fresh_synthesis", "l2_cache"
    bool yosysProcessSpawned{false};
    std::string yosysParseStatus{"not_requested"};    // "not_requested", "not_run", "ok", "failed"
    std::string yosysAnalysisStatus{"not_requested"}; // "not_requested", "not_run", "ok", "failed", "skipped"
    bool yosysTimedOut{false};
    bool yosysCancelled{false};
    bool yosysSrcIdentityUnverified{false};
    std::string yosysFailureCode;
    YosysCacheTelemetry yosysCache;
    std::vector<RuleSeverityOverride> severityOverrides;
    std::string standardId;
    std::vector<StandardRuleAssessment> standardAssessments;
    std::map<std::string, RuleIncompleteNote> incompleteRuleNotes;
    PowerOnPolicy powerOnPolicy;
    VerilogHeaderPolicy verilogHeaderPolicy;
    VerilogKeywordPolicy verilogKeywordPolicy;
    // M3-B: Unified completeness model & explicit project root metadata.
    std::filesystem::path projectRoot;
    bool cancelled{false};
    bool countOnlyScope{false};
    bool noWorkScope{false};
    bool fatalFailure{false};
    bool fromDiskReportCache{false};
    bool rulesStageExecuted{false};
    std::vector<CompletenessReason> recordedReasons;
    AnalysisCompleteness completeness;
};

// Discovers HDL inputs, extracts design hierarchy, applies deterministic rules,
// and returns source-mapped diagnostics suitable for CLI/GUI/reporting.
class Analyzer {
public:
    explicit Analyzer(AnalysisOptions options = {});

    [[nodiscard]] AnalysisResult
    analyzePaths(const std::vector<std::filesystem::path>& inputs) const;

    [[nodiscard]] AnalysisResult
    analyzeSource(const core::SourceFile& source) const;

    [[nodiscard]] AnalysisResult
    analyzeSources(const std::vector<core::SourceFile>& sources) const;

    [[nodiscard]] static core::HdlLanguage
    languageFromPath(const std::filesystem::path& path) noexcept;

    // Populates a queryable DesignDatabase snapshot (modules, ports, parameters,
    // instances, clocks, resets, and signal driver/load/domain edges) from
    // an AnalysisResult's extracted design structure.
    [[nodiscard]] static design::DesignDatabase
    buildDesignDatabase(const AnalysisResult& result);

private:
    [[nodiscard]] AnalysisResult
    analyzeSourceImpl(const core::SourceFile& source, bool runTimingRules,
                      const parser::FrontendPreprocessorResult* frontend,
                      std::vector<parser::DesignUnitInfo>* sourceBoundStructure=nullptr,
                      std::size_t inputOrdinal=0,
                      const parser::VhdlProjectTypeContext* externalVhdlTypeCtx=nullptr) const;

    AnalysisOptions options_;
};

[[nodiscard]] std::string_view severityName(Severity severity) noexcept;

} // namespace fpga::analysis
