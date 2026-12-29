#pragma once

#include "analysis/analyzer.h"
#include "analysis/violation.h"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace fpga::analysis {

struct RulesetEntry {
    bool enabled{true};
    Severity severity{Severity::Warning};
};

struct RulesetProfile {
    std::string name{"custom"};
    std::string standardId;
    bool mandatoryOnly{false};
    std::map<std::string, RulesetEntry> rules; // internal clauseId -> {enabled, severity}
};

// Build a RulesetProfile reflecting current AnalysisOptions for a given standard profile.
[[nodiscard]] RulesetProfile
buildRulesetFromOptions(const AnalysisOptions& options, std::string_view standardId = {});

// Apply a loaded RulesetProfile into AnalysisOptions (updates disabledRules & severityOverrides).
void applyRulesetToOptions(const RulesetProfile& profile, AnalysisOptions& options);

// Load a ruleset from TOML (.toml), JSON (.json), or generic XML ruleset (.xml / .lprp).
[[nodiscard]] std::optional<RulesetProfile>
loadRulesetFile(const std::filesystem::path& path, std::string* errorOut = nullptr);

// Serialize a ruleset to TOML (.toml), JSON (.json), or generic XML ruleset (.xml / .lprp).
[[nodiscard]] std::string
serializeRulesetFile(const std::filesystem::path& path, const RulesetProfile& profile);

// Save a ruleset to TOML (.toml), JSON (.json), or generic XML ruleset (.xml / .lprp).
[[nodiscard]] bool
saveRulesetFile(const std::filesystem::path& path, const RulesetProfile& profile,
                std::string* errorOut = nullptr);

// Convert between XML tag name (e.g. GJB10157_VLOG_5_1_1_NUM) and internal clauseId (GJB10157.5.1.1).
[[nodiscard]] std::string clauseIdToXmlTag(std::string_view clauseId);
[[nodiscard]] std::optional<std::string> xmlTagToClauseId(std::string_view xmlTag);

} // namespace fpga::analysis
