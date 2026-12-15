#pragma once

#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

constexpr std::uint32_t kFpgaRustExpectedAbiVersion = 3;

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

struct FpgaLineCountsC {
    std::uint64_t total;
    std::uint64_t code;
    std::uint64_t comment;
    std::uint64_t blank;
};

struct FpgaNativeCommentCountsC {
    std::uint64_t total_lines;
    std::uint64_t comment_lines;
};

struct FpgaByteBufC {
    std::uint8_t* data;
    std::size_t len;
};

struct FpgaLongLineMatchC {
    std::uint64_t line;
    std::uint64_t ascii_len;
    std::uint8_t needs_acp_check;
};

struct FpgaLongLinesResultC {
    FpgaLongLineMatchC* matches;
    std::size_t matches_len;
};

struct FpgaHeaderKeywordC {
    const char* keyword;
    std::uint8_t case_sensitive;
};

struct FpgaHeaderPolicyResultC {
    std::uint8_t status;
    std::uint8_t missing_header;
    char** missing_keywords;
    std::size_t missing_keywords_len;
};

struct FpgaFileBatchInputC {
    const std::uint8_t* data;
    std::size_t len;
    std::uint8_t language;
    std::uint8_t scan_long_lines;
    std::size_t line_length_threshold;
};

struct FpgaFileBatchItemC {
    FpgaLineCountsC line_counts;
    FpgaNativeCommentCountsC native_comment_counts;
    FpgaLongLineMatchC* long_lines;
    std::size_t long_lines_len;
};

struct FpgaFileBatchResultC {
    FpgaFileBatchItemC* items;
    std::size_t items_len;
};

struct FpgaNetlistFindingC {
    char* gjb_clause_id;
    char* generic_rule_id;
    std::uint8_t severity;
    char* message;
    char* description;
    char* recommendation;
    char* file;
    std::uint64_t line;
    std::uint64_t column;
    char* module_name;
    char* signal_name;
};

struct FpgaYosysAnalysisResultC {
    std::uint8_t executed;
    std::size_t modules_elaborated;
    std::size_t blackbox_modules;
    double parse_json_ms;
    double netlist_ms;
    FpgaNetlistFindingC* findings;
    std::size_t findings_len;
    char* error;
};

struct FpgaGraphCycleC {
    std::uint32_t* nodes;
    std::size_t nodes_len;
};

struct FpgaGraphCyclesResultC {
    FpgaGraphCycleC* cycles;
    std::size_t cycles_len;
};

std::uint32_t fpga_rust_abi_version();

FpgaReportParseResultC* fpga_rust_parse_previous_report_json(
    const std::uint8_t* json_ptr, std::size_t json_len);
void fpga_rust_free_report_result(FpgaReportParseResultC* ptr_res);

FpgaRulesetParseResultC* fpga_rust_parse_ruleset_json(
    const std::uint8_t* json_ptr, std::size_t json_len);
void fpga_rust_free_ruleset_result(FpgaRulesetParseResultC* ptr_res);

FpgaLineCountsC fpga_rust_count_source_lines(
    const std::uint8_t* ptr, std::size_t len, std::uint8_t language);
FpgaNativeCommentCountsC fpga_rust_native_comment_counts(
    const std::uint8_t* ptr, std::size_t len);

FpgaByteBufC* fpga_rust_strip_comments(
    const std::uint8_t* ptr, std::size_t len, std::uint8_t vhdl);
void fpga_rust_free_byte_buf(FpgaByteBufC* ptr_buf);

FpgaLongLinesResultC* fpga_rust_scan_verilog_long_lines(
    const std::uint8_t* ptr, std::size_t len, std::size_t threshold);
void fpga_rust_free_long_lines_result(FpgaLongLinesResultC* ptr_res);

FpgaHeaderPolicyResultC* fpga_rust_eval_header_policy(
    const std::uint8_t* ptr, std::size_t len, std::size_t declaration_line,
    std::uint8_t source_language, std::uint8_t expected_language,
    std::uint8_t config_known,
    const FpgaHeaderKeywordC* reqs_ptr, std::size_t reqs_len);
void fpga_rust_free_header_policy_result(FpgaHeaderPolicyResultC* ptr_res);

FpgaFileBatchResultC* fpga_rust_analyze_files_batch(
    const FpgaFileBatchInputC* inputs_ptr, std::size_t inputs_len);
void fpga_rust_free_batch_file_result(FpgaFileBatchResultC* ptr_res);

