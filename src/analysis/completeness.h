#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis {

struct AnalysisOptions;
struct AnalysisResult;

enum class CompletenessStatus {
    Complete,
    Partial,
    Failed,
    Cancelled
};

enum class StageCompletenessState {
    Succeeded,
    ReusedVerified,
    Partial,
    Failed,
    Cancelled,
    NotRequested,
    NotApplicable
};

struct StageCompletenessInfo {
    std::string stage;          // "discovery", "preprocess", "parse", "semantic", "rules", "yosys", "comparison"
    StageCompletenessState state{StageCompletenessState::NotRequested};
    std::string evidenceSource{"none"}; // "live_execution", "disk_report_cache", "l2_netlist_cache",
                                        // "incremental_file_cache", "previous_report", "none"
    bool operator==(const StageCompletenessInfo&) const = default;
};

struct CompletenessReason {
    std::string code;          // Stable machine-readable reason code
    std::string stage;         // Affected stage
    std::string affectedScope; // File path, rule ID, directory, or "project"
    std::string detail;        // Human-readable diagnostic context
    bool operator==(const CompletenessReason&) const = default;
};

struct AnalysisCompleteness {
    CompletenessStatus status{CompletenessStatus::Complete};
    bool complete{true};              // Strictly derived: status == CompletenessStatus::Complete
    std::string scope{"project"};     // "project", "count_only", "no_work"
    bool eligibleForProjectGate{true}; // Strictly derived: complete && scope == "project"
    std::vector<std::string> requestedStages;
    std::vector<StageCompletenessInfo> stages;
    std::vector<CompletenessReason> reasons;
    bool operator==(const AnalysisCompleteness&) const = default;
};

// M3-B-CLOSE-02: Authoritative production-shared legal stage/request/applicability/state/evidence
// combination table. Shared by completeness reduction and historical previous-report validation
// (identical contract on Rust ON and Rust OFF).
struct StageEvidenceRuleEntry {
    std::string_view stage;            // Canonical stage name
    bool requested;                    // Must be present in requestedStages
    bool applicable;                   // Whether stage is applicable to the workload/scope
    std::string_view state;            // Execution state enum
    std::string_view evidenceSource;   // Evidence source enum
    std::string_view scopeConstraint;  // "any", "project", "project_or_count_only", "non_project", "no_work"
    std::string_view cacheGranularity; // "none", "whole_report_cache", "single_stage_reuse", "live_or_external"
};

struct StageEvidenceObservation {
    std::string stage;
    bool requested{false};
    std::string state;
    std::string evidenceSource;
};

struct StageCrossCheckContext {
    std::optional<bool> yosysBackendRequested;
    std::optional<std::string> yosysBackendState;
    std::optional<std::string> yosysNetlistSource;
    std::optional<bool> hasComparisonSection;
};

[[nodiscard]] std::string_view completenessStatusName(CompletenessStatus status) noexcept;
[[nodiscard]] std::string_view stageCompletenessStateName(StageCompletenessState state) noexcept;
[[nodiscard]] bool parseCompletenessStatus(std::string_view text, CompletenessStatus& out) noexcept;

[[nodiscard]] std::span<const StageEvidenceRuleEntry> stageEvidenceLegalCombinations() noexcept;
[[nodiscard]] bool isKnownCompletenessStage(std::string_view stage) noexcept;
[[nodiscard]] bool validateStageEvidenceCombination(
    std::string_view stage,
    bool requested,
    std::string_view scope,
    std::string_view state,
    std::string_view evidenceSource,
    std::string& errorDetailOut);
[[nodiscard]] bool validateAllStageEvidenceCombinations(
    std::string_view scope,
    std::span<const StageEvidenceObservation> observations,
    const StageCrossCheckContext& context,
    std::vector<std::string>& errorsOut);

// Single authoritative completeness reducer shared by Analyzer, CLI, GUI, ReportWriter, and Cache.
// Must be re-invoked after CLI attaches historical comparison or cache metadata, prior to
// quality-gate grading, report rendering, or any protected write.
[[nodiscard]] AnalysisCompleteness reduceAnalysisCompleteness(
    const AnalysisResult& result,
    const AnalysisOptions& options);

} // namespace fpga::analysis
