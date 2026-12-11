#pragma once

#include "analysis/analyzer.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace fpga::analysis {

struct AutoFixEdit {
    std::string ruleId;
    std::size_t line{0};
    std::string summary;
};

struct AutoFixFilePatch {
    std::filesystem::path file;
    std::string originalContent;
    std::string fixedContent;
    std::string unifiedDiff;
    std::vector<AutoFixEdit> edits;
};

struct AutoFixPlan {
    std::vector<AutoFixFilePatch> patches;
    std::size_t totalEdits{0};
};

// Computes safe, non-semantic formatting and skeleton fixes for high-confidence
// style/header/missing-default findings, returning a unified-diff preview plan.
[[nodiscard]] AutoFixPlan buildAutoFixPlan(const AnalysisResult& result);

// Writes every patch in `plan` to disk. Returns false on I/O error.
[[nodiscard]] bool applyAutoFixPlan(const AutoFixPlan& plan, std::vector<std::string>& errors);

} // namespace fpga::analysis
