#pragma once

#include "analysis/violation.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis {

struct AnalysisResult;

struct ReportViolationSnapshot {
    std::string ruleId;
    std::string severity;
    std::string file;
    std::size_t line{0};
    std::string message;
};

struct ReportComparison {
    std::filesystem::path baselineReportPath;
    std::vector<Violation> added;                      // New regressions in current run
    std::vector<ReportViolationSnapshot> fixed;        // Resolved since previous report
    std::size_t unchangedCount{0};
    std::string previousCompletenessStatus{"unknown"}; // "complete", "partial", "failed", "cancelled", "unknown"
    std::string previousScope;                         // "project", "count_only", "no_work", or ""
    bool previousReportContradictory{false};
    bool previousScopeNotComparable{false};
    bool previousNotGateEligible{false};
    bool previousRuleScopeIncompatible{false};
    std::string comparabilityDetail;
    bool identityAmbiguous{false};
    std::string identityAmbiguityDetail;
};

struct QualityGateSummary {
    char grade{'A'};                 // A / B / C / D (retained type)
    bool provisional{false};         // true whenever analysisCompleteness.complete == false
    bool eligibleForGate{true};      // true only when complete && project scope
    double mandatoryPassRate{100.0}; // 0..100 %
    double densityPerKloc{0.0};      // violations per 1000 code lines
    std::size_t mandatoryViolations{0};
    std::size_t advisoryViolations{0};
};

struct PreviousReportLoadResult {
    std::vector<ReportViolationSnapshot> violations;
    std::vector<std::string> errors;
    // M3-B04, M3-B09, M3-B-R02 & M3-B-R03: Historical completeness, scope, gate eligibility,
    // rule configuration, and contradiction diagnostics.
    std::string completenessStatus{"unknown"}; // "complete", "partial", "failed", "cancelled", "unknown"
    bool hasCompletenessField{false};
    std::optional<bool> completenessCompleteField;
    std::string scope;                         // "project", "count_only", "no_work", or ""
    std::optional<bool> eligibleForProjectGate;
    std::optional<bool> qualityGateEligibleForGate;
    std::string standardId;
    std::optional<bool> mandatoryOnly;
    std::optional<std::vector<std::string>> disabledRules;
    std::optional<bool> yosysRequested;
    bool reportContradictory{false};
    std::string contradictionDetail;
    std::filesystem::path projectRoot;
    std::vector<std::string> reportErrors; // Top-level "errors" array from previous report
};

// Loads the "violations" array and metadata from a previous JSON report emitted by writeJson().
[[nodiscard]] PreviousReportLoadResult loadPreviousJsonReport(
    const std::filesystem::path& path);

[[nodiscard]] PreviousReportLoadResult parsePreviousJsonReportText(
    std::string_view jsonText);

// Computes added (regression), fixed, and unchanged findings vs. a previous JSON report.
// Uses explicit project-relative file identity anchored to projectRoot (never bare basename).
[[nodiscard]] ReportComparison compareWithPreviousReport(
    const AnalysisResult& current,
    const std::vector<ReportViolationSnapshot>& previous,
    const std::filesystem::path& baselinePath,
    const std::filesystem::path& previousProjectRoot = {},
    std::string_view previousCompletenessStatus = "unknown",
    bool previousReportContradictory = false);

// M3-B-R02: Full metadata-aware comparison validating execution completeness, scope comparability,
// project-gate eligibility, and rule/standard configuration compatibility.
[[nodiscard]] ReportComparison compareWithPreviousReport(
    const AnalysisResult& current,
    const PreviousReportLoadResult& previousReport,
    const std::filesystem::path& baselinePath);

// Computes industrial quality gate grade (A/B/C/D), mandatory pass rate, and KLOC defect density.
[[nodiscard]] QualityGateSummary computeQualityGateSummary(const AnalysisResult& result);

} // namespace fpga::analysis