std::uint8_t fpga_rust_eval_mul_bits(
    const std::uint8_t* left_ptr, const std::uint8_t* right_ptr,
    std::size_t width, std::uint8_t op, std::uint8_t is_signed, std::uint8_t* out_ptr);
std::uint8_t fpga_rust_eval_shift_bits(
    const std::uint8_t* data_ptr, std::size_t width,
    const std::uint8_t* amount_ptr, std::size_t amount_len,
    std::uint8_t op_code, std::uint8_t is_signed, std::uint8_t* out_ptr);
std::int8_t fpga_rust_eval_cmp_scalar(
    const std::uint8_t* left_ptr, const std::uint8_t* right_ptr,
    std::size_t width, std::uint8_t op_code, std::uint8_t is_signed);
std::int8_t fpga_rust_eval_reduction_scalar(
    const std::uint8_t* input_ptr, std::size_t len, std::uint8_t op_code);

FpgaYosysAnalysisResultC* fpga_rust_analyze_yosys_rtlil_json(
    const std::uint8_t* json_ptr, std::size_t json_len);
void fpga_rust_free_yosys_result(FpgaYosysAnalysisResultC* ptr_res);

FpgaGraphCyclesResultC* fpga_rust_find_graph_cycles(
    std::size_t node_count, const std::uint32_t* edge_from,
    const std::uint32_t* edge_to, std::size_t edge_count);
void fpga_rust_free_graph_cycles(FpgaGraphCyclesResultC* ptr_res);

// ============================================================================
// Independent Versioned Persistent L2 Cache C ABI (CACHE_ABI_VERSION = 1)
// Global FPGA_RUST_ABI_VERSION stays at 3 untouched.
// ============================================================================
constexpr std::uint32_t FPGA_RUST_CACHE_ABI_VERSION = 1;

constexpr std::int32_t FPGA_CACHE_STATUS_OK = 0;
constexpr std::int32_t FPGA_CACHE_STATUS_MISS = 1;
constexpr std::int32_t FPGA_CACHE_STATUS_STALE = 2;
constexpr std::int32_t FPGA_CACHE_STATUS_CORRUPT = 3;
constexpr std::int32_t FPGA_CACHE_STATUS_BUDGET_REJECTED = 4;
constexpr std::int32_t FPGA_CACHE_STATUS_LOCK_TIMEOUT = 5;
constexpr std::int32_t FPGA_CACHE_STATUS_UNAVAILABLE = 6;
constexpr std::int32_t FPGA_CACHE_STATUS_ABI_MISMATCH = 7;
constexpr std::int32_t FPGA_CACHE_STATUS_INVALID_INPUT = 8;
constexpr std::int32_t FPGA_CACHE_STATUS_INTERNAL_ERROR = 9;

struct FpgaCacheTextResultC {
    std::int32_t status;
    char* json_text;
    char* error;
};

struct FpgaCacheLookupResultC {
    std::int32_t status;
    char* status_code_str;
    char* reason;
    std::uint8_t* payload_ptr;
    std::size_t payload_len;
    char* payload_sha256;
    std::size_t dep_count;
    std::size_t neg_probe_count;
    std::uint64_t modules_elaborated;
    std::uint64_t blackbox_modules;
    double lookup_ms;
    double dep_verify_ms;
    double hash_ms;
    double read_ms;
};

struct FpgaCacheCommitResultC {
    std::int32_t status;
    char* status_code_str;
    char* reason;
    std::uint64_t written_bytes;
    std::uint64_t total_cache_bytes;
    std::uint64_t evicted_entries;
    double write_ms;
    double hash_ms;
};

struct FpgaCacheLockHandleC;

std::uint32_t fpga_rust_cache_abi_version();

std::int32_t fpga_rust_cache_sha256_bytes(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* data_ptr, std::size_t data_len,
    char* out_hex_65);

std::int32_t fpga_rust_cache_sha256_file(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* path_utf8_ptr, std::size_t path_utf8_len,
    char* out_hex_65, std::uint64_t* out_size);

FpgaCacheTextResultC* fpga_rust_cache_snapshot_dep(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* raw_path_ptr, std::size_t raw_path_len,
    const std::uint8_t* open_path_ptr, std::size_t open_path_len);

FpgaCacheTextResultC* fpga_rust_cache_tool_lookup(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* req_json_ptr, std::size_t req_json_len);

FpgaCacheTextResultC* fpga_rust_cache_tool_store(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* rec_json_ptr, std::size_t rec_json_len);

FpgaCacheTextResultC* fpga_rust_cache_hint_lookup(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* synth_key_ptr, std::size_t synth_key_len,
    const std::uint8_t* tool_key_ptr, std::size_t tool_key_len);

