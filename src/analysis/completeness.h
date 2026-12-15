#pragma once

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

[[nodiscard]] std::string_view completenessStatusName(CompletenessStatus status) noexcept;
[[nodiscard]] std::string_view stageCompletenessStateName(StageCompletenessState state) noexcept;
[[nodiscard]] bool parseCompletenessStatus(std::string_view text, CompletenessStatus& out) noexcept;

// Single authoritative completeness reducer shared by Analyzer, CLI, GUI, ReportWriter, and Cache.
// Must be re-invoked after CLI attaches historical comparison or cache metadata, prior to
// quality-gate grading, report rendering, or any protected write.
[[nodiscard]] AnalysisCompleteness reduceAnalysisCompleteness(
    const AnalysisResult& result,
    const AnalysisOptions& options);

} // namespace fpga::analysis
