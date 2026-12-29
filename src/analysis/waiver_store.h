#pragma once

#include "analysis/violation.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis {

struct StructuredWaiver {
    std::string id;
    std::string ruleId;     // canonical clause ID or public R-X-X / A-X-X ID
    std::string filePattern; // filename, relative suffix, or "*"
    std::optional<std::string> signal;
    std::optional<std::size_t> line;
    std::string reason;     // 豁免理由
    std::string author;     // 提交人
    std::string approver;   // 审批人
    std::string createdAt;  // ISO-8601 date/time
};

struct WaivedViolation {
    Violation violation;
    StructuredWaiver waiver;
};

struct WaiverLoadResult {
    std::vector<StructuredWaiver> waivers;
    std::vector<std::string> errors;
};

[[nodiscard]] bool waiverMatchesViolation(
    const StructuredWaiver& waiver, const Violation& violation,
    const std::filesystem::path& projectRoot = {});

[[nodiscard]] WaiverLoadResult parseWaiverJson(std::string_view jsonText);
[[nodiscard]] WaiverLoadResult loadWaiverFile(const std::filesystem::path& path);
[[nodiscard]] std::string serializeWaiversJson(const std::vector<StructuredWaiver>& waivers);
[[nodiscard]] bool saveWaiverFile(
    const std::filesystem::path& path, const std::vector<StructuredWaiver>& waivers,
    std::string* errorOut = nullptr);

// Partition active violations into active + waived according to structured waivers.
std::vector<WaivedViolation> applyStructuredWaivers(
    std::vector<Violation>& violations,
    const std::vector<StructuredWaiver>& waivers,
    const std::filesystem::path& projectRoot = {});

} // namespace fpga::analysis