FpgaCacheTextResultC* fpga_rust_cache_hint_store(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* rec_json_ptr, std::size_t rec_json_len);

void fpga_rust_cache_free_text_result(FpgaCacheTextResultC* ptr_res);

FpgaCacheLockHandleC* fpga_rust_cache_lock_acquire(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* synth_key_ptr, std::size_t synth_key_len,
    std::int32_t* out_status, double* out_wait_ms);

void fpga_rust_cache_lock_release(FpgaCacheLockHandleC* handle);

FpgaCacheLookupResultC* fpga_rust_cache_entry_lookup(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* synth_key_ptr, std::size_t synth_key_len,
    const std::uint8_t* tool_key_ptr, std::size_t tool_key_len);

void fpga_rust_cache_free_lookup_result(FpgaCacheLookupResultC* ptr_res);

FpgaCacheCommitResultC* fpga_rust_cache_entry_commit(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    const std::uint8_t* manifest_json_ptr, std::size_t manifest_json_len,
    const std::uint8_t* payload_ptr, std::size_t payload_len);

void fpga_rust_cache_free_commit_result(FpgaCacheCommitResultC* ptr_res);

FpgaCacheTextResultC* fpga_rust_cache_inspect_usage(
    std::uint32_t expected_cache_abi,
    const std::uint8_t* cfg_json_ptr, std::size_t cfg_json_len,
    std::uint8_t reclaim_dead);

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

struct ByteBufDeleter {
    void operator()(FpgaByteBufC* p) const noexcept {
        if (p) fpga_rust_free_byte_buf(p);
    }
};
using ByteBufPtr = std::unique_ptr<FpgaByteBufC, ByteBufDeleter>;

struct LongLinesDeleter {
    void operator()(FpgaLongLinesResultC* p) const noexcept {
        if (p) fpga_rust_free_long_lines_result(p);
    }
};
using LongLinesPtr = std::unique_ptr<FpgaLongLinesResultC, LongLinesDeleter>;

struct HeaderPolicyDeleter {
    void operator()(FpgaHeaderPolicyResultC* p) const noexcept {
        if (p) fpga_rust_free_header_policy_result(p);
    }
};
using HeaderPolicyPtr = std::unique_ptr<FpgaHeaderPolicyResultC, HeaderPolicyDeleter>;

struct BatchFileResultDeleter {
    void operator()(FpgaFileBatchResultC* p) const noexcept {
        if (p) fpga_rust_free_batch_file_result(p);
    }
};
using BatchFileResultPtr = std::unique_ptr<FpgaFileBatchResultC, BatchFileResultDeleter>;

struct YosysResultDeleter {
    void operator()(FpgaYosysAnalysisResultC* p) const noexcept {
        if (p) fpga_rust_free_yosys_result(p);
    }
};
using YosysResultPtr = std::unique_ptr<FpgaYosysAnalysisResultC, YosysResultDeleter>;

struct GraphCyclesDeleter {
    void operator()(FpgaGraphCyclesResultC* p) const noexcept {
        if (p) fpga_rust_free_graph_cycles(p);
    }
};
using GraphCyclesPtr = std::unique_ptr<FpgaGraphCyclesResultC, GraphCyclesDeleter>;

struct CacheTextResultDeleter {
    void operator()(FpgaCacheTextResultC* p) const noexcept {
        if (p) fpga_rust_cache_free_text_result(p);
    }
};
using CacheTextResultPtr = std::unique_ptr<FpgaCacheTextResultC, CacheTextResultDeleter>;

struct CacheLookupResultDeleter {
    void operator()(FpgaCacheLookupResultC* p) const noexcept {
        if (p) fpga_rust_cache_free_lookup_result(p);
    }
};
using CacheLookupResultPtr = std::unique_ptr<FpgaCacheLookupResultC, CacheLookupResultDeleter>;

struct CacheCommitResultDeleter {
    void operator()(FpgaCacheCommitResultC* p) const noexcept {
        if (p) fpga_rust_cache_free_commit_result(p);
    }
};
using CacheCommitResultPtr = std::unique_ptr<FpgaCacheCommitResultC, CacheCommitResultDeleter>;

struct CacheLockDeleter {
    void operator()(FpgaCacheLockHandleC* p) const noexcept {
        if (p) fpga_rust_cache_lock_release(p);
    }
};
using CacheLockPtr = std::unique_ptr<FpgaCacheLockHandleC, CacheLockDeleter>;

} // namespace fpga::rust
#endif
