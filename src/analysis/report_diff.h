#pragma once

#include "analysis/violation.h"

#include <cstddef>
#include <filesystem>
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
};

struct QualityGateSummary {
    char grade{'A'};              // A / B / C / D
    double mandatoryPassRate{100.0}; // 0..100 %
    double densityPerKloc{0.0};      // violations per 1000 code lines
    std::size_t mandatoryViolations{0};
    std::size_t advisoryViolations{0};
};

struct PreviousReportLoadResult {
    std::vector<ReportViolationSnapshot> violations;
    std::vector<std::string> errors;
};

// Loads the "violations" array from a previous JSON report emitted by writeJson().
[[nodiscard]] PreviousReportLoadResult loadPreviousJsonReport(
    const std::filesystem::path& path);

[[nodiscard]] PreviousReportLoadResult parsePreviousJsonReportText(
    std::string_view jsonText);

// Computes added (regression), fixed, and unchanged findings vs. a previous JSON report.
[[nodiscard]] ReportComparison compareWithPreviousReport(
    const AnalysisResult& current,
    const std::vector<ReportViolationSnapshot>& previous,
    const std::filesystem::path& baselinePath);

// Computes industrial quality gate grade (A/B/C/D), mandatory pass rate, and KLOC defect density.
[[nodiscard]] QualityGateSummary computeQualityGateSummary(const AnalysisResult& result);

} // namespace fpga::analysis
