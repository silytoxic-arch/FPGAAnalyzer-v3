#pragma once

#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

constexpr std::uint32_t kFpgaRustExpectedAbiVersion = 1;

struct FpgaReportViolationC {
    char* rule_id;
    char* severity;
    char* file;
    std::uint64_t line;
    char* message;
};

struct FpgaReportParseResultC {
    std::uint32_t status;
    FpgaReportViolationC* violations;
    std::size_t violations_len;
    char** errors;
    std::size_t errors_len;
};

struct FpgaRulesetRuleC {
    char* raw_key;
    std::uint8_t has_enabled;
    std::uint8_t enabled;
    char* severity;
};

struct FpgaRulesetParseResultC {
    std::uint32_t status;
    char* name;
    char* standard_id;
    std::uint8_t mandatory_only;
    FpgaRulesetRuleC* rules;
    std::size_t rules_len;
    char* error;
};

std::uint32_t fpga_rust_abi_version();

FpgaReportParseResultC* fpga_rust_parse_previous_report_json(
    const std::uint8_t* json_ptr, std::size_t json_len);
void fpga_rust_free_report_result(FpgaReportParseResultC* ptr_res);

FpgaRulesetParseResultC* fpga_rust_parse_ruleset_json(
    const std::uint8_t* json_ptr, std::size_t json_len);
void fpga_rust_free_ruleset_result(FpgaRulesetParseResultC* ptr_res);

#ifdef __cplusplus
} // extern "C"

#include <memory>

namespace fpga::rust {

struct ReportResultDeleter {
    void operator()(FpgaReportParseResultC* p) const noexcept {
        if (p) fpga_rust_free_report_result(p);
    }
};
using ReportResultPtr = std::unique_ptr<FpgaReportParseResultC, ReportResultDeleter>;

struct RulesetResultDeleter {
    void operator()(FpgaRulesetParseResultC* p) const noexcept {
        if (p) fpga_rust_free_ruleset_result(p);
    }
};
using RulesetResultPtr = std::unique_ptr<FpgaRulesetParseResultC, RulesetResultDeleter>;

} // namespace fpga::rust
#endif
