#include "analysis/standard_evaluator.h"

#include "analysis/analyzer.h"
#include "analysis/rtl_ir.h"
#include "analysis/timing_model_merge.h"
#include "analysis/structure_model.h"
#include "analysis/verilog_hierarchy_lines.h"
#include "analysis/standard_profiles.h"
#include "project/constraints.h"
#include "parser/design_parser.h"
#include "parser/preprocessor.h"
#include "parser/frontend_preprocessor.h"
#include "parser/frontend_source_view.h"
#include "parser/semantic_analyzer.h"
#include "analysis/verilog_constant_expression.h"
#include "analysis/verilog_condition_expression.h"
#include "analysis/native_verilog_integer.h"
#include "analysis/native_verilog_literal_states.h"
#include "analysis/verilog_function_checks.h"
#include "analysis/unknown_arithmetic.h"
#include "analysis/verilog_unknown_relation.h"
#include "analysis/default_assignment_unknown.h"
#include "analysis/verilog_tristate_mux.h"
#include "analysis/verilog_continuous_assignments.h"
#include "analysis/verilog_tristate_enable_graph.h"
#include "analysis/verilog_case_labels.h"
#include "analysis/native_comparison_bits.h"
#include "analysis/native_verilog_literal_bits.h"
#include "analysis/verilog_repeat_checks.h"
#include "analysis/function_recursion.h"
#include "analysis/verilog_index_checks.h"
#include "analysis/verilog_naming_declarations.h"
#include "analysis/vhdl_clock_control.h"
#include "analysis/vhdl_empty_statement.h"
#include "analysis/vhdl_fsm_model.h"
#include "analysis/verilog_naming_shape.h"
#include "analysis/verilog_name_length.h"
#include "analysis/verilog_power_names.h"
#include "analysis/verilog_global_assignment.h"
#include "analysis/verilog_function_return_width.h"
#include "analysis/verilog_task_argument_width.h"
#include "analysis/verilog_override_assignment.h"
#include "analysis/vhdl_tristate_rules.h"
#include "analysis/verilog_multiple_reset.h"
#include "analysis/verilog_sized_literal.h"
#include "analysis/verilog_fsm_state_count.h"
#include "analysis/verilog_gate_feedback.h"
#include "analysis/verilog_power_initialization.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "analysis/standard_evaluator_internal.h"
#include "analysis/comment_filter.h"
#include "core/platform_path.h"
#include <unordered_map>

namespace fpga::analysis {
namespace eval_internal {

struct StandardEvalCacheState {
    const StandardEvalCacheState* readOnlyParent{nullptr};
    const std::vector<parser::DesignUnitInfo>* boundStructure{nullptr};
    std::unordered_map<std::string, std::vector<std::size_t>> unitIndicesByNormPath;
    std::unordered_map<std::string, std::size_t> verilogModuleCounts;
    bool structureIndexed{false};
    struct TokenKey {
        std::string path;
        core::HdlLanguage language;
        std::size_t size;
        std::uint64_t hash;
        bool operator==(const TokenKey&) const = default;
    };
    struct TokenKeyHash {
        std::size_t operator()(const TokenKey& k) const noexcept {
            std::size_t h = std::hash<std::string>{}(k.path);
            h ^= static_cast<std::size_t>(k.language) + 0x9e3779b9U + (h << 6) + (h >> 2);
            h ^= k.size + 0x9e3779b9U + (h << 6) + (h >> 2);
            h ^= static_cast<std::size_t>(k.hash) + 0x9e3779b9U + (h << 6) + (h >> 2);
            return h;
        }
    };
    struct TokenEntry {
        std::string content;
        std::shared_ptr<const std::vector<parser::HdlToken>> tokens;
    };
    std::unordered_map<TokenKey, TokenEntry, TokenKeyHash> standardTokenCache;
    std::map<std::pair<const core::SourceFile*, const parser::FrontendPreprocessorResult*>,
             std::unique_ptr<parser::FrontendSourceView>> sourceViewCache;
    std::map<std::pair<const core::SourceFile*, const parser::FrontendPreprocessorResult*>,
             parser::PreprocessorResult> preprocessCache;
    std::optional<ExpandedWidthProject> expandedWidthProject;
};

namespace {
thread_local StandardEvalCacheState* activeStandardEvalCache = nullptr;

unsigned effectiveEvalWorkerThreads() noexcept {
    unsigned hwThreads = std::max(1u, std::thread::hardware_concurrency());
    if (const char* envThreads = std::getenv("FPGA_ANALYZER_THREADS"); envThreads && *envThreads) {
        char* endPtr = nullptr;
        const long parsed = std::strtol(envThreads, &endPtr, 10);
        if (endPtr != envThreads && parsed >= 1) {
            hwThreads = std::min<unsigned>(hwThreads, static_cast<unsigned>(parsed));
        }
    }
    return hwThreads;
}

template <class Fn>
void forUnitsInSource(const AnalysisResult& result, const core::SourceFile& source, Fn&& fn) {
    if (activeStandardEvalCache && activeStandardEvalCache->boundStructure == &result.structure) {
        const StandardEvalCacheState* idxState = nullptr;
        if (activeStandardEvalCache->structureIndexed) {
            idxState = activeStandardEvalCache;
        } else if (activeStandardEvalCache->readOnlyParent &&
                   activeStandardEvalCache->readOnlyParent->structureIndexed) {
            idxState = activeStandardEvalCache->readOnlyParent;
        }
        if (idxState) {
            const auto normKey = core::pathToGenericUtf8(source.path().lexically_normal());
            if (const auto it = idxState->unitIndicesByNormPath.find(normKey);
                it != idxState->unitIndicesByNormPath.end()) {
                for (const std::size_t idx : it->second) {
                    if (idx < result.structure.size()) {
                        if (!fn(result.structure[idx])) return;
                    }
                }
            }
            return;
        }
    }
    const auto sourceNorm = source.path().lexically_normal();
    for (const auto& unit : result.structure) {
        if (unit.location.file.lexically_normal() != sourceNorm) continue;
        if (!fn(unit)) return;
    }
}

std::vector<const parser::DesignUnitInfo*>
sourceUnits(const AnalysisResult& result, const core::SourceFile& source) {
    std::vector<const parser::DesignUnitInfo*> matched;
    forUnitsInSource(result, source, [&](const parser::DesignUnitInfo& unit) {
        matched.push_back(&unit);
        return true;
    });
    return matched;
}

std::size_t verilogModuleCountFor(const AnalysisResult& result, const std::string& name) {
    if (activeStandardEvalCache && activeStandardEvalCache->boundStructure == &result.structure) {
        const StandardEvalCacheState* idxState = nullptr;
        if (activeStandardEvalCache->structureIndexed) {
            idxState = activeStandardEvalCache;
        } else if (activeStandardEvalCache->readOnlyParent &&
                   activeStandardEvalCache->readOnlyParent->structureIndexed) {
            idxState = activeStandardEvalCache->readOnlyParent;
        }
        if (idxState) {
            const auto it = idxState->verilogModuleCounts.find(name);
            return it == idxState->verilogModuleCounts.end() ? 0 : it->second;
        }
    }
    std::size_t count = 0;
    for (const auto& unit : result.structure) {
        if (unit.kind == parser::DesignUnitKind::VerilogModule && unit.name == name) ++count;
    }
    return count;
}

std::uint64_t fnv1a64(std::string_view text) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}
} // namespace

StandardEvalCacheScope::StandardEvalCacheScope()
    : impl_(std::make_unique<StandardEvalCacheState>()), previous_(activeStandardEvalCache) {
    activeStandardEvalCache = impl_.get();
}

StandardEvalCacheScope::StandardEvalCacheScope(const StandardEvalCacheState* readOnlyParent)
    : impl_(std::make_unique<StandardEvalCacheState>()), previous_(activeStandardEvalCache) {
    impl_->readOnlyParent = readOnlyParent;
    activeStandardEvalCache = impl_.get();
}

StandardEvalCacheScope::~StandardEvalCacheScope() {
    if (activeStandardEvalCache == impl_.get()) {
        activeStandardEvalCache = previous_;
    }
}

const StandardEvalCacheState* StandardEvalCacheScope::state() const noexcept {
    return impl_.get();
}

std::unique_ptr<StandardEvalCacheState> StandardEvalCacheScope::extractState() {
    if (activeStandardEvalCache == impl_.get()) {
        activeStandardEvalCache = previous_;
    }
    return std::move(impl_);
}

void StandardEvalCacheScope::mergeState(std::unique_ptr<StandardEvalCacheState> other) {
    if (!impl_ || !other) return;
    impl_->standardTokenCache.reserve(
        impl_->standardTokenCache.size() + other->standardTokenCache.size());
    for (auto& [k, v] : other->standardTokenCache) {
        impl_->standardTokenCache.try_emplace(k, std::move(v));
    }
    for (auto& [k, v] : other->sourceViewCache) {
        impl_->sourceViewCache.try_emplace(k, std::move(v));
    }
    for (auto& [k, v] : other->preprocessCache) {
        impl_->preprocessCache.try_emplace(k, std::move(v));
    }
}

void StandardEvalCacheScope::indexStructure(const std::vector<parser::DesignUnitInfo>& structure) {
    if (!impl_) return;
    impl_->unitIndicesByNormPath.clear();
    impl_->verilogModuleCounts.clear();
    impl_->unitIndicesByNormPath.reserve(structure.size() * 2 + 16);
    impl_->verilogModuleCounts.reserve(structure.size() * 2 + 16);
    for (std::size_t i = 0; i < structure.size(); ++i) {
        const auto& unit = structure[i];
        impl_->unitIndicesByNormPath[core::pathToGenericUtf8(unit.location.file.lexically_normal())]
            .push_back(i);
        if (unit.kind == parser::DesignUnitKind::VerilogModule) {
            ++impl_->verilogModuleCounts[unit.name];
        }
    }
    impl_->structureIndexed = true;
    impl_->boundStructure = &structure;
}

void StandardEvalCacheScope::bindStructure(
    const std::vector<parser::DesignUnitInfo>* structure) noexcept {
    if (impl_) impl_->boundStructure = structure;
}

const ExpandedWidthProject& cachedExpandedWidthProject(
    std::span<const core::SourceFile> sources,
    const FrontendInputMap& inputs,
    std::optional<ExpandedWidthProject>& fallback) {
    if (activeStandardEvalCache) {
        if (activeStandardEvalCache->readOnlyParent &&
            activeStandardEvalCache->readOnlyParent->expandedWidthProject) {
            return *activeStandardEvalCache->readOnlyParent->expandedWidthProject;
        }
        if (!activeStandardEvalCache->expandedWidthProject) {
            activeStandardEvalCache->expandedWidthProject.emplace(sources, inputs);
        }
        return *activeStandardEvalCache->expandedWidthProject;
    }
    fallback.emplace(sources, inputs);
    return *fallback;
}

const parser::FrontendSourceView& cachedFrontendSourceView(
    const core::SourceFile& original,
    const parser::FrontendPreprocessorResult& frontend,
    std::optional<parser::FrontendSourceView>& fallback) {
    if (activeStandardEvalCache) {
        const auto key = std::make_pair(&original, &frontend);
        if (const auto* parent = activeStandardEvalCache->readOnlyParent) {
            const auto pIt = parent->sourceViewCache.find(key);
            if (pIt != parent->sourceViewCache.end() && pIt->second) {
                return *pIt->second;
            }
        }
        auto& slot = activeStandardEvalCache->sourceViewCache[key];
        if (!slot) slot = std::make_unique<parser::FrontendSourceView>(original, frontend);
        return *slot;
    }
    fallback.emplace(original, frontend);
    return *fallback;
}

parser::PreprocessorResult projectPreprocess(
    const core::SourceFile& source, const AnalysisOptions& options,
    const FrontendInputMap& inputs) {
    const auto found = inputs.find(&source);
    const auto* frontend = found == inputs.end() ? nullptr : found->second;
    if (activeStandardEvalCache) {
        const auto key = std::make_pair(&source, frontend);
        if (const auto* parent = activeStandardEvalCache->readOnlyParent) {
            const auto pIt = parent->preprocessCache.find(key);
            if (pIt != parent->preprocessCache.end()) return pIt->second;
        }
        const auto cached = activeStandardEvalCache->preprocessCache.find(key);
        if (cached != activeStandardEvalCache->preprocessCache.end()) return cached->second;
        auto computed = parser::preprocess(
            source, {options.includeDirectories, options.defines}, frontend);
        activeStandardEvalCache->preprocessCache.emplace(key, computed);
        return computed;
    }
    return parser::preprocess(source, {options.includeDirectories, options.defines}, frontend);
}

struct DiagnosticMapping {
    std::string_view standardId;
    std::string_view analyzerRuleId;
    std::string_view clauseId;
};

constexpr std::array Mappings{
    DiagnosticMapping{"GJB10157-2021", "STRUCT-MIXED-PORT-CONNECTION-STYLE", "GJB10157.5.2.9"},
    DiagnosticMapping{"GJB10157-2021", "STRUCT-POSITIONAL-PORT-COUNT", "GJB10157.5.2.9"},
    DiagnosticMapping{"GJB10157-2021", "RTL-UNUSED-INPUT-PORT", "GJB10157.5.2.18"},
    DiagnosticMapping{"GJB10157-2021", "RTL-UNUSED-SIGNAL", "GJB10157.5.2.18"},
    DiagnosticMapping{"GJB10157-2021", "RTL-WRITE-ONLY-SIGNAL", "GJB10157.5.2.10"},
    DiagnosticMapping{"GJB10157-2021", "RTL-WRITE-ONLY-SIGNAL", "GJB10157.5.2.18"},
    DiagnosticMapping{"GJB10157-2021", "VL-DEFPARAM", "GJB10157.5.2.16"},
    // Kept as the catalog's executable-detector registration. Standard
    // translation below deliberately suppresses the generic aggregate; the
    // native-shaped source adapter emits GJB10157.6.2.2 directly.
    DiagnosticMapping{"GJB10157-2021", "RTL-MIXED-RESET-MODE", "GJB10157.6.2.2"},
    DiagnosticMapping{"GJB10157-2021", "RTL-COMBINATIONAL-LOOP", "GJB10157.7.2.1"},
    // The packaged 7.2.1 example also marks a combinational process with
    // incomplete assignment as violating. This is a documented subpredicate,
    // not a reconstruction of the native netlist-cycle implementation.
    DiagnosticMapping{"GJB10157-2021", "RTL-LATCH-INFERRED", "GJB10157.7.2.1"},
    DiagnosticMapping{"GJB10157-2021", "RTL-COMPARISON-WIDTH-MISMATCH", "GJB10157.8.1"},
    DiagnosticMapping{"GJB10157-2021", "RTL-BITWISE-WIDTH-MISMATCH", "GJB10157.8.2"},
    DiagnosticMapping{"GJB10157-2021", "RTL-MIXED-SIGNEDNESS-ARITHMETIC", "GJB10157.8.3"},
    DiagnosticMapping{"GJB10157-2021", "RTL-WIDTH-TRUNCATION", "GJB10157.8.7"},
    DiagnosticMapping{"GJB10157-2021", "RTL-ARITHMETIC-RESULT-WIDTH-RISK", "GJB10157.8.7"},
    DiagnosticMapping{"GJB10157-2021", "VL-COMB-NONBLOCKING", "GJB10157.9.1.3"},
    DiagnosticMapping{"GJB10157-2021", "VL-SEQ-BLOCKING", "GJB10157.9.1.4"},
    DiagnosticMapping{"GJB10157-2021", "RTL-NONSYNTHESIZABLE-DELAY", "GJB10157.9.1.6"},
    DiagnosticMapping{"GJB10157-2021", "RTL-COMBINATIONAL-LOOP", "GJB10157.9.4.7"},
    DiagnosticMapping{"GJB10157-2021", "RTL-OUT-OF-RANGE-SELECT", "GJB10157.9.4.8"},
    DiagnosticMapping{"GJB10157-2021", "RTL-INCOMPLETE-SENSITIVITY", "GJB10157.9.4.9"},
    DiagnosticMapping{"GJB10157-2021", "RTL-REDUNDANT-SENSITIVITY", "GJB10157.9.4.9"},
    DiagnosticMapping{"GJB9765-2020", "STRUCT-MIXED-PORT-CONNECTION-STYLE", "GJB9765.4.1.a"},
    DiagnosticMapping{"GJB9765-2020", "STRUCT-POSITIONAL-PORT-COUNT", "GJB9765.4.1.a"},
    DiagnosticMapping{"GJB9765-2020", "RTL-INCOMPLETE-SENSITIVITY", "GJB9765.4.3.a"},
    DiagnosticMapping{"GJB9765-2020", "RTL-REDUNDANT-SENSITIVITY", "GJB9765.4.3.a"},
    DiagnosticMapping{"GJB9765-2020", "RTL-UNUSED-SIGNAL", "GJB9765.4.4.b"},
    DiagnosticMapping{"GJB9765-2020", "RTL-UNDRIVEN-SIGNAL", "GJB9765.4.6.a"},
    DiagnosticMapping{"GJB9765-2020", "RTL-WIDTH-TRUNCATION", "GJB9765.4.6.b.1"},
    DiagnosticMapping{"GJB9765-2020", "RTL-COMPARISON-WIDTH-MISMATCH", "GJB9765.4.6.b.1"},
    DiagnosticMapping{"GJB9765-2020", "RTL-BITWISE-WIDTH-MISMATCH", "GJB9765.4.6.b.1"},
    DiagnosticMapping{"GJB9765-2020", "RTL-CASE-ITEM-WIDTH-MISMATCH", "GJB9765.4.6.b.2"},
    DiagnosticMapping{"GJB9765-2020", "VHDL-CASE-OTHERS", "GJB9765.4.8.c"},
    DiagnosticMapping{"GJB9765-2020", "RTL-RESET-POLARITY-CONFLICT", "GJB9765.4.10.j"},
    DiagnosticMapping{"GJB9765-2020", "VHDL-BUFFER-PORT", "GJB9765.4.12.c"},
};

// Every clause in this list has a dedicated check in directChecks().  Keeping
// the registry separate from the PDF-derived catalogue lets the tests reject a
// rule marked "automated" unless executable evidence exists for it.
constexpr std::array DirectClauses{
    std::string_view{"GJB10157.10.1"}, std::string_view{"GJB10157.10.2"},
    std::string_view{"GJB10157.10.3"}, std::string_view{"GJB10157.10.4"},
    std::string_view{"GJB10157.10.5"},
    std::string_view{"GJB10157.11.1"}, std::string_view{"GJB10157.11.2"},
    std::string_view{"GJB10157.11.3"},
    std::string_view{"GJB10157.12.2"},
    std::string_view{"GJB10157.5.2.3"},
    std::string_view{"GJB10157.5.1.1"}, std::string_view{"GJB10157.5.1.2"},
    std::string_view{"GJB10157.5.1.3"}, std::string_view{"GJB10157.5.1.5"},
    std::string_view{"GJB10157.5.1.4"},
    std::string_view{"GJB10157.5.1.6"}, std::string_view{"GJB10157.5.1.7"},
    std::string_view{"GJB10157.5.1.8"},
    std::string_view{"GJB10157.5.2.5"}, std::string_view{"GJB10157.5.2.6"},
    std::string_view{"GJB10157.5.2.1"}, std::string_view{"GJB10157.5.2.2"},
    std::string_view{"GJB10157.5.2.4"},
    std::string_view{"GJB10157.5.2.7"}, std::string_view{"GJB10157.5.2.8"},
    std::string_view{"GJB10157.5.2.9"},
    std::string_view{"GJB10157.5.2.11"}, std::string_view{"GJB10157.5.2.12"},
    std::string_view{"GJB10157.5.2.13"}, std::string_view{"GJB10157.5.2.14"},
    std::string_view{"GJB10157.5.2.15"},
    std::string_view{"GJB10157.5.2.17"},
    std::string_view{"GJB10157.5.3.1"}, std::string_view{"GJB10157.5.3.2"},
    std::string_view{"GJB10157.5.3.3"}, std::string_view{"GJB10157.5.3.4"},
    std::string_view{"GJB10157.5.3.5"},
    std::string_view{"GJB10157.6.1.1"},
    std::string_view{"GJB10157.6.1.2"},
    std::string_view{"GJB10157.6.1.3"},
    std::string_view{"GJB10157.6.1.4"},
    std::string_view{"GJB10157.6.1.5"},
    std::string_view{"GJB10157.6.1.6"},
    std::string_view{"GJB10157.6.1.7"},
    std::string_view{"GJB10157.6.2.1"},
    std::string_view{"GJB10157.6.2.4"},
    std::string_view{"GJB10157.6.2.5"},
    std::string_view{"GJB10157.6.2.6"},
    std::string_view{"GJB10157.6.2.3"},
    std::string_view{"GJB10157.6.2.7"},
    std::string_view{"GJB10157.6.2.8"},
    std::string_view{"GJB10157.6.2.9"},
    std::string_view{"GJB10157.6.2.10"},
    std::string_view{"GJB10157.7.1.1"},
    std::string_view{"GJB10157.7.1.2"},
    std::string_view{"GJB10157.7.1.3"},
    std::string_view{"GJB10157.7.2.2"}, std::string_view{"GJB10157.7.2.3"},
    std::string_view{"GJB10157.7.3.1"},
    std::string_view{"GJB10157.7.3.2"},
    std::string_view{"GJB10157.7.3.3"},
    std::string_view{"GJB10157.9.1.1"},
    std::string_view{"GJB10157.9.1.2"},
    std::string_view{"GJB10157.9.2.1"},
    std::string_view{"GJB10157.9.2.3"},
    std::string_view{"GJB10157.9.2.7"},
    std::string_view{"GJB10157.9.2.10"},
    std::string_view{"GJB10157.9.2.11"},
    std::string_view{"GJB10157.9.3.4"},
    std::string_view{"GJB10157.9.3.2"},
    std::string_view{"GJB10157.9.3.1"},
    std::string_view{"GJB10157.9.3.3"},
    std::string_view{"GJB10157.8.4"}, std::string_view{"GJB10157.8.5"},
    std::string_view{"GJB10157.8.6"}, std::string_view{"GJB10157.8.9"},
    std::string_view{"GJB10157.8.8"},
    std::string_view{"GJB10157.9.4.1"}, std::string_view{"GJB10157.9.4.2"},
    std::string_view{"GJB10157.9.4.4"},
    std::string_view{"GJB10157.9.4.5"},
    std::string_view{"GJB10157.9.4.6"},
    std::string_view{"GJB10157.9.4.3"},
    std::string_view{"GJB10157.9.1.5"},
    std::string_view{"GJB10157.9.2.5"},
    std::string_view{"GJB10157.9.2.2"}, std::string_view{"GJB10157.9.2.4"},
    std::string_view{"GJB10157.9.2.6"},
    std::string_view{"GJB10157.9.2.8"}, std::string_view{"GJB10157.9.2.9"},
    std::string_view{"GJB10157.9.3.5"}, std::string_view{"GJB10157.9.3.6"},
    std::string_view{"GJB10157.9.4.10"},
    std::string_view{"GJB10157.12.1"}, std::string_view{"GJB10157.12.3"},
    std::string_view{"GJB9765.4.1.a"}, std::string_view{"GJB9765.4.10.h"},
    std::string_view{"GJB9765.4.14.d.3"},
    std::string_view{"GJB9765.4.14.d.4"},
    std::string_view{"GJB9765.4.14.c.2"},
    std::string_view{"GJB9765.4.14.c.3"},
    std::string_view{"GJB9765.4.14.c.1"},
    std::string_view{"GJB9765.4.14.a.1"},
    std::string_view{"GJB9765.4.14.b.1"},
    std::string_view{"GJB9765.4.14.b.2"},
    std::string_view{"GJB9765.4.14.b.3"},
    std::string_view{"GJB9765.4.14.b.4"},
    std::string_view{"GJB9765.4.14.b.5"},
    std::string_view{"GJB9765.4.14.b.6"},
    std::string_view{"GJB9765.4.8.a"},
    std::string_view{"GJB9765.4.8.b"},
    std::string_view{"GJB9765.4.8.d"},
    std::string_view{"GJB9765.4.8.e"},
    std::string_view{"GJB9765.4.2.b"}, std::string_view{"GJB9765.4.2.d"},
    std::string_view{"GJB9765.4.2.e"}, std::string_view{"GJB9765.4.2.f"},
    std::string_view{"GJB9765.4.4.a"},
    std::string_view{"GJB9765.4.5.g"},
    std::string_view{"GJB9765.4.6.c"}, std::string_view{"GJB9765.4.6.d"},
    std::string_view{"GJB9765.4.6.e"}, std::string_view{"GJB9765.4.6.g"},
    std::string_view{"GJB9765.4.10.a"}, std::string_view{"GJB9765.4.10.b"},
    std::string_view{"GJB9765.4.10.c"}, std::string_view{"GJB9765.4.10.d"},
    std::string_view{"GJB9765.4.10.e"}, std::string_view{"GJB9765.4.10.f"},
    std::string_view{"GJB9765.4.10.g"},
    std::string_view{"GJB9765.4.10.i"}, std::string_view{"GJB9765.4.10.k"},
    std::string_view{"GJB9765.4.6.h"},
    std::string_view{"GJB9765.4.6.i"},
    std::string_view{"GJB9765.4.9.a"}, std::string_view{"GJB9765.4.9.c"},
    std::string_view{"GJB9765.4.9.d.1"},
    std::string_view{"GJB9765.4.9.e"},
    std::string_view{"GJB9765.4.9.f"},
    std::string_view{"GJB9765.4.9.j"},
    std::string_view{"GJB9765.4.9.b"},
    std::string_view{"GJB9765.4.9.d"},
    std::string_view{"GJB9765.4.9.g"},
    std::string_view{"GJB9765.4.9.h"},
    std::string_view{"GJB9765.4.9.i"},
    std::string_view{"GJB9765.4.7.a"},
    std::string_view{"GJB9765.4.7.b"},
    std::string_view{"GJB9765.4.7.c"},
    std::string_view{"GJB9765.4.6.f"},
    std::string_view{"GJB9765.4.1.b"},
    std::string_view{"GJB9765.4.1.c"},
    std::string_view{"GJB9765.4.11.f.a"},
    std::string_view{"GJB9765.4.11.a"}, std::string_view{"GJB9765.4.11.b"},
    std::string_view{"GJB9765.4.11.c"},
    std::string_view{"GJB9765.4.11.d"}, std::string_view{"GJB9765.4.11.e"},
    std::string_view{"GJB9765.4.11.f.b"}, std::string_view{"GJB9765.4.11.f.c"},
    std::string_view{"GJB9765.4.12.a"}, std::string_view{"GJB9765.4.12.b"},
    std::string_view{"GJB9765.4.12.c"}, std::string_view{"GJB9765.4.12.d"},
    std::string_view{"GJB9765.4.2.a"}, std::string_view{"GJB9765.4.2.c"},
    std::string_view{"GJB9765.4.2.g"},
    std::string_view{"GJB9765.4.4.c"}, std::string_view{"GJB9765.4.4.d"},
    std::string_view{"GJB9765.4.5.e"},
    std::string_view{"GJB9765.4.5.a"}, std::string_view{"GJB9765.4.5.b"},
    std::string_view{"GJB9765.4.5.c"},
    std::string_view{"GJB9765.4.5.d"},
    std::string_view{"GJB9765.4.5.f.1"}, std::string_view{"GJB9765.4.5.f.2"},
    std::string_view{"GJB9765.4.5.f.3"}, std::string_view{"GJB9765.4.5.f.4"},
    std::string_view{"GJB9765.4.5.f.5"}, std::string_view{"GJB9765.4.5.f.6"},
    std::string_view{"GJB9765.4.5.f.8"}, std::string_view{"GJB9765.4.5.f.9"},
    std::string_view{"GJB9765.4.5.f.10"},
    std::string_view{"GJB9765.4.5.f.14"}, std::string_view{"GJB9765.4.5.f.15"},
    std::string_view{"GJB9765.4.5.f.16"}, std::string_view{"GJB9765.4.5.f.18"},
    std::string_view{"GJB9765.4.5.f.19"}, std::string_view{"GJB9765.4.5.f.20"},
    std::string_view{"GJB9765.4.5.f.22"},
    std::string_view{"GJB9765.4.5.f.23"}, std::string_view{"GJB9765.4.5.f.24"},
    std::string_view{"GJB9765.4.5.f.26"}, std::string_view{"GJB9765.4.5.f.28"},
    std::string_view{"GJB9765.4.5.f.29"},
    std::string_view{"GJB9765.4.5.f.30"}, std::string_view{"GJB9765.4.13.a"},
    std::string_view{"GJB9765.4.13.b"}, std::string_view{"GJB9765.4.13.c"},
    std::string_view{"GJB9765.4.14.d.1"}, std::string_view{"GJB9765.4.14.d.2"},
};

std::string lower(std::string value) {
    std::ranges::transform(value, value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string_view configuredVerilogTop(std::string_view name) {
    // Verilog escaped identifiers retain a leading '\\' in the native Yosys
    // key but the product lexer stores the identifier text without it.
    return name.starts_with('\\') ? name.substr(1) : name;
}

bool selectedTop(const parser::DesignUnitInfo& unit,
                 const AnalysisOptions& options) {
    if (!options.topModule) return unit.topLevel;
    if (unit.kind == parser::DesignUnitKind::VhdlEntity)
        return lower(unit.name) == lower(*options.topModule);
    return unit.name == configuredVerilogTop(*options.topModule);
}

bool nativeVerilogClockName(std::string_view name) {
    if (name.size() < 5) return false;
    const bool lowercase = name.starts_with("clk_");
    if (!lowercase && !name.starts_with("Clk_")) return false;
    const auto alnum = [lowercase](char c) {
        return (c >= '0' && c <= '9') ||
            (lowercase ? (c >= 'a' && c <= 'z') : (c >= 'A' && c <= 'Z'));
    };
    if (!alnum(name[4])) return false;
    return std::ranges::all_of(name.substr(5), [&](char c) {
        return alnum(c) || c == '_';
    });
}

std::string nativeVerilogFileStem(const std::filesystem::path& path) {
    // Native 5.2.11 first replaces every '\\' with '/', then takes bytes
    // after the last slash and before the last dot.  A dot preceding the last
    // slash does not delimit the filename; a leading filename dot yields an
    // empty stem.  This intentionally does not use host filesystem semantics.
    auto normalized = core::pathToUtf8(path);
    std::ranges::replace(normalized, '\\', '/');
    const auto slash = normalized.rfind('/');
    const auto begin = slash == std::string::npos ? 0 : slash + 1;
    const auto dot = normalized.rfind('.');
    const auto end = dot == std::string::npos || dot < begin ? normalized.size() : dot;
    return normalized.substr(begin, end - begin);
}

bool nativeVerilogResetName(std::string_view name) {
    const auto polarityMarker = [](std::string_view value, char negative, char positive) {
        const std::string n = std::string{"_"} + negative;
        const std::string p = std::string{"_"} + positive;
        const auto suffix = value.size() >= 2 ? value.size() - 2 : std::string_view::npos;
        return value.find(n) == suffix || value.find(p) == suffix ||
            value.find(n + "_") != std::string_view::npos ||
            value.find(p + "_") != std::string_view::npos;
    };
    if (name.starts_with("rst_") || name.starts_with("reset_"))
        return polarityMarker(name, 'n', 'p');
    if (name.starts_with("RST_") || name.starts_with("Reset_"))
        return polarityMarker(name, 'N', 'P');
    return false;
}

const StandardRuleEntry* inventoryEntry(std::string_view clauseId) {
    static const std::unordered_map<std::string_view, const StandardRuleEntry*> kByClause = [] {
        std::unordered_map<std::string_view, const StandardRuleEntry*> m;
        const auto inv = standardRuleInventory();
        m.reserve(inv.size() * 2);
        for (const auto& entry : inv) m.emplace(entry.clauseId, &entry);
        return m;
    }();
    const auto found = kByClause.find(clauseId);
    return found == kByClause.end() ? nullptr : found->second;
}

void emit(AnalysisResult& result, std::string_view clauseId,
          const core::SourceFile& source, std::size_t line, std::size_t column,
          std::string message, std::optional<std::string> signal) {
    const auto* entry = inventoryEntry(clauseId);
    const auto detail = findStandardRuleDetail(clauseId);
    if (!entry || !detail) return;
    result.violations.push_back({std::string(clauseId), entry->severity, std::move(message),
        std::string(detail->summary), "按照该 GJB 条款及标准中的遵循示例修改代码。",
        source.path(), line, column, std::nullopt, std::move(signal)});
}

void emitAtLocation(AnalysisResult& result, std::string_view clauseId,
                    const core::SourceLocation& location, std::string message) {
    const auto* entry = inventoryEntry(clauseId);
    const auto detail = findStandardRuleDetail(clauseId);
    if (!entry || !detail) return;
    result.violations.push_back({std::string(clauseId), entry->severity, std::move(message),
        std::string(detail->summary), "按照该 GJB 条款及标准中的遵循示例修改代码。",
        location.file, location.line, location.column, std::nullopt, std::nullopt});
}

bool applicable(const core::SourceFile& source, std::string_view standardId) {
    if (standardId == "GJB10157-2021") {
        return source.language() == core::HdlLanguage::Verilog ||
               source.language() == core::HdlLanguage::SystemVerilog;
    }
    return standardId == "GJB9765-2020" && source.language() == core::HdlLanguage::Vhdl;
}

std::vector<std::string> linesOf(const std::string& content) {
    std::vector<std::string> lines;
    std::istringstream stream(content);
    for (std::string line; std::getline(stream, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

std::vector<std::string> nativeVhdlTextChunks(const std::string& content,
                                              std::size_t maximumBytes = 254) {
    std::string translated;
    translated.reserve(content.size());
    for (std::size_t index = 0; index < content.size(); ++index) {
        if (content[index] == '\r' && index + 1 < content.size() &&
            content[index + 1] == '\n') {
            translated.push_back('\n');
            ++index;
        } else {
            translated.push_back(content[index]);
        }
    }
    std::vector<std::string> chunks;
    for (std::size_t offset = 0; offset < translated.size();) {
        const auto start = offset;
        std::size_t count = 0;
        while (offset < translated.size() && count < maximumBytes) {
            const auto value = translated[offset++];
            ++count;
            if (value == '\n') break;
        }
        chunks.emplace_back(translated.substr(start, count));
    }
    return chunks;
}

void checkVhdlPortDeclarationComments(AnalysisResult& result,
                                      const core::SourceFile& source,
                                      const std::vector<std::string>& lines) {
    if (!parser::checkSyntax(source).empty()) return;
    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        if (unit.kind != parser::DesignUnitKind::VhdlEntity) continue;
        for (const auto& port : unit.ports) {
            const auto line = port.location.line;
            if (line == 0 || line > lines.size()) continue;
            if (lines[line - 1].find("--") != std::string::npos) continue;
            emit(result, "GJB9765.4.13.b", source, line, port.location.column,
                 "端口 " + port.name + " 的定义行缺少注释");
        }
    }
}

void checkVhdlInternalDeclarationComments(AnalysisResult& result,
                                          const core::SourceFile& source,
                                          const std::vector<std::string>& lines) {
    if (!parser::checkSyntax(source).empty()) return;
    const auto tokensPtr = parser::tokenizeView(source);
    const auto& tokens = *tokensPtr;
    std::size_t portDepth = 0;
    bool enteringPort = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.kind == parser::HdlTokenKind::Identifier && lower(token.text) == "port" &&
            i + 1 < tokens.size() && tokens[i + 1].text == "(") enteringPort = true;
        if (token.text == "(") {
            if (enteringPort) {
                portDepth = 1;
                enteringPort = false;
            } else if (portDepth != 0) {
                ++portDepth;
            }
            continue;
        }
        if (token.text == ")" && portDepth != 0) {
            --portDepth;
            continue;
        }
        if (portDepth != 0 || token.kind != parser::HdlTokenKind::Identifier) continue;
        const auto kind = lower(token.text);
        if (kind != "signal" && kind != "variable") continue;

        std::vector<const parser::HdlToken*> names;
        std::size_t at = i + 1;
        for (; at < tokens.size() && tokens[at].text != ":"; ++at) {
            if (tokens[at].text == ";" || tokens[at].text == "(") break;
            if (tokens[at].kind == parser::HdlTokenKind::Identifier)
                names.push_back(&tokens[at]);
        }
        if (at == tokens.size() || tokens[at].text != ":") continue;
        for (const auto* name : names) {
            const auto line = name->line;
            if (line == 0 || line > lines.size() ||
                lines[line - 1].find("--") != std::string::npos) continue;
            emit(result, "GJB9765.4.13.c", source, line, name->column,
                 std::string(kind == "signal" ? "内部信号 " : "变量 ") +
                 name->text + " 的定义行缺少注释");
        }
    }
}

std::size_t tab4DisplayColumn(const std::string& line, std::size_t sourceColumn) {
    std::size_t display = 0;
    const auto prefix = std::min(sourceColumn > 0 ? sourceColumn - 1 : 0, line.size());
    for (std::size_t i = 0; i < prefix; ++i) {
        if (line[i] == '\t') display += 4 - display % 4;
        else ++display;
    }
    return display + 1;
}

std::size_t nativeExpandedIndent(std::string_view line) {
    std::size_t column = 0;
    for (const char c : line) {
        if (c == ' ') ++column;
        else if (c == '\t') column += 4;
        else break;
    }
    return column;
}

std::size_t nativePortDeclarationColumn(std::string_view line) {
    std::string expanded;
    expanded.reserve(line.size());
    for (const char c : line) {
        if (c == '\t') expanded += "    ";
        else expanded.push_back(c);
    }
    for (const auto keyword : {std::string_view{"input"}, std::string_view{"output"},
                               std::string_view{"inout"}}) {
        const auto found = expanded.find(keyword);
        if (found != std::string::npos) return found;
    }
    const auto indent = nativeExpandedIndent(line);
    return indent == 0 ? std::numeric_limits<std::uint32_t>::max() : indent - 1;
}

void checkVerilogDeclarationLeftAlignment(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens, const std::vector<std::string>& lines) {
    const auto declarationType = [](std::string_view word) {
        static constexpr std::array types{
            std::string_view{"wire"}, std::string_view{"reg"},
            std::string_view{"logic"}, std::string_view{"bit"},
            std::string_view{"byte"}, std::string_view{"shortint"},
            std::string_view{"int"}, std::string_view{"longint"},
            std::string_view{"integer"}, std::string_view{"time"},
            std::string_view{"realtime"}, std::string_view{"tri"},
            std::string_view{"tri0"}, std::string_view{"tri1"},
            std::string_view{"supply0"}, std::string_view{"supply1"},
            std::string_view{"wand"}, std::string_view{"wor"},
            std::string_view{"trireg"}, std::string_view{"uwire"}
        };
        return std::ranges::find(types, word) != types.end();
    };
    const auto qualifier = [&](std::string_view word) {
        return declarationType(word) || word == "signed" || word == "unsigned" ||
               word == "automatic" || word == "static" || word == "var" ||
               word == "const";
    };
    const auto sourceLine = [&](std::size_t line) -> std::string_view {
        return line > 0 && line <= lines.size() ? std::string_view{lines[line - 1]}
                                                : std::string_view{};
    };
    using Candidate = std::pair<std::size_t, std::string>;
    const auto reportGroup = [&](const std::vector<Candidate>& group, bool ports) {
        if (group.size() < 2) return;
        const auto column = [&](std::size_t line) {
            return ports ? nativePortDeclarationColumn(sourceLine(line))
                         : nativeExpandedIndent(sourceLine(line));
        };
        const auto expected = column(group.front().first);
        for (std::size_t index = 1; index < group.size(); ++index) {
            if (column(group[index].first) == expected) continue;
            emit(result, "GJB10157.5.1.3", source, group[index].first, 1,
                 group[index].second + "定义左端未对齐");
        }
    };

    for (std::size_t module = 0; module < tokens.size(); ++module) {
        if (tokens[module].text != "module") continue;
        std::size_t moduleEnd = module + 1;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule")
            ++moduleEnd;

        std::vector<Candidate> portLines;
        for (const auto* unitPtr : sourceUnits(result, source)) {
            const auto& unit = *unitPtr;
            if (unit.kind != parser::DesignUnitKind::VerilogModule ||
                unit.location.line < tokens[module].line ||
                (moduleEnd < tokens.size() && unit.location.line > tokens[moduleEnd].line)) continue;
            for (const auto& port : unit.ports)
                portLines.emplace_back(port.location.line, port.name);
            break;
        }
        std::ranges::stable_sort(portLines, {}, [](const auto& item) { return item.first; });
        portLines.erase(std::unique(portLines.begin(), portLines.end(),
            [](const auto& left, const auto& right) { return left.first == right.first; }),
            portLines.end());

        std::vector<Candidate> internalLines;
        for (std::size_t index = module + 1; index < moduleEnd; ++index) {
            if (!declarationType(lower(tokens[index].text))) continue;
            bool expectName = true;
            int squareDepth = 0;
            int roundDepth = 0;
            int braceDepth = 0;
            for (std::size_t cursor = index + 1; cursor < moduleEnd; ++cursor) {
                const auto& token = tokens[cursor];
                const auto word = lower(token.text);
                if (token.text == ";" && squareDepth == 0 && roundDepth == 0 && braceDepth == 0) {
                    index = cursor;
                    break;
                }
                if (token.text == "[") { ++squareDepth; continue; }
                if (token.text == "]") { if (squareDepth > 0) --squareDepth; continue; }
                if (token.text == "(") { ++roundDepth; continue; }
                if (token.text == ")") { if (roundDepth > 0) --roundDepth; continue; }
                if (token.text == "{") { ++braceDepth; continue; }
                if (token.text == "}") { if (braceDepth > 0) --braceDepth; continue; }
                if (squareDepth != 0 || roundDepth != 0 || braceDepth != 0) continue;
                if (token.text == ",") { expectName = true; continue; }
                if (!expectName || token.kind != parser::HdlTokenKind::Identifier || qualifier(word))
                    continue;
                expectName = false;
                const bool portLine = std::ranges::any_of(portLines, [&](const auto& item) {
                    return item.first == token.line;
                });
                if (!portLine) internalLines.emplace_back(token.line, token.text);
            }
        }
        std::ranges::stable_sort(internalLines, {}, [](const auto& item) { return item.first; });
        internalLines.erase(std::unique(internalLines.begin(), internalLines.end(),
            [](const auto& left, const auto& right) { return left.first == right.first; }),
            internalLines.end());
        reportGroup(portLines, true);
        reportGroup(internalLines, false);
        module = moduleEnd;
    }
}

bool nativeIndentCodeByte(unsigned char c, bool initial) {
    const auto alpha = initial ? static_cast<unsigned char>(c + 0x9f) < 0x1a
                               : static_cast<unsigned char>(c + 0x9e) < 0x18;
    const auto offset = static_cast<unsigned>(c) - 0x22u;
    const auto mask = initial ? 0x2fffffff9fffbfd1ULL : 0x2effffff1f7f3fd1ULL;
    return alpha || (offset < 0x3e && ((mask >> (offset & 0x3f)) & 1ULL) != 0) || c == '\n';
}

bool nativeVhdlLeadingSpaceViolation(std::string_view line) {
    for (std::size_t i = 0; i < line.size(); ++i) {
        const auto c = static_cast<unsigned char>(line[i]);
        if (c == '\t') return false;
        if (nativeIndentCodeByte(c, i == 0)) return i != 0;
    }
    return !line.empty();
}

bool nativeVhdlPreviousLineHasCode(std::string_view line) {
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '-' && i + 1 < line.size() && line[i + 1] == '-') break;
        if (line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n')
            return true;
    }
    return false;
}

// Product policy: commented RTL is not code. Preserve line numbers and
// live whitespace, but omit comment bytes from physical-source checks too.
std::string codeWithoutComments(const core::SourceFile& source) {
    const auto& text = source.content();
    const bool vhdl = source.language() == core::HdlLanguage::Vhdl;
#if defined(FPGA_HAS_RUST_KERNEL)
    const fpga::rust::ByteBufPtr raw(fpga_rust_strip_comments(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size(),
        vhdl ? std::uint8_t{1} : std::uint8_t{0}));
    if (!raw || !raw->data || raw->len == 0) return {};
    return std::string(reinterpret_cast<const char*>(raw->data), raw->len);
#else
    std::string result;
    bool block = false, line = false, quoted = false;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at], next = at + 1 < text.size() ? text[at + 1] : '\0';
        if (line) {
            if (c == '\n') { line = false; result += c; }
        } else if (block) {
            if (c == '*' && next == '/') { block = false; ++at; }
            else if (c == '\n') result += c;
        } else if (quoted) {
            result += c;
            if (!vhdl && c == '\\' && at + 1 < text.size()) result += text[++at];
            else if (c == '"') {
                if (vhdl && next == '"') result += text[++at];
                else quoted = false;
            }
        } else if ((!vhdl && c == '/' && next == '/') ||
                   (vhdl && c == '-' && next == '-')) { line = true; ++at; }
        else if (c == '/' && next == '*') { block = true; ++at; }
        else if (c == '"') { quoted = true; result += c; }
        else if (!vhdl && c == '\\') {
            result += c;
            while (at + 1 < text.size() &&
                   !std::isspace(static_cast<unsigned char>(text[at + 1]))) result += text[++at];
        } else result += c;
    }
    return result;
#endif
}

// The public lexer excludes comments and preserves source locations. Join its
// single-character symbols here, without changing the general HDL parser.
std::shared_ptr<const std::vector<parser::HdlToken>>
standardTokensView(const core::SourceFile& source) {
    const auto build = [&]() {
        const auto rawPtr = parser::tokenizeView(source);
        const auto& raw = *rawPtr;
        std::vector<parser::HdlToken> tokens;
        tokens.reserve(raw.size());
        const bool vhdl = source.language() == core::HdlLanguage::Vhdl;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            auto token = raw[i];
            if (token.text == "'" && i + 1 < raw.size() &&
                raw[i + 1].offset == token.offset + 1) {
                const bool qualifiedOpenParen = vhdl && raw[i + 1].text == "(" && i > 0 &&
                    raw[i - 1].kind == parser::HdlTokenKind::Identifier &&
                    raw[i - 1].offset + raw[i - 1].text.size() == token.offset;
                if (vhdl && !qualifiedOpenParen && i + 2 < raw.size() &&
                    raw[i + 1].text.size() == 1 &&
                    raw[i + 2].text == "'" && raw[i + 2].offset == token.offset + 2) {
                    token.text += raw[i + 1].text + "'";
                    token.kind = parser::HdlTokenKind::Number;
                    i += 2;
                } else if (!vhdl && (raw[i + 1].kind == parser::HdlTokenKind::Identifier ||
                                    raw[i + 1].kind == parser::HdlTokenKind::Number)) {
                    token.text += raw[++i].text;
                    token.kind = parser::HdlTokenKind::Number;
                }
            } else if (token.kind == parser::HdlTokenKind::Symbol && i + 1 < raw.size() &&
                       raw[i + 1].offset == token.offset + token.text.size()) {
                const auto pair = token.text + raw[i + 1].text;
                if (pair == "==" || pair == "!=" || pair == "<=" || pair == ">=" ||
                    pair == "/=" || pair == "?=" || pair == ":=" || pair == "&&" || pair == "||" ||
                    pair == "=>" || pair == "**" || (!vhdl && (pair == "<<" ||
                    pair == ">>" || pair == "::" || pair == "+:" || pair == "-:" ||
                    pair == "~&" || pair == "~|" || pair == "~^" || pair == "^~"))) {
                    token.text = pair;
                    ++i;
                    if (!vhdl && (pair == "==" || pair == "!=") && i + 1 < raw.size() &&
                        (raw[i + 1].text == "=" || raw[i + 1].text == "?") &&
                        raw[i + 1].offset == token.offset + 2) {
                        token.text += raw[i + 1].text;
                        ++i;
                    } else if (!vhdl && (pair == "<<" || pair == ">>") && i + 1 < raw.size() &&
                               raw[i + 1].text == pair.substr(0, 1) &&
                               raw[i + 1].offset == token.offset + 2) {
                        token.text += raw[i + 1].text;
                        ++i;
                    }
                }
            }
            tokens.push_back(std::move(token));
        }
        return std::make_shared<const std::vector<parser::HdlToken>>(std::move(tokens));
    };
    if (!activeStandardEvalCache) return build();
    const StandardEvalCacheState::TokenKey key{
        core::pathToGenericUtf8(source.path()), source.language(),
        source.content().size(), fnv1a64(source.content())};
    if (const auto* parent = activeStandardEvalCache->readOnlyParent) {
        const auto pFound = parent->standardTokenCache.find(key);
        if (pFound != parent->standardTokenCache.end() &&
            pFound->second.content == source.content()) {
            return pFound->second.tokens;
        }
    }
    const auto found = activeStandardEvalCache->standardTokenCache.find(key);
    if (found != activeStandardEvalCache->standardTokenCache.end() &&
        found->second.content == source.content()) {
        return found->second.tokens;
    }
    auto built = build();
    auto& slot = activeStandardEvalCache->standardTokenCache[key];
    slot.content = source.content();
    slot.tokens = built;
    return built;
}

std::vector<parser::HdlToken> standardTokens(const core::SourceFile& source) {
    return *standardTokensView(source);
}

bool explicitConditionalTriStateDrivers(const std::vector<parser::HdlToken>& tokens,
                                        std::string_view signal) {
    std::size_t assignments = 0;
    std::optional<std::string> commonControl;
    for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
        if (lower(tokens[i].text) != signal || tokens[i + 1].text != "<=") continue;
        ++assignments;
        std::size_t end = i + 2;
        while (end < tokens.size() && tokens[end].text != ";") ++end;
        if (end == tokens.size() || end < i + 8 || lower(tokens[end - 2].text) != "else" ||
            lower(tokens[end - 1].text) != "'z'") return false;

        std::size_t when = i + 2;
        while (when < end && lower(tokens[when].text) != "when") ++when;
        if (when != i + 3 || tokens[i + 2].kind != parser::HdlTokenKind::Identifier)
            return false; // Native helper requires a direct data identifier.

        const auto relationBegin = when + 1;
        const auto relationEnd = end - 2;
        std::size_t relationToken = relationEnd;
        for (auto token = relationBegin; token < relationEnd; ++token) {
            const auto& text = tokens[token].text;
            if (text != "=" && text != "/=" && text != "<" && text != "<=" &&
                text != ">" && text != ">=") continue;
            if (relationToken != relationEnd) return false;
            relationToken = token;
        }
        if (relationToken == relationBegin || relationToken + 1 >= relationEnd)
            return false;
        const auto simpleAtom = [&](std::size_t begin, std::size_t atomEnd) {
            if (begin + 1 == atomEnd)
                return tokens[begin].kind == parser::HdlTokenKind::Identifier ||
                       tokens[begin].kind == parser::HdlTokenKind::Number ||
                       tokens[begin].kind == parser::HdlTokenKind::String;
            return begin + 2 == atomEnd && tokens[begin].text == "'" &&
                   !tokens[begin + 1].text.empty() &&
                   tokens[begin + 1].text.back() == '\'';
        };
        if (!simpleAtom(relationBegin, relationToken) ||
            !simpleAtom(relationToken + 1, relationEnd)) return false;
        std::optional<std::string> control;
        if (relationBegin + 1 == relationToken &&
            tokens[relationBegin].kind == parser::HdlTokenKind::Identifier)
            control = lower(tokens[relationBegin].text);
        else if (relationToken + 2 == relationEnd &&
                 tokens[relationToken + 1].kind == parser::HdlTokenKind::Identifier)
            control = lower(tokens[relationToken + 1].text);
        if (!control) return false;
        if (!commonControl) commonControl = *control;
        else if (*commonControl != *control) return false;
        i = end;
    }
    return assignments > 1;
}

void checkVhdlMultipleDrivers(AnalysisResult& result, const core::SourceFile& source,
                              const std::vector<parser::HdlToken>& tokens,
                              const std::vector<Violation>& frozenGenericFacts) {
    // Component OUT/INOUT port map drivers and local <= drivers are unified inside
    // analyzeVhdl (semantic_analyzer.cpp) with full generate-condition intersection,
    // local-signal scoping, and bit-slice overlap tracking.
    std::set<std::pair<std::string, std::size_t>> reportedBySite;
    for (const auto& issue : frozenGenericFacts) {
        if (issue.ruleId != "RTL-MULTIPLE-DRIVERS" || issue.file != source.path() ||
            !issue.signal) continue;
        const auto name = lower(*issue.signal);
        if (explicitConditionalTriStateDrivers(tokens, name)) continue;
        if (reportedBySite.insert({name, issue.line}).second)
            emit(result, "GJB9765.4.6.f", source, issue.line, issue.column,
                 "同一模块中的信号存在多个独立驱动源：" + *issue.signal);
    }
}

struct VhdlComponentPort {
    std::string name;
    parser::PortDirection direction{parser::PortDirection::Unknown};
    bool hasDefault{false};
};

std::vector<std::size_t> vhdlArchitectureOrdinals(
    const std::vector<parser::HdlToken>& tokens) {
    std::vector<std::size_t> ordinals(tokens.size());
    std::size_t current = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (lower(tokens[i].text) == "architecture" &&
            (i == 0 || lower(tokens[i - 1].text) != "end")) ++current;
        ordinals[i] = current;
    }
    return ordinals;
}

std::map<std::pair<std::size_t, std::string>, std::vector<VhdlComponentPort>>
localVhdlComponentPorts(const std::vector<parser::HdlToken>& tokens,
                        const std::vector<std::size_t>& architectureAt) {
    std::map<std::pair<std::size_t, std::string>, std::vector<VhdlComponentPort>> components;
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (lower(tokens[i].text) != "component" ||
            (i > 0 && lower(tokens[i - 1].text) == "end") ||
            tokens[i + 1].kind != parser::HdlTokenKind::Identifier) continue;
        const auto component = lower(tokens[i + 1].text);
        std::size_t end = i + 2;
        while (end + 1 < tokens.size() &&
               !(lower(tokens[end].text) == "end" &&
                 lower(tokens[end + 1].text) == "component")) ++end;
        if (end + 1 >= tokens.size()) continue;
        const auto key = std::pair{architectureAt[i], component};
        for (std::size_t port = i + 2; port + 1 < end; ++port) {
            if (lower(tokens[port].text) != "port" || tokens[port + 1].text != "(") continue;
            const auto appendSegment = [&](std::size_t first, std::size_t last) {
                std::size_t colon = first;
                while (colon < last && tokens[colon].text != ":") ++colon;
                if (colon == last) return;
                parser::PortDirection direction = parser::PortDirection::Unknown;
                bool hasDefault = false;
                for (std::size_t k = colon + 1; k < last; ++k) {
                    const auto word = lower(tokens[k].text);
                    if (word == "in") direction = parser::PortDirection::Input;
                    else if (word == "out" || word == "buffer")
                        direction = parser::PortDirection::Output;
                    else if (word == "inout") direction = parser::PortDirection::Inout;
                    else if (tokens[k].text == ":=") hasDefault = true;
                }
                for (std::size_t k = first; k < colon; ++k) {
                    if (tokens[k].kind == parser::HdlTokenKind::Identifier)
                        components[key].push_back({tokens[k].text, direction, hasDefault});
                }
            };
            std::size_t first = port + 2;
            int depth = 0;
            for (std::size_t k = first; k < end; ++k) {
                if (tokens[k].text == "(" || tokens[k].text == "[") ++depth;
                else if (tokens[k].text == ")" || tokens[k].text == "]") {
                    if (depth == 0) {
                        appendSegment(first, k);
                        break;
                    }
                    --depth;
                }
                if (depth == 0 && tokens[k].text == ";") {
                    appendSegment(first, k);
                    first = k + 1;
                }
            }
            break;
        }
        i = end + 1;
    }
    return components;
}

void checkVhdlComponentPortConnections(AnalysisResult& result, const core::SourceFile& source,
                                       const std::vector<parser::HdlToken>& tokens) {
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    const auto components = localVhdlComponentPorts(tokens, architectureAt);
    const auto explicitOpen = [&](std::size_t line, std::size_t column, bool named) {
        const auto found = std::ranges::find_if(tokens, [&](const auto& token) {
            return token.line == line && token.column == column;
        });
        if (found == tokens.end()) return false;
        const auto index = static_cast<std::size_t>(found - tokens.begin());
        return named ? index + 2 < tokens.size() && tokens[index + 1].text == "=>" &&
                           lower(tokens[index + 2].text) == "open"
                     : lower(tokens[index].text) == "open";
    };
    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        for (const auto& instance : unit.instances) {
            const auto targetToken = std::ranges::find_if(tokens, [&](const auto& token) {
                return token.line == instance.location.line &&
                       token.column == instance.location.column;
            });
            if (targetToken == tokens.end()) continue;
            const auto tokenIndex = static_cast<std::size_t>(targetToken - tokens.begin());
            if (!instance.hasPortConnectionList) continue;
            std::vector<VhdlComponentPort> ports;
            if (instance.resolved && !instance.external) {
                const auto target = std::ranges::find_if(result.structure, [&](const auto& candidate) {
                    return candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                           lower(candidate.name) == lower(instance.target);
                });
                if (target != result.structure.end()) {
                    for (const auto& port : target->ports)
                        ports.push_back({port.name, port.direction, port.hasDefault});
                }
            } else {
                const auto found = components.find(
                    {architectureAt[tokenIndex], lower(instance.target)});
                if (found != components.end()) ports = found->second;
            }
            for (std::size_t index = 0; index < ports.size(); ++index) {
                const auto& port = ports[index];
                if (port.direction != parser::PortDirection::Input &&
                    port.direction != parser::PortDirection::Output) continue;
                bool connected = false;
                bool present = false;
                bool open = false;
                std::size_t line = instance.location.line;
                std::size_t column = instance.location.column;
                if (index < instance.positionalConnections.size()) {
                    const auto& positional = instance.positionalConnections[index];
                    present = true;
                    connected = positional.actualConnected;
                    line = positional.location.line;
                    column = positional.location.column;
                    open = explicitOpen(line, column, false);
                }
                for (const auto& named : instance.namedConnections) {
                    if (lower(named.formal) != lower(port.name)) continue;
                    present = true;
                    connected = named.actualConnected;
                    line = named.location.line;
                    column = named.location.column;
                    open = explicitOpen(line, column, true);
                }
                if (port.direction == parser::PortDirection::Input &&
                    !connected && !port.hasDefault)
                    emit(result, "GJB9765.4.1.b", source, line, column,
                         "实例的必需输入端口未连接：" + instance.name + "." + port.name);
                if (port.direction == parser::PortDirection::Output &&
                    (!present || (!connected && !open)))
                    emit(result, "GJB9765.4.1.c", source, line, column,
                         "未使用的输出端口应显式映射为 open：" + instance.name + "." + port.name);
            }
        }
    }
}

void checkVhdlResetPortsNotOpen(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens) {
    const auto resetFormal = [](std::string name) {
        name = lower(std::move(name));
        return name.starts_with("rst") || name.starts_with("reset");
    };
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    const auto components = localVhdlComponentPorts(tokens, architectureAt);
    const auto explicitOpen = [&](std::size_t line, std::size_t column, bool named) {
        const auto found = std::ranges::find_if(tokens, [&](const auto& token) {
            return token.line == line && token.column == column;
        });
        if (found == tokens.end()) return false;
        const auto index = static_cast<std::size_t>(found - tokens.begin());
        return named ? index + 2 < tokens.size() && tokens[index + 1].text == "=>" &&
                           lower(tokens[index + 2].text) == "open"
                     : lower(tokens[index].text) == "open";
    };

    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        for (const auto& instance : unit.instances) {
            if (!instance.hasPortConnectionList) continue;
            const auto targetToken = std::ranges::find_if(tokens, [&](const auto& token) {
                return token.line == instance.location.line &&
                    token.column == instance.location.column;
            });
            if (targetToken == tokens.end()) continue;
            const auto tokenIndex = static_cast<std::size_t>(targetToken - tokens.begin());

            std::vector<VhdlComponentPort> ports;
            if (instance.resolved && !instance.external) {
                const auto target = std::ranges::find_if(result.structure, [&](const auto& candidate) {
                    return candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                        lower(candidate.name) == lower(instance.target);
                });
                if (target != result.structure.end()) {
                    for (const auto& port : target->ports)
                        ports.push_back({port.name, port.direction, port.hasDefault});
                }
            } else if (const auto found = components.find(
                           {architectureAt[tokenIndex], lower(instance.target)});
                       found != components.end()) {
                ports = found->second;
            }
            for (std::size_t index = 0; index < ports.size(); ++index) {
                const auto& port = ports[index];
                if (port.direction != parser::PortDirection::Input ||
                    !resetFormal(port.name)) continue;

                bool open = false;
                std::size_t line = instance.location.line;
                std::size_t column = instance.location.column;
                if (index < instance.positionalConnections.size()) {
                    const auto& positional = instance.positionalConnections[index];
                    line = positional.location.line;
                    column = positional.location.column;
                    open = explicitOpen(line, column, false);
                }
                for (const auto& named : instance.namedConnections) {
                    if (lower(named.formal) != lower(port.name)) continue;
                    line = named.location.line;
                    column = named.location.column;
                    open = explicitOpen(line, column, true);
                }
                if (open)
                    emit(result, "GJB9765.4.10.d", source, line, column,
                         "寄存器复位端口未被驱动，处于悬空：" +
                             instance.name + "." + port.name);
            }
        }
    }
}

void checkVhdlSingleResetDomain(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens) {
    const auto clockFormal = [](std::string name) {
        name = lower(std::move(name));
        return name.starts_with("clk") || name.starts_with("clock");
    };
    const auto resetFormal = [](std::string name) {
        name = lower(std::move(name));
        return name.starts_with("arst") || name.starts_with("rst") ||
            name.starts_with("reset") || name.starts_with("srst");
    };
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    const auto components = localVhdlComponentPorts(tokens, architectureAt);

    struct DirectActual {
        std::string normalized;
        std::string spelling;
        std::size_t line{};
        std::size_t column{};
    };
    const auto tokenAt = [&](std::size_t line, std::size_t column) {
        return std::ranges::find_if(tokens, [&](const auto& token) {
            return token.line == line && token.column == column;
        });
    };
    const auto namedActual = [&](const parser::NamedPortConnectionInfo& connection)
        -> std::optional<DirectActual> {
        const auto formal = tokenAt(connection.location.line, connection.location.column);
        if (formal == tokens.end()) return std::nullopt;
        const auto index = static_cast<std::size_t>(formal - tokens.begin());
        if (!connection.actualConnected || index + 3 >= tokens.size() ||
            tokens[index + 1].text != "=>" ||
            tokens[index + 2].kind != parser::HdlTokenKind::Identifier ||
            (tokens[index + 3].text != "," && tokens[index + 3].text != ")"))
            return std::nullopt;
        return DirectActual{lower(tokens[index + 2].text), tokens[index + 2].text,
                            tokens[index + 2].line, tokens[index + 2].column};
    };
    const auto positionalActual = [&](const parser::PositionalPortConnectionInfo& connection)
        -> std::optional<DirectActual> {
        const auto actual = tokenAt(connection.location.line, connection.location.column);
        if (actual == tokens.end()) return std::nullopt;
        const auto index = static_cast<std::size_t>(actual - tokens.begin());
        if (!connection.actualConnected ||
            actual->kind != parser::HdlTokenKind::Identifier ||
            index + 1 >= tokens.size() ||
            (tokens[index + 1].text != "," && tokens[index + 1].text != ")"))
            return std::nullopt;
        return DirectActual{lower(actual->text), actual->text,
                            actual->line, actual->column};
    };

    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        for (const auto& instance : unit.instances) {
            if (!instance.hasPortConnectionList) continue;
            const auto target = tokenAt(instance.location.line, instance.location.column);
            if (target == tokens.end()) continue;
            const auto targetIndex = static_cast<std::size_t>(target - tokens.begin());

            std::vector<VhdlComponentPort> ports;
            if (instance.resolved && !instance.external) {
                const auto entity = std::ranges::find_if(result.structure, [&](const auto& candidate) {
                    return candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                        lower(candidate.name) == lower(instance.target);
                });
                if (entity != result.structure.end()) {
                    for (const auto& port : entity->ports)
                        ports.push_back({port.name, port.direction, port.hasDefault});
                }
            } else if (const auto found = components.find(
                           {architectureAt[targetIndex], lower(instance.target)});
                       found != components.end()) {
                ports = found->second;
            }
            if (ports.empty()) continue;

            std::vector<std::size_t> clocks;
            std::vector<std::size_t> resets;
            for (std::size_t index = 0; index < ports.size(); ++index) {
                if (ports[index].direction != parser::PortDirection::Input) continue;
                if (clockFormal(ports[index].name)) clocks.push_back(index);
                else if (resetFormal(ports[index].name)) resets.push_back(index);
            }
            if (clocks.size() != 1 || resets.size() < 2) continue;

            const auto actualFor = [&](std::size_t port)
                -> std::optional<DirectActual> {
                for (const auto& named : instance.namedConnections)
                    if (lower(named.formal) == lower(ports[port].name))
                        return namedActual(named);
                if (port < instance.positionalConnections.size())
                    return positionalActual(instance.positionalConnections[port]);
                return std::nullopt;
            };
            // A direct clock binding is required before applying the recovered
            // one-clock-domain predicate to this source-level instance.
            if (!actualFor(clocks.front())) continue;

            std::optional<DirectActual> baseline;
            for (const auto reset : resets) {
                const auto actual = actualFor(reset);
                if (!actual) continue;
                if (!baseline) {
                    baseline = actual;
                    continue;
                }
                if (actual->normalized == baseline->normalized) continue;
                emit(result, "GJB9765.4.10.f", source, actual->line, actual->column,
                     "同一时钟域实例使用了不同复位域：" + instance.name + "（" +
                         baseline->spelling + " / " + actual->spelling + "）");
            }
        }
    }
}

void checkVhdlCrossHierarchySignalNames(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    const auto components = localVhdlComponentPorts(tokens, architectureAt);
    const auto matchingEntityPorts = [&](std::string_view target)
        -> std::optional<std::vector<std::string>> {
        const auto normalizedTarget = lower(std::string{target});
        std::vector<const parser::DesignUnitInfo*> matches;
        for (const auto& candidate : result.structure)
            if (candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                lower(candidate.name) == normalizedTarget)
                matches.push_back(&candidate);
        if (matches.size() != 1) return std::nullopt;
        std::vector<std::string> names;
        for (const auto& port : matches.front()->ports) names.push_back(lower(port.name));
        return names;
    };
    const auto matchingParen = [&](std::size_t open) {
        std::size_t depth = 0;
        for (auto index = open; index < tokens.size(); ++index) {
            if (tokens[index].text == "(") ++depth;
            else if (tokens[index].text == ")" && depth && --depth == 0) return index;
        }
        return tokens.size();
    };
    const auto reportMismatch = [&](std::string_view formal, std::size_t actual) {
        if (formal == lower(tokens[actual].text)) return;
        emit(result, "GJB9765.4.5.g", source,
             tokens[actual].line, tokens[actual].column,
             "跨层级信号命名不一致：" + std::string(formal) + " => " +
                 tokens[actual].text);
    };

    for (std::size_t label = 0; label + 4 < tokens.size(); ++label) {
        if (tokens[label].kind != parser::HdlTokenKind::Identifier ||
            tokens[label + 1].text != ":") continue;
        auto target = label + 2;
        const bool directEntity = lower(tokens[target].text) == "entity";
        if (directEntity) ++target;
        if (target >= tokens.size() ||
            tokens[target].kind != parser::HdlTokenKind::Identifier) continue;
        if (target + 2 < tokens.size() && tokens[target + 1].text == "." &&
            tokens[target + 2].kind == parser::HdlTokenKind::Identifier)
            target += 2;
        const auto targetName = lower(tokens[target].text);

        std::size_t portMap = tokens.size();
        for (auto cursor = target + 1; cursor + 2 < tokens.size(); ++cursor) {
            if (tokens[cursor].text == ";") break;
            if (lower(tokens[cursor].text) == "port" &&
                lower(tokens[cursor + 1].text) == "map" &&
                tokens[cursor + 2].text == "(") {
                portMap = cursor + 2;
                break;
            }
        }
        if (portMap == tokens.size()) continue;
        const auto close = matchingParen(portMap);
        if (close == tokens.size()) continue;

        std::vector<std::string> formalNames;
        if (directEntity) {
            const auto entity = matchingEntityPorts(targetName);
            if (!entity) continue;
            formalNames = *entity;
        } else if (const auto component = components.find(
                       {architectureAt[label], targetName});
                   component != components.end()) {
            for (const auto& port : component->second)
                formalNames.push_back(lower(port.name));
        } else {
            // The proprietary component binder is not yet recovered. A bare
            // component without a local declaration therefore remains review.
            continue;
        }
        if (formalNames.empty()) continue;

        struct AssociationSegment {
            std::size_t begin{};
            std::size_t end{};
            std::optional<std::size_t> arrow;
        };
        std::vector<AssociationSegment> associations;
        auto segment = portMap + 1;
        std::size_t depth = 0;
        for (auto cursor = segment; cursor <= close; ++cursor) {
            if (cursor < close && (tokens[cursor].text == "(" ||
                                   tokens[cursor].text == "[")) ++depth;
            else if (cursor < close && (tokens[cursor].text == ")" ||
                                        tokens[cursor].text == "]") && depth) --depth;
            if (cursor != close && !(depth == 0 && tokens[cursor].text == ","))
                continue;
            std::optional<std::size_t> arrow;
            std::size_t nested = 0;
            for (auto item = segment; item < cursor; ++item) {
                if (tokens[item].text == "(" || tokens[item].text == "[") ++nested;
                else if ((tokens[item].text == ")" || tokens[item].text == "]") && nested)
                    --nested;
                else if (nested == 0 && tokens[item].text == "=>") {
                    arrow = item;
                    break;
                }
            }
            if (segment < cursor) associations.push_back({segment, cursor, arrow});
            segment = cursor + 1;
        }
        const bool anyNamed = std::ranges::any_of(
            associations, [](const auto& association) { return association.arrow.has_value(); });
        for (std::size_t ordinal = 0; ordinal < associations.size(); ++ordinal) {
            const auto& association = associations[ordinal];
            std::string formal;
            std::size_t actual = association.begin;
            if (association.arrow) {
                if (*association.arrow != association.begin + 1 ||
                    tokens[association.begin].kind != parser::HdlTokenKind::Identifier)
                    continue;
                formal = lower(tokens[association.begin].text);
                if (std::ranges::find(formalNames, formal) == formalNames.end()) continue;
                actual = *association.arrow + 1;
            } else {
                if (anyNamed || ordinal >= formalNames.size()) continue;
                formal = formalNames[ordinal];
            }
            if (actual + 1 != association.end ||
                tokens[actual].kind != parser::HdlTokenKind::Identifier ||
                lower(tokens[actual].text) == "open") continue;
            reportMismatch(formal, actual);
        }
        label = close;
    }
}

void checkVhdlHierarchyUndrivenReads(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,
    const parser::VhdlProjectTypeContext* projectTypeCtx = nullptr) {
    const auto architectureAt = vhdlArchitectureOrdinals(tokens);
    const auto components = localVhdlComponentPorts(tokens, architectureAt);

    parser::VhdlProjectTypeContext localTypeCtx;
    if (projectTypeCtx) localTypeCtx = *projectTypeCtx;
    parser::vhdl_cov_detail::collectRecordsAndConstantsFromTokens(tokens, localTypeCtx, false);

    std::vector<std::size_t> activeArchitecture(tokens.size());
    std::map<std::size_t, std::size_t> archBodyBegin;
    std::map<std::size_t, std::size_t> archEndTok;
    for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "architecture" ||
            tokens[index + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[index + 2].text) != "of") continue;
        const auto architectureName = lower(tokens[index + 1].text);
        auto end = index + 4;
        for (; end + 1 < tokens.size(); ++end) {
            if (lower(tokens[end].text) != "end") continue;
            const auto suffix = lower(tokens[end + 1].text);
            if (suffix == "architecture" || suffix == architectureName) break;
        }
        const auto finish = end + 1 < tokens.size() ? end + 2 : tokens.size();
        const auto archId = architectureAt[index];
        for (auto token = index; token < finish; ++token)
            activeArchitecture[token] = archId;
        // Locate architecture `begin` (skipping subprogram declarations if any)
        std::size_t bodyPos = index + 4;
        while (bodyPos < finish && lower(tokens[bodyPos].text) != "begin") ++bodyPos;
        archBodyBegin[archId] = bodyPos;
        archEndTok[archId] = finish;
        index = finish == 0 ? index : finish - 1;
    }

    using SignalKey = std::pair<std::size_t, std::string>;
    std::map<SignalKey, core::SourceLocation> candidates;
    std::map<SignalKey, parser::VhdlSignalDeclInfo> candidateDecls;
    for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
        const auto architecture = activeArchitecture[index];
        if (architecture == 0 || lower(tokens[index].text) != "signal") continue;
        auto colon = index + 1;
        while (colon < tokens.size() && activeArchitecture[colon] == architecture &&
               tokens[colon].text != ":" && tokens[colon].text != ";") ++colon;
        if (colon >= tokens.size() || tokens[colon].text != ":") continue;
        auto semi = colon + 1;
        while (semi < tokens.size() && activeArchitecture[semi] == architecture &&
               tokens[semi].text != ";") ++semi;
        const auto declInfo = parser::vhdl_cov_detail::resolveSignalDeclInfo(
            tokens, colon + 1, semi, localTypeCtx);
        for (auto name = index + 1; name < colon; ++name) {
            if (tokens[name].kind != parser::HdlTokenKind::Identifier) continue;
            const SignalKey key{architecture, lower(tokens[name].text)};
            candidates.try_emplace(
                key,
                core::SourceLocation{source.path(), tokens[name].line,
                                     tokens[name].column, tokens[name].offset});
            candidateDecls.try_emplace(key, declInfo);
        }
        index = colon;
    }

    std::map<SignalKey, parser::VhdlDriverCoverage> driverCov;
    std::set<std::size_t> assignTargetOffsets;
    for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
        const auto architecture = activeArchitecture[index];
        if (architecture == 0 ||
            tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
        if (index > 0 && tokens[index - 1].text == ".") continue;
        const SignalKey key{architecture, lower(tokens[index].text)};
        if (!candidates.contains(key)) continue;
        std::size_t afterSuffix = index + 1;
        const auto drvSpec = parser::vhdl_cov_detail::parseVhdlAccessSpec(
            tokens, index + 1, tokens.size(), localTypeCtx.intConstants, &afterSuffix);
        if (afterSuffix < tokens.size() && activeArchitecture[afterSuffix] == architecture &&
            tokens[afterSuffix].text == "<=") {
            // Guard against relational `<=` inside conditions
            bool isCondition = false;
            for (std::size_t back = index; back > 0;) {
                const auto prev = lower(tokens[--back].text);
                if (prev == ";" || prev == "begin" || prev == "then" || prev == "else" ||
                    prev == "loop" || prev == "=>" || prev == "generate") break;
                if (prev == "if" || prev == "elsif" || prev == "while" || prev == "when" ||
                    prev == "until" || prev == "assert" || prev == "(" || prev == "<=" || prev == ":=") {
                    isCondition = true;
                    break;
                }
            }
            if (!isCondition) {
                driverCov[key].addAccess(drvSpec);
                assignTargetOffsets.insert(tokens[index].offset);
            }
        }
    }

    const auto matchingEntityPorts = [&](std::string_view target)
        -> std::optional<std::vector<VhdlComponentPort>> {
        const auto normalized = lower(std::string{target});
        std::vector<const parser::DesignUnitInfo*> matches;
        for (const auto& unit : result.structure) {
            if (unit.kind == parser::DesignUnitKind::VhdlEntity &&
                lower(unit.name) == normalized) matches.push_back(&unit);
        }
        if (matches.size() != 1) return std::nullopt;
        std::vector<VhdlComponentPort> ports;
        for (const auto& port : matches.front()->ports)
            ports.push_back({port.name, port.direction, port.hasDefault});
        return ports;
    };
    const auto matchingParen = [&](std::size_t open) {
        std::size_t depth = 0;
        for (auto index = open; index < tokens.size(); ++index) {
            if (tokens[index].text == "(") ++depth;
            else if (tokens[index].text == ")" && depth && --depth == 0) return index;
        }
        return tokens.size();
    };

    struct HierarchyRead {
        std::string spelling;
        std::size_t line{};
        std::size_t column{};
        parser::VhdlAccessSpec spec;
    };
    std::map<SignalKey, std::vector<HierarchyRead>> reads;
    std::set<SignalKey> resolvedPortMapSignals;
    std::set<SignalKey> unresolvedPortMapSignals;
    std::set<std::size_t> portMapActualOffsets;
    for (std::size_t label = 0; label + 4 < tokens.size(); ++label) {
        const auto architecture = activeArchitecture[label];
        if (architecture == 0 ||
            tokens[label].kind != parser::HdlTokenKind::Identifier ||
            tokens[label + 1].text != ":") continue;
        auto target = label + 2;
        const bool directEntity = lower(tokens[target].text) == "entity";
        if (directEntity) ++target;
        if (target >= tokens.size() ||
            tokens[target].kind != parser::HdlTokenKind::Identifier) continue;
        if (target + 2 < tokens.size() && tokens[target + 1].text == "." &&
            tokens[target + 2].kind == parser::HdlTokenKind::Identifier)
            target += 2;
        const auto targetName = lower(tokens[target].text);

        std::size_t portMap = tokens.size();
        for (auto cursor = target + 1; cursor + 2 < tokens.size(); ++cursor) {
            if (tokens[cursor].text == ";") break;
            if (lower(tokens[cursor].text) == "port" &&
                lower(tokens[cursor + 1].text) == "map" &&
                tokens[cursor + 2].text == "(") {
                portMap = cursor + 2;
                break;
            }
        }
        if (portMap == tokens.size()) continue;
        const auto close = matchingParen(portMap);
        if (close == tokens.size()) continue;

        std::vector<VhdlComponentPort> ports;
        bool unitResolved = false;
        if (directEntity) {
            if (const auto entity = matchingEntityPorts(targetName)) {
                ports = *entity;
                unitResolved = true;
            }
        } else if (const auto component = components.find(
                       {architectureAt[label], targetName});
                   component != components.end()) {
            ports = component->second;
            unitResolved = true;
        }
        if (!unitResolved || ports.empty()) {
            // Mark any candidate actual in an unresolved component port map as opaque
            for (std::size_t t = portMap + 1; t < close; ++t) {
                if (tokens[t].kind != parser::HdlTokenKind::Identifier) continue;
                if (t + 1 < close && tokens[t + 1].text == "=>") continue;
                const SignalKey key{architecture, lower(tokens[t].text)};
                if (candidates.contains(key)) unresolvedPortMapSignals.insert(key);
            }
            label = close;
            continue;
        }

        struct Association {
            std::size_t begin{};
            std::size_t end{};
            std::optional<std::size_t> arrow;
        };
        std::vector<Association> associations;
        auto segment = portMap + 1;
        std::size_t depth = 0;
        for (auto cursor = segment; cursor <= close; ++cursor) {
            if (cursor < close && (tokens[cursor].text == "(" ||
                                   tokens[cursor].text == "[")) ++depth;
            else if (cursor < close && (tokens[cursor].text == ")" ||
                                        tokens[cursor].text == "]") && depth) --depth;
            if (cursor != close && !(depth == 0 && tokens[cursor].text == ","))
                continue;
            std::optional<std::size_t> arrow;
            std::size_t nested = 0;
            for (auto item = segment; item < cursor; ++item) {
                if (tokens[item].text == "(" || tokens[item].text == "[") ++nested;
                else if ((tokens[item].text == ")" || tokens[item].text == "]") && nested)
                    --nested;
                else if (nested == 0 && tokens[item].text == "=>") {
                    arrow = item;
                    break;
                }
            }
            if (segment < cursor) associations.push_back({segment, cursor, arrow});
            segment = cursor + 1;
        }

        bool namedSeen = false;
        for (std::size_t ordinal = 0; ordinal < associations.size(); ++ordinal) {
            const auto& association = associations[ordinal];
            std::optional<std::size_t> formalIndex;
            std::size_t actual = association.begin;
            if (association.arrow) {
                namedSeen = true;
                if (tokens[association.begin].kind != parser::HdlTokenKind::Identifier)
                    continue;
                // Allow sliced/indexed formal port names like `p_o(0) => sig`
                const auto formal = lower(tokens[association.begin].text);
                const auto found = std::ranges::find_if(ports, [&](const auto& port) {
                    return lower(port.name) == formal;
                });
                if (found == ports.end()) continue;
                formalIndex = static_cast<std::size_t>(found - ports.begin());
                actual = *association.arrow + 1;
            } else {
                if (namedSeen || ordinal >= ports.size()) continue;
                formalIndex = ordinal;
            }
            if (!formalIndex || actual >= association.end ||
                tokens[actual].kind != parser::HdlTokenKind::Identifier ||
                lower(tokens[actual].text) == "open") continue;
            const auto direction = ports[*formalIndex].direction;
            const SignalKey key{architecture, lower(tokens[actual].text)};
            if (!candidates.contains(key)) continue;
            std::size_t actualEnd = actual + 1;
            const auto accessSpec = parser::vhdl_cov_detail::parseVhdlAccessSpec(
                tokens, actual + 1, association.end, localTypeCtx.intConstants, &actualEnd);
            if (actualEnd != association.end) continue; // skip complex expression actuals like `a and b`
            portMapActualOffsets.insert(tokens[actual].offset);
            resolvedPortMapSignals.insert(key);
            if (direction == parser::PortDirection::Output ||
                direction == parser::PortDirection::Inout) {
                driverCov[key].addAccess(accessSpec);
            } else if (direction == parser::PortDirection::Input) {
                reads[key].push_back(HierarchyRead{tokens[actual].text,
                                                   tokens[actual].line,
                                                   tokens[actual].column,
                                                   accessSpec});
            }
        }
        label = close;
    }

    // Also inspect local reads of signals that participate ONLY in resolved port maps
    // (because semantic_analyzer.cpp skips any signal connected to a port map).
    for (const auto& [archId, bodyPos] : archBodyBegin) {
        const auto endPos = archEndTok[archId];
        for (std::size_t t = bodyPos; t < endPos; ++t) {
            if (tokens[t].kind != parser::HdlTokenKind::Identifier) continue;
            if (t > bodyPos && tokens[t - 1].text == ".") continue;
            if (assignTargetOffsets.contains(tokens[t].offset) ||
                portMapActualOffsets.contains(tokens[t].offset)) continue;
            if (t + 2 < endPos && tokens[t + 1].text == "'" &&
                parser::vhdl_cov_detail::isStaticAttrName(lower(tokens[t + 2].text))) continue;
            const SignalKey key{archId, lower(tokens[t].text)};
            if (!resolvedPortMapSignals.contains(key) || unresolvedPortMapSignals.contains(key)) continue;
            const auto readSpec = parser::vhdl_cov_detail::parseVhdlAccessSpec(
                tokens, t + 1, endPos, localTypeCtx.intConstants);
            reads[key].push_back(HierarchyRead{tokens[t].text, tokens[t].line, tokens[t].column, readSpec});
        }
    }

    for (const auto& [key, readList] : reads) {
        if (unresolvedPortMapSignals.contains(key)) continue;
        const auto& cov = driverCov[key];
        const auto dIt = candidateDecls.find(key);
        const parser::VhdlSignalDeclInfo emptyDecl;
        const auto& decl = (dIt != candidateDecls.end()) ? dIt->second : emptyDecl;
        for (const auto& read : readList) {
            if (cov.coversAccess(read.spec, decl)) continue;
            emit(result, "GJB9765.4.6.a", source, read.line, read.column,
                 cov.empty()
                     ? ("内部信号在没有赋值或层次驱动时被实例输入端口读取：" + read.spelling)
                     : ("内部信号仅部分位/字段有驱动，读取位置存在未驱动部分：" + read.spelling),
                 read.spelling);
            break;
        }
    }
}

bool verilogUnknown(const parser::HdlToken& token, bool xOnly) {
    if (token.kind != parser::HdlTokenKind::Number) return false;
    const auto text = lower(token.text);
    const auto quote = text.find('\'');
    if (quote == std::string::npos) return false;
    auto digits = quote + 1;
    if (digits < text.size() && text[digits] == 's') ++digits;
    if (digits < text.size() && std::string_view("bodh").find(text[digits]) != std::string_view::npos)
        ++digits;
    return text.find('x', digits) != std::string::npos ||
        (!xOnly && (text.find('z', digits) != std::string::npos ||
                    text.find('?', digits) != std::string::npos));
}

bool vhdlMetaValue(const parser::HdlToken& token) {
    if (token.kind != parser::HdlTokenKind::Number && token.kind != parser::HdlTokenKind::String)
        return false;
    const auto text = lower(token.text);
    if (text.size() < 3 || (text.front() != '\'' && text.front() != '"')) return false;
    bool meta = false;
    for (std::size_t i = 1; i + 1 < text.size(); ++i) {
        if (std::string_view("01xzuhwl-_").find(text[i]) == std::string_view::npos) return false;
        meta |= std::string_view("xzuhwl-").find(text[i]) != std::string_view::npos;
    }
    return meta;
}

bool vhdlForbiddenComparisonValue(const parser::HdlToken& token) {
    if (token.kind != parser::HdlTokenKind::Number &&
        token.kind != parser::HdlTokenKind::String) return false;
    const auto& text = token.text;
    if (text.size() < 3 || (text.front() != '\'' && text.front() != '"')) return false;
    return text.find_first_of("XZUHL-W") != std::string::npos;
}

std::size_t closeParen(const std::vector<parser::HdlToken>& tokens, std::size_t open) {
    std::size_t depth = 0;
    for (auto i = open; i < tokens.size(); ++i) {
        if (tokens[i].text == "(") ++depth;
        else if (tokens[i].text == ")" && depth > 0 && --depth == 0) return i;
    }
    return tokens.size();
}

// Bound one default branch by its HDL statement, not by physical lines. This
// handles begin/end, nested case and if/else without borrowing the next item.
std::size_t statementEnd(const std::vector<parser::HdlToken>& tokens, std::size_t start) {
    if (start >= tokens.size()) return start;
    const auto& word = tokens[start].text;
    if (word == "begin") {
        int depth = 1;
        for (auto i = start + 1; i < tokens.size(); ++i) {
            if (tokens[i].text == "begin") ++depth;
            else if (tokens[i].text == "end" && --depth == 0) return i + 1;
        }
    } else if (word == "case" || word == "casex" || word == "casez") {
        int depth = 1;
        for (auto i = start + 1; i < tokens.size(); ++i) {
            const auto& text = tokens[i].text;
            if (text == "case" || text == "casex" || text == "casez") ++depth;
            else if (text == "endcase" && --depth == 0) return i + 1;
        }
    } else if (word == "if" && start + 1 < tokens.size() && tokens[start + 1].text == "(") {
        const auto close = closeParen(tokens, start + 1);
        if (close == tokens.size()) return tokens.size();
        auto end = statementEnd(tokens, close + 1);
        if (end < tokens.size() && tokens[end].text == "else") end = statementEnd(tokens, end + 1);
        return end;
    } else if ((word == "for" || word == "while" || word == "repeat") &&
               start + 1 < tokens.size() && tokens[start + 1].text == "(") {
        const auto close = closeParen(tokens, start + 1);
        return close == tokens.size() ? close : statementEnd(tokens, close + 1);
    } else if (word == "forever") {
        return statementEnd(tokens, start + 1);
    } else {
        for (auto i = start; i < tokens.size(); ++i) {
            if (tokens[i].text == ";") return i + 1;
            if (tokens[i].text == "endcase") return i;
        }
    }
    return tokens.size();
}

std::size_t matchingNativeCaseEnd(const std::vector<parser::HdlToken>& tokens,
                                  std::size_t caseToken) {
    if (caseToken + 1 >= tokens.size() || tokens[caseToken + 1].text != "(")
        return tokens.size();
    const auto selectorClose = closeParen(tokens, caseToken + 1);
    if (selectorClose == tokens.size()) return tokens.size();
    int caseDepth = 1;
    for (auto at = selectorClose + 1; at < tokens.size(); ++at) {
        const auto& text = tokens[at].text;
        if (text == "case" || text == "casez" || text == "casex") ++caseDepth;
        else if (text == "endcase" && --caseDepth == 0) return at;
    }
    return tokens.size();
}

bool nativeCaseSelectorIsIdentifier(const std::vector<parser::HdlToken>& tokens,
                                    std::size_t caseToken) {
    if (caseToken + 1 >= tokens.size() || tokens[caseToken + 1].text != "(")
        return false;
    const auto close = closeParen(tokens, caseToken + 1);
    if (close == tokens.size() || caseToken + 2 >= close ||
        tokens[caseToken + 2].kind != parser::HdlTokenKind::Identifier)
        return false;
    auto cursor = caseToken + 3;
    while (cursor < close) {
        if (tokens[cursor].text == "[") {
            unsigned depth = 1;
            ++cursor;
            while (cursor < close && depth != 0) {
                if (tokens[cursor].text == "[") ++depth;
                else if (tokens[cursor].text == "]") --depth;
                ++cursor;
            }
            if (depth != 0) return false;
        } else if ((tokens[cursor].text == "." || tokens[cursor].text == "::") &&
                   cursor + 1 < close &&
                   tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier) {
            cursor += 2;
        } else {
            return false;
        }
    }
    return true;
}

bool nativeDirectCaseDefault(const std::vector<parser::HdlToken>& tokens,
                             std::size_t caseToken, std::size_t candidate) {
    if (candidate >= tokens.size() || tokens[candidate].text != "default" ||
        caseToken + 1 >= tokens.size() || tokens[caseToken + 1].text != "(")
        return false;
    const auto close = closeParen(tokens, caseToken + 1);
    if (close == tokens.size() || candidate <= close) return false;
    int nestedCases = 0;
    int blocks = 0;
    int round = 0;
    int square = 0;
    int brace = 0;
    for (auto at = close + 1; at <= candidate; ++at) {
        if (at == candidate)
            return nestedCases == 0 && blocks == 0 && round == 0 &&
                   square == 0 && brace == 0;
        const auto& text = tokens[at].text;
        if (text == "case" || text == "casex" || text == "casez") ++nestedCases;
        else if (text == "endcase" && nestedCases > 0) --nestedCases;
        else if (nestedCases == 0) {
            if (text == "begin") ++blocks;
            else if (text == "end" && blocks > 0) --blocks;
            else if (text == "(") ++round;
            else if (text == ")" && round > 0) --round;
            else if (text == "[") ++square;
            else if (text == "]" && square > 0) --square;
            else if (text == "{") ++brace;
            else if (text == "}" && brace > 0) --brace;
        }
    }
    return false;
}

bool nativeWildcardCaseHasItem(const std::vector<parser::HdlToken>& tokens,
                               std::size_t caseToken) {
    if (caseToken + 1 >= tokens.size() || tokens[caseToken + 1].text != "(")
        return false;
    const auto selectorClose = closeParen(tokens, caseToken + 1);
    if (selectorClose == tokens.size()) return false;
    const auto caseEnd = matchingNativeCaseEnd(tokens, caseToken);
    if (caseEnd == tokens.size()) return false;

    int round = 0, square = 0, brace = 0, ternary = 0;
    for (auto at = selectorClose + 1; at < caseEnd; ++at) {
        const auto& text = tokens[at].text;
        if (round == 0 && square == 0 && brace == 0 && text == "default")
            return true;
        if (text == "(") ++round;
        else if (text == ")") --round;
        else if (text == "[") ++square;
        else if (text == "]") --square;
        else if (text == "{") ++brace;
        else if (text == "}") --brace;
        else if (round == 0 && square == 0 && brace == 0 && text == "?") ++ternary;
        else if (round == 0 && square == 0 && brace == 0 && text == ":") {
            if (ternary > 0) --ternary;
            else return true;
        }
        if (round < 0 || square < 0 || brace < 0) return false;
    }
    return false;
}

void checkVerilogStatementLeftAlignment(AnalysisResult& result,
                                        const core::SourceFile& source,
                                        const std::vector<parser::HdlToken>& tokens) {
    const auto afterStatement = [&](std::size_t start) {
        auto end = statementEnd(tokens, start);
        if (end + 1 < tokens.size() && tokens[end].text == ":" &&
            tokens[end + 1].kind == parser::HdlTokenKind::Identifier) end += 2;
        return end;
    };

    // Only the leading IF of an else-if chain establishes the native group.
    // Reprocessing the nested `if` would double-report its later ELSE nodes.
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        if (tokens[index].text != "if" ||
            (index > 0 && tokens[index - 1].text == "else") ||
            index + 1 >= tokens.size() || tokens[index + 1].text != "(") continue;
        const auto expected = tokens[index].column;
        auto currentIf = index;
        while (currentIf + 1 < tokens.size() && tokens[currentIf + 1].text == "(") {
            const auto close = closeParen(tokens, currentIf + 1);
            if (close == tokens.size() || close + 1 >= tokens.size()) break;
            const auto branchEnd = afterStatement(close + 1);
            if (branchEnd >= tokens.size() || tokens[branchEnd].text != "else") break;
            if (tokens[branchEnd].column != expected)
                emit(result, "GJB10157.5.1.2", source,
                     tokens[branchEnd].line, 1,
                     "建议同一层次的所有语句左端对齐");
            if (branchEnd + 1 >= tokens.size() || tokens[branchEnd + 1].text != "if") break;
            currentIf = branchEnd + 1;
        }
    }

    for (std::size_t index = 0; index < tokens.size(); ++index) {
        if (tokens[index].text != "case" && tokens[index].text != "casex" &&
            tokens[index].text != "casez") continue;
        auto cursor = index + 1;
        if (cursor >= tokens.size() || tokens[cursor].text != "(") continue;
        const auto controlEnd = closeParen(tokens, cursor);
        if (controlEnd == tokens.size()) continue;
        cursor = controlEnd + 1;
        const auto expected = tokens[index].column;
        while (cursor < tokens.size() && tokens[cursor].text != "endcase") {
            std::vector<std::size_t> labels{cursor};
            std::size_t colon = cursor;
            int parentheses = 0;
            int brackets = 0;
            int braces = 0;
            int ternary = 0;
            for (; colon < tokens.size(); ++colon) {
                const auto& text = tokens[colon].text;
                if (text == "(") ++parentheses;
                else if (text == ")") --parentheses;
                else if (text == "[") ++brackets;
                else if (text == "]") --brackets;
                else if (text == "{") ++braces;
                else if (text == "}") --braces;
                else if (parentheses == 0 && brackets == 0 && braces == 0 && text == "?")
                    ++ternary;
                else if (parentheses == 0 && brackets == 0 && braces == 0 && text == ":") {
                    if (ternary > 0) --ternary;
                    else break;
                } else if (parentheses == 0 && brackets == 0 && braces == 0 &&
                           ternary == 0 && text == "," && colon + 1 < tokens.size()) {
                    labels.push_back(colon + 1);
                } else if (text == "endcase") break;
            }
            if (colon >= tokens.size() || tokens[colon].text != ":") break;
            for (const auto label : labels) {
                if (tokens[label].column == expected) continue;
                emit(result, "GJB10157.5.1.2", source,
                     tokens[label].line, 1,
                     "建议同一层次的所有语句左端对齐");
            }
            cursor = afterStatement(colon + 1);
            if (cursor <= colon) ++cursor;
        }
    }
}

void checkVerilogPortOrder(AnalysisResult& result, const core::SourceFile& source) {
    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;

        std::set<std::string> clocks;
        std::set<std::string> resets;
        for (const auto& clock : unit.clocks) clocks.insert(clock.signal);
        for (const auto& reset : unit.resets) resets.insert(reset.signal);

        std::vector<const parser::PortInfo*> expected;
        expected.reserve(unit.ports.size());
        const auto append = [&](const auto& predicate) {
            for (const auto& port : unit.ports) {
                if (predicate(port) && std::ranges::find(expected, &port) == expected.end())
                    expected.push_back(&port);
            }
        };
        append([&](const auto& port) {
            return port.direction == parser::PortDirection::Input && clocks.contains(port.name);
        });
        append([&](const auto& port) {
            return port.direction == parser::PortDirection::Input &&
                   !clocks.contains(port.name) && resets.contains(port.name);
        });
        append([&](const auto& port) {
            return port.direction == parser::PortDirection::Input;
        });
        append([&](const auto& port) {
            return port.direction == parser::PortDirection::Output;
        });
        append([&](const auto& port) {
            return port.direction == parser::PortDirection::Inout;
        });

        // Unknown-direction declarations are not admitted by the native flag
        // triples, so they remain outside the automated comparison.
        std::vector<const parser::PortInfo*> actual;
        for (const auto& port : unit.ports) {
            if (port.direction != parser::PortDirection::Unknown) actual.push_back(&port);
        }
        std::set<std::string> actualNames;
        if (std::ranges::any_of(actual, [&](const auto* port) {
                return !actualNames.insert(port->name).second;
            })) continue;
        if (actual.size() != expected.size()) continue;
        for (std::size_t index = 0; index < actual.size(); ++index) {
            if (actual[index]->name == expected[index]->name) continue;
            emit(result, "GJB10157.5.1.5", source,
                 actual[index]->location.line, 1,
                 "端口列表应按照“时钟、复位、输入、输出、双向端口”的顺序描述");
            break;
        }
    }
}

void checkTopLevelVerilogPortTypes(AnalysisResult& result,
                                   const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens,
                                   const AnalysisOptions& options) {
    const std::set<std::string_view> rejectedTypes{
        "wand", "wor", "tri", "triand", "trior", "trireg",
        "tri0", "tri1", "supply0", "supply1", "integer", "time"
    };
    const auto sameFile = [&](const auto& unit) {
        return unit.kind == parser::DesignUnitKind::VerilogModule && selectedTop(unit, options);
    };
    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        if (!sameFile(unit)) continue;
        std::size_t module = tokens.size();
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].text == "module" && tokens[i + 1].text == unit.name &&
                tokens[i + 1].line == unit.location.line) {
                module = i;
                break;
            }
        }
        if (module == tokens.size()) continue;
        auto moduleEnd = module + 2;
        while (moduleEnd < tokens.size() && tokens[moduleEnd].text != "endmodule") ++moduleEnd;

        bool inSubprogram = false;
        for (std::size_t direction = module + 2; direction < moduleEnd; ++direction) {
            const auto& word = tokens[direction].text;
            if (word == "function" || word == "task") { inSubprogram = true; continue; }
            if (word == "endfunction" || word == "endtask") { inSubprogram = false; continue; }
            if (inSubprogram || (word != "input" && word != "output" && word != "inout"))
                continue;

            auto limit = direction + 1;
            int square = 0;
            int round = 0;
            int brace = 0;
            for (; limit < moduleEnd; ++limit) {
                const auto& text = tokens[limit].text;
                if (text == "[") ++square;
                else if (text == "]") --square;
                else if (text == "{") ++brace;
                else if (text == "}") --brace;
                else if (text == "(") ++round;
                else if (text == ")") {
                    if (round == 0 && square == 0 && brace == 0) break;
                    --round;
                }
                if (square == 0 && round == 0 && brace == 0 &&
                    (text == ";" || (limit != direction &&
                     (text == "input" || text == "output" || text == "inout")))) break;
            }

            std::vector<std::pair<const parser::PortInfo*, std::size_t>> declared;
            for (const auto& port : unit.ports) {
                for (auto index = direction + 1; index < limit; ++index) {
                    if (tokens[index].line == port.location.line &&
                        tokens[index].column == port.location.column &&
                        tokens[index].text == port.name) {
                        declared.emplace_back(&port, index);
                        break;
                    }
                }
            }
            if (declared.empty()) continue;
            const auto firstName = std::ranges::min_element(
                declared, {}, [](const auto& item) { return item.second; })->second;
            bool rejected = false;
            for (auto index = direction + 1; index < firstName; ++index) {
                if (rejectedTypes.contains(tokens[index].text)) {
                    rejected = true;
                    break;
                }
            }
            if (!rejected) continue;
            for (const auto& [port, index] : declared) {
                static_cast<void>(index);
                emit(result, "GJB10157.5.3.2", source,
                     port->location.line, 1,
                     "顶层模块的输入输出端口必须只使用reg型和wire型数据");
            }
            direction = limit == 0 ? direction : limit - 1;
        }
    }
}

bool nativeDirectIdentifierRhs(const std::vector<parser::HdlToken>& tokens,
                               std::size_t begin, std::size_t end) {
    while (begin < end && tokens[begin].text == "(" &&
           closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (begin >= end || tokens[begin].kind != parser::HdlTokenKind::Identifier) return false;
    ++begin;
    while (begin < end && tokens[begin].text == "[") {
        int depth = 1;
        ++begin;
        while (begin < end && depth > 0) {
            if (tokens[begin].text == "[") ++depth;
            else if (tokens[begin].text == "]") --depth;
            ++begin;
        }
        if (depth != 0) return false;
    }
    return begin == end;
}

bool nativeVhdlTopLevelGlueOperator(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    static const std::set<std::string_view> operators{
        "not", "and", "or", "xor", "xnor",
        "sll", "srl", "sla", "sra", "rol", "ror", "when"
    };
    for (std::size_t index = begin; index < end; ++index) {
        if (operators.contains(lower(tokens[index].text))) return true;
    }
    return false;
}

std::size_t vhdlEndConstruct(const std::vector<parser::HdlToken>& tokens,
                             std::size_t begin, std::size_t limit,
                             std::string_view construct) {
    for (std::size_t index = begin + 1; index + 1 < limit; ++index) {
        if (!ir::asciiEqualInsensitive(tokens[index].text, "end") ||
            !ir::asciiEqualInsensitive(tokens[index + 1].text, construct)) continue;
        auto end = index + 2;
        while (end < limit && tokens[end].text != ";") ++end;
        return end < limit ? end : limit - 1;
    }
    return limit - 1;
}

void checkVhdlTopLevelInstantiationOnly(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens,
    const AnalysisOptions& options) {
    for (std::size_t architecture = 0; architecture + 3 < tokens.size();
         ++architecture) {
        if (lower(tokens[architecture].text) != "architecture" ||
            (architecture > 0 && lower(tokens[architecture - 1].text) == "end") ||
            lower(tokens[architecture + 2].text) != "of") continue;
        const auto architectureName = lower(tokens[architecture + 1].text);
        const auto entityName = lower(tokens[architecture + 3].text);
        const auto top = std::ranges::find_if(result.structure, [&](const auto& unit) {
            return unit.kind == parser::DesignUnitKind::VhdlEntity && selectedTop(unit, options) &&
                lower(unit.name) == entityName;
        });
        if (top == result.structure.end()) continue;

        std::size_t architectureEnd = tokens.size();
        for (std::size_t index = architecture + 4; index + 1 < tokens.size(); ++index) {
            if (lower(tokens[index].text) != "end") continue;
            const auto following = lower(tokens[index + 1].text);
            if (following == "architecture" || following == architectureName) {
                architectureEnd = index;
                break;
            }
        }
        if (architectureEnd == tokens.size()) continue;

        // Locate the architecture statement part while excluding a subprogram
        // declaration body in the declarative region.
        int subprogramDepth = 0;
        std::size_t bodyBegin = architectureEnd;
        for (std::size_t index = architecture + 4; index + 1 < architectureEnd; ++index) {
            const auto word = lower(tokens[index].text);
            if (word == "end" &&
                (lower(tokens[index + 1].text) == "function" ||
                 lower(tokens[index + 1].text) == "procedure")) {
                if (subprogramDepth != 0) --subprogramDepth;
                ++index;
                continue;
            }
            if (word == "function" || word == "procedure") {
                ++subprogramDepth;
                continue;
            }
            if (word == "begin" && subprogramDepth == 0) {
                bodyBegin = index;
                break;
            }
        }
        if (bodyBegin == architectureEnd) continue;

        std::vector<bool> ignored(tokens.size(), false);
        for (std::size_t index = bodyBegin + 1; index < architectureEnd; ++index) {
            const auto word = lower(tokens[index].text);
            if (word == "generate" || word == "block") {
                const auto end = vhdlEndConstruct(tokens, index, architectureEnd, word);
                std::fill(ignored.begin() + static_cast<std::ptrdiff_t>(index),
                          ignored.begin() + static_cast<std::ptrdiff_t>(end + 1), true);
                index = end;
                continue;
            }
            if (word != "process" ||
                (index > 0 && lower(tokens[index - 1].text) == "end")) continue;
            emit(result, "GJB9765.4.2.d", source, tokens[index].line,
                 tokens[index].column, "顶层架构不能包含进程逻辑：" + entityName);
            const auto end = vhdlEndConstruct(tokens, index, architectureEnd, "process");
            std::fill(ignored.begin() + static_cast<std::ptrdiff_t>(index),
                      ignored.begin() + static_cast<std::ptrdiff_t>(end + 1), true);
            index = end;
        }

        const auto itemLocation = [&](std::size_t begin, std::size_t end) {
            if (begin + 2 < end &&
                tokens[begin + 1].text == ":" &&
                tokens[begin].kind == parser::HdlTokenKind::Identifier) return begin + 2;
            if (lower(tokens[begin].text) == "postponed" && begin + 1 < end) return begin + 1;
            return begin;
        };
        const auto inspectItem = [&](std::size_t begin, std::size_t end) {
            while (begin < end && tokens[begin].text == ";") ++begin;
            if (begin >= end) return;
            const auto semantic = itemLocation(begin, end);
            if (semantic >= end) return;
            // The native collector visits concurrent assignments and instance
            // nodes, not arbitrary concurrent statements (for example ASSERT).
            const auto firstWord = lower(tokens[semantic].text);
            if (firstWord == "assert" || firstWord == "report" ||
                firstWord == "disconnect") return;
            bool assignment = false;
            bool instantiation = false;
            for (auto index = semantic; index + 1 < end; ++index) {
                if (tokens[index].text == "<=" ||
                    (tokens[index].text == "<" && tokens[index + 1].text == "="))
                    assignment = true;
                if ((lower(tokens[index].text) == "port" ||
                     lower(tokens[index].text) == "generic") &&
                    lower(tokens[index + 1].text) == "map")
                    instantiation = true;
            }
            if (!assignment && !instantiation) return;
            std::size_t with = end;
            std::size_t select = end;
            for (auto index = semantic; index < end; ++index) {
                const auto word = lower(tokens[index].text);
                if (word == "with" && with == end) with = index;
                else if (word == "select" && select == end) select = index;
            }
            if (with != end && select != end) {
                emit(result, "GJB9765.4.2.d", source, tokens[with].line,
                     tokens[with].column, "顶层架构不能包含选择信号赋值");
                return;
            }
            if (nativeVhdlTopLevelGlueOperator(tokens, semantic, end)) {
                for (auto index = semantic; index < end; ++index) {
                    const auto word = lower(tokens[index].text);
                    if (word == "not" || word == "and" || word == "or" ||
                        word == "xor" || word == "xnor" || word == "sll" ||
                        word == "srl" || word == "sla" || word == "sra" ||
                        word == "rol" || word == "ror" || word == "when") {
                        emit(result, "GJB9765.4.2.d", source, tokens[semantic].line,
                             tokens[semantic].column,
                             "顶层架构不能包含运算符或条件粘合逻辑");
                        return;
                    }
                }
            }
        };

        std::size_t segment = bodyBegin + 1;
        int roundDepth = 0;
        for (std::size_t index = bodyBegin + 1; index < architectureEnd; ++index) {
            if (ignored[index]) {
                if (roundDepth == 0) segment = index + 1;
                roundDepth = 0;
                continue;
            }
            if (tokens[index].text == "(") ++roundDepth;
            else if (tokens[index].text == ")") roundDepth = std::max(0, roundDepth - 1);
            if (tokens[index].text != ";" || roundDepth != 0) continue;
            inspectItem(segment, index);
            segment = index + 1;
        }
    }
}

void checkVhdlStdLogicVectorRanges(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "std_logic_vector") continue;
        if (index + 1 < tokens.size() && tokens[index + 1].text == "(") continue;
        emit(result, "GJB9765.4.4.a", source, tokens[index].line,
             tokens[index].column,
             "std_logic_vector 数据类型的对象在定义时应有位宽范围限制");
    }
}

struct VhdlAsyncBranch {
    std::string signal;
    std::size_t signalToken{};
    std::map<std::string, std::set<unsigned>> directBinaryValues;
};

std::size_t vhdlThenToken(const std::vector<parser::HdlToken>& tokens,
                          std::size_t begin, std::size_t limit) {
    int depth = 0;
    for (auto index = begin; index < limit; ++index) {
        if (tokens[index].text == "(") ++depth;
        else if (tokens[index].text == ")") depth = std::max(0, depth - 1);
        if (depth == 0 && ir::asciiEqualInsensitive(tokens[index].text, "then")) return index;
    }
    return limit;
}

std::size_t vhdlNextBranchBoundary(const std::vector<parser::HdlToken>& tokens,
                                   std::size_t begin, std::size_t limit) {
    int nestedIf = 0;
    for (auto index = begin; index < limit; ++index) {
        const std::string_view word = tokens[index].text;
        if (ir::asciiEqualInsensitive(word, "if")) {
            ++nestedIf;
            continue;
        }
        if (ir::asciiEqualInsensitive(word, "end") && index + 1 < limit &&
            ir::asciiEqualInsensitive(tokens[index + 1].text, "if")) {
            if (nestedIf == 0) return index;
            --nestedIf;
            ++index;
            continue;
        }
        if (nestedIf == 0 && (ir::asciiEqualInsensitive(word, "elsif") ||
                              ir::asciiEqualInsensitive(word, "else") ||
                              ir::asciiEqualInsensitive(word, "end"))) return index;
    }
    return limit;
}

std::optional<std::pair<std::string, std::size_t>> vhdlAsyncControl(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    while (begin < end && tokens[begin].text == "(" &&
           closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    std::size_t relation = end;
    std::size_t relationWidth = 0;
    for (auto index = begin; index < end; ++index) {
        if (tokens[index].text == "=" || tokens[index].text == "/=") {
            if (relation != end) return std::nullopt;
            relation = index;
            relationWidth = 1;
        } else if (tokens[index].text == "/" && index + 1 < end &&
                   tokens[index + 1].text == "=") {
            if (relation != end) return std::nullopt;
            relation = index;
            relationWidth = 2;
            ++index;
        }
    }
    if (relation == begin || relation + relationWidth >= end) return std::nullopt;
    const auto binaryLiteral = [&](std::size_t first, std::size_t last) {
        while (first < last && tokens[first].text == "(") ++first;
        while (first < last && tokens[last - 1].text == ")") --last;
        if (first + 1 == last) {
            const auto text = lower(tokens[first].text);
            return text == "0" || text == "1" || text == "0'" || text == "1'" ||
                   text == "'0'" || text == "'1'" || text == "\"0\"" || text == "\"1\"";
        }
        return first + 2 == last && tokens[first].text == "'" &&
            (tokens[first + 1].text == "0" || tokens[first + 1].text == "1" ||
             tokens[first + 1].text == "0'" || tokens[first + 1].text == "1'");
    };
    const auto directIdentifier = [&](std::size_t first, std::size_t last)
        -> std::optional<std::size_t> {
        while (first < last && tokens[first].text == "(") ++first;
        while (first < last && tokens[last - 1].text == ")") --last;
        if (first + 1 == last && tokens[first].kind == parser::HdlTokenKind::Identifier)
            return first;
        return std::nullopt;
    };
    const auto leftIdentifier = directIdentifier(begin, relation);
    const auto rightIdentifier = directIdentifier(relation + relationWidth, end);
    if (leftIdentifier && binaryLiteral(relation + relationWidth, end))
        return std::pair{lower(tokens[*leftIdentifier].text), *leftIdentifier};
    if (rightIdentifier && binaryLiteral(begin, relation))
        return std::pair{lower(tokens[*rightIdentifier].text), *rightIdentifier};
    return std::nullopt;
}

std::set<std::string> vhdlBranchAssignmentTargets(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    std::set<std::string> targets;
    for (auto index = begin + 1; index < end; ++index) {
        const bool signalAssignment = tokens[index].text == "<=" ||
            (tokens[index].text == "<" && index + 1 < end && tokens[index + 1].text == "=");
        const bool variableAssignment = tokens[index].text == ":=" ||
            (tokens[index].text == ":" && index + 1 < end && tokens[index + 1].text == "=");
        if (!signalAssignment && !variableAssignment) continue;
        auto target = index;
        while (target > begin && tokens[target - 1].text == "]") {
            --target;
            int depth = 1;
            while (target > begin && depth > 0) {
                --target;
                if (tokens[target].text == "]") ++depth;
                else if (tokens[target].text == "[") --depth;
            }
        }
        if (target > begin &&
            tokens[target - 1].kind == parser::HdlTokenKind::Identifier) {
            targets.insert(lower(tokens[target - 1].text));
        }
    }
    return targets;
}

std::map<std::string, std::set<unsigned>> vhdlBranchDirectBinaryAssignments(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    const auto literal = [&](std::size_t first, std::size_t last)
        -> std::optional<unsigned> {
        while (first < last && tokens[first].text == "(") ++first;
        while (first < last && tokens[last - 1].text == ")") --last;
        if (first + 1 == last) {
            const auto value = lower(tokens[first].text);
            if (value == "0" || value == "'0'" || value == "\"0\"") return 0U;
            if (value == "1" || value == "'1'" || value == "\"1\"") return 1U;
        }
        if (first + 2 == last && tokens[first].text == "'") {
            if (tokens[first + 1].text == "0'" || tokens[first + 1].text == "0") return 0U;
            if (tokens[first + 1].text == "1'" || tokens[first + 1].text == "1") return 1U;
        }
        return std::nullopt;
    };
    const auto aggregate = [&](std::size_t first, std::size_t last)
        -> std::optional<unsigned> {
        if (first >= last || tokens[first].text != "(") return std::nullopt;
        const auto close = closeParen(tokens, first);
        if (close + 1 != last || first + 4 >= close ||
            lower(tokens[first + 1].text) != "others" ||
            tokens[first + 2].text != "=" || tokens[first + 3].text != ">")
            return std::nullopt;
        return literal(first + 4, close);
    };

    std::map<std::string, std::set<unsigned>> assignments;
    for (auto op = begin + 1; op < end; ++op) {
        const bool signalAssignment = tokens[op].text == "<=" ||
            (tokens[op].text == "<" && op + 1 < end && tokens[op + 1].text == "=");
        const bool variableAssignment = tokens[op].text == ":=" ||
            (tokens[op].text == ":" && op + 1 < end && tokens[op + 1].text == "=");
        if (!signalAssignment && !variableAssignment) continue;
        const auto operatorWidth = (tokens[op].text == "<" || tokens[op].text == ":") ? 2U : 1U;
        if (op == begin || tokens[op - 1].kind != parser::HdlTokenKind::Identifier)
            continue; // Keep this adapter on direct scalar targets only.
        auto rhsBegin = op + operatorWidth;
        auto rhsEnd = rhsBegin;
        int parenthesisDepth = 0;
        while (rhsEnd < end) {
            if (tokens[rhsEnd].text == "(") ++parenthesisDepth;
            else if (tokens[rhsEnd].text == ")") --parenthesisDepth;
            if (parenthesisDepth == 0 && tokens[rhsEnd].text == ";") break;
            ++rhsEnd;
        }
        if (rhsEnd == end) continue;
        auto value = literal(rhsBegin, rhsEnd);
        if (!value) value = aggregate(rhsBegin, rhsEnd);
        if (value) assignments[lower(tokens[op - 1].text)].insert(*value);
        op = rhsEnd;
    }
    return assignments;
}

void checkVhdlSharedAsyncControl(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (lower(tokens[process].text) != "process" ||
            (process > 0 && lower(tokens[process - 1].text) == "end")) continue;
        const auto processEnd = vhdlEndConstruct(tokens, process, tokens.size(), "process");
        auto bodyBegin = process + 1;
        while (bodyBegin < processEnd && lower(tokens[bodyBegin].text) != "begin")
            ++bodyBegin;
        if (bodyBegin == processEnd) continue;
        std::size_t clockEvent = processEnd;
        for (auto index = bodyBegin + 1; index < processEnd; ++index) {
            const auto word = lower(tokens[index].text);
            if (word == "rising_edge" || word == "falling_edge") {
                clockEvent = index;
                break;
            }
        }
        if (clockEvent == processEnd) continue;

        auto branchToken = bodyBegin + 1;
        while (branchToken < clockEvent && lower(tokens[branchToken].text) != "if")
            ++branchToken;
        if (branchToken >= clockEvent) continue;

        std::vector<VhdlAsyncBranch> branches;
        while (branchToken < clockEvent) {
            const auto thenToken = vhdlThenToken(tokens, branchToken + 1, processEnd);
            if (thenToken == processEnd) break;
            if (const auto control = vhdlAsyncControl(tokens, branchToken + 1, thenToken)) {
                const auto boundary = vhdlNextBranchBoundary(
                    tokens, thenToken + 1, processEnd);
                auto directBinaryValues = vhdlBranchDirectBinaryAssignments(
                    tokens, thenToken + 1, boundary);
                if (!directBinaryValues.empty())
                    branches.push_back({control->first, control->second,
                        std::move(directBinaryValues)});
            }
            const auto boundary = vhdlNextBranchBoundary(tokens, thenToken + 1, processEnd);
            if (boundary < processEnd && lower(tokens[boundary].text) == "elsif") {
                branchToken = boundary;
                continue;
            }
            break;
        }

        struct AsyncSetResetOccurrence {
            std::vector<std::size_t> locations;
            std::set<unsigned> values;
        };
        std::map<std::string, std::map<std::string, AsyncSetResetOccurrence>> occurrences;
        for (const auto& branch : branches) {
            for (const auto& [target, values] : branch.directBinaryValues) {
                auto& occurrence = occurrences[target][branch.signal];
                occurrence.locations.push_back(branch.signalToken);
                occurrence.values.insert(values.begin(), values.end());
            }
        }
        std::set<std::string> reported;
        for (const auto& [target, bySignal] : occurrences) {
            static_cast<void>(target);
            for (const auto& [signal, occurrence] : bySignal) {
                if (occurrence.locations.size() < 2 ||
                    !occurrence.values.contains(0U) || !occurrence.values.contains(1U) ||
                    !reported.insert(signal).second) continue;
                const auto token = tokens[occurrence.locations[1]];
                emit(result, "GJB9765.4.6.g", source, token.line, token.column,
                     "同一信号源驱动同一寄存器的多个异步控制端：" + signal);
                emit(result, "GJB9765.4.10.b", source, token.line, token.column,
                     "复位与置位信号来自同一个信号：" + signal);
            }
        }
        process = processEnd;
    }
}

void checkVhdlAsyncResetPaths(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct Driver {
        std::vector<std::string> dependencies;
        std::size_t targetToken{};
        bool combinational{};
    };
    const std::set<std::string_view> operators{
        "not", "and", "or", "xor", "xnor", "nand", "nor", "when",
        "sll", "srl", "sla", "sra", "rol", "ror", "+", "-", "*", "/",
        "mod", "rem", "&"
    };
    const std::set<std::string_view> ignored{
        "not", "and", "or", "xor", "xnor", "nand", "nor", "when", "else",
        "sll", "srl", "sla", "sra", "rol", "ror", "mod", "rem", "true",
        "false", "others", "after", "transport", "inertial"
    };

    for (std::size_t architecture = 0; architecture + 3 < tokens.size(); ++architecture) {
        if (lower(tokens[architecture].text) != "architecture" ||
            lower(tokens[architecture + 2].text) != "of") continue;
        auto architectureEnd = architecture + 4;
        while (architectureEnd < tokens.size() &&
               !(lower(tokens[architectureEnd].text) == "architecture" &&
                 (architectureEnd == 0 ||
                  lower(tokens[architectureEnd - 1].text) != "end")))
            ++architectureEnd;

        std::vector<bool> insideProcess(architectureEnd - architecture, false);
        int processDepth = 0;
        for (auto cursor = architecture; cursor < architectureEnd; ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if (word == "process" &&
                !(cursor > architecture && lower(tokens[cursor - 1].text) == "end"))
                ++processDepth;
            insideProcess[cursor - architecture] = processDepth > 0;
            if (word == "process" && cursor > architecture &&
                lower(tokens[cursor - 1].text) == "end" && processDepth > 0)
                --processDepth;
        }

        std::map<std::string, std::vector<Driver>> drivers;
        for (auto cursor = architecture; cursor + 2 < architectureEnd; ++cursor) {
            if (insideProcess[cursor - architecture] ||
                tokens[cursor].kind != parser::HdlTokenKind::Identifier ||
                tokens[cursor + 1].text != "<=") continue;
            if (cursor > architecture) {
                const auto previous = lower(tokens[cursor - 1].text);
                if (tokens[cursor - 1].text != ";" && tokens[cursor - 1].text != ":" &&
                    previous != "begin" && previous != "select") continue;
            }
            auto end = cursor + 2;
            int parentheses = 0;
            for (; end < architectureEnd; ++end) {
                if (tokens[end].text == "(") ++parentheses;
                else if (tokens[end].text == ")" && parentheses > 0) --parentheses;
                else if (parentheses == 0 && tokens[end].text == ";") break;
            }
            if (end == architectureEnd) continue;
            Driver driver;
            driver.targetToken = cursor;
            const auto target = lower(tokens[cursor].text);
            for (auto rhs = cursor + 2; rhs < end; ++rhs) {
                const auto word = lower(tokens[rhs].text);
                driver.combinational |= operators.contains(word);
                if (tokens[rhs].kind == parser::HdlTokenKind::Identifier &&
                    word != target && !ignored.contains(word))
                    driver.dependencies.push_back(word);
            }
            drivers[target].push_back(std::move(driver));
            cursor = end;
        }

        const auto reachesRegister = [&](auto&& self, const std::string& signal,
                                         const std::string& registerName,
                                         bool sawLogic, std::set<std::string>& active)
            -> bool {
            if (signal == registerName) return sawLogic;
            if (!active.insert(signal).second) return false;
            const auto found = drivers.find(signal);
            if (found == drivers.end() || found->second.size() != 1) {
                active.erase(signal);
                return false;
            }
            const auto& driver = found->second.front();
            for (const auto& dependency : driver.dependencies) {
                if (self(self, dependency, registerName,
                         sawLogic || driver.combinational, active)) {
                    active.erase(signal);
                    return true;
                }
            }
            active.erase(signal);
            return false;
        };
        const auto combinationalOrigin = [&](auto&& self, const std::string& signal,
                                             std::set<std::string>& active)
            -> std::optional<std::size_t> {
            if (!active.insert(signal).second) return std::nullopt;
            const auto found = drivers.find(signal);
            if (found == drivers.end() || found->second.size() != 1) {
                active.erase(signal);
                return std::nullopt;
            }
            const auto& driver = found->second.front();
            if (driver.combinational) {
                active.erase(signal);
                return driver.targetToken;
            }
            if (driver.dependencies.size() == 1) {
                auto origin = self(self, driver.dependencies.front(), active);
                active.erase(signal);
                return origin;
            }
            active.erase(signal);
            return std::nullopt;
        };

        std::set<std::pair<std::size_t, std::string>> reported;
        std::set<std::size_t> reportedCombinationalResets;
        for (auto process = architecture; process < architectureEnd; ++process) {
            if (lower(tokens[process].text) != "process" ||
                (process > architecture && lower(tokens[process - 1].text) == "end"))
                continue;
            const auto processEnd = vhdlEndConstruct(
                tokens, process, architectureEnd, "process");
            if (processEnd == architectureEnd) continue;
            auto bodyBegin = process + 1;
            while (bodyBegin < processEnd && lower(tokens[bodyBegin].text) != "begin")
                ++bodyBegin;
            if (bodyBegin == processEnd) continue;
            auto branch = bodyBegin + 1;
            while (branch < processEnd && lower(tokens[branch].text) != "if") ++branch;
            if (branch == processEnd) continue;
            const auto thenToken = vhdlThenToken(tokens, branch + 1, processEnd);
            if (thenToken == processEnd) continue;
            const auto control = vhdlAsyncControl(tokens, branch + 1, thenToken);
            if (!control) continue;
            const auto boundary = vhdlNextBranchBoundary(
                tokens, thenToken + 1, processEnd);
            bool clockAfterReset = false;
            for (auto cursor = boundary; cursor < processEnd; ++cursor) {
                const auto word = lower(tokens[cursor].text);
                if (word == "rising_edge" || word == "falling_edge" ||
                    (cursor + 2 < processEnd && tokens[cursor].kind ==
                         parser::HdlTokenKind::Identifier &&
                     tokens[cursor + 1].text == "'" &&
                     lower(tokens[cursor + 2].text) == "event")) {
                    clockAfterReset = true;
                    break;
                }
            }
            if (!clockAfterReset) continue;
            {
                std::set<std::string> active;
                if (const auto origin = combinationalOrigin(
                        combinationalOrigin, control->first, active);
                    origin && reportedCombinationalResets.insert(
                        control->second).second) {
                    const auto& token = tokens[control->second];
                    emit(result, "GJB9765.4.10.k", source,
                         token.line, token.column,
                         "组合逻辑输出 " + tokens[*origin].text +
                             " 未经时序同步即作为异步复位或置位信号 " +
                             token.text);
                }
            }
            const auto targets = vhdlBranchAssignmentTargets(
                tokens, thenToken + 1, boundary);
            for (const auto& target : targets) {
                std::set<std::string> active;
                if (!reachesRegister(reachesRegister, control->first, target,
                                     false, active) ||
                    !reported.emplace(control->second, target).second) continue;
                const auto& token = tokens[control->second];
                emit(result, "GJB9765.4.10.a", source, token.line, token.column,
                     "寄存器输出 " + target +
                         " 经组合逻辑反馈到异步复位或置位端 " + token.text);
            }
            process = processEnd;
        }
        architecture = architectureEnd == tokens.size()
            ? architecture : architectureEnd - 1;
    }
}

void checkVhdlAsyncResetSynchronousRelease(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct AssignmentValue {
        enum class Kind { Identifier, Literal, Other } kind{Kind::Other};
        std::string text;
    };
    struct AsyncProcess {
        std::size_t process{};
        std::size_t resetToken{};
        std::string reset;
        char asserted{};
        std::map<std::string, AssignmentValue> resetAssignments;
        std::map<std::string, AssignmentValue> clockAssignments;
    };

    const auto literal = [&](std::size_t index, std::size_t end)
        -> std::optional<char> {
        if (index >= end) return std::nullopt;
        const auto text = lower(tokens[index].text);
        if (text == "0" || text == "0'" || text == "'0'" || text == "\"0\"")
            return '0';
        if (text == "1" || text == "1'" || text == "'1'" || text == "\"1\"")
            return '1';
        if (text == "'" && index + 1 < end) {
            const auto next = lower(tokens[index + 1].text);
            if (next == "0" || next == "0'") return '0';
            if (next == "1" || next == "1'") return '1';
        }
        return std::nullopt;
    };
    const auto assignments = [&](std::size_t begin, std::size_t end) {
        std::map<std::string, AssignmentValue> found;
        for (auto index = begin; index + 2 < end; ++index) {
            if (tokens[index].kind != parser::HdlTokenKind::Identifier ||
                tokens[index + 1].text != "<=") continue;
            auto statementEnd = index + 2;
            while (statementEnd < end && tokens[statementEnd].text != ";")
                ++statementEnd;
            if (statementEnd >= end) break;
            AssignmentValue value;
            if (const auto bit = literal(index + 2, statementEnd)) {
                value.kind = AssignmentValue::Kind::Literal;
                value.text.assign(1, *bit);
            } else if (index + 3 == statementEnd &&
                       tokens[index + 2].kind == parser::HdlTokenKind::Identifier) {
                value.kind = AssignmentValue::Kind::Identifier;
                value.text = lower(tokens[index + 2].text);
            }
            found[lower(tokens[index].text)] = std::move(value);
            index = statementEnd;
        }
        return found;
    };
    const auto conditionLiteral = [&](std::size_t signal, std::size_t begin,
                                      std::size_t end) -> std::optional<char> {
        if (signal + 2 < end &&
            (tokens[signal + 1].text == "=" || tokens[signal + 1].text == "/="))
            return literal(signal + 2, end);
        for (auto index = begin; index + 1 < signal; ++index)
            if (const auto bit = literal(index, signal);
                bit && (tokens[index + 1].text == "=" ||
                        tokens[index + 1].text == "/=")) return bit;
        return std::nullopt;
    };

    std::vector<AsyncProcess> processes;
    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (lower(tokens[process].text) != "process" ||
            (process > 0 && lower(tokens[process - 1].text) == "end")) continue;
        const auto processEnd = vhdlEndConstruct(tokens, process, tokens.size(), "process");
        if (processEnd == tokens.size()) continue;
        std::set<std::string> sensitivity;
        if (process + 1 < processEnd && tokens[process + 1].text == "(") {
            const auto close = closeParen(tokens, process + 1);
            if (close >= processEnd) continue;
            for (auto index = process + 2; index < close; ++index)
                if (tokens[index].kind == parser::HdlTokenKind::Identifier)
                    sensitivity.insert(lower(tokens[index].text));
        }
        auto body = process + 1;
        while (body < processEnd && lower(tokens[body].text) != "begin") ++body;
        if (body == processEnd) continue;
        auto branch = body + 1;
        while (branch < processEnd && lower(tokens[branch].text) != "if") ++branch;
        if (branch == processEnd) continue;
        const auto resetThen = vhdlThenToken(tokens, branch + 1, processEnd);
        if (resetThen == processEnd) continue;
        const auto control = vhdlAsyncControl(tokens, branch + 1, resetThen);
        if (!control || !sensitivity.contains(control->first)) continue;
        const auto asserted = conditionLiteral(control->second, branch + 1, resetThen);
        if (!asserted) continue;
        const auto resetBoundary = vhdlNextBranchBoundary(
            tokens, resetThen + 1, processEnd);
        if (resetBoundary >= processEnd ||
            lower(tokens[resetBoundary].text) != "elsif") continue;
        const auto clockThen = vhdlThenToken(tokens, resetBoundary + 1, processEnd);
        if (clockThen == processEnd) continue;
        bool edge = false;
        for (auto index = resetBoundary + 1; index < clockThen; ++index) {
            const auto word = lower(tokens[index].text);
            if (word == "rising_edge" || word == "falling_edge" ||
                (index + 2 < clockThen &&
                 tokens[index].kind == parser::HdlTokenKind::Identifier &&
                 tokens[index + 1].text == "'" &&
                 lower(tokens[index + 2].text) == "event")) {
                edge = true;
                break;
            }
        }
        if (!edge) continue;
        const auto clockBoundary = vhdlNextBranchBoundary(
            tokens, clockThen + 1, processEnd);
        processes.push_back({process, control->second, control->first, *asserted,
            assignments(resetThen + 1, resetBoundary),
            assignments(clockThen + 1, clockBoundary)});
        process = processEnd;
    }

    std::set<std::string> synchronizedResets;
    std::set<std::size_t> synchronizerProcesses;
    for (const auto& process : processes) {
        const char deasserted = process.asserted == '0' ? '1' : '0';
        for (const auto& [first, resetValue] : process.resetAssignments) {
            if (resetValue.kind != AssignmentValue::Kind::Literal ||
                resetValue.text != std::string(1, process.asserted)) continue;
            const auto firstClock = process.clockAssignments.find(first);
            if (firstClock == process.clockAssignments.end() ||
                firstClock->second.kind != AssignmentValue::Kind::Literal ||
                firstClock->second.text != std::string(1, deasserted)) continue;
            for (const auto& [second, secondReset] : process.resetAssignments) {
                if (second == first ||
                    secondReset.kind != AssignmentValue::Kind::Literal ||
                    secondReset.text != std::string(1, process.asserted)) continue;
                const auto secondClock = process.clockAssignments.find(second);
                if (secondClock == process.clockAssignments.end() ||
                    secondClock->second.kind != AssignmentValue::Kind::Identifier ||
                    secondClock->second.text != first) continue;
                synchronizedResets.insert(second);
                synchronizerProcesses.insert(process.process);
            }
        }
    }

    std::set<std::pair<std::string, std::size_t>> reported;
    for (const auto& process : processes) {
        if (synchronizerProcesses.contains(process.process) ||
            synchronizedResets.contains(process.reset) ||
            !reported.emplace(process.reset, process.resetToken).second) continue;
        const auto& token = tokens[process.resetToken];
        emit(result, "GJB9765.4.10.c", source, token.line, token.column,
             "异步复位信号 " + token.text +
                 " 未经两级寄存器同步释放即直接控制业务寄存器");
    }
}

void checkVhdlExternalSynchronousReset(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto sourcePathNorm = source.path().lexically_normal();
    const auto tokIdx = ir::TokenIndex::build(tokens, true);
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != sourcePathNorm)
            continue;
        std::set<std::string> inputs;
        for (const auto& port : unit.ports)
            if (port.direction == parser::PortDirection::Input)
                inputs.insert(lower(port.name));

        const auto resetLike = [](std::string_view name) {
            return ir::asciiStartsWithInsensitive(name, "arst") ||
                   ir::asciiStartsWithInsensitive(name, "rst") ||
                   ir::asciiStartsWithInsensitive(name, "reset") ||
                   ir::asciiStartsWithInsensitive(name, "srst");
        };
        std::set<std::pair<std::string, std::size_t>> reported;
        std::set<std::size_t> inspectedProcesses;
        for (const auto& timing : unit.sequentialProcesses) {
            const auto spanIdx = tokIdx.findProcessContainingLine(timing.location.line);
            if (!spanIdx) continue;
            const auto& span = tokIdx.processes[*spanIdx];
            const std::size_t process = span.beginToken;
            const std::size_t processEnd = span.endToken;
            if (process >= tokens.size() || processEnd > tokens.size() ||
                !inspectedProcesses.insert(process).second) continue;
            auto body = process + 1;
            while (body < processEnd && !tokIdx.isWord(body, "begin")) ++body;
            if (body == processEnd) continue;
            auto edgeIf = body + 1;
            while (edgeIf < processEnd && !tokIdx.isWord(edgeIf, "if")) ++edgeIf;
            if (edgeIf == processEnd) continue;
            const auto edgeThen = vhdlThenToken(tokens, edgeIf + 1, processEnd);
            if (edgeThen == processEnd) continue;
            bool clockEdge = false;
            for (auto index = edgeIf + 1; index < edgeThen; ++index) {
                if (tokIdx.isWord(index, "rising_edge") || tokIdx.isWord(index, "falling_edge") ||
                    (index + 2 < edgeThen &&
                     tokens[index].kind == parser::HdlTokenKind::Identifier &&
                     tokens[index + 1].text == "'" &&
                     tokIdx.isWord(index + 2, "event"))) {
                    clockEdge = true;
                    break;
                }
            }
            if (!clockEdge) continue;

            auto resetIf = edgeThen + 1;
            while (resetIf < processEnd && !tokIdx.isWord(resetIf, "if")) {
                if (tokens[resetIf].text == "<=" || tokens[resetIf].text == ":=") {
                    resetIf = processEnd;
                    break;
                }
                ++resetIf;
            }
            if (resetIf == processEnd) continue;
            const auto resetThen = vhdlThenToken(tokens, resetIf + 1, processEnd);
            if (resetThen == processEnd) continue;
            const auto control = vhdlAsyncControl(tokens, resetIf + 1, resetThen);
            if (!control || !inputs.contains(control->first) ||
                !resetLike(control->first) ||
                !reported.emplace(control->first, tokens[control->second].line).second)
                continue;
            const auto& reset = tokens[control->second];
            emit(result, "GJB9765.4.10.i", source, reset.line, reset.column,
                 "同步复位时，外部复位信号 " + reset.text +
                     " 宜使用两级级联寄存器同步");
        }
    }
}

void checkVhdlRegisterResetInitialization(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    const auto tokIdx = ir::TokenIndex::build(tokens, true);
    const auto directTargets = [&](std::size_t begin, std::size_t end) {
        std::map<std::string, std::size_t> found;
        for (auto token = begin; token + 1 < end; ++token) {
            if (tokens[token].kind != parser::HdlTokenKind::Identifier ||
                tokens[token + 1].text != "<=") continue;
            if (token > begin) {
                const auto& prevText = tokens[token - 1].text;
                if (prevText != ";" && prevText != ":" &&
                    !tokIdx.isWord(token - 1, "begin") && !tokIdx.isWord(token - 1, "then") &&
                    !tokIdx.isWord(token - 1, "else") && !tokIdx.isWord(token - 1, "loop") &&
                    !tokIdx.isWord(token - 1, "is")) continue;
            }
            found.try_emplace(std::string(tokIdx.tokenKey(token)), token);
        }
        return found;
    };

    const auto sourcePathNorm = source.path().lexically_normal();
    for (const auto& unit : result.structure) {
        if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
            unit.location.file.lexically_normal() != sourcePathNorm)
            continue;
        for (const auto& timing : unit.sequentialProcesses) {
            if (timing.location.file != source.path() &&
                timing.location.file.lexically_normal() != sourcePathNorm) continue;
            auto spanIdx = tokIdx.findProcessContainingLine(timing.location.line);
            if (!spanIdx) {
                for (const auto& clock : timing.clockEvents) {
                    if ((spanIdx = tokIdx.findProcessContainingLine(clock.location.line))) break;
                }
            }
            if (!spanIdx) continue;
            const auto& span = tokIdx.processes[*spanIdx];
            const std::size_t process = span.beginToken;
            const std::size_t processEnd = span.endToken;
            if (process >= tokens.size() || processEnd > tokens.size()) continue;

            auto bodyBegin = process + 1;
            while (bodyBegin < processEnd && !tokIdx.isWord(bodyBegin, "begin"))
                ++bodyBegin;
            if (bodyBegin == processEnd) continue;
            const auto allTargets = directTargets(bodyBegin + 1, processEnd);
            if (allTargets.empty()) continue;

            std::set<std::string> resetNames;
            for (const auto& reset : timing.resets)
                resetNames.insert(lower(reset.signal));
            std::set<std::string> resetTargets;
            if (!resetNames.empty()) {
                for (auto branch = bodyBegin + 1; branch < processEnd; ++branch) {
                    const bool isIf = tokIdx.isWord(branch, "if");
                    const bool isElsif = !isIf && tokIdx.isWord(branch, "elsif");
                    if (!isIf && !isElsif) continue;
                    if (isIf && branch > bodyBegin + 1 &&
                        tokIdx.isWord(branch - 1, "end")) continue;
                    const auto thenToken = vhdlThenToken(
                        tokens, branch + 1, processEnd);
                    if (thenToken == processEnd) continue;
                    const auto control = vhdlAsyncControl(
                        tokens, branch + 1, thenToken);
                    if (!control || !resetNames.contains(control->first)) continue;
                    const auto boundary = vhdlNextBranchBoundary(
                        tokens, thenToken + 1, processEnd);
                    const auto covered = directTargets(thenToken + 1, boundary);
                    for (const auto& [name, location] : covered) {
                        static_cast<void>(location);
                        resetTargets.insert(name);
                    }
                }
            }

            for (const auto& [name, location] : allTargets) {
                if (resetTargets.contains(name)) continue;
                const auto& token = tokens[location];
                emit(result, "GJB9765.4.10.e", source,
                     token.line, token.column,
                     "寄存器 " + token.text + " 未通过复位分支初始化");
            }
        }
    }
}

void checkVhdlFsmEnumerationType(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct Signal {
        std::string type;
        std::size_t declaration{0};
        std::optional<std::string> initial;
        bool ambiguous{false};
    };
    struct Process {
        std::size_t begin{0}, end{0};
        bool clocked{false};
    };
    const auto directAssignments = [&](std::size_t begin, std::size_t end) {
        std::set<std::string> names;
        for (auto token = begin; token + 1 < end; ++token)
            if (tokens[token].kind == parser::HdlTokenKind::Identifier &&
                tokens[token + 1].text == "<=")
                names.insert(lower(tokens[token].text));
        return names;
    };

    for (std::size_t architecture = 0; architecture + 3 < tokens.size(); ++architecture) {
        if (lower(tokens[architecture].text) != "architecture" ||
            (architecture > 0 && lower(tokens[architecture - 1].text) == "end")) continue;
        auto architectureEnd = architecture + 4;
        while (architectureEnd < tokens.size() &&
               !(lower(tokens[architectureEnd].text) == "architecture" &&
                 (architectureEnd == 0 ||
                  lower(tokens[architectureEnd - 1].text) != "end")))
            ++architectureEnd;
        auto declarationEnd = architecture + 4;
        while (declarationEnd < architectureEnd &&
               lower(tokens[declarationEnd].text) != "begin") ++declarationEnd;
        if (declarationEnd == architectureEnd) continue;

        std::map<std::string, std::set<std::string>> enumTypes;
        std::map<std::string, Signal> signals;
        for (auto token = architecture + 4; token < declarationEnd; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "type" && token + 3 < declarationEnd &&
                tokens[token + 1].kind == parser::HdlTokenKind::Identifier &&
                lower(tokens[token + 2].text) == "is" && tokens[token + 3].text == "(") {
                const auto close = closeParen(tokens, token + 3);
                if (close < declarationEnd) {
                    std::set<std::string> literals;
                    bool valid = true, expectLiteral = true;
                    for (auto literal = token + 4; literal < close; ++literal) {
                        if (expectLiteral &&
                            tokens[literal].kind == parser::HdlTokenKind::Identifier) {
                            literals.insert(lower(tokens[literal].text));
                            expectLiteral = false;
                        } else if (!expectLiteral && tokens[literal].text == ",") {
                            expectLiteral = true;
                        } else valid = false;
                    }
                    if (valid && !expectLiteral)
                        enumTypes[lower(tokens[token + 1].text)] = std::move(literals);
                }
            }
            if (word != "signal") continue;
            auto finish = token + 1;
            while (finish < declarationEnd && tokens[finish].text != ";") ++finish;
            auto colon = token + 1;
            while (colon < finish && tokens[colon].text != ":") ++colon;
            if (colon + 1 >= finish ||
                tokens[colon + 1].kind != parser::HdlTokenKind::Identifier) continue;
            const auto type = lower(tokens[colon + 1].text);
            std::optional<std::string> initial;
            for (auto cursor = colon + 2; cursor + 1 < finish; ++cursor) {
                if (tokens[cursor].text != ":=") continue;
                if (cursor + 2 == finish) initial = lower(tokens[cursor + 1].text);
                break;
            }
            for (auto name = token + 1; name < colon; ++name) {
                if (tokens[name].text == ",") continue;
                if (tokens[name].kind != parser::HdlTokenKind::Identifier) continue;
                const auto key = lower(tokens[name].text);
                const auto [found, inserted] = signals.emplace(
                    key, Signal{type, name, initial, false});
                if (!inserted) found->second.ambiguous = true;
            }
            token = finish;
        }

        std::vector<Process> processes;
        for (auto token = declarationEnd + 1; token < architectureEnd; ++token) {
            if (lower(tokens[token].text) != "process" ||
                (token > declarationEnd && lower(tokens[token - 1].text) == "end")) continue;
            const auto finish = vhdlEndConstruct(tokens, token, architectureEnd, "process");
            if (finish == architectureEnd) continue;
            bool clocked = false;
            for (auto cursor = token + 1; cursor < finish; ++cursor) {
                const auto edge = lower(tokens[cursor].text);
                if (edge == "rising_edge" || edge == "falling_edge" ||
                    (cursor + 2 < finish && tokens[cursor + 1].text == "'" &&
                     lower(tokens[cursor + 2].text) == "event")) {
                    clocked = true;
                    break;
                }
            }
            processes.push_back({token, finish, clocked});
            token = finish;
        }

        std::set<std::string> reportedEnumeration, reportedInitialization,
            reportedInvalidStateHandling, reportedThreeStage;
        for (const auto& process : processes) {
            for (auto caseToken = process.begin + 1; caseToken + 2 < process.end; ++caseToken) {
                if (lower(tokens[caseToken].text) != "case" ||
                    (caseToken > process.begin && lower(tokens[caseToken - 1].text) == "end") ||
                    tokens[caseToken + 1].kind != parser::HdlTokenKind::Identifier ||
                    lower(tokens[caseToken + 2].text) != "is") continue;
                const auto control = lower(tokens[caseToken + 1].text);
                const auto declaration = signals.find(control);
                if (declaration == signals.end() || declaration->second.ambiguous) continue;

                auto finish = caseToken + 3;
                int depth = 1;
                bool nestedCase = false;
                for (; finish + 1 < process.end; ++finish) {
                    if (lower(tokens[finish].text) == "case" &&
                        lower(tokens[finish - 1].text) != "end") {
                        ++depth;
                        nestedCase = true;
                    }
                    else if (lower(tokens[finish].text) == "end" &&
                             lower(tokens[finish + 1].text) == "case" && --depth == 0) break;
                }
                if (finish + 1 >= process.end || nestedCase) continue;
                std::set<std::string> legalStates;
                if (const auto enumeration = enumTypes.find(declaration->second.type);
                    enumeration != enumTypes.end())
                    legalStates.insert(enumeration->second.begin(), enumeration->second.end());
                unsigned explicitBranches = 0;
                std::set<std::string> explicitTargets, othersTargets, explicitLabels;
                std::optional<std::size_t> othersToken;
                for (auto cursor = caseToken + 3; cursor + 2 < finish;) {
                    if (lower(tokens[cursor].text) != "when") { ++cursor; continue; }
                    const auto label = lower(tokens[cursor + 1].text);
                    auto arrow = cursor + 2;
                    while (arrow < finish && tokens[arrow].text != "=>") ++arrow;
                    if (arrow == finish) break;
                    auto bodyEnd = arrow + 1;
                    while (bodyEnd < finish && lower(tokens[bodyEnd].text) != "when") ++bodyEnd;
                    const auto targets = directAssignments(arrow + 1, bodyEnd);
                    if (label == "others") {
                        othersToken = cursor;
                        othersTargets.insert(targets.begin(), targets.end());
                    } else {
                        ++explicitBranches;
                        explicitLabels.insert(label);
                        explicitTargets.insert(targets.begin(), targets.end());
                        if (arrow == cursor + 2) legalStates.insert(label);
                    }
                    cursor = bodyEnd;
                }
                if (explicitBranches < 2) continue;

                const auto writes = directAssignments(caseToken + 3, finish);
                bool recognized = process.clocked && writes.contains(control);
                const Process* stateProcess = recognized ? &process : nullptr;
                std::optional<std::string> nextState;
                if (!recognized) {
                    for (const auto& next : writes) {
                        const auto nextDeclaration = signals.find(next);
                        if (nextDeclaration == signals.end() || next == control ||
                            nextDeclaration->second.ambiguous ||
                            nextDeclaration->second.type != declaration->second.type) continue;
                        unsigned transfers = 0;
                        const Process* transferProcess = nullptr;
                        for (const auto& clockProcess : processes) {
                            if (!clockProcess.clocked || clockProcess.begin == process.begin) continue;
                            for (auto cursor = clockProcess.begin + 1;
                                 cursor + 2 < clockProcess.end; ++cursor)
                                if (lower(tokens[cursor].text) == control &&
                                    tokens[cursor + 1].text == "<=" &&
                                    lower(tokens[cursor + 2].text) == next) {
                                    ++transfers;
                                    transferProcess = &clockProcess;
                                }
                        }
                        if (transfers == 1) {
                            recognized = true;
                            stateProcess = transferProcess;
                            nextState = next;
                            break;
                        }
                    }
                }
                if (!recognized || stateProcess == nullptr) continue;
                const auto& location = tokens[declaration->second.declaration];
                if (!enumTypes.contains(declaration->second.type) &&
                    reportedEnumeration.insert(control).second)
                    emit(result, "GJB9765.4.11.e", source,
                         location.line, location.column,
                         "已识别状态机 " + location.text + " 未使用枚举类型声明");

                std::vector<std::string> missingTargets;
                if (othersToken)
                    for (const auto& target : explicitTargets)
                        if (!othersTargets.contains(target)) missingTargets.push_back(target);
                std::optional<std::size_t> stateCapacity;
                if (const auto enumeration = enumTypes.find(declaration->second.type);
                    enumeration != enumTypes.end() && !enumeration->second.empty()) {
                    std::size_t capacity = 1;
                    while (capacity < enumeration->second.size()) capacity <<= 1;
                    stateCapacity = capacity;
                } else if (!explicitLabels.empty()) {
                    std::optional<std::size_t> width;
                    bool binary = true;
                    for (const auto& label : explicitLabels) {
                        if (label.size() < 3 || label.front() != '"' ||
                            label.back() != '"') { binary = false; break; }
                        const auto bits = label.size() - 2;
                        if (!std::ranges::all_of(label.substr(1, bits),
                            [](char ch) { return ch == '0' || ch == '1'; })) {
                            binary = false;
                            break;
                        }
                        if (width && *width != bits) { binary = false; break; }
                        width = bits;
                    }
                    if (binary && width && *width < sizeof(std::size_t) * 8)
                        stateCapacity = std::size_t{1} << *width;
                }
                const bool uncoveredEncoding = !othersToken && stateCapacity &&
                    explicitLabels.size() < *stateCapacity;
                if ((!missingTargets.empty() || uncoveredEncoding) &&
                    reportedInvalidStateHandling.insert(control).second) {
                    const auto& reportToken = tokens[othersToken.value_or(caseToken)];
                    const auto message = uncoveredEncoding
                        ? "已识别状态机 " + location.text + " 存在未处理的无效状态编码"
                        : "已识别状态机 " + location.text + " 的 others 分支遗漏赋值目标：" +
                            missingTargets.front();
                    emit(result, "GJB9765.4.11.a", source,
                         reportToken.line, reportToken.column, message);
                }

                bool threeStage = false;
                if (nextState) {
                    std::set<std::string> transitionTargets = explicitTargets;
                    transitionTargets.insert(othersTargets.begin(), othersTargets.end());
                    const bool pureTransition = !transitionTargets.empty() &&
                        std::ranges::all_of(transitionTargets, [&](const auto& target) {
                            return target == *nextState;
                        });
                    bool separateOutputDecoder = false;
                    if (pureTransition) {
                        const auto stateTargets = directAssignments(stateProcess->begin + 1, stateProcess->end);
                        for (const auto& outputProcess : processes) {
                            if (outputProcess.clocked || outputProcess.begin == process.begin ||
                                outputProcess.begin == stateProcess->begin) continue;
                            // Case 1: explicit `case <control> is ... end case` output decoder
                            for (auto candidate = outputProcess.begin + 1;
                                 candidate + 2 < outputProcess.end; ++candidate) {
                                if (lower(tokens[candidate].text) != "case" ||
                                    tokens[candidate + 1].kind != parser::HdlTokenKind::Identifier ||
                                    lower(tokens[candidate + 1].text) != control ||
                                    lower(tokens[candidate + 2].text) != "is") continue;
                                auto candidateEnd = candidate + 3;
                                int candidateDepth = 1;
                                bool candidateNested = false;
                                for (; candidateEnd + 1 < outputProcess.end; ++candidateEnd) {
                                    if (lower(tokens[candidateEnd].text) == "case" &&
                                        lower(tokens[candidateEnd - 1].text) != "end") {
                                        ++candidateDepth;
                                        candidateNested = true;
                                    } else if (lower(tokens[candidateEnd].text) == "end" &&
                                               lower(tokens[candidateEnd + 1].text) == "case" &&
                                               --candidateDepth == 0) break;
                                }
                                if (candidateEnd + 1 >= outputProcess.end || candidateNested) continue;
                                const auto outputTargets = directAssignments(candidate + 3, candidateEnd);
                                if (!outputTargets.empty() && !outputTargets.contains(control) &&
                                    !outputTargets.contains(*nextState)) {
                                    separateOutputDecoder = true;
                                    break;
                                }
                            }
                            if (separateOutputDecoder) break;
                            // Case 2: independent combinational output decoder using if/elsif
                            // control-flow branches conditioned on `control` (not restricted to `case`).
                            bool dependsOnControl = false;
                            for (auto cur = outputProcess.begin + 1; cur < outputProcess.end; ++cur) {
                                const auto w = lower(tokens[cur].text);
                                if (w != "if" && w != "elsif") continue;
                                if (cur > outputProcess.begin + 1 && lower(tokens[cur - 1].text) == "end") continue;
                                for (auto cond = cur + 1; cond < outputProcess.end; ++cond) {
                                    const auto cw = lower(tokens[cond].text);
                                    if (cw == "then" || cw == ";") break;
                                    if (tokens[cond].kind == parser::HdlTokenKind::Identifier &&
                                        cw == control) {
                                        dependsOnControl = true;
                                        break;
                                    }
                                }
                                if (dependsOnControl) break;
                            }
                            if (dependsOnControl) {
                                const auto outputTargets = directAssignments(
                                    outputProcess.begin + 1, outputProcess.end);
                                const bool sharesOutputWithState = std::ranges::any_of(
                                    outputTargets, [&](const auto& tgt) {
                                        return tgt != control && stateTargets.contains(tgt);
                                    });
                                if (!outputTargets.empty() && !outputTargets.contains(control) &&
                                    !outputTargets.contains(*nextState) && !sharesOutputWithState) {
                                    separateOutputDecoder = true;
                                    break;
                                }
                            }
                        }
                    }
                    threeStage = pureTransition && separateOutputDecoder;
                }
                if (!threeStage && reportedThreeStage.insert(control).second)
                    emit(result, "GJB9765.4.11.d", source,
                         tokens[caseToken].line, tokens[caseToken].column,
                         "已识别状态机 " + location.text +
                             " 未分离状态寄存器、next-state 组合逻辑和输出译码逻辑");

                std::set<std::string> initialStates;
                if (declaration->second.initial)
                    initialStates.insert(*declaration->second.initial);
                for (auto cursor = stateProcess->begin + 1;
                     cursor + 3 < stateProcess->end; ++cursor) {
                    if (stateProcess->begin == process.begin &&
                        cursor >= caseToken && cursor <= finish + 1) continue;
                    if (lower(tokens[cursor].text) != control ||
                        tokens[cursor + 1].text != "<=" ||
                        tokens[cursor + 3].text != ";") continue;
                    const auto value = lower(tokens[cursor + 2].text);
                    if (nextState && value == *nextState) continue;
                    initialStates.insert(value);
                }
                const bool validInitialization = !initialStates.empty() &&
                    std::ranges::all_of(initialStates, [&](const auto& state) {
                        return legalStates.contains(state);
                    });
                if (!validInitialization && reportedInitialization.insert(control).second) {
                    const auto reason = initialStates.empty()
                        ? " 缺少复位或声明初始化"
                        : " 的初始化值不属于已解析合法状态集合";
                    emit(result, "GJB9765.4.11.c", source,
                         location.line, location.column,
                         "已识别状态机 " + location.text + reason);
                }
                caseToken = finish + 1;
            }
        }
        architecture = architectureEnd == tokens.size()
            ? architecture : architectureEnd - 1;
    }
}

struct VhdlDirectTriSource {
    std::string base;
    std::optional<std::string> select;

    [[nodiscard]] std::string display() const {
        return select ? base + "(" + *select + ")" : base;
    }
};

std::optional<VhdlDirectTriSource> vhdlDirectTriSourceParts(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    // The native 4.6.h path distinguishes vec(0) from vec(1).
    if (begin >= end || tokens[begin].kind != parser::HdlTokenKind::Identifier)
        return std::nullopt;
    auto name = lower(tokens[begin].text);
    if (end == begin + 1) return VhdlDirectTriSource{std::move(name), std::nullopt};
    if (end != begin + 4 || tokens[begin + 1].text != "(" ||
        tokens[begin + 3].text != ")" ||
        (tokens[begin + 2].kind != parser::HdlTokenKind::Number &&
         tokens[begin + 2].kind != parser::HdlTokenKind::Identifier))
        return std::nullopt;
    return VhdlDirectTriSource{std::move(name), lower(tokens[begin + 2].text)};
}

std::optional<std::string> vhdlDirectTriSource(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    const auto source = vhdlDirectTriSourceParts(tokens, begin, end);
    return source ? std::optional<std::string>{source->display()} : std::nullopt;
}

void checkVhdlTriStateSharedSource(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t assign = 0; assign + 6 < tokens.size(); ++assign) {
        if (tokens[assign].text != "<=") continue;
        auto end = assign + 1;
        while (end < tokens.size() && tokens[end].text != ";") ++end;
        if (end >= tokens.size() || end < assign + 6 ||
            lower(tokens[end - 2].text) != "else" ||
            lower(tokens[end - 1].text) != "'z'") continue;
        auto when = assign + 1;
        while (when < end && lower(tokens[when].text) != "when") ++when;
        if (when >= end) continue;
        const auto data = vhdlDirectTriSourceParts(tokens, assign + 1, when);
        if (!data) continue;
        auto conditionBegin = when + 1;
        auto conditionEnd = end - 2;
        while (conditionBegin < conditionEnd &&
               tokens[conditionBegin].text == "(" &&
               closeParen(tokens, conditionBegin) + 1 == conditionEnd) {
            ++conditionBegin;
            --conditionEnd;
        }
        auto equal = conditionBegin;
        while (equal < conditionEnd && tokens[equal].text != "=") ++equal;
        if (equal >= conditionEnd) continue;
        const auto left = vhdlDirectTriSourceParts(tokens, conditionBegin, equal);
        const auto right = vhdlDirectTriSourceParts(tokens, equal + 1, conditionEnd);
        const auto binaryLiteral = [&](std::size_t begin, std::size_t finish) {
            if (begin + 1 == finish) {
                const auto value = lower(tokens[begin].text);
                return value == "'0'" || value == "'1'" ||
                       value == "\"0\"" || value == "\"1\"";
            }
            return begin + 2 == finish && tokens[begin].text == "'" &&
                (tokens[begin + 1].text == "0'" || tokens[begin + 1].text == "1'");
        };
        const bool leftLiteral = binaryLiteral(conditionBegin, equal);
        const bool rightLiteral = binaryLiteral(equal + 1, conditionEnd);
        const auto control = rightLiteral ? left : leftLiteral ? right : std::nullopt;
        if (!control || control->base != data->base) continue;
        if (control->select && data->select && *control->select != *data->select)
            continue;
        const auto location = tokens[assign + 1];
        emit(result, "GJB9765.4.6.h", source, location.line, location.column,
             "三态数据端与使能端由同一信号源驱动：" + data->display());
    }
}

void checkVhdlCombinationalTriStateEnable(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    struct Assignment {
        std::string target;
        std::size_t targetToken{};
        std::size_t rhsBegin{};
        std::size_t rhsEnd{};
    };
    struct Driver {
        std::size_t targetToken{};
        std::set<std::string> sources;
        bool hasCombinationalRoot{};
    };

    const std::set<std::string_view> rootOperators{
        "not", "and", "or", "xor", "xnor", "nand", "nor",
        "+", "-", "*", "/", "when"
    };
    const std::set<std::string_view> ignoredIdentifiers{
        "not", "and", "or", "xor", "xnor", "nand", "nor", "when",
        "else", "true", "false", "others"
    };
    const auto stripOuterParentheses = [&](std::size_t& begin, std::size_t& end) {
        while (begin < end && tokens[begin].text == "(" &&
               closeParen(tokens, begin) + 1 == end) {
            ++begin;
            --end;
        }
    };
    const auto hasCombinationalRoot = [&](std::size_t begin, std::size_t end) {
        stripOuterParentheses(begin, end);
        if (begin >= end) return false;
        if (lower(tokens[begin].text) == "not") return true;
        int parentheses = 0;
        for (auto cursor = begin; cursor < end; ++cursor) {
            if (tokens[cursor].text == "(") ++parentheses;
            else if (tokens[cursor].text == ")") --parentheses;
            else if (parentheses == 0 &&
                     rootOperators.contains(lower(tokens[cursor].text))) {
                const auto op = lower(tokens[cursor].text);
                // Native 4.6.i admits binary AST_ADD/SUB (0x3c/0x3d) but
                // not unary AST_POS/NEG (0x43/0x44). After removing outer
                // parentheses, a leading +/- is therefore not a recovered
                // combinational root for this rule.
                if ((op == "+" || op == "-") && cursor == begin) continue;
                return true;
            }
        }
        return false;
    };
    const auto controlSource = [&](std::size_t begin, std::size_t end)
        -> std::optional<std::pair<std::string, std::size_t>> {
        stripOuterParentheses(begin, end);
        auto equal = begin;
        int parentheses = 0;
        for (; equal < end; ++equal) {
            if (tokens[equal].text == "(") ++parentheses;
            else if (tokens[equal].text == ")") --parentheses;
            else if (parentheses == 0 && tokens[equal].text == "=") break;
        }
        if (equal >= end) return std::nullopt;
        const auto left = vhdlDirectTriSource(tokens, begin, equal);
        const auto right = vhdlDirectTriSource(tokens, equal + 1, end);
        const auto literal = [&](std::size_t first, std::size_t last) {
            if (first + 1 == last) {
                const auto value = lower(tokens[first].text);
                return value == "'0'" || value == "'1'";
            }
            return first + 2 == last && tokens[first].text == "'" &&
                (tokens[first + 1].text == "0'" || tokens[first + 1].text == "1'");
        };
        if (right && literal(begin, equal))
            return std::pair{right->substr(0, right->find('(')), equal + 1};
        if (left && literal(equal + 1, end))
            return std::pair{left->substr(0, left->find('(')), begin};
        return std::nullopt;
    };

    for (std::size_t architecture = 0; architecture + 3 < tokens.size(); ++architecture) {
        if (lower(tokens[architecture].text) != "architecture" ||
            lower(tokens[architecture + 2].text) != "of") continue;
        auto architectureEnd = architecture + 4;
        while (architectureEnd < tokens.size() &&
               lower(tokens[architectureEnd].text) != "architecture") ++architectureEnd;

        std::vector<bool> insideProcess(architectureEnd - architecture, false);
        int processDepth = 0;
        for (auto cursor = architecture; cursor < architectureEnd; ++cursor) {
            const auto word = lower(tokens[cursor].text);
            if (word == "process" &&
                !(cursor > architecture && lower(tokens[cursor - 1].text) == "end"))
                ++processDepth;
            insideProcess[cursor - architecture] = processDepth > 0;
            if (word == "process" && cursor > architecture &&
                lower(tokens[cursor - 1].text) == "end" && processDepth > 0)
                --processDepth;
        }

        std::vector<Assignment> assignments;
        for (auto cursor = architecture; cursor + 2 < architectureEnd; ++cursor) {
            if (insideProcess[cursor - architecture] ||
                tokens[cursor].kind != parser::HdlTokenKind::Identifier ||
                tokens[cursor + 1].text != "<=") continue;
            if (cursor > architecture) {
                const auto previous = lower(tokens[cursor - 1].text);
                if (tokens[cursor - 1].text != ";" && tokens[cursor - 1].text != ":" &&
                    previous != "begin") continue;
            }
            auto end = cursor + 2;
            int parentheses = 0;
            for (; end < architectureEnd; ++end) {
                if (tokens[end].text == "(") ++parentheses;
                else if (tokens[end].text == ")") --parentheses;
                else if (parentheses == 0 && tokens[end].text == ";") break;
            }
            if (end >= architectureEnd) continue;
            assignments.push_back({lower(tokens[cursor].text), cursor, cursor + 2, end});
            cursor = end;
        }

        std::map<std::string, Driver> drivers;
        struct TriStateUse { std::string control; std::size_t token; };
        std::vector<TriStateUse> triStateUses;
        for (const auto& assignment : assignments) {
            auto when = assignment.rhsBegin;
            int parentheses = 0;
            for (; when < assignment.rhsEnd; ++when) {
                if (tokens[when].text == "(") ++parentheses;
                else if (tokens[when].text == ")") --parentheses;
                else if (parentheses == 0 && lower(tokens[when].text) == "when") break;
            }
            const bool triState = when < assignment.rhsEnd &&
                assignment.rhsEnd >= when + 3 &&
                lower(tokens[assignment.rhsEnd - 2].text) == "else" &&
                lower(tokens[assignment.rhsEnd - 1].text) == "'z'";
            if (triState) {
                if (const auto control = controlSource(when + 1, assignment.rhsEnd - 2))
                    triStateUses.push_back({control->first, control->second});
                continue;
            }

            Driver driver{assignment.targetToken, {},
                          hasCombinationalRoot(assignment.rhsBegin, assignment.rhsEnd)};
            for (auto rhs = assignment.rhsBegin; rhs < assignment.rhsEnd; ++rhs) {
                if (tokens[rhs].kind != parser::HdlTokenKind::Identifier) continue;
                const auto name = lower(tokens[rhs].text);
                if (ignoredIdentifiers.contains(name) || name == assignment.target) continue;
                driver.sources.insert(name);
            }
            drivers[assignment.target] = std::move(driver);
        }

        const auto origin = [&](std::string current) -> std::optional<std::size_t> {
            std::set<std::string> visited;
            while (visited.insert(current).second) {
                const auto driver = drivers.find(current);
                if (driver == drivers.end()) return std::nullopt;
                if (driver->second.hasCombinationalRoot) return driver->second.targetToken;
                if (driver->second.sources.size() != 1) return std::nullopt;
                current = *driver->second.sources.begin();
            }
            return std::nullopt;
        };
        std::set<std::size_t> reported;
        for (const auto& use : triStateUses) {
            const auto driver = origin(use.control);
            if (!driver || !reported.insert(use.token).second) continue;
            const auto& token = tokens[use.token];
            emit(result, "GJB9765.4.6.i", source, token.line, token.column,
                 "组合逻辑输出 " + tokens[*driver].text + " 被用作三态门使能");
        }
        architecture = architectureEnd == tokens.size() ? architecture : architectureEnd - 1;
    }
}

std::optional<std::string> nativeResetAliasSource(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end) {
    while (begin < end && tokens[begin].text == "(" &&
           closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (nativeDirectIdentifierRhs(tokens, begin, end))
        return tokens[begin].text;
    if (begin >= end || (tokens[begin].text != "!" && tokens[begin].text != "~"))
        return std::nullopt;
    ++begin;
    while (begin < end && tokens[begin].text == "(" &&
           closeParen(tokens, begin) + 1 == end) {
        ++begin;
        --end;
    }
    if (!nativeDirectIdentifierRhs(tokens, begin, end)) return std::nullopt;
    return tokens[begin].text;
}

bool nativeFullCaseHotComment(std::string_view body) {
    std::size_t cursor = 0;
    while (cursor < body.size() && std::isspace(static_cast<unsigned char>(body[cursor])))
        ++cursor;
    constexpr std::array tags{std::string_view{"synopsys"}, std::string_view{"synthesis"}};
    const auto tag = std::ranges::find_if(tags, [&](const auto candidate) {
        return body.substr(cursor).starts_with(candidate);
    });
    if (tag == tags.end()) return false;
    cursor += tag->size();
    if (cursor == body.size() || !std::isspace(static_cast<unsigned char>(body[cursor])))
        return false;
    while (cursor < body.size() && std::isspace(static_cast<unsigned char>(body[cursor])))
        ++cursor;
    return body.substr(cursor).starts_with("full_case");
}

bool nativeExplicitFullCaseAttribute(std::string_view body) {
    std::size_t cursor = 0;
    while (cursor < body.size()) {
        while (cursor < body.size() &&
               (std::isspace(static_cast<unsigned char>(body[cursor])) || body[cursor] == ','))
            ++cursor;
        if (cursor == body.size()) break;
        const auto keyStart = cursor;
        if (body[cursor] == '\\') {
            ++cursor;
            while (cursor < body.size() &&
                   !std::isspace(static_cast<unsigned char>(body[cursor])) &&
                   body[cursor] != ',' && body[cursor] != '=') ++cursor;
        } else {
            while (cursor < body.size() &&
                   (std::isalnum(static_cast<unsigned char>(body[cursor])) ||
                    body[cursor] == '_' || body[cursor] == '$')) ++cursor;
        }
        const auto key = body.substr(keyStart, cursor - keyStart);
        if (key == "full_case" || key == "\\full_case") return true;

        unsigned paren = 0, bracket = 0, brace = 0;
        bool quoted = false, escaped = false;
        for (; cursor < body.size(); ++cursor) {
            const char ch = body[cursor];
            if (quoted) {
                if (escaped) escaped = false;
                else if (ch == '\\') escaped = true;
                else if (ch == '"') quoted = false;
                continue;
            }
            if (ch == '"') { quoted = true; continue; }
            if (ch == '(') ++paren;
            else if (ch == ')' && paren) --paren;
            else if (ch == '[') ++bracket;
            else if (ch == ']' && bracket) --bracket;
            else if (ch == '{') ++brace;
            else if (ch == '}' && brace) --brace;
            else if (ch == ',' && !paren && !bracket && !brace) { ++cursor; break; }
        }
    }
    return false;
}

void checkVerilogFullCaseAttribute(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens) {
    const auto& content = source.content();
    std::string moduleName;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto keyword = lower(tokens[i].text);
        if (keyword == "module" && i + 1 < tokens.size() &&
            tokens[i + 1].kind == parser::HdlTokenKind::Identifier)
            moduleName = tokens[i + 1].text;
        if (keyword == "endmodule") moduleName.clear();
        if (keyword != "case" && keyword != "casex" && keyword != "casez") continue;
        bool attributed = false;

        // One or more explicit attribute blocks immediately attached before
        // the case statement. Attribute-map keys are exact and case-sensitive.
        auto before = tokens[i].offset;
        while (before > 0 && std::isspace(static_cast<unsigned char>(content[before - 1])))
            --before;
        while (before >= 2 && content.substr(before - 2, 2) == "*)") {
            const auto open = content.rfind("(*", before - 2);
            if (open == std::string::npos) break;
            const auto body = content.substr(open + 2, before - open - 4);
            if (nativeExplicitFullCaseAttribute(body)) { attributed = true; break; }
            before = open;
            while (before > 0 && std::isspace(static_cast<unsigned char>(content[before - 1])))
                --before;
        }

        auto headerEnd = tokens[i].offset + tokens[i].text.size();
        std::size_t openParen = i + 1;
        while (openParen < tokens.size() && tokens[openParen].text != "(" &&
               tokens[openParen].line == tokens[i].line) ++openParen;
        if (openParen < tokens.size() && tokens[openParen].text == "(") {
            unsigned depth = 0;
            for (std::size_t j = openParen; j < tokens.size(); ++j) {
                if (tokens[j].text == "(") ++depth;
                else if (tokens[j].text == ")" && depth && --depth == 0) {
                    headerEnd = tokens[j].offset + tokens[j].text.size();
                    break;
                }
            }
        }
        const auto lineEnd = content.find('\n', tokens[i].offset);
        const auto end = lineEnd == std::string::npos ? content.size() : lineEnd;
        const auto slash = content.find("//", headerEnd);
        if (!attributed && slash != std::string::npos && slash < end)
            attributed = nativeFullCaseHotComment(content.substr(slash + 2, end - slash - 2));
        const auto block = content.find("/*", headerEnd);
        if (!attributed && block != std::string::npos && block < end &&
            (slash == std::string::npos || block < slash)) {
            const auto close = content.find("*/", block + 2);
            if (close != std::string::npos)
                attributed = nativeFullCaseHotComment(
                    content.substr(block + 2, close - block - 2));
        }
        if (attributed)
            emit(result, "GJB10157.12.3", source, tokens[i].line, tokens[i].column,
                 "Synopsys full case用于模块" + moduleName + "第" +
                     std::to_string(tokens[i].line) + "行.");
    }
}

struct VerilogFsmDeclaration {
    std::size_t token{};
    bool widthGreaterThanOne{};
};

std::string commaSeparated(const std::vector<std::string>& values) {
    std::ostringstream stream;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) stream << "、";
        stream << values[i];
    }
    return stream.str();
}

std::optional<VerilogFsmDeclaration> boundedVerilogFsmDeclaration(
    const std::vector<parser::HdlToken>& tokens,
    const VerilogFsmStateCountCandidate& candidate) {
    std::optional<VerilogFsmDeclaration> result;
    for (std::size_t name = 0; name < candidate.caseToken && name < tokens.size(); ++name) {
        if (tokens[name].kind != parser::HdlTokenKind::Identifier ||
            tokens[name].text != candidate.control) continue;

        std::size_t begin = name;
        while (begin > 0 && tokens[begin - 1].text != ";") --begin;
        std::size_t end = name;
        while (end < tokens.size() && tokens[end].text != ";") ++end;
        if (end == tokens.size()) continue;

        bool declaration = false;
        bool integer = false;
        for (auto i = begin; i < name; ++i) {
            const auto word = lower(tokens[i].text);
            if (word == "reg" || word == "logic" || word == "bit") declaration = true;
            if (word == "integer") { declaration = true; integer = true; }
            if (declaration && (tokens[i].text == "=" || tokens[i].text == "<=")) {
                declaration = false;
                break;
            }
        }
        if (!declaration) continue;

        bool widthResolved = integer;
        bool widthGreaterThanOne = integer;
        for (auto i = begin; i + 4 < name; ++i) {
            if (tokens[i].text != "[" || tokens[i + 2].text != ":" ||
                tokens[i + 4].text != "]" ||
                tokens[i + 1].kind != parser::HdlTokenKind::Number ||
                tokens[i + 3].kind != parser::HdlTokenKind::Number) continue;
            unsigned left = 0, right = 0;
            const auto leftText = tokens[i + 1].text;
            const auto rightText = tokens[i + 3].text;
            const auto leftResult = std::from_chars(leftText.data(), leftText.data() + leftText.size(), left);
            const auto rightResult = std::from_chars(rightText.data(), rightText.data() + rightText.size(), right);
            if (leftResult.ec != std::errc{} || leftResult.ptr != leftText.data() + leftText.size() ||
                rightResult.ec != std::errc{} || rightResult.ptr != rightText.data() + rightText.size())
                continue;
            widthResolved = true;
            widthGreaterThanOne = left != right;
            break;
        }
        if (!widthResolved) {
            // A scalar reg/logic/bit is the one-bit case excluded by the native
            // worker. More than two distinct source states prove a wider
            // representation even when its typedef is outside this adapter.
            widthResolved = true;
            widthGreaterThanOne = candidate.sourceStates.size() > 2;
        }
        VerilogFsmDeclaration found{name, widthGreaterThanOne};
        if (result && result->token != found.token) return std::nullopt;
        result = found;
    }
    return result;
}

enum class VerilogFsmSafeDirective { Missing, Safe, Disabled };

VerilogFsmSafeDirective nativeVerilogFsmSafeDirective(
    const core::SourceFile& source, const parser::HdlToken& declaration) {
    const auto& content = source.content();
    if (declaration.offset >= content.size()) return VerilogFsmSafeDirective::Missing;

    auto lineStart = content.rfind('\n', declaration.offset);
    lineStart = lineStart == std::string::npos ? 0 : lineStart + 1;
    auto previousStart = lineStart == 0 ? 0 : content.rfind('\n', lineStart - 2);
    previousStart = previousStart == std::string::npos ? 0 : previousStart + 1;
    auto lineEnd = content.find('\n', declaration.offset);
    lineEnd = lineEnd == std::string::npos ? content.size() : lineEnd;
    const auto window = content.substr(previousStart, lineEnd - previousStart);

    // Parse only live attribute tokens immediately attached to this
    // declaration. A raw regex also matched commented-out attributes and
    // attributes belonging to a preceding, unrelated declaration.
    const auto tokensPtr = standardTokensView(source);
    const auto& tokens = *tokensPtr;
    const auto position = std::ranges::find_if(tokens, [&](const auto& token) {
        return token.offset == declaration.offset;
    });
    if (position != tokens.end()) {
        auto start = static_cast<std::size_t>(position - tokens.begin());
        while (start > 0 && tokens[start].text != "reg" && tokens[start].text != "logic" &&
               tokens[start].text != "bit" && tokens[start].text != "integer" &&
               tokens[start - 1].text != ";") --start;
        auto attributeStart = start;
        while (attributeStart >= 2 && tokens[attributeStart - 1].text == ")" &&
               tokens[attributeStart - 2].text == "*") {
            auto open = attributeStart - 2;
            while (open > 0 && !(tokens[open - 1].text == "(" && tokens[open].text == "*")) --open;
            if (open == 0) break;
            attributeStart = open - 1;
        }
        bool safe = false, disabled = false;
        for (auto at = attributeStart; at + 2 < start; ++at) {
            if (tokens[at + 1].text != "=" ||
                tokens[at + 2].kind != parser::HdlTokenKind::String) continue;
            const auto& quoted = tokens[at + 2].text;
            const auto value = quoted.size() >= 2 ? quoted.substr(1, quoted.size() - 2) : "";
            if (tokens[at].text == "fsm_encoding") {
                disabled |= value == "none";
                safe |= value.find("safe") != std::string::npos;
            } else if (tokens[at].text == "fsm_safe_state") {
                // AMD UG901: these four exact values request recovery logic.
                safe |= value == "auto_safe_state" || value == "reset_state" ||
                        value == "power_on_state" || value == "default_state";
            }
        }
        if (disabled) return VerilogFsmSafeDirective::Disabled;
        if (safe) return VerilogFsmSafeDirective::Safe;
    }

    static const std::regex synEncoding(
        R"(^\s*synthesis\s*(syn_encoding)?\s*=\s*".*safe.*"\s*$)",
        std::regex::ECMAScript | std::regex::icase);
    static const std::regex safeState(
        R"(^\s*(synthesis)?\s*fsm_safe_state\s*=\s*".*state.*"\s*$)",
        std::regex::ECMAScript | std::regex::icase);
    const auto accepts = [&](std::string_view body) {
        const std::string text(body);
        return std::regex_match(text, synEncoding) || std::regex_match(text, safeState);
    };
    for (std::size_t at = 0; at < window.size();) {
        const auto lineComment = window.find("//", at);
        const auto blockComment = window.find("/*", at);
        const auto next = std::min(lineComment == std::string::npos ? window.size() : lineComment,
                                   blockComment == std::string::npos ? window.size() : blockComment);
        if (next == window.size()) break;
        if (next == lineComment) {
            const auto end = window.find('\n', next + 2);
            const auto finish = end == std::string::npos ? window.size() : end;
            if (accepts(std::string_view(window).substr(next + 2, finish - next - 2)))
                return VerilogFsmSafeDirective::Safe;
            at = finish;
        } else {
            const auto end = window.find("*/", next + 2);
            if (end == std::string::npos) break;
            if (accepts(std::string_view(window).substr(next + 2, end - next - 2)))
                return VerilogFsmSafeDirective::Safe;
            at = end + 2;
        }
    }
    return VerilogFsmSafeDirective::Missing;
}

void runExpandedAsyncResetProjectPass(AnalysisResult& result,
    std::span<const core::SourceFile> sources,
    const FrontendInputMap& inputs) {
    std::vector<ExpandedAsyncResetFile> asyncResetFiles;
    std::vector<std::optional<parser::FrontendSourceView>> fallbackViews;
    if (!activeStandardEvalCache) fallbackViews.resize(sources.size());
    asyncResetFiles.reserve(sources.size());
    for (std::size_t idx = 0; idx < sources.size(); ++idx) {
        const auto& original = sources[idx];
        if (original.language() != core::HdlLanguage::Verilog &&
            original.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto found = inputs.find(&original);
        if (found == inputs.end() || !found->second) continue;
        std::optional<parser::FrontendSourceView> dummy;
        auto& fb = fallbackViews.empty() ? dummy : fallbackViews[idx];
        const auto& view = cachedFrontendSourceView(original, *found->second, fb);
        if (!view.admitted()) continue;
        const auto& source = view.input();
        auto tokensPtr = standardTokensView(source);
        auto units = *parser::parseDesignUnitsView(source);
        asyncResetFiles.push_back({&source, &view, idx, std::move(tokensPtr), std::move(units)});
    }
    if (!asyncResetFiles.empty()) {
        checkCombinationalOutputUsedAsAsyncResetProject(result, asyncResetFiles);
    }
}

detail::VerilogProjectParamEnvs buildExpandedVerilogParamEnvs(
    std::span<const core::SourceFile> sources, const AnalysisOptions& options,
    const FrontendInputMap& inputs) {
    std::vector<std::optional<parser::FrontendSourceView>> fallbackViews;
    if (!activeStandardEvalCache) fallbackViews.resize(sources.size());
    std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>> projectTokenOwners;
    std::vector<const std::vector<parser::HdlToken>*> projectTokenPtrs;
    projectTokenOwners.reserve(sources.size());
    projectTokenPtrs.reserve(sources.size());
    for (std::size_t idx = 0; idx < sources.size(); ++idx) {
        const auto& original = sources[idx];
        if (original.language() != core::HdlLanguage::Verilog &&
            original.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto found = inputs.find(&original);
        if (found == inputs.end() || !found->second) continue;
        std::optional<parser::FrontendSourceView> dummy;
        auto& fb = fallbackViews.empty() ? dummy : fallbackViews[idx];
        const auto& view = cachedFrontendSourceView(original, *found->second, fb);
        if (!view.admitted()) continue;
        auto tokPtr = standardTokensView(view.input());
        projectTokenPtrs.push_back(tokPtr.get());
        projectTokenOwners.push_back(std::move(tokPtr));
    }
    const std::optional<std::string> configuredTop =
        options.topModule ? std::optional<std::string>(configuredVerilogTop(*options.topModule)) : std::nullopt;
    return detail::VerilogProjectParamEnvs::build(projectTokenPtrs, configuredTop);
}

void checkExpandedClockAndResetRules(AnalysisResult& result,
    std::span<const core::SourceFile> sources,const AnalysisOptions& options,
    const FrontendInputMap& inputs,
    bool runProjectAsyncResetPass = true) {
    SvPackageSymbolIndex projectPackages;
    {
        std::vector<std::optional<parser::FrontendSourceView>> pkgFallbackViews;
        if (!activeStandardEvalCache) pkgFallbackViews.resize(sources.size());
        for (std::size_t idx = 0; idx < sources.size(); ++idx) {
            const auto& original = sources[idx];
            if (original.language() != core::HdlLanguage::Verilog &&
                original.language() != core::HdlLanguage::SystemVerilog) continue;
            const auto found = inputs.find(&original);
            if (found == inputs.end() || !found->second) continue;
            std::optional<parser::FrontendSourceView> dummy;
            auto& fb = pkgFallbackViews.empty() ? dummy : pkgFallbackViews[idx];
            const auto& view = cachedFrontendSourceView(original, *found->second, fb);
            if (!view.admitted()) continue;
            const auto tokPtr = standardTokensView(view.input());
            collectSvPackageSymbols(*tokPtr, projectPackages);
        }
    }
    std::vector<ExpandedAsyncResetFile> asyncResetFiles;
    std::vector<std::optional<parser::FrontendSourceView>> retainedViews;
    if (runProjectAsyncResetPass) {
        retainedViews.reserve(sources.size());
        asyncResetFiles.reserve(sources.size());
    }
    forExpandedRuleRoots(result,sources,inputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        AnalysisResult model;
        model.structure=*parser::parseDesignUnitsView(source);
        for(auto& timing:parser::extractTimingInfo(source))mergeTimingInfo(model,std::move(timing));
        const auto tokensPtr=standardTokensView(source);
        const auto& tokens=*tokensPtr;
        checkRegisterOutputUsedAsClock(model, source);
        checkSequentiallyGeneratedAsyncReset(model, source, tokens);
        checkFlipFlopAsyncResetCoverage(model, source, tokens, &projectPackages);
        checkResetConditionEdgePolarity(model, source, tokens);
        checkAsyncResetConnectedToNonResetUse(model, source, tokens);
        checkSynchronousUseOfAsynchronousReset(model, source, tokens);
        checkClockUsedAsData(model, source, tokens);
        checkCombinationalOutputUsedAsClock(model, source, tokens);
        checkMixedClockEdges(model, source, tokens);
        checkGatedClocks(model, source, tokens);
        checkMultipleClockDomains(model, source, tokens, options);
        checkMixedAsynchronousSetReset(model, source, tokens);
        result.violations.insert(result.violations.end(),
            std::make_move_iterator(model.violations.begin()),
            std::make_move_iterator(model.violations.end()));
        if (runProjectAsyncResetPass) {
            retainedViews.emplace_back(input.view);
            asyncResetFiles.push_back({&retainedViews.back()->input(), &*retainedViews.back(),
                                       input.inputOrdinal, tokensPtr, std::move(model.structure)});
        }
    });
    if (runProjectAsyncResetPass && !asyncResetFiles.empty()) {
        checkCombinationalOutputUsedAsAsyncResetProject(result, asyncResetFiles);
    }
}

void checkExpandedControlAndSubprogramRules(AnalysisResult& result,
    std::span<const core::SourceFile> sources,const AnalysisOptions& options,
    const FrontendInputMap& inputs,
    const std::vector<Violation>* inheritedFacts = nullptr,
    const parser::ParseCacheState* sharedParseParent = nullptr,
    const StandardEvalCacheState* sharedEvalParent = nullptr,
    const detail::VerilogProjectParamEnvs* prebuiltParamEnvs = nullptr) {
    (void)options;
    std::optional<ExpandedWidthProject> widthProjectFallback;
    const auto& widthProject = cachedExpandedWidthProject(sources, inputs, widthProjectFallback);

    // M2-03 / C-CL04: Pre-index frozen generic semantic facts by inputOrdinal ONCE
    // from an explicit immutable snapshot (when provided) instead of reading a mutating
    // or empty worker-local result.violations, guaranteeing 100% identical A-7-1
    // (GJB10157.7.2.3) results across 1, 2, 8, and default thread counts.
    const auto& factSource = inheritedFacts ? *inheritedFacts : result.violations;
    std::unordered_map<std::size_t, std::vector<Violation>> inheritedByOrdinal;
    for (const auto& violation : factSource) {
        if (!violation.identity || violation.identity->producer != violation.ruleId) continue;
        auto parsed = violation;
        parsed.file = violation.identity->parsedLocation.file;
        parsed.line = violation.identity->parsedLocation.line;
        parsed.column = violation.identity->parsedLocation.column;
        inheritedByOrdinal[violation.identity->inputOrdinal].push_back(std::move(parsed));
    }

    struct AdmittedRoot {
        std::size_t inputOrdinal{0};
        const parser::FrontendSourceView* view{nullptr};
    };
    std::vector<AdmittedRoot> roots;
    roots.reserve(sources.size());
    std::vector<std::optional<parser::FrontendSourceView>> fallbackViews;
    if (!activeStandardEvalCache) fallbackViews.resize(sources.size());
    for (std::size_t idx = 0; idx < sources.size(); ++idx) {
        const auto& original = sources[idx];
        if (original.language() != core::HdlLanguage::Verilog &&
            original.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto found = inputs.find(&original);
        if (found == inputs.end() || !found->second) continue;
        std::optional<parser::FrontendSourceView> dummy;
        auto& fb = fallbackViews.empty() ? dummy : fallbackViews[idx];
        const auto& view = cachedFrontendSourceView(original, *found->second, fb);
        if (!view.admitted()) continue;
        roots.push_back(AdmittedRoot{idx, &view});
    }

    std::optional<detail::VerilogProjectParamEnvs> localParamEnvs;
    if (!prebuiltParamEnvs) {
        std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>> projectTokenOwners;
        std::vector<const std::vector<parser::HdlToken>*> projectTokenPtrs;
        projectTokenOwners.reserve(roots.size());
        projectTokenPtrs.reserve(roots.size());
        for (const auto& root : roots) {
            auto tokPtr = standardTokensView(root.view->input());
            projectTokenPtrs.push_back(tokPtr.get());
            projectTokenOwners.push_back(std::move(tokPtr));
        }
        const std::optional<std::string> configuredTop =
            options.topModule ? std::optional<std::string>(configuredVerilogTop(*options.topModule)) : std::nullopt;
        localParamEnvs = detail::VerilogProjectParamEnvs::build(projectTokenPtrs, configuredTop);
    }
    const auto& projectParamEnvs = prebuiltParamEnvs ? *prebuiltParamEnvs : *localParamEnvs;

    auto processRoot = [&](const AdmittedRoot& root, AnalysisResult& out) {
        const auto& view = *root.view;
        const auto& source = view.input();
        const auto tokensPtr = standardTokensView(source);
        const auto& tokens = *tokensPtr;
        AnalysisResult model;
        model.structure = *parser::parseDesignUnitsView(source);
        for (auto& timing : parser::extractTimingInfo(source)) mergeTimingInfo(model, std::move(timing));
        if (const auto it = inheritedByOrdinal.find(root.inputOrdinal); it != inheritedByOrdinal.end()) {
            model.violations = it->second;
        }
        const auto inherited = model.violations.size();
        checkLatchMixedWithCombinationalLogic(model, source, tokens);
        checkCombinationalTristateEnable(model, source, tokens, widthProject);
        checkInternalVerilogTristate(model, source, tokens);
        checkAlwaysIfElseNative(model, source, tokens);
        checkDefinitelyEmptyVerilogFor(model, source, tokens);
        checkForBodyRuntimeArithmetic(model, source, tokens);
        checkForHeaderConsistency(model, source, tokens);
        checkResetBranchInsideFor(model, source, tokens);
        for (const auto index : VerilogMultipleReset(tokens).violatingAlwaysIndices())
            emit(model, "GJB10157.6.2.10", source, tokens[index].line,
                 tokens[index].column,
                 "同一 always 过程的事件列表含多个显式复位/置位条件，应只使用一个复位信号");
        for (const auto index : VerilogSizedLiteral(tokens).violatingLiteralIndices())
            emit(model, "GJB10157.8.9", source, tokens[index].line,
                 tokens[index].column,
                 "数值常量缺少显式正位宽或 b/o/d/h 进制标记");
        for (const auto index : VerilogSizedLiteral(tokens).overflowingLiteralIndices())
            emit(model, "GJB10157.8.6", source, tokens[index].line,
                 tokens[index].column,
                 "显式位宽小于字面量所需位数（二进制前导零及未知位计入位数）");
        for (const auto index : detail::VerilogOverrideAssignments(tokens, &projectParamEnvs).find())
            emit(model, "GJB10157.9.1.5", source,
                 tokens[index].line, tokens[index].column,
                 "同一控制路径中对相同信号位重复赋值，后一次赋值覆盖前一次");
        for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
            if ((tokens[i].text != "always" &&
                 tokens[i].text != "always_ff") ||
                tokens[i + 1].text != "@" ||
                tokens[i + 2].text != "(") continue;
            const auto close = closeParen(tokens, i + 2);
            if (close == tokens.size()) continue;
            const bool hasEventOp = std::ranges::any_of(
                tokens.begin() + static_cast<std::ptrdiff_t>(i + 3),
                tokens.begin() + static_cast<std::ptrdiff_t>(close),
                [](const auto& token) {
                    return token.text == "|" || token.text == "||" ||
                           token.text == "&" || token.text == "^" ||
                           token.text == "^~" || token.text == "~^";
                });
            if (hasEventOp)
                emit(model, "GJB10157.9.2.5", source,
                     tokens[i].line, tokens[i].column,
                     "显式敏感列表使用了按位或逻辑连接符，应使用 or 或逗号分隔");
            i = close;
        }
        const VerilogConstantExpressions activeConstants(tokens);
        for (const auto index :
             VerilogCaseLabels(tokens, activeConstants).runtimeLabelIndices())
            emit(model, "GJB10157.9.2.6", source,
                 tokens[index].line, tokens[index].column,
                 "case 分支标签包含运行时变量，必须使用常量选择值");
        for (const auto index : verilogRepeatRuntimeDependencies(
                 source, tokens, activeConstants))
            emit(model, "GJB10157.9.3.6", source,
                 tokens[index].line, tokens[index].column,
                 "避免在repeat语句表达式中使用变量.");
        const auto recursion = detail::functionRecursion(source, tokens);
        for (const auto& cycle : recursion.cycles) {
            if (cycle.functions.empty()) continue;
            const auto function = cycle.functions.front();
            const auto index = recursion.functions[function].nameToken;
            std::string message = "禁止调用递归函数.函数";
            for (std::size_t i = 0; i < cycle.functions.size(); ++i) {
                const auto& item = recursion.functions[cycle.functions[i]];
                auto functionName = item.name;
                if (!functionName.empty() && functionName.front() == '\\')
                    functionName.erase(functionName.begin());
                if (i != 0) message += "、";
                message += item.moduleName + "/" + functionName;
            }
            message += cycle.functions.size() == 1 ? "存在递归调用" : "组成递归调用";
            emit(model, "GJB10157.9.3.5", source,
                 tokens[index].line, tokens[index].column,
                 message);
        }
        if (recursion.incomplete) {
            std::string reasonCode;
            std::string detailMsg;
            const std::string fileLabel = core::pathToUtf8(source.path().filename());
            if (recursion.ffiFailed) {
                reasonCode = "rust_graph_cycles_ffi_failed";
                detailMsg = "文件 " + fileLabel + " 递归图分析 FFI 执行异常：" +
                    (recursion.ffiErrorDetail.empty() ? "返回空指针或不一致结构" : recursion.ffiErrorDetail);
            } else if (recursion.nodeLimitExceeded) {
                reasonCode = "node_limit_exceeded";
                detailMsg = "文件 " + fileLabel + " 函数调用图节点数(" +
                    std::to_string(recursion.nodeCount) + ")超过上限 " +
                    std::to_string(recursion.nodeLimit) + "，递归检查已截断，需人工复核";
            } else if (recursion.unresolvedCallee) {
                reasonCode = "unresolved_callee";
                detailMsg = "文件 " + fileLabel + " 存在未解析的外部/限定或宏函数调用，递归检查未覆盖全部调用路径，需人工复核";
            } else if (recursion.unsupportedConstruct) {
                reasonCode = "unsupported_construct";
                detailMsg = "文件 " + fileLabel + " 含 class/extern/pure virtual 函数结构，超出静态递归检查范围，需人工复核";
            } else {
                reasonCode = "syntax_truncated";
                detailMsg = "文件 " + fileLabel + " 函数或模块语法边界未闭合，递归检查未完成，需人工复核";
            }
            auto& note = out.incompleteRuleNotes["GJB10157.9.3.5"];
            if (note.reasonCode.empty() || reasonCode == "rust_graph_cycles_ffi_failed" || reasonCode == "node_limit_exceeded") {
                note.reasonCode = reasonCode;
            } else if (note.reasonCode.find(reasonCode) == std::string::npos) {
                note.reasonCode += "," + reasonCode;
            }
            if (note.detail.empty()) {
                note.detail = detailMsg;
            } else if (note.detail.find(detailMsg) == std::string::npos) {
                note.detail += "；" + detailMsg;
            }
        }
        for (const auto index :
             VerilogIndexChecks(source, tokens).complexIndexIndices())
            emit(model, "GJB10157.9.4.10", source,
                 tokens[index].line, tokens[index].column,
                 "建议数组索引为简单的信号，避免使用表达式");
        for (const auto index : functionNonblockingAssignments(tokens))
            emit(model, "GJB10157.9.4.3", source,
                 tokens[index].line, tokens[index].column,
                 "禁止在function语句中使用非阻塞赋值.");
        for (const auto& write : detail::globalRegBlockingWrites(tokens)) {
            const auto& token = tokens[write.token];
            emit(model, "GJB10157.9.4.4", source, token.line, token.column,
                 std::string{write.function ? "在function语句中，禁止对全局信号" :
                                              "在task语句中，禁止对全局信号"} +
                     write.signal + "进行赋值");
        }
        for (const auto& mismatch : detail::functionReturnWidthMismatches(tokens)) {
            const auto& token = tokens[mismatch.token];
            emit(model, "GJB10157.9.4.5", source, token.line, token.column,
                 "在function语句中，返回值的位宽" +
                     std::to_string(mismatch.returnWidth) +
                     "与输入信号的位宽" + std::to_string(mismatch.inputWidth) +
                     "不一致");
        }
        for (const auto& mismatch : detail::taskArgumentWidthMismatches(tokens)) {
            const auto& token = tokens[mismatch.token];
            emit(model, "GJB10157.9.4.6", source, token.line, token.column,
                 "task语句，输入信号的位宽" + std::to_string(mismatch.leftWidth) +
                     "与输出信号的位宽" + std::to_string(mismatch.rightWidth) +
                     "不一致" +
                     (mismatch.direction == detail::TaskBindingDirection::Input ?
                          "，任务输入：" : "，任务输出：") +
                     mismatch.formalName);
        }
        expressionChecks(model, source, tokens, false, &view);
        unsigned activeModuleDepth = 0;
        unsigned activeTaskDepth = 0;
        unsigned activeSubprogramDepth = 0;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const auto& token = tokens[i];
            if (token.kind == parser::HdlTokenKind::Identifier) {
                if (token.text == "module" || token.text == "macromodule" ||
                    token.text == "interface" || token.text == "program") {
                    ++activeModuleDepth;
                } else if (token.text == "endmodule" ||
                           token.text == "endinterface" ||
                           token.text == "endprogram") {
                    if (activeModuleDepth != 0) --activeModuleDepth;
                    activeTaskDepth = 0;
                    activeSubprogramDepth = 0;
                } else if (token.text == "task") {
                    ++activeTaskDepth;
                    ++activeSubprogramDepth;
                } else if (token.text == "function") {
                    ++activeSubprogramDepth;
                } else if (token.text == "endtask") {
                    if (activeTaskDepth != 0) --activeTaskDepth;
                    if (activeSubprogramDepth != 0) --activeSubprogramDepth;
                } else if (token.text == "endfunction" &&
                           activeSubprogramDepth != 0) {
                    --activeSubprogramDepth;
                }
            }
            const bool assignmentDelay = i > 0 &&
                (tokens[i - 1].text == "=" ||
                 tokens[i - 1].text == "<=");
            if (activeTaskDepth != 0 && token.text == "#" &&
                !assignmentDelay) {
                emit(model, "GJB10157.9.4.1", source, token.line, token.column,
                     "task 中使用了前置 # 延时控制语句");
            }
            if (activeTaskDepth != 0 && token.text == "@" &&
                !assignmentDelay &&
                !(i > 0 && tokens[i - 1].kind == parser::HdlTokenKind::Identifier &&
                  tokens[i - 1].text == "always")) {
                emit(model, "GJB10157.9.4.1", source, token.line, token.column,
                     "task 中使用了事件控制语句 @");
            }
            if (activeTaskDepth != 0 &&
                token.kind == parser::HdlTokenKind::Identifier &&
                token.text == "wait" &&
                i + 1 < tokens.size() && tokens[i + 1].text == "(") {
                emit(model, "GJB10157.9.4.1", source, token.line, token.column,
                     "task 中使用了 wait 等待控制语句");
            }
            if (token.text == "initial" &&
                token.kind == parser::HdlTokenKind::Identifier &&
                activeModuleDepth != 0 && activeSubprogramDepth == 0) {
                emit(model, "GJB10157.9.4.2", source, token.line, token.column,
                     "禁止使用initial语句");
            }
        }

        const auto outFirst = out.violations.size();
        out.violations.insert(out.violations.end(),
            std::make_move_iterator(model.violations.begin() + static_cast<std::ptrdiff_t>(inherited)),
            std::make_move_iterator(model.violations.end()));
        for (auto at = outFirst; at < out.violations.size(); ++at) {
            auto& violation = out.violations[at];
            const auto mapped = view.reportLocation(violation.line, violation.column);
            violation.identity = DiagnosticIdentity{
                root.inputOrdinal, "expanded:" + violation.ruleId, at - outFirst,
                {view.input().path(), violation.line, violation.column, 0}, !mapped.exactToken};
            violation.file = mapped.location.file;
            violation.line = mapped.location.line;
            violation.column = mapped.location.column;
        }
    };

    const std::size_t workers = std::min<std::size_t>(roots.size(), effectiveEvalWorkerThreads());
    if (roots.size() >= 4 && workers >= 2) {
        std::vector<AnalysisResult> perRoot(roots.size());
        std::atomic<std::size_t> nextRoot{0};
        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (std::size_t w = 0; w < workers; ++w) {
            threads.emplace_back([&] {
                parser::ParseCacheScope workerParseCache(sharedParseParent);
                StandardEvalCacheScope workerEvalCache(sharedEvalParent);
                for (;;) {
                    const auto slot = nextRoot.fetch_add(1, std::memory_order_relaxed);
                    if (slot >= roots.size()) break;
                    processRoot(roots[slot], perRoot[slot]);
                }
            });
        }
        for (auto& t : threads) t.join();
        for (auto& batch : perRoot) {
            result.violations.insert(result.violations.end(),
                                     std::make_move_iterator(batch.violations.begin()),
                                     std::make_move_iterator(batch.violations.end()));
            for (const auto& [clauseId, inc] : batch.incompleteRuleNotes) {
                auto& dst = result.incompleteRuleNotes[clauseId];
                if (dst.reasonCode.empty() || inc.reasonCode == "node_limit_exceeded") {
                    dst.reasonCode = inc.reasonCode;
                } else if (!inc.reasonCode.empty() && dst.reasonCode.find(inc.reasonCode) == std::string::npos) {
                    dst.reasonCode += "," + inc.reasonCode;
                }
                if (dst.detail.empty()) {
                    dst.detail = inc.detail;
                } else if (!inc.detail.empty() && dst.detail.find(inc.detail) == std::string::npos) {
                    dst.detail += "；" + inc.detail;
                }
            }
        }
    } else {
        for (const auto& root : roots) {
            processRoot(root, result);
        }
    }
}

void checkExpandedPortAndTopRules(AnalysisResult& result,
    std::span<const core::SourceFile> sources,const AnalysisOptions& options,
    const FrontendInputMap& inputs) {
    AnalysisResult project;
    std::map<std::size_t,std::pair<std::size_t,std::size_t>> ranges;
    bool complete=true;
    for(const auto& source:sources) {
        if(source.language()!=core::HdlLanguage::Verilog &&
           source.language()!=core::HdlLanguage::SystemVerilog)continue;
        const auto found=inputs.find(&source);
        if(found==inputs.end()||!found->second||!found->second->issues.empty())complete=false;
    }
    forExpandedRuleRoots(result,sources,inputs,[&](const ExpandedRuleInput& input) {
        auto units=parser::parseDesignUnits(input.source);
        ranges.emplace(input.inputOrdinal,std::pair{project.structure.size(),units.size()});
        for(auto& unit:units)project.structure.push_back(std::move(unit));
    });
    // Reuse core resolution over all roots, rather than treating every
    // individually expanded file as a top. Generic findings stay in this
    // private model and are not emitted again as standard diagnostics.
    if(complete)analyzeProjectStructure(project,options);
    forExpandedRuleRoots(result,sources,inputs,[&](const ExpandedRuleInput& input) {
        const auto& source=input.source;
        const auto tokensPtr=standardTokensView(source);
        const auto& tokens=*tokensPtr;
        const auto [first,size]=ranges.at(input.inputOrdinal);
        AnalysisResult model;
        model.structure.assign(project.structure.begin()+static_cast<std::ptrdiff_t>(first),
            project.structure.begin()+static_cast<std::ptrdiff_t>(first+size));
        for(const auto& unit:model.structure) {
            for(const auto& instance:unit.instances) {
                // Native AST_CELL: one finding per positional cell, and one
                // per argument whose first child has a known non-admitted
                // expression root. Empty/unknown connections remain excluded.
                if(instance.hasPositionalConnections)
                    emit(model,"GJB10157.5.2.9",source,instance.location.line,1,
                        "实例"+instance.name+"未使用命名关联端口映射连接");
                for(const auto& connection:instance.namedConnections)
                    if(connection.actualExpression)
                        emit(model,"GJB10157.5.3.1",source,connection.actualLocation.line,1,
                            "端口例化时禁止使用表达式");
                for(const auto& connection:instance.positionalConnections)
                    if(connection.actualExpression)
                        emit(model,"GJB10157.5.3.1",source,connection.location.line,1,
                            "端口例化时禁止使用表达式");
            }
        }
        if(complete) {
            checkTopLevelVerilogPortTypes(model,source,tokens,options);
            checkTopLevelVerilogGlueLogic(model,source,tokens,options);
            checkNonTopVerilogHierarchyLogic(model,source,tokens,options,input.view);
        }
        checkRegisteredVerilogModuleOutputs(model,source,tokens);
        for(auto& finding:model.violations)result.violations.push_back(std::move(finding));
    });
}

void directChecks(AnalysisResult& result, const core::SourceFile& source,
                  std::string_view standardId, const AnalysisOptions& options,
                  const parser::FrontendPreprocessorResult* expandedFrontend,
                  const std::map<std::string,std::size_t>& frontendModules,
                  bool frontendModuleIndexKnown,
                  const std::vector<Violation>& frozenGenericFacts,
                  const detail::VhdlTriStateProjectContext* vhdlTriStateProjectCtx = nullptr,
                  const parser::VhdlProjectTypeContext* vhdlTypeCtx = nullptr) {
    const bool vhdl = standardId == "GJB9765-2020";
    const auto lines = linesOf(source.content());
    const auto tokensPtr = standardTokensView(source);
    const auto& tokens = *tokensPtr;
    // Keep one configured preprocessing result for every Verilog rule whose
    // native input is a frontend AST. Raw physical-line predicates continue
    // to use source/tokens below. VHDL does not consume this Verilog branch.
    auto preprocessed = parser::preprocess(
        source, {options.includeDirectories, options.defines},expandedFrontend);
    const auto activeTokensPtr = preprocessed.issues.empty()
        ? standardTokensView(preprocessed.source)
        : std::shared_ptr<const std::vector<parser::HdlToken>>{};
    static const std::vector<parser::HdlToken> kEmptyStandardTokens;
    const auto& activeTokens = activeTokensPtr ? *activeTokensPtr : kEmptyStandardTokens;
    if (expandedFrontend) {
        const auto& frontend=*expandedFrontend;
        for (const auto& issue:frontend.issues) {
            if(std::any_of(result.violations.begin(),result.violations.end(),[&](const auto& item) {
                return item.ruleId==issue.ruleId && item.file==issue.location.file &&
                    item.line==issue.location.line && item.column==issue.location.column;
            })) continue;
            result.violations.push_back({issue.ruleId,Severity::Error,issue.message,
                "无法可靠建立宏展开及包含文件后的前端输入。",
                "检查宏定义、实参和 include 路径；行号 0 表示尚无可靠的精确位置。",
                issue.location.file,issue.location.line,issue.location.column,std::nullopt,std::nullopt});
        }
        if (frontend.issues.empty()) {
            const auto expandedTokensPtr = standardTokensView(frontend.source);
            const auto& expandedTokens = *expandedTokensPtr;
            const auto shape=scanVerilogNamingShape(frontend.source,expandedTokens);
            // Count expanded owners across every source in this analysis, not
            // the raw structure or just this physical root. Include files and
            // macro-generated modules participate in the same name groups.
            const auto& modules=frontendModules;
            // Native 5.2.15 uses its own declaration-family boundary. Preserve
            // that selector while changing only the configured frontend input.
            for(const auto& declaration:VerilogNamingDeclarations(frontend.source,expandedTokens).collect()) {
                const auto owner=modules.find(declaration.moduleName);
                if(!frontendModuleIndexKnown || owner==modules.end() || owner->second!=1) continue;
                if(checkVerilogNamingStyle(declaration.normalizedName,declaration.subject)!=true) continue;
                const auto& token=expandedTokens[declaration.tokenIndex];
                emitAtLocation(result,"GJB10157.5.2.15",frontend.origin(token.line),
                    declaration.normalizedName+(declaration.subject==VerilogNamingSubject::WireLike ?
                        ":建议变量的命名中字母全部采用小写或者仅首字母大写" : ":建议常量的命名中字母全部采用大写"));
            }
            const auto caseStart=result.violations.size();
            if (frontendModuleIndexKnown)
                caseOnlyDeclarationChecks(result,frontend.source,expandedTokens,shape,modules);
            for(auto index=caseStart;index<result.violations.size();++index) {
                const auto at=frontend.origin(result.violations[index].line);
                result.violations[index].file=at.file;result.violations[index].line=at.line;
                result.violations[index].column=1;
            }
            for (const auto& declaration:shape.declarations) {
                if(!frontendModuleIndexKnown) continue;
                const auto module=modules.find(declaration.moduleName);
                if(module==modules.end() || module->second!=1) continue;
                const auto& token=expandedTokens[declaration.tokenIndex];
                const auto at=frontend.origin(token.line); // Native records have no column.
                if(checkVerilogPowerName(declaration.normalizedName,declaration.subject)==true)
                    emitAtLocation(result,"GJB10157.5.2.4",at,"禁止使用"+declaration.normalizedName+"命名");
                if(declaration.subject!=VerilogNamingShapeSubject::Function &&
                   checkVerilogNameLength(declaration.normalizedName)==true)
                    emitAtLocation(result,"GJB10157.5.2.12",at,
                        declaration.normalizedName+":建议命名长度在2到32个字符之间");
                if(declaration.predicates.firstByteViolation==true)
                    emitAtLocation(result,"GJB10157.5.2.1",at,
                        declaration.normalizedName+"命名必须以字母开始");
                if(declaration.predicates.underscoreViolation==true) {
                    const bool consecutive=declaration.normalizedName.find("__")!=std::string::npos;
                    emitAtLocation(result,"GJB10157.5.2.2",at,declaration.normalizedName+
                        (consecutive ? ":禁止命名中使用连续的\"__\"" : ":禁止命名末尾使用\"_\""));
                }
            }
            if (frontendModuleIndexKnown && parser::checkSyntax(frontend.source).empty()) {
                const auto& keywordPolicy=options.verilogKeywordPolicy.configurationKnown
                    ? options.verilogKeywordPolicy : Gjb10157DocumentedKeywordPolicy;
                for(const auto& declaration:shape.declarations) {
                    const auto owner=modules.find(declaration.moduleName);
                    if(owner==modules.end() || owner->second!=1) continue;
                    const auto match=checkVerilogKeywordName(
                        declaration.normalizedName,declaration.subject,keywordPolicy);
                    if(match.status!=VerilogKeywordStatus::Matched) continue;
                    const auto& token=expandedTokens[declaration.tokenIndex];
                    emitAtLocation(result,"GJB10157.5.2.3",frontend.origin(token.line),
                        nativeVerilogKeywordMessage(*match.category,declaration.normalizedName));
                }
            }
        }
    }

    if (vhdl) {
        for (const auto& issue : parser::analyzeVhdlUnreachableComparisons(source))
            emit(result, "GJB9765.4.2.e", source, issue.location.line,
                 issue.location.column, "直接比较的常量超出无符号信号的可达范围：" +
                     issue.signal.value_or(""));
    }
    if (!vhdl) {
        static const std::set<std::string> pragmaProducers{
            "synopsys", "synthesis", "pragma", "cadence", "ambit",
            "exemplar", "altera", "xilinx", "mentor", "translate", "rtl_synthesis"
        };
        static const std::set<std::string> resetDirectives{
            "async_set_reset", "sync_set_reset",
            "async_set_reset_local", "sync_set_reset_local",
            "async_set_reset_local_all", "sync_set_reset_local_all"
        };
        const auto matchResetPragma = [&](std::string_view commentContent,
                                          std::size_t baseOffset) -> std::optional<std::size_t> {
            std::size_t p = 0;
            while (p < commentContent.size() &&
                   (commentContent[p] == ' ' || commentContent[p] == '\t')) ++p;
            const std::size_t prodStart = p;
            while (p < commentContent.size() &&
                   (std::isalnum(static_cast<unsigned char>(commentContent[p])) ||
                    commentContent[p] == '_')) ++p;
            if (p == prodStart) return std::nullopt;
            const std::string producer = lower(std::string(commentContent.substr(prodStart, p - prodStart)));
            if (!pragmaProducers.contains(producer)) return std::nullopt;
            while (p < commentContent.size() &&
                   (commentContent[p] == ' ' || commentContent[p] == '\t')) ++p;
            const std::size_t dirStart = p;
            while (p < commentContent.size() &&
                   (std::isalnum(static_cast<unsigned char>(commentContent[p])) ||
                    commentContent[p] == '_')) ++p;
            if (p == dirStart) return std::nullopt;
            const std::string directive = std::string(commentContent.substr(dirStart, p - dirStart));
            if (!resetDirectives.contains(directive)) return std::nullopt;
            return baseOffset + dirStart;
        };
        // Consume the exact active preprocessed stream and source-origin map produced
        // by the product frontend (FrontendPreprocessorSession). Inactive branches,
        // unincluded headers, and unexpanded macro bodies are never present in
        // activeFrontend->source, so header `define/`undef/`resetall, nested and
        // repeated includes, conditional switching, cross-file session macros, and
        // CLI -D defines all match the real frontend without scanning unconsumed text.
        std::optional<parser::FrontendPreprocessorResult> fallbackFrontend;
        const parser::FrontendPreprocessorResult* activeFrontend = expandedFrontend;
        if (!activeFrontend) {
            fallbackFrontend.emplace(parser::expandFrontendSource(
                source, {options.includeDirectories, options.defines}));
            activeFrontend = &*fallbackFrontend;
        }
        if (activeFrontend && activeFrontend->issues.empty() && !activeFrontend->origins.empty()) {
            const std::string_view expandedText = activeFrontend->source.content();
            bool inBlockComment = false;
            std::size_t lineStart = 0;
            std::size_t lineIndex = 0;
            while (lineStart < expandedText.size()) {
                const std::size_t nl = expandedText.find('\n', lineStart);
                std::size_t lineEnd = (nl == std::string_view::npos) ? expandedText.size() : nl;
                if (lineEnd > lineStart && expandedText[lineEnd - 1] == '\r') --lineEnd;
                const std::string_view line = expandedText.substr(lineStart, lineEnd - lineStart);
                bool inString = false;
                std::optional<std::size_t> hitOffset;
                for (std::size_t pos = 0; pos < line.size(); ++pos) {
                    const char c = line[pos];
                    const char next = pos + 1 < line.size() ? line[pos + 1] : '\0';
                    if (inBlockComment) {
                        if (c == '*' && next == '/') {
                            inBlockComment = false;
                            ++pos;
                        }
                        continue;
                    }
                    if (inString) {
                        if (c == '\\' && pos + 1 < line.size()) { ++pos; continue; }
                        if (c == '"') inString = false;
                        continue;
                    }
                    if (c == '"') { inString = true; continue; }
                    if (c == '/' && next == '*') {
                        const std::size_t bodyStart = pos + 2;
                        const auto endPos = line.find("*/", bodyStart);
                        if (endPos != std::string_view::npos) {
                            if (!hitOffset) {
                                const std::string_view blockBody = line.substr(bodyStart, endPos - bodyStart);
                                hitOffset = matchResetPragma(blockBody, bodyStart);
                            }
                            pos = endPos + 1;
                        } else {
                            if (!hitOffset) {
                                const std::string_view blockBody = line.substr(bodyStart);
                                hitOffset = matchResetPragma(blockBody, bodyStart);
                            }
                            inBlockComment = true;
                            break;
                        }
                        continue;
                    }
                    if (c == '/' && next == '/') {
                        if (!hitOffset) {
                            const std::size_t bodyStart = pos + 2;
                            const std::string_view beforeComment = line.substr(0, pos);
                            const bool commentOnlyLine =
                                beforeComment.find_first_not_of(" \t\r") == std::string_view::npos;
                            const std::string_view commentBody = line.substr(bodyStart);
                            if (!(commentOnlyLine && looksLikeCommentedRtlCode(commentBody, false))) {
                                hitOffset = matchResetPragma(commentBody, bodyStart);
                            }
                        }
                        break;
                    }
                }
                if (hitOffset) {
                    auto loc = activeFrontend->origin(lineIndex + 1);
                    if (loc.line > 0 && !loc.file.empty()) {
                        loc.column = *hitOffset + 1;
                        emitAtLocation(result, "GJB10157.12.1", loc,
                                       "禁止使用综合工具改变代码的复位属性.");
                    }
                }
                lineStart = (nl == std::string_view::npos) ? expandedText.size() : nl + 1;
                ++lineIndex;
            }
        }
    }
    if (!vhdl && preprocessed.issues.empty()) {
        checkVerilogStatementLeftAlignment(
            result, preprocessed.source, activeTokens);
        checkVerilogDeclarationLeftAlignment(
            result, preprocessed.source, activeTokens, lines);
    }
    if (!vhdl) checkVerilogPortOrder(result, source);
    if (vhdl) {
        std::vector<const parser::DesignUnitInfo*> fileEntities;
        for (const auto* unitPtr : sourceUnits(result, source)) {
            if (unitPtr->kind == parser::DesignUnitKind::VhdlEntity)
                fileEntities.push_back(unitPtr);
        }
        if (fileEntities.size() > 1) {
            for (const auto* entity : fileEntities) {
                emit(result, "GJB9765.4.2.g", source,
                     entity->location.line, entity->location.column,
                     "一个文件宜对应一个设计实体：" + entity->name);
            }
        }
        checkVhdlGatedClocks(result, source, tokens);
        checkVhdlRippleClocks(result, source, tokens);
        checkVhdlMultipleClockDomains(result, source, options);
        checkVhdlClockAsControl(result, source, tokens);
        struct NativeProcessClock {
            std::string name;
            bool rising{};
            std::size_t token{};
        };
        const auto firstEdgeInCondition = [&](std::size_t begin, std::size_t end)
            -> std::optional<NativeProcessClock> {
            const auto edge = findFirstVhdlEdgeCondition(source, tokens, begin, end);
            if (edge.status == VhdlEdgeConditionStatus::Matched)
                return NativeProcessClock{edge.clockName,
                    edge.direction == VhdlEdgeDirection::Rising, edge.clockToken};
            return std::nullopt;
        };

        const auto r94ArchitectureAt = vhdlArchitectureOrdinals(tokens);
        std::vector<std::size_t> r94ArchitectureStarts;
        for (std::size_t token = 0; token + 3 < tokens.size(); ++token) {
            if (lower(tokens[token].text) == "architecture" &&
                lower(tokens[token + 2].text) == "of" &&
                (token == 0 || lower(tokens[token - 1].text) != "end"))
                r94ArchitectureStarts.push_back(token);
        }
        std::vector<bool> r94DirectArchitectureToken(tokens.size(), false);
        for (std::size_t index = 0; index < r94ArchitectureStarts.size(); ++index) {
            const auto begin = r94ArchitectureStarts[index];
            const auto end = index + 1 < r94ArchitectureStarts.size()
                ? r94ArchitectureStarts[index + 1] : tokens.size();
            const auto direct = vhdlDirectArchitectureTokenMask(tokens, begin, end);
            for (auto token = begin; token < end; ++token)
                r94DirectArchitectureToken[token] =
                    r94DirectArchitectureToken[token] || direct[token];
        }
        std::map<std::string, std::set<std::string>> r94GenericsByEntity;
        for (const auto& unit : result.structure) {
            if (unit.kind != parser::DesignUnitKind::VhdlEntity) continue;
            auto& names = r94GenericsByEntity[lower(unit.name)];
            for (const auto& parameter : unit.parameters)
                names.insert(lower(parameter.name));
        }
        std::map<std::size_t, std::set<std::string>> r94StaticNames;
        for (std::size_t architecture = 0; architecture + 4 < tokens.size();
             ++architecture) {
            if (lower(tokens[architecture].text) != "architecture" ||
                (architecture > 0 && lower(tokens[architecture - 1].text) == "end"))
                continue;
            auto headerIs = architecture + 1;
            std::string entity;
            for (; headerIs < tokens.size() && lower(tokens[headerIs].text) != "is";
                 ++headerIs) {
                if (lower(tokens[headerIs].text) == "of" &&
                    headerIs + 1 < tokens.size() &&
                    tokens[headerIs + 1].kind == parser::HdlTokenKind::Identifier)
                    entity = lower(tokens[headerIs + 1].text);
            }
            if (headerIs >= tokens.size()) continue;
            const auto ordinal = r94ArchitectureAt[architecture];
            auto& names = r94StaticNames[ordinal];
            if (const auto generics = r94GenericsByEntity.find(entity);
                generics != r94GenericsByEntity.end())
                names.insert(generics->second.begin(), generics->second.end());

            auto bodyBegin = tokens.size();
            for (auto cursor = headerIs + 1; cursor < tokens.size(); ++cursor) {
                const auto word = lower(tokens[cursor].text);
                if (word == "package" &&
                    (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                    auto nameToken = cursor + 1;
                    if (nameToken < tokens.size() && lower(tokens[nameToken].text) == "body")
                        ++nameToken;
                    const auto packageName = nameToken < tokens.size()
                        ? lower(tokens[nameToken].text) : std::string{};
                    auto ending = nameToken + 1;
                    for (; ending + 1 < tokens.size(); ++ending) {
                        if (lower(tokens[ending].text) != "end") continue;
                        const auto next = lower(tokens[ending + 1].text);
                        if (next == "package" || next == packageName ||
                            tokens[ending + 1].text == ";") break;
                    }
                    cursor = std::min(ending + 1, tokens.size() - 1);
                    continue;
                }
                if ((word == "function" || word == "procedure") &&
                    (cursor == 0 || lower(tokens[cursor - 1].text) != "end")) {
                    auto marker = cursor + 1;
                    int parentheses = 0;
                    for (; marker < tokens.size(); ++marker) {
                        if (tokens[marker].text == "(") ++parentheses;
                        else if (tokens[marker].text == ")" && parentheses > 0)
                            --parentheses;
                        else if (parentheses == 0 &&
                                 (lower(tokens[marker].text) == "is" ||
                                  tokens[marker].text == ";")) break;
                    }
                    if (marker < tokens.size() && lower(tokens[marker].text) == "is") {
                        auto ending = marker + 1;
                        for (; ending + 1 < tokens.size(); ++ending) {
                            if (lower(tokens[ending].text) != "end") continue;
                            const auto next = lower(tokens[ending + 1].text);
                            if (next == word || tokens[ending + 1].text == ";") break;
                        }
                        cursor = std::min(ending + 1, tokens.size() - 1);
                    } else if (marker < tokens.size()) {
                        cursor = marker;
                    }
                    continue;
                }
                if (word == "begin") {
                    bodyBegin = cursor;
                    break;
                }
                if (word == "end" && cursor + 1 < tokens.size() &&
                    lower(tokens[cursor + 1].text) == "architecture") break;
            }
            if (bodyBegin == tokens.size()) continue;
            for (auto declaration = headerIs + 1; declaration < bodyBegin; ++declaration) {
                const auto word = lower(tokens[declaration].text);
                if (word == "package" &&
                    (declaration == 0 || lower(tokens[declaration - 1].text) != "end")) {
                    auto nameToken = declaration + 1;
                    if (nameToken < bodyBegin && lower(tokens[nameToken].text) == "body")
                        ++nameToken;
                    const auto packageName = nameToken < bodyBegin
                        ? lower(tokens[nameToken].text) : std::string{};
                    auto ending = nameToken + 1;
                    for (; ending + 1 < bodyBegin; ++ending) {
                        if (lower(tokens[ending].text) != "end") continue;
                        const auto next = lower(tokens[ending + 1].text);
                        if (next == "package" || next == packageName ||
                            tokens[ending + 1].text == ";") break;
                    }
                    declaration = std::min(ending + 1, bodyBegin - 1);
                    continue;
                }
                if ((word == "function" || word == "procedure") &&
                    (declaration == 0 || lower(tokens[declaration - 1].text) != "end")) {
                    auto marker = declaration + 1;
                    int parentheses = 0;
                    for (; marker < bodyBegin; ++marker) {
                        if (tokens[marker].text == "(") ++parentheses;
                        else if (tokens[marker].text == ")" && parentheses > 0)
                            --parentheses;
                        else if (parentheses == 0 &&
                                 (lower(tokens[marker].text) == "is" ||
                                  tokens[marker].text == ";")) break;
                    }
                    if (marker < bodyBegin && lower(tokens[marker].text) == "is") {
                        auto ending = marker + 1;
                        for (; ending + 1 < bodyBegin; ++ending) {
                            if (lower(tokens[ending].text) != "end") continue;
                            const auto next = lower(tokens[ending + 1].text);
                            if (next == word || tokens[ending + 1].text == ";") break;
                        }
                        declaration = std::min(ending + 1, bodyBegin - 1);
                    } else if (marker < bodyBegin) {
                        declaration = marker;
                    }
                    continue;
                }
                if (word == "constant") {
                    auto colon = declaration + 1;
                    while (colon < bodyBegin && tokens[colon].text != ":" &&
                           tokens[colon].text != ";") ++colon;
                    if (colon < bodyBegin && tokens[colon].text == ":")
                        for (auto name = declaration + 1; name < colon; ++name)
                            if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                                names.insert(lower(tokens[name].text));
                    while (declaration < bodyBegin && tokens[declaration].text != ";")
                        ++declaration;
                    continue;
                }
                if (word == "type") {
                    auto isToken = declaration + 1;
                    auto semicolon = isToken;
                    while (semicolon < bodyBegin && tokens[semicolon].text != ";")
                        ++semicolon;
                    while (isToken < semicolon && lower(tokens[isToken].text) != "is")
                        ++isToken;
                    if (isToken + 1 < semicolon && tokens[isToken + 1].text == "(") {
                        const auto close = closeParen(tokens, isToken + 1);
                        if (close < semicolon)
                            for (auto literal = isToken + 2; literal < close; ++literal)
                                if (tokens[literal].kind == parser::HdlTokenKind::Identifier)
                                    names.insert(lower(tokens[literal].text));
                    }
                    declaration = semicolon;
                }
            }
            architecture = bodyBegin;
        }
        (void)r94StaticNames;

        for (std::size_t process = 0; process + 1 < tokens.size(); ++process) {
            if (lower(tokens[process].text) != "process" ||
                !r94DirectArchitectureToken[process] ||
                (process > 0 && lower(tokens[process - 1].text) == "end")) continue;
            auto processEnd = process + 1;
            while (processEnd + 1 < tokens.size() &&
                   !(lower(tokens[processEnd].text) == "end" &&
                     lower(tokens[processEnd + 1].text) == "process")) ++processEnd;
            if (processEnd + 1 >= tokens.size()) continue;
            auto body = process + 1;
            int parentheses = 0;
            for (; body < processEnd; ++body) {
                if (tokens[body].text == "(") ++parentheses;
                else if (tokens[body].text == ")" && parentheses > 0) --parentheses;
                if (parentheses == 0 && lower(tokens[body].text) == "begin") {
                    ++body;
                    break;
                }
            }
            if (body >= processEnd) {
                process = processEnd + 1;
                continue;
            }
            std::vector<NativeProcessClock> clocks;
            struct TopLevelSourceIf {
                std::size_t begin{};
                std::size_t end{}; // index of the matching `end` token
            };
            std::vector<TopLevelSourceIf> sourceIfs;
            std::optional<std::size_t> topLevelIf;
            unsigned ifDepth = 0;
            unsigned caseDepth = 0;
            unsigned loopDepth = 0;
            for (auto token = body; token + 1 < processEnd; ++token) {
                const auto word = lower(tokens[token].text);
                if (word == "end") {
                    const auto closing = lower(tokens[token + 1].text);
                    if (closing == "if" && ifDepth != 0) {
                        --ifDepth;
                        if (ifDepth == 0 && topLevelIf) {
                            sourceIfs.push_back({*topLevelIf, token});
                            topLevelIf.reset();
                        }
                    } else if (closing == "case" && caseDepth != 0) {
                        --caseDepth;
                    } else if (closing == "loop" && loopDepth != 0) {
                        --loopDepth;
                    }
                    if (closing == "if" || closing == "case" || closing == "loop")
                        ++token; // do not reinterpret the closing keyword as an opener
                    continue;
                }
                if (word == "if") {
                    if (ifDepth == 0 && caseDepth == 0 && loopDepth == 0)
                        topLevelIf = token;
                    ++ifDepth;
                } else if (word == "case") {
                    ++caseDepth;
                } else if (word == "loop") {
                    ++loopDepth;
                }
            }

            for (const auto& sourceIf : sourceIfs) {
                auto firstThen = sourceIf.begin + 1;
                int conditionDepth = 0;
                for (; firstThen < sourceIf.end; ++firstThen) {
                    if (tokens[firstThen].text == "(") ++conditionDepth;
                    else if (tokens[firstThen].text == ")" && conditionDepth > 0)
                        --conditionDepth;
                    if (conditionDepth == 0 && lower(tokens[firstThen].text) == "then") break;
                }
                if (firstThen >= sourceIf.end) continue;

                std::vector<NativeProcessClock> categoryClocks;
                if (auto mainEdge = firstEdgeInCondition(sourceIf.begin + 1, firstThen)) {
                    categoryClocks.push_back(std::move(*mainEdge));
                }

                // Walk every direct ELSIF and ELSE-IF in source order to aggregate all
                // clock edge triggers in this process (asynchronous reset branches without
                // rising_edge/falling_edge/'event are naturally excluded by firstEdgeInCondition).
                std::vector<std::size_t> elsifTokens;
                std::size_t elseToken = sourceIf.end;
                unsigned nestedIf = 0;
                for (auto token = firstThen + 1; token < sourceIf.end; ++token) {
                    const auto word = lower(tokens[token].text);
                    if (word == "end" && token + 1 < sourceIf.end &&
                        lower(tokens[token + 1].text) == "if") {
                        if (nestedIf != 0) --nestedIf;
                        ++token;
                        continue;
                    }
                    if (word == "if") {
                        ++nestedIf;
                    } else if (nestedIf == 0 && word == "elsif") {
                        elsifTokens.push_back(token);
                    } else if (nestedIf == 0 && word == "else") {
                        elseToken = token;
                        break;
                    }
                }

                for (std::size_t branch = 0; branch < elsifTokens.size(); ++branch) {
                    const auto elsifToken = elsifTokens[branch];
                    const auto branchEnd = branch + 1 < elsifTokens.size()
                        ? elsifTokens[branch + 1]
                        : elseToken < sourceIf.end ? elseToken : sourceIf.end;
                    auto thenToken = elsifToken + 1;
                    conditionDepth = 0;
                    for (; thenToken < branchEnd; ++thenToken) {
                        if (tokens[thenToken].text == "(") ++conditionDepth;
                        else if (tokens[thenToken].text == ")" && conditionDepth > 0)
                            --conditionDepth;
                        if (conditionDepth == 0 && lower(tokens[thenToken].text) == "then") break;
                    }
                    if (thenToken >= branchEnd) continue;
                    if (auto edge = firstEdgeInCondition(elsifToken + 1, thenToken)) {
                        categoryClocks.push_back(std::move(*edge));
                    }
                }

                if (elseToken < sourceIf.end) {
                    std::optional<std::size_t> directIf;
                    unsigned elseIfDepth = 0;
                    unsigned elseCaseDepth = 0;
                    unsigned elseLoopDepth = 0;
                    for (auto token = elseToken + 1; token + 1 < sourceIf.end; ++token) {
                        const auto word = lower(tokens[token].text);
                        if (word == "end") {
                            const auto closing = lower(tokens[token + 1].text);
                            if (closing == "if" && elseIfDepth != 0) {
                                --elseIfDepth;
                                if (elseIfDepth == 0 && directIf) {
                                    auto linkedThen = *directIf + 1;
                                    conditionDepth = 0;
                                    for (; linkedThen < token; ++linkedThen) {
                                        if (tokens[linkedThen].text == "(") ++conditionDepth;
                                        else if (tokens[linkedThen].text == ")" && conditionDepth > 0)
                                            --conditionDepth;
                                        if (conditionDepth == 0 && lower(tokens[linkedThen].text) == "then") break;
                                    }
                                    if (linkedThen < token) {
                                        if (auto edge = firstEdgeInCondition(*directIf + 1, linkedThen)) {
                                            categoryClocks.push_back(std::move(*edge));
                                        }
                                    }
                                    directIf.reset();
                                }
                            } else if (closing == "case" && elseCaseDepth != 0) {
                                --elseCaseDepth;
                            } else if (closing == "loop" && elseLoopDepth != 0) {
                                --elseLoopDepth;
                            }
                            if (closing == "if" || closing == "case" || closing == "loop")
                                ++token;
                            continue;
                        }
                        if (word == "if") {
                            if (elseIfDepth == 0 && elseCaseDepth == 0 && elseLoopDepth == 0)
                                directIf = token;
                            ++elseIfDepth;
                        } else if (word == "case") {
                            ++elseCaseDepth;
                        } else if (word == "loop") {
                            ++elseLoopDepth;
                        }
                    }
                }

                if (categoryClocks.empty()) continue;
                clocks.insert(clocks.end(), categoryClocks.begin(), categoryClocks.end());
            }
            std::map<std::string, bool> clockEdges;
            for (const auto& clock : clocks) {
                const auto existing = clockEdges.find(clock.name);
                const auto& location = tokens[clock.token];
                if (existing != clockEdges.end()) {
                    if (existing->second != clock.rising) {
                        emit(result, "GJB9765.4.9.d", source, location.line, location.column,
                             "同一进程中时钟信号 " + location.text + " 出现多个沿触发");
                    }
                    continue;
                }
                if (!clockEdges.empty()) {
                    emit(result, "GJB9765.4.9.d", source, location.line, location.column,
                         "同一进程中出现多个时钟信号，新增时钟：" + location.text);
                }
                clockEdges.emplace(clock.name, clock.rising);
            }
            process = processEnd + 1;
        }
        struct VhdlArchitectureRange {
            std::string entity;
            std::size_t begin{};
            std::size_t end{};
        };
        std::vector<VhdlArchitectureRange> architectureRanges;
        for (std::size_t index = 0; index + 3 < tokens.size(); ++index) {
            if (lower(tokens[index].text) != "architecture" ||
                lower(tokens[index + 2].text) != "of") continue;
            const auto entity = lower(tokens[index + 3].text);
            auto end = index + 4;
            for (; end + 1 < tokens.size(); ++end) {
                if (lower(tokens[end].text) == "end" &&
                    lower(tokens[end + 1].text) == "architecture") {
                    end += 2;
                    break;
                }
            }
            architectureRanges.push_back({entity, index, std::min(end, tokens.size())});
            index = end == 0 ? index : end - 1;
        }
        for (const auto& unit : result.structure) {
            if (unit.kind != parser::DesignUnitKind::VhdlEntity) continue;
            struct DirectProcessOffsets {
                std::size_t begin{};
                std::size_t end{};
            };
            std::vector<DirectProcessOffsets> directProcesses;
            for (const auto& range : architectureRanges) {
                if (range.entity != lower(unit.name)) continue;
                for (auto process = range.begin; process < range.end; ++process) {
                    if (lower(tokens[process].text) != "process" ||
                        !r94DirectArchitectureToken[process] ||
                        (process > range.begin &&
                         lower(tokens[process - 1].text) == "end")) continue;
                    auto end = process + 1;
                    while (end + 1 < range.end &&
                           !(lower(tokens[end].text) == "end" &&
                             lower(tokens[end + 1].text) == "process")) ++end;
                    if (end + 1 >= range.end) continue;
                    end += 2;
                    directProcesses.push_back({
                        tokens[process].offset,
                        tokens[end - 1].offset + tokens[end - 1].text.size()});
                    process = end - 1;
                }
            }
            std::map<std::string, unsigned> edgeMasks;
            std::map<std::string, const parser::ClockInfo*> lastClock;
            std::set<std::string> reportedDirect;
            for (const auto& clock : unit.clocks) {
                if (clock.location.file.lexically_normal() !=
                    source.path().lexically_normal()) continue;
                const bool fromDirectProcess = std::ranges::any_of(
                    directProcesses, [&](const auto& process) {
                        return clock.location.byteOffset >= process.begin &&
                               clock.location.byteOffset < process.end;
                    });
                if (!fromDirectProcess) continue;
                const auto name = lower(clock.signal);
                auto& mask = edgeMasks[name];
                mask |= clock.risingEdge ? 1U : 2U;
                lastClock[name] = &clock;
                if (mask != 3U || !reportedDirect.insert(name).second) continue;
                emit(result, "GJB9765.4.9.i", source,
                     clock.location.line, clock.location.column,
                     "同一时钟源同时驱动上升沿和下降沿寄存器：" + clock.signal);
            }
            std::set<std::pair<std::string, std::string>> reportedInverters;
            for (const auto& range : architectureRanges) {
                if (range.entity != lower(unit.name)) continue;
                for (auto index = range.begin; index + 4 < range.end; ++index) {
                    if (tokens[index].kind != parser::HdlTokenKind::Identifier ||
                        tokens[index + 1].text != "<=" ||
                        lower(tokens[index + 2].text) != "not" ||
                        tokens[index + 3].kind != parser::HdlTokenKind::Identifier ||
                        tokens[index + 4].text != ";") continue;
                    const auto target = lower(tokens[index].text);
                    const auto sourceName = lower(tokens[index + 3].text);
                    if (target == sourceName) continue;
                    const auto targetEdges = edgeMasks.find(target);
                    const auto sourceEdges = edgeMasks.find(sourceName);
                    if (targetEdges == edgeMasks.end() || sourceEdges == edgeMasks.end() ||
                        (targetEdges->second & sourceEdges->second) == 0) continue;
                    const auto pair = std::minmax(target, sourceName);
                    if (!reportedInverters.emplace(pair.first, pair.second).second) continue;
                    const auto location = lastClock.find(target);
                    const auto line = location != lastClock.end()
                        ? location->second->location.line : tokens[index].line;
                    const auto column = location != lastClock.end()
                        ? location->second->location.column : tokens[index].column;
                    emit(result, "GJB9765.4.9.i", source, line, column,
                         "反相时钟别名使同一时钟源驱动不同触发沿：" +
                             tokens[index + 3].text + " / " + tokens[index].text);
                }
            }
        }
        checkVhdlPortDeclarationComments(result, source, lines);
        checkVhdlInternalDeclarationComments(result, source, lines);
        checkVhdlMultipleEventControls(result, source, tokens);
        checkVhdlCombinationalIfElse(result, source, tokens);
        checkVhdlNativeLatchRisks(result, source, tokens);
        checkVhdlStaticCaseChoices(result, source, tokens);
        checkVhdlForVariableWrites(result, source, tokens);
        checkVhdlConstantStaticInitializers(result, source, tokens);
        checkVhdlImplicitNumericConversions(result, source, tokens);
        checkVhdlConstantControlConditions(result, source, tokens);
        checkVhdlResetNames(result, source, tokens);
        checkVhdlUnsynthesizableConstructs(result, source, tokens);
        checkVhdlStdLogicVectorRanges(result, source, tokens);
        checkVhdlSharedAsyncControl(result, source, tokens);
        checkVhdlAsyncResetPaths(result, source, tokens);
        checkVhdlAsyncResetSynchronousRelease(result, source, tokens);
        checkVhdlExternalSynchronousReset(result, source, tokens);
        checkVhdlRegisterResetInitialization(result, source, tokens);
        checkVhdlFsmEnumerationType(result, source, tokens);
        checkVhdlTriStateSharedSource(result, source, tokens);
        checkVhdlCombinationalTriStateEnable(result, source, tokens);
        checkVhdlMultipleDrivers(result, source, tokens, frozenGenericFacts);
        checkVhdlTopLevelInstantiationOnly(result, source, tokens, options);
        checkVhdlComponentPortConnections(result, source, tokens);
        checkVhdlResetPortsNotOpen(result, source, tokens);
        checkVhdlSingleResetDomain(result, source, tokens);
        checkVhdlCrossHierarchySignalNames(result, source, tokens);
        checkVhdlHierarchyUndrivenReads(result, source, tokens, vhdlTypeCtx);
        checkVhdlPortlessComponents(result, source, tokens);
        checkVhdlEntityPortDirectionSuffixes(result, source, tokens);
        checkVhdlIdentifierFoundation(result, source, tokens);
        checkVhdlDeclarationPrefixes(result, source, tokens);
        checkVhdlConstantAndDesignUnitNames(result, source, tokens);
        checkVhdlSemanticSignalNames(result, source, tokens);
        checkVhdlStatementLabelSuffixes(result, source, tokens);
        const auto vhdlLineKinds = classifySourceLines(source);
        // Physical line scan for trailing ASCII space (GJB9765.4.14.b.2 / A-14-4):
        // preserves exact physical line numbers across LF, CRLF, long lines (>511 bytes),
        // and final lines without a trailing newline (no 511-byte chunk drift!).
        {
            const auto& raw = source.content();
            std::size_t lineNo = 1;
            std::size_t lineStart = 0;
            while (lineStart < raw.size()) {
                const auto nl = raw.find('\n', lineStart);
                const std::size_t lineEnd = (nl == std::string::npos) ? raw.size() : nl;
                std::size_t contentEnd = lineEnd;
                if (contentEnd > lineStart && raw[contentEnd - 1] == '\r') --contentEnd;
                const bool commentedCodeOnly = (lineNo - 1 < vhdlLineKinds.size() &&
                    vhdlLineKinds[lineNo - 1] == SourceLineKind::CommentedCodeOnly);
                if (!commentedCodeOnly && contentEnd > lineStart && raw[contentEnd - 1] == ' ') {
                    emit(result, "GJB9765.4.14.b.2", source, lineNo,
                         (contentEnd - lineStart), "换行前存在多余的 ASCII 空格");
                }
                if (nl == std::string::npos) break;
                lineStart = nl + 1;
                ++lineNo;
            }
        }
        const auto bChunks = nativeVhdlTextChunks(source.content(), 511);
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (lower(tokens[index].text) != "process" ||
                (index > 0 && lower(tokens[index - 1].text) == "end")) continue;
            const auto line = tokens[index].line;
            if (line < 2 || line > lines.size() || lines[line - 2].size() > 511 ||
                lines[line - 1].size() > 511) continue;
            std::size_t first = index;
            while (first > 0 && tokens[first - 1].line == line) --first;
            // The process keyword may follow one label and/or POSTPONED on
            // its own line. Avoid treating arbitrary expressions as AST nodes.
            auto cursor = first;
            if (cursor + 1 < index && tokens[cursor + 1].text == ":") cursor += 2;
            if (cursor < index && lower(tokens[cursor].text) == "postponed") ++cursor;
            if (cursor != index || !nativeVhdlPreviousLineHasCode(lines[line - 2])) continue;
            emit(result, "GJB9765.4.14.a.1", source, line, 1,
                 "该过程语句与前一节之间缺少空行或独立注释行");
        }
        // The native rule checks source bytes, including whitespace-only
        // lines. An unindented first code byte and a leading Tab are accepted;
        // leading spaces before a recognised code byte are reported.
        for (std::size_t index = 0; index < bChunks.size(); ++index) {
            if (index < vhdlLineKinds.size() && vhdlLineKinds[index] == SourceLineKind::CommentedCodeOnly)
                continue;
            if (nativeVhdlLeadingSpaceViolation(bChunks[index]))
                emit(result, "GJB9765.4.14.b.1", source, index + 1, 1,
                     "行首缩进未使用 Tab（原生逐行扫描判断）");
        }
        const auto tokenColumn = [&](const parser::HdlToken& token) {
            return token.line > 0 && token.line <= lines.size()
                ? tab4DisplayColumn(lines[token.line - 1], token.column)
                : token.column;
        };
        const auto startsIfStatement = [&](std::size_t index) {
            if (index > 0 && lower(tokens[index - 1].text) == "end") return false;
            for (auto cursor = index + 1; cursor < tokens.size(); ++cursor) {
                const auto word = lower(tokens[cursor].text);
                if (word == "then") return true;
                if (word == "generate" || tokens[cursor].text == ";") return false;
            }
            return false;
        };
        // Native 4.8.e appends each admitted NULL/empty BLOCK under ALWAYS.
        // Keep multiplicity, native fixed text and fallback column 1.
        for (const auto line : nativeVhdlEmptyStatementLines(tokens))
            emit(result, "GJB9765.4.8.e", source, line, 1,
                 "避免在进程中出现空语句");
        struct IfAlignmentGroup { const parser::HdlToken* opening; };
        std::vector<IfAlignmentGroup> ifAlignment;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
            const auto word = lower(tokens[index].text);
            if (word == "end" && index + 1 < tokens.size() &&
                lower(tokens[index + 1].text) == "if") {
                if (!ifAlignment.empty()) ifAlignment.pop_back();
                ++index;
                continue;
            }
            if (word == "elsif") {
                if (!ifAlignment.empty() &&
                    tokenColumn(tokens[index]) != tokenColumn(*ifAlignment.back().opening))
                    emit(result, "GJB9765.4.14.b.3", source,
                         tokens[index].line, tokens[index].column,
                         "同一 if 语句的 elsif 未与起始 if 左端对齐");
                continue;
            }
            if (word == "else") {
                const bool branchKeyword = index > 0 &&
                    (tokens[index - 1].text == ";" || lower(tokens[index - 1].text) == "then");
                if (branchKeyword && !ifAlignment.empty() &&
                    tokenColumn(tokens[index]) != tokenColumn(*ifAlignment.back().opening))
                    emit(result, "GJB9765.4.14.b.3", source,
                         tokens[index].line, tokens[index].column,
                         "同一 if 语句的 else 未与起始 if 左端对齐");
                continue;
            }
            if (word == "if" && startsIfStatement(index))
                ifAlignment.push_back({&tokens[index]});
        }

        struct CaseAlignmentGroup {
            const parser::HdlToken* opening;
            std::optional<std::size_t> firstWhenColumn;
        };
        const auto startsCaseStatement = [&](std::size_t index) {
            if (index > 0 && lower(tokens[index - 1].text) == "end") return false;
            for (auto cursor = index + 1; cursor < tokens.size(); ++cursor) {
                const auto word = lower(tokens[cursor].text);
                if (word == "is") return true;
                if (word == "generate" || tokens[cursor].text == ";") return false;
            }
            return false;
        };
        const auto startsCaseAlternative = [&](std::size_t index) {
            for (auto cursor = index + 1; cursor < tokens.size(); ++cursor) {
                if (tokens[cursor].text == "=>") return true;
                if (tokens[cursor].text == ";") return false;
            }
            return false;
        };
        std::map<std::string, std::set<std::string>> entityGenericConstants;
        for (const auto& unit : result.structure) {
            if (unit.kind != parser::DesignUnitKind::VhdlEntity ||
                unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
            auto& generics = entityGenericConstants[lower(unit.name)];
            for (const auto& parameter : unit.parameters)
                generics.insert(lower(parameter.name));
        }
        std::set<std::string> architectureConstants;
        bool architectureHeader = false;
        bool architectureDeclarations = false;
        bool architectureBody = false;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
            const auto word = lower(tokens[index].text);
            if (word == "architecture" &&
                (index == 0 || lower(tokens[index - 1].text) != "end")) {
                architectureConstants.clear();
                for (auto cursor = index + 1; cursor + 1 < tokens.size(); ++cursor) {
                    const auto headerWord = lower(tokens[cursor].text);
                    if (headerWord == "is") break;
                    if (headerWord == "of" &&
                        tokens[cursor + 1].kind == parser::HdlTokenKind::Identifier) {
                        const auto found = entityGenericConstants.find(lower(tokens[cursor + 1].text));
                        if (found != entityGenericConstants.end())
                            architectureConstants.insert(found->second.begin(), found->second.end());
                        break;
                    }
                }
                architectureHeader = true;
                architectureDeclarations = false;
                architectureBody = false;
                continue;
            }
            if (word == "end" && index + 1 < tokens.size() &&
                lower(tokens[index + 1].text) == "architecture") {
                architectureHeader = false;
                architectureDeclarations = false;
                architectureBody = false;
                continue;
            }
            if (architectureHeader && word == "is") {
                architectureHeader = false;
                architectureDeclarations = true;
                continue;
            }
            if (architectureDeclarations && word == "begin") {
                architectureDeclarations = false;
                architectureBody = true;
                continue;
            }
            if ((architectureDeclarations || architectureBody) && word == "constant") {
                auto cursor = index + 1;
                std::vector<std::string> declaredNames;
                while (cursor < tokens.size() &&
                       tokens[cursor].kind == parser::HdlTokenKind::Identifier) {
                    declaredNames.push_back(lower(tokens[cursor].text));
                    ++cursor;
                    if (cursor >= tokens.size() || tokens[cursor].text != ",") break;
                    ++cursor;
                }
                if (cursor < tokens.size() && tokens[cursor].text == ":")
                    architectureConstants.insert(declaredNames.begin(), declaredNames.end());
                continue;
            }
            // Also record VHDL enumeration literals from `type <name> is (<lit1>, <lit2>, ...);`
            // so qualified enumeration literals like `t_mode'(M0)` are recognized as static constants.
            if (architectureDeclarations && word == "type" && index + 3 < tokens.size() &&
                tokens[index + 1].kind == parser::HdlTokenKind::Identifier &&
                lower(tokens[index + 2].text) == "is" && tokens[index + 3].text == "(") {
                const auto close = closeParen(tokens, index + 3);
                if (close < tokens.size()) {
                    bool allEnumItems = true;
                    std::vector<std::string> enumLits;
                    for (auto k = index + 4; k < close; ++k) {
                        if (tokens[k].text == ",") continue;
                        if (tokens[k].text == "'" && k + 1 < close &&
                            tokens[k + 1].text.size() == 2 && tokens[k + 1].text.back() == '\'') {
                            ++k;
                            continue;
                        }
                        if (tokens[k].kind == parser::HdlTokenKind::Identifier) {
                            enumLits.push_back(lower(tokens[k].text));
                            continue;
                        }
                        allEnumItems = false;
                        break;
                    }
                    if (allEnumItems)
                        architectureConstants.insert(enumLits.begin(), enumLits.end());
                }
                continue;
            }
            if (!architectureBody || word != "case" || !startsCaseStatement(index)) continue;
            auto end = index + 1;
            while (end < tokens.size() && lower(tokens[end].text) != "is") ++end;
            if (end == tokens.size() || end == index + 1) continue;
            auto begin = index + 1;
            while (begin < end && tokens[begin].text == "(" &&
                   closeParen(tokens, begin) == end - 1) {
                ++begin;
                --end;
            }
            if (begin >= end) continue;
            bool hasOperand = false;
            bool allKnown = true;
            for (auto cursor = begin; cursor < end; ++cursor) {
                const auto& part = tokens[cursor];
                // VHDL qualified expression: `<type_mark>'(<expr>)` or `<pkg>.<type_mark>'(<expr>)`.
                // Penetrate the type mark and apostrophe to evaluate the qualified inner expression!
                if (part.kind == parser::HdlTokenKind::Identifier) {
                    auto q = cursor + 1;
                    while (q + 1 < end && tokens[q].text == "." &&
                           tokens[q + 1].kind == parser::HdlTokenKind::Identifier) {
                        q += 2;
                    }
                    if (q + 1 < end && tokens[q].text == "'" && tokens[q + 1].text == "(") {
                        cursor = q; // skip type mark and apostrophe; next iteration consumes '('
                        continue;
                    }
                }
                // The shared lexer may split a VHDL character literal into
                // apostrophe plus a one-character token ending in apostrophe.
                if (part.text == "'" && cursor + 1 < end &&
                    tokens[cursor + 1].offset == part.offset + 1 &&
                    tokens[cursor + 1].text.size() == 2 &&
                    tokens[cursor + 1].text.back() == '\'') {
                    hasOperand = true;
                    ++cursor;
                    continue;
                }
                if (part.kind == parser::HdlTokenKind::Number ||
                    part.kind == parser::HdlTokenKind::String) {
                    hasOperand = true;
                } else if (part.kind == parser::HdlTokenKind::Identifier) {
                    const auto name = lower(part.text);
                    if (name == "and" || name == "or" || name == "xor" ||
                        name == "xnor" || name == "nand" || name == "nor" ||
                        name == "not" || name == "mod" || name == "rem" ||
                        name == "abs" || name == "sll" || name == "srl" ||
                        name == "sla" || name == "sra" || name == "rol" ||
                        name == "ror") continue;
                    if (!architectureConstants.contains(name)) { allKnown = false; break; }
                    hasOperand = true;
                } else if (part.kind == parser::HdlTokenKind::Symbol) {
                    if (part.text != "(" && part.text != ")" && part.text != "+" &&
                        part.text != "-" && part.text != "*" && part.text != "/" &&
                        part.text != "**" && part.text != "&" && part.text != "=" &&
                        part.text != "/=" && part.text != "<" && part.text != ">" &&
                        part.text != "<=" && part.text != ">=") {
                        allKnown = false;
                        break;
                    }
                }
            }
            if (hasOperand && allKnown)
                emit(result, "GJB9765.4.8.a", source,
                     tokens[begin].line, tokens[begin].column,
                     "case 选择表达式仅由已知常量组成");
        }
        std::vector<CaseAlignmentGroup> caseAlignment;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
            const auto word = lower(tokens[index].text);
            if (word == "end" && index + 1 < tokens.size() &&
                lower(tokens[index + 1].text) == "case") {
                if (!caseAlignment.empty()) caseAlignment.pop_back();
                ++index;
                continue;
            }
            if (word == "case" && startsCaseStatement(index)) {
                caseAlignment.push_back({&tokens[index], std::nullopt});
                continue;
            }
            if (word != "when" || caseAlignment.empty() || !startsCaseAlternative(index)) continue;
            auto& group = caseAlignment.back();
            const auto currentColumn = tokenColumn(tokens[index]);
            const auto caseColumn = tokenColumn(*group.opening);
            if (currentColumn <= caseColumn)
                emit(result, "GJB9765.4.14.b.3", source,
                     tokens[index].line, tokens[index].column,
                     "case 分支 when 未相对 case 增加缩进");
            if (!group.firstWhenColumn) group.firstWhenColumn = currentColumn;
            else if (currentColumn != *group.firstWhenColumn)
                emit(result, "GJB9765.4.14.b.3", source,
                     tokens[index].line, tokens[index].column,
                     "同一 case 语句的 when 未与首个分支左端对齐");
        }

        struct IfBranch {
            const parser::HdlToken* keyword;
            bool firstNestedIfLinked{false};
        };
        std::vector<IfBranch> ifBranches;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
            const auto word = lower(tokens[index].text);
            if (word == "end" && index + 1 < tokens.size() &&
                lower(tokens[index + 1].text) == "if") {
                if (!ifBranches.empty()) ifBranches.pop_back();
                ++index;
                continue;
            }
            if (word == "elsif") {
                if (!ifBranches.empty()) {
                    ifBranches.back().keyword = &tokens[index];
                    ifBranches.back().firstNestedIfLinked = false;
                }
                continue;
            }
            if (word == "else") {
                const bool branchKeyword = index > 0 &&
                    (tokens[index - 1].text == ";" || lower(tokens[index - 1].text) == "then");
                if (branchKeyword && !ifBranches.empty()) {
                    ifBranches.back().keyword = &tokens[index];
                    ifBranches.back().firstNestedIfLinked = false;
                }
                continue;
            }
            if (word != "if" || !startsIfStatement(index)) continue;
            if (!ifBranches.empty() && !ifBranches.back().firstNestedIfLinked) {
                ifBranches.back().firstNestedIfLinked = true;
                const auto parentColumn = tokenColumn(*ifBranches.back().keyword);
                const auto childColumn = tokenColumn(tokens[index]);
                if (childColumn <= parentColumn)
                    emit(result, "GJB9765.4.14.b.4", source,
                         tokens[index].line, tokens[index].column,
                         "嵌套 if 未相对父分支增加缩进");
            }
            ifBranches.push_back({&tokens[index]});
        }
        const auto reportDeclarationAlignment = [&](const std::vector<const parser::HdlToken*>& names) {
            if (names.size() < 2) return;
            std::vector<const parser::HdlToken*> laterLines{names.front()};
            for (std::size_t index = 1; index < names.size(); ++index)
                if (names[index]->line > names.front()->line) laterLines.push_back(names[index]);
            if (laterLines.size() < 2) return;
            auto displayColumn = [&](const parser::HdlToken& token) {
                return token.line > 0 && token.line <= lines.size()
                    ? tab4DisplayColumn(lines[token.line - 1], token.column)
                    : token.column;
            };
            auto previousColumn = displayColumn(*laterLines.front());
            for (std::size_t index = 1; index < laterLines.size(); ++index) {
                const auto currentColumn = displayColumn(*laterLines[index]);
                if (currentColumn != previousColumn)
                    emit(result, "GJB9765.4.14.b.5", source,
                         laterLines[index]->line, laterLines[index]->column,
                         "声明名称未与前一项对齐：" + laterLines[index]->text);
                previousColumn = currentColumn;
            }
        };
        const auto declarationName = [&](std::size_t begin, std::size_t end)
            -> const parser::HdlToken* {
            static constexpr std::array<std::string_view, 4> InterfaceClasses{
                "signal", "constant", "variable", "file"};
            int depth = 0;
            for (auto index = begin; index < end; ++index) {
                if (tokens[index].text == "(") { ++depth; continue; }
                if (tokens[index].text == ")") { --depth; continue; }
                if (depth != 0) continue;
                if (tokens[index].text == ":") break;
                if (tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
                const auto word = lower(tokens[index].text);
                if (std::ranges::find(InterfaceClasses, word) != InterfaceClasses.end()) continue;
                return &tokens[index];
            }
            return nullptr;
        };
        std::vector<std::pair<std::size_t, std::size_t>> portRanges;
        for (std::size_t port = 0; port + 1 < tokens.size(); ++port) {
            if (tokens[port].kind != parser::HdlTokenKind::Identifier ||
                lower(tokens[port].text) != "port" || tokens[port + 1].text != "(") continue;
            const auto close = closeParen(tokens, port + 1);
            if (close == tokens.size()) continue;
            portRanges.emplace_back(port, close);
            std::vector<const parser::HdlToken*> names;
            auto clauseBegin = port + 2;
            int depth = 0;
            for (auto index = clauseBegin; index <= close; ++index) {
                if (index < close && tokens[index].text == "(") { ++depth; continue; }
                if (index < close && tokens[index].text == ")") { --depth; continue; }
                if (index < close && (depth != 0 || tokens[index].text != ";")) continue;
                if (const auto* name = declarationName(clauseBegin, index)) names.push_back(name);
                clauseBegin = index + 1;
            }
            reportDeclarationAlignment(names);
            port = close;
        }
        const auto insidePort = [&](std::size_t index) {
            return std::ranges::any_of(portRanges, [&](const auto& range) {
                return index >= range.first && index <= range.second;
            });
        };
        for (std::size_t index = 0; index < tokens.size();) {
            if (insidePort(index) || tokens[index].kind != parser::HdlTokenKind::Identifier) {
                ++index;
                continue;
            }
            auto word = lower(tokens[index].text);
            auto keyword = index;
            if (word == "shared" && index + 1 < tokens.size() &&
                lower(tokens[index + 1].text) == "variable") {
                keyword = ++index;
                word = "variable";
            }
            if (word != "signal" && word != "variable") { ++index; continue; }
            std::vector<const parser::HdlToken*> names;
            while (keyword < tokens.size() && !insidePort(keyword)) {
                auto end = keyword + 1;
                while (end < tokens.size() && tokens[end].text != ";") ++end;
                if (end == tokens.size()) { index = tokens.size(); break; }
                if (const auto* name = declarationName(keyword + 1, end)) names.push_back(name);
                auto next = end + 1;
                if (next < tokens.size() && lower(tokens[next].text) == "shared" &&
                    next + 1 < tokens.size() && lower(tokens[next + 1].text) == word) ++next;
                if (next >= tokens.size() || lower(tokens[next].text) != word || insidePort(next)) {
                    index = end + 1;
                    break;
                }
                keyword = next;
                index = next;
            }
            reportDeclarationAlignment(names);
        }
        const auto cChunks = nativeVhdlTextChunks(stripBlockCommentsPreservingLines(source.content(), true));
        for (std::size_t chunkIndex = 0; chunkIndex < cChunks.size(); ++chunkIndex) {
            const auto& chunk = cChunks[chunkIndex];
            const auto comment = chunk.find("--");
            const auto limit = comment == std::string::npos ? chunk.size() : comment;
            bool flagged = false;
            std::size_t flagColumn = 1;
            const auto admittedCommon = [](char value) {
                return value == '\t' || value == '\n' || value == ' ' ||
                       value == '\'' || value == '"' ||
                       (value >= '0' && value <= '9');
            };
            for (std::size_t position = 0; position < limit; ++position) {
                if (chunk[position] == '(' && position + 1 < chunk.size()) {
                    const auto adjacent = chunk[position + 1];
                    const bool admitted = admittedCommon(adjacent) || adjacent == '(';
                    if (!admitted) {
                        if (position + 7 <= chunk.size() &&
                            lower(chunk.substr(position + 1, 6)) == "others") {
                            flagged = false;
                            flagColumn = 1;
                        } else {
                            flagged = true;
                            flagColumn = position + 1;
                        }
                    }
                }
                if (chunk[position] == ')' && position > 0) {
                    const auto adjacent = chunk[position - 1];
                    if (!admittedCommon(adjacent) && adjacent != ')') {
                        flagged = true;
                        flagColumn = position + 1;
                    }
                }
            }
            if (flagged)
                emit(result, "GJB9765.4.14.c.1", source, chunkIndex + 1, flagColumn,
                     "括号内侧缺少规则允许的分隔字符");
        }
        for (std::size_t chunkIndex = 0; chunkIndex < cChunks.size(); ++chunkIndex) {
            const auto& chunk = cChunks[chunkIndex];
            const auto comment = chunk.find("--");
            const auto limit = comment == std::string::npos ? chunk.size() : comment;
            for (std::size_t position = 0; position < limit; ++position) {
                if (position + 2 >= chunk.size()) continue;
                const std::string_view op{chunk.data() + position, 2};
                if (op != "<=" && op != ":=") continue;
                const auto separated = [](char value) {
                    return value == ' ' || value == '\t';
                };
                const bool leftSeparated = position > 0 && separated(chunk[position - 1]);
                const bool rightSeparated = separated(chunk[position + 2]);
                if (!leftSeparated || !rightSeparated)
                    emit(result, "GJB9765.4.14.c.2", source,
                         chunkIndex + 1, position + 1,
                         "赋值符号 " + std::string(op) + " 两侧应保留空格或 Tab");
                ++position;
            }
        }
        // GJB9765.4.14.c.3 (A-14-11): VHDL lexical-boundary-aware operator spacing scan.
        // Scans the full physical source stream (no 254-byte chunk splitting) while tracking
        // exact 1-based physical line/column and respecting VHDL strings (with "" escapes and
        // embedded --), character literals vs attribute/qualified ticks, extended identifiers
        // (\...\, with \\ escapes), single-line (--) and VHDL-2008 block (/* ... */) comments,
        // and numeric scientific exponents.
        {
            static const std::set<std::string_view> vhdlKeywordsNotPrimary{
                "abs", "access", "after", "alias", "and", "architecture", "array", "assert",
                "assume", "assume_guarantee", "attribute", "begin", "block", "body", "buffer",
                "bus", "case", "component", "configuration", "constant", "context", "cover",
                "default", "disconnect", "downto", "else", "elsif", "end", "entity", "exit",
                "fairness", "file", "for", "force", "function", "generate", "generic", "group",
                "guarded", "if", "impure", "in", "inertial", "inout", "is", "label", "library",
                "linkage", "literal", "loop", "map", "mod", "nand", "new", "next", "nor", "not",
                "null", "of", "on", "open", "or", "others", "out", "package", "parameter", "port",
                "postponed", "procedure", "process", "property", "protected", "pure", "range",
                "record", "register", "reject", "release", "rem", "report", "restrict",
                "restrict_guarantee", "return", "rol", "ror", "select", "sequence", "severity",
                "shared", "signal", "sla", "sll", "sra", "srl", "strong", "subtype", "then",
                "to", "transport", "type", "unaffected", "units", "until", "use", "variable",
                "vmode", "vprop", "vunit", "wait", "when", "while", "with", "xnor", "xor"
            };
            const auto& raw = source.content();
            const std::size_t n = raw.size();
            const auto separated = [](char value) {
                return value == ' ' || value == '\t';
            };
            const auto isIdentStart = [](unsigned char ch) {
                return std::isalpha(ch) || ch == '_';
            };
            const auto isIdentChar = [](unsigned char ch) {
                return std::isalnum(ch) || ch == '_';
            };
            const auto utf8CharLen = [&](std::size_t pos) -> std::size_t {
                if (pos >= n) return 0;
                const unsigned char b = static_cast<unsigned char>(raw[pos]);
                if (b < 0x80) return 1;
                if ((b & 0xE0) == 0xC0 && pos + 1 < n) return 2;
                if ((b & 0xF0) == 0xE0 && pos + 2 < n) return 3;
                if ((b & 0xF8) == 0xF0 && pos + 3 < n) return 4;
                return 1;
            };

            std::size_t line = 1;
            std::size_t col = 1;
            bool prevWasPrimary = false;

            std::size_t i = 0;
            while (i < n) {
                const char c = raw[i];
                const char next = (i + 1 < n) ? raw[i + 1] : '\0';

                // Physical line endings (CRLF and LF)
                if (c == '\r' && next == '\n') {
                    i += 2;
                    ++line;
                    col = 1;
                    prevWasPrimary = false;
                    continue;
                }
                if (c == '\n') {
                    ++i;
                    ++line;
                    col = 1;
                    prevWasPrimary = false;
                    continue;
                }
                if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
                    ++i;
                    ++col;
                    continue;
                }

                // Single-line VHDL comment `-- ...`
                if (c == '-' && next == '-') {
                    i += 2;
                    col += 2;
                    while (i < n && raw[i] != '\n' && !(raw[i] == '\r' && i + 1 < n && raw[i + 1] == '\n')) {
                        ++i;
                        ++col;
                    }
                    continue;
                }

                // VHDL-2008 block comment `/* ... */` (preserving exact physical line & col!)
                if (c == '/' && next == '*') {
                    i += 2;
                    col += 2;
                    while (i < n) {
                        if (raw[i] == '*' && i + 1 < n && raw[i + 1] == '/') {
                            i += 2;
                            col += 2;
                            break;
                        }
                        if (raw[i] == '\r' && i + 1 < n && raw[i + 1] == '\n') {
                            i += 2;
                            ++line;
                            col = 1;
                            prevWasPrimary = false;
                            continue;
                        }
                        if (raw[i] == '\n') {
                            ++i;
                            ++line;
                            col = 1;
                            prevWasPrimary = false;
                            continue;
                        }
                        ++i;
                        ++col;
                    }
                    continue;
                }

                // Double-quoted VHDL string / bit-string literal `"..."` (with `""` escapes)
                if (c == '"') {
                    ++i;
                    ++col;
                    while (i < n) {
                        if (raw[i] == '"') {
                            if (i + 1 < n && raw[i + 1] == '"') {
                                i += 2;
                                col += 2;
                                continue;
                            }
                            ++i;
                            ++col;
                            break;
                        }
                        if (raw[i] == '\n' || (raw[i] == '\r' && i + 1 < n && raw[i + 1] == '\n')) {
                            break; // Unterminated string recovers cleanly at EOL
                        }
                        ++i;
                        ++col;
                    }
                    prevWasPrimary = true;
                    continue;
                }

                // VHDL extended identifier `\...\`, with `\\` escapes
                if (c == '\\') {
                    ++i;
                    ++col;
                    while (i < n) {
                        if (raw[i] == '\\') {
                            if (i + 1 < n && raw[i + 1] == '\\') {
                                i += 2;
                                col += 2;
                                continue;
                            }
                            ++i;
                            ++col;
                            break;
                        }
                        if (raw[i] == '\n' || (raw[i] == '\r' && i + 1 < n && raw[i + 1] == '\n')) {
                            break;
                        }
                        ++i;
                        ++col;
                    }
                    prevWasPrimary = true;
                    continue;
                }

                // VHDL character literal `'c'` vs attribute/qualified-expression tick `'`
                if (c == '\'') {
                    if (!prevWasPrimary && i + 1 < n && raw[i + 1] != '\n' && raw[i + 1] != '\r') {
                        const std::size_t chLen = utf8CharLen(i + 1);
                        if (chLen > 0 && i + 1 + chLen < n && raw[i + 1 + chLen] == '\'') {
                            const std::size_t step = 2 + chLen;
                            i += step;
                            col += step;
                            prevWasPrimary = true;
                            continue;
                        }
                    }
                    // Attribute / qualified expression tick
                    ++i;
                    ++col;
                    prevWasPrimary = false;
                    continue;
                }

                // Identifier or keyword (note: bit-string base specifier immediately before `"` is handled on next iter)
                if (isIdentStart(static_cast<unsigned char>(c))) {
                    const std::size_t start = i;
                    while (i < n && isIdentChar(static_cast<unsigned char>(raw[i]))) {
                        ++i;
                        ++col;
                    }
                    const std::string word = lower(raw.substr(start, i - start));
                    prevWasPrimary = !vhdlKeywordsNotPrimary.contains(word);
                    continue;
                }

                // Numeric literal (including based literals `16#...#` and scientific exponents `1.0e-5`, `1E+3`)
                if (std::isdigit(static_cast<unsigned char>(c))) {
                    while (i < n && (std::isdigit(static_cast<unsigned char>(raw[i])) || raw[i] == '_')) {
                        ++i;
                        ++col;
                    }
                    if (i < n && raw[i] == '#') {
                        ++i;
                        ++col;
                        while (i < n && raw[i] != '#' && raw[i] != '\n' && raw[i] != '\r') {
                            ++i;
                            ++col;
                        }
                        if (i < n && raw[i] == '#') {
                            ++i;
                            ++col;
                        }
                    } else if (i + 1 < n && raw[i] == '.' && std::isdigit(static_cast<unsigned char>(raw[i + 1]))) {
                        ++i;
                        ++col;
                        while (i < n && (std::isdigit(static_cast<unsigned char>(raw[i])) || raw[i] == '_')) {
                            ++i;
                            ++col;
                        }
                    }
                    if (i < n && (raw[i] == 'e' || raw[i] == 'E')) {
                        std::size_t look = i + 1;
                        if (look < n && (raw[look] == '+' || raw[look] == '-')) ++look;
                        if (look < n && std::isdigit(static_cast<unsigned char>(raw[look]))) {
                            const std::size_t adv = look - i;
                            i = look;
                            col += adv;
                            while (i < n && (std::isdigit(static_cast<unsigned char>(raw[i])) || raw[i] == '_')) {
                                ++i;
                                ++col;
                            }
                        }
                    }
                    prevWasPrimary = true;
                    continue;
                }

                // Compound non-c.3 delimiters / operators (skip atomically so inner chars aren't misread as bare `=`/`/`/`*`)
                if ((c == '<' && (next == '=' || next == '>')) ||
                    (c == ':' && next == '=') ||
                    (c == '=' && next == '>') ||
                    (c == '*' && next == '*') ||
                    (c == '>' && next == '=') ||
                    (c == '?' && (next == '=' || next == '?'))) {
                    i += 2;
                    col += 2;
                    prevWasPrimary = false;
                    continue;
                }
                if (c == '?' && ((next == '/' && i + 2 < n && raw[i + 2] == '=') ||
                                 (next == '<' && i + 2 < n && raw[i + 2] == '=') ||
                                 (next == '>' && i + 2 < n && raw[i + 2] == '='))) {
                    i += 3;
                    col += 3;
                    prevWasPrimary = false;
                    continue;
                }

                // Real VHDL operators checked by GJB9765.4.14.c.3 (`A-14-11`): `/=`, `+`, `-`, `*`, `/`, `=`
                std::size_t opWidth = 0;
                if (c == '/' && next == '=') {
                    if (!(i + 2 < n && raw[i + 2] == '>')) opWidth = 2;
                } else if (c == '+' || c == '-' || c == '*' || c == '/' || c == '=') {
                    opWidth = 1;
                }
                if (opWidth > 0) {
                    const bool leftSeparated = (i > 0 && separated(raw[i - 1]));
                    const bool rightSeparated = (i + opWidth < n && separated(raw[i + opWidth]));
                    if (!leftSeparated || !rightSeparated) {
                        const std::string op = raw.substr(i, opWidth);
                        emit(result, "GJB9765.4.14.c.3", source, line, col,
                             "运算符 " + op + " 两侧应保留空格或 Tab");
                    }
                    i += opWidth;
                    col += opWidth;
                    prevWasPrimary = false;
                    continue;
                }

                // Closing delimiters can precede an attribute tick (e.g. `arr(0)'high+1`)
                prevWasPrimary = (c == ')' || c == ']');
                ++i;
                ++col;
            }
        }
        const auto isAbsoluteVhdlPath = [](std::string_view quoted) -> bool {
            std::string_view p = quoted;
            if (p.size() >= 2 && p.front() == '"' && p.back() == '"')
                p = p.substr(1, p.size() - 2);
            if (p.empty()) return false;
            if (p.front() == '/') return true;
            if (p.size() >= 2 && p[0] == '\\' && p[1] == '\\') return true;
            if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) &&
                p[1] == ':' && (p[2] == '/' || p[2] == '\\')) return true;
            if (p.find("://") != std::string_view::npos) return true;
            return false;
        };
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
            if (tokens[i].kind != parser::HdlTokenKind::Identifier) continue;
            const auto kw = lower(tokens[i].text);
            if (kw == "file_open" && tokens[i + 1].text == "(") {
                const auto close = closeParen(tokens, i + 1);
                if (close == tokens.size()) continue;
                int depth = 1;
                for (auto j = i + 2; j < close; ++j) {
                    if (tokens[j].text == "(") { ++depth; continue; }
                    if (tokens[j].text == ")") { --depth; continue; }
                    if (depth != 1 || tokens[j].kind != parser::HdlTokenKind::String) continue;
                    const auto& literal = tokens[j].text;
                    if (!isAbsoluteVhdlPath(literal)) continue;
                    emit(result, "GJB9765.4.14.d.4", source,
                         tokens[j].line, tokens[j].column,
                         "FILE_OPEN 使用了绝对路径字面量：" + literal);
                }
            } else if (kw == "file" &&
                       (i + 1 < tokens.size() && lower(tokens[i + 1].text) != "of")) {
                // VHDL file object declaration: `file <name> : <type> [open <mode>] is "<path>";`
                // Distinguish from file type declaration (`type T is file of ...`) via following `of`,
                // so a file object declared directly after `architecture/process/package ... is` is never skipped.
                bool sawColon = false;
                int depth = 0;
                for (auto j = i + 1; j < tokens.size(); ++j) {
                    if (tokens[j].text == "(") { ++depth; continue; }
                    if (tokens[j].text == ")") { if (depth > 0) --depth; continue; }
                    if (depth != 0) continue;
                    if (tokens[j].text == ";") break;
                    if (tokens[j].text == ":") { sawColon = true; continue; }
                    if (sawColon && tokens[j].kind == parser::HdlTokenKind::Identifier &&
                        lower(tokens[j].text) == "is" && j + 1 < tokens.size() &&
                        tokens[j + 1].kind == parser::HdlTokenKind::String) {
                        const auto& literal = tokens[j + 1].text;
                        if (isAbsoluteVhdlPath(literal)) {
                            emit(result, "GJB9765.4.14.d.4", source,
                                 tokens[j + 1].line, tokens[j + 1].column,
                                 "file 声明使用了绝对路径字面量：" + literal);
                        }
                        break;
                    }
                }
            }
        }
        const auto rawTokensPtr = parser::tokenizeView(source);
        const auto& rawTokens = *rawTokensPtr;
        const auto control = scanVhdlClockControl(source, rawTokens);
        for (const auto& overlap : control.overlaps) {
            const auto& token = rawTokens[overlap.clockToken];
            emit(result, "GJB9765.4.10.h", source, token.line, 1,
                 "禁止时钟作为异步复位/复位");
        }
        const auto fsmExtraction = extractBoundedVhdlFsmModels(source, rawTokens);
        for (const auto& model : fsmExtraction.models) {
            if (!model.clockBindingComplete) continue;
            const auto& token = rawTokens[model.caseToken];
            if (model.sourceStates.size() > 40)
                emit(result, "GJB9765.4.11.f.a", source, token.line, token.column,
                     "已识别状态机的显式转换源状态超过 40 个：" + model.control);
            if (!model.encodingResolved) continue;
            const auto& encodingToken = rawTokens[model.encodingExplicit ? model.encodingToken : model.caseToken];
            // Native 4.11.f.b and 4.11.f.c are independently enabled rules in
            // the shipped GJB9765 profiles. Their recovered entries compare
            // the recognized encoding directly; neither reads the product's
            // later-added area/speed preference. Preserve those two native
            // predicates without inventing an external run gate.
            if (model.encoding != 0)
                emit(result, "GJB9765.4.11.f.b", source, encodingToken.line, encodingToken.column,
                     "已识别状态机未使用顺序编码：" + model.control);
            if (model.encoding != 1)
                emit(result, "GJB9765.4.11.f.c", source, encodingToken.line, encodingToken.column,
                     "已识别状态机未使用独热编码：" + model.control);
        }
        for (const auto& candidate : fsmExtraction.oversizedStateCandidates) {
            const auto& token = rawTokens[candidate.caseToken];
            emit(result, "GJB9765.4.11.f.a", source, token.line, token.column,
                 "已识别状态机的显式转换源状态超过 40 个：" + candidate.control);
        }
    }
    if (!vhdl) {
        if (preprocessed.issues.empty()) {
            for (auto target : uninitializedPowerOnRegisters(activeTokens, options.powerOnPolicy)) {
                const auto& token = activeTokens[target];
                emit(result, "GJB10157.6.2.5", source, token.line, 1,
                     "必须对寄存器" + token.text + "进行上电初始化,赋固定值");
            }
            for (const auto& feedback : VerilogGateFeedback(activeTokens).findings(false)) {
                const auto& token = activeTokens[feedback.token];
                const bool alreadyReported = std::ranges::any_of(frozenGenericFacts,
                    [&](const auto& violation) {
                        return violation.ruleId == "RTL-COMBINATIONAL-LOOP" &&
                            violation.file == source.path() &&
                            violation.module == feedback.module && violation.signal &&
                            std::ranges::find(feedback.signals, *violation.signal) != feedback.signals.end();
                    });
                if (!alreadyReported)
                    emit(result, "GJB10157.7.2.1", source, token.line, token.column,
                         "检测到基本门组合回路：" + commaSeparated(feedback.signals));
                if (!alreadyReported)
                    emit(result, "GJB10157.9.4.7", source, token.line, token.column,
                         "检测到组合回路" + commaSeparated(feedback.signals));
                if (feedback.countedGateCells <= 2)
                    emit(result, "GJB10157.7.2.2", source, token.line, token.column,
                         "发现使用基本逻辑门描述的反馈锁存结构：" + commaSeparated(feedback.signals));
            }
            checkVerilogFullCaseAttribute(result, preprocessed.source, activeTokens);
            checkNativeVerilogForbiddenTypes(result, preprocessed.source, activeTokens);
            for (const auto& candidate : VerilogFsmStateCount(activeTokens).candidates()) {
                const auto& token = activeTokens[candidate.caseToken];
                if (candidate.hasDefaultBranch && candidate.defaultResetSetComplete &&
                    candidate.defaultFilteredResetSetEmpty) {
                    const auto& defaultToken = activeTokens[candidate.defaultToken];
                    emit(result, "GJB10157.10.2", source,
                         defaultToken.line, defaultToken.column,
                         "状态机信号" + candidate.control +
                             "在default状态时，没有把状态机中所有寄存器重置为确定状态.");
                }
                if (const auto declaration = boundedVerilogFsmDeclaration(activeTokens, candidate);
                    declaration && declaration->widthGreaterThanOne) {
                    const auto directive = nativeVerilogFsmSafeDirective(
                        preprocessed.source, activeTokens[declaration->token]);
                    if (directive == VerilogFsmSafeDirective::Missing) {
                        const auto& declarationToken = activeTokens[declaration->token];
                        emit(result, "GJB10157.12.2", source,
                             declarationToken.line, declarationToken.column,
                             "状态机未设置为safe模式");
                    }
                }
                if (token.text == "case" && candidate.transitionGraphComplete) {
                    for (const auto& [state, destinations] : candidate.transitions) {
                        if (destinations.size() == 1 && destinations.contains(state))
                            emit(result, "GJB10157.10.1", source, token.line, token.column,
                                 "禁止使用死循环状态机，" + candidate.control +
                                     "状态" + state);
                    }
                    if (!candidate.initialState.empty()) {
                        std::set<std::string> reachable{candidate.initialState};
                        std::vector<std::string> pending{candidate.initialState};
                        while (!pending.empty()) {
                            const auto current = std::move(pending.back());
                            pending.pop_back();
                            const auto outgoing = candidate.transitions.find(current);
                            if (outgoing == candidate.transitions.end()) continue;
                            for (const auto& destination : outgoing->second)
                                if (reachable.insert(destination).second)
                                    pending.push_back(destination);
                        }
                        for (const auto& state : candidate.sourceStates) {
                            if (!reachable.contains(state))
                                emit(result, "GJB10157.10.1", source,
                                     token.line, token.column,
                                     "状态机变量" + candidate.control +
                                         "状态" + state + "不可达");
                        }
                    }
                }
                if (!candidate.initialized)
                    emit(result, "GJB10157.10.3", source, token.line, token.column,
                         "状态机变量" + candidate.control + "未设置初始状态");
                if (candidate.sourceStates.size() > 40)
                    emit(result, "GJB10157.10.4", source, token.line, token.column,
                         "状态机状态数不应超过40个,当前" +
                             std::to_string(candidate.sourceStates.size()) + "个");
            }
            std::map<std::size_t, std::size_t> portLineCounts;
            for (const auto& unit : parser::parseDesignUnits(preprocessed.source)) {
                if (unit.kind != parser::DesignUnitKind::VerilogModule) continue;
                for (const auto& port : unit.ports) {
                    if (port.direction == parser::PortDirection::Unknown ||
                        port.location.line == 0) continue;
                    const auto earlierPorts = portLineCounts[port.location.line]++;
                    for (std::size_t pair = 0; pair < earlierPorts; ++pair)
                        emit(result, "GJB10157.5.1.7", source,
                             port.location.line, port.location.column,
                             "一行中存在多个端口声明");
                }
            }
        }
    }
    auto names = declaredNames(result, source);
    if (vhdl) expressionChecks(result, source, tokens, true);

    if (!vhdl) {
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].text != "wire" && tokens[i].text != "reg" &&
                tokens[i].text != "logic" && tokens[i].text != "integer") continue;
            int bracketDepth = 0;
            bool expectsName = true;
            for (auto j = i + 1; j < tokens.size() && tokens[j].text != ";"; ++j) {
                const auto& token = tokens[j];
                if (token.text == "(") break; // port list/initializer expression is not a declaration list
                if (token.text == "[") ++bracketDepth;
                else if (token.text == "]") --bracketDepth;
                else if (bracketDepth == 0 && token.text == ",") expectsName = true;
                else if (bracketDepth == 0 && token.text == "=") expectsName = false;
                else if (bracketDepth == 0 && expectsName && token.kind == parser::HdlTokenKind::Identifier) {
                    if (token.text == "signed" || token.text == "unsigned") continue;
                    if (token.text == "input" || token.text == "output" || token.text == "inout") break;
                    const bool present = std::ranges::any_of(names, [&](const auto& name) {
                        return name.first == token.text && name.second.line == token.line &&
                               name.second.column == token.column;
                    });
                    if (!present) names.emplace_back(token.text, core::SourceLocation{
                        source.path(), token.line, token.column, token.offset});
                    expectsName = false;
                }
            }
        }
    }

    if (vhdl) {
        const auto& vhdlHeaderPolicy = options.verilogHeaderPolicy.configurationKnown
            ? options.verilogHeaderPolicy : Gjb9765DocumentedCommentPolicy;
        configuredVhdlHeaderChecks(result, source, tokens, vhdlHeaderPolicy);
    } else if (!vhdl && options.verilogHeaderPolicy.configurationKnown) {
        configuredVerilogHeaderChecks(result, source, tokens, options.verilogHeaderPolicy);
    } else if (!vhdl && (!startsWithHeaderComment(lines, false) ||
                         !documentedHeader(source, tokens))) {
        emit(result, "GJB10157.5.1.1", source, 1, 1,
             "产品默认文件头模板缺少文件名、作者、功能描述或修改记录字段（非厂商默认策略）");
    }

    std::vector<std::size_t> statementCounts(lines.size(), 0);
    std::vector<std::vector<bool>> assignmentCandidates(lines.size());
    std::vector<std::size_t> codeEnds(lines.size(), 0);
    // Native 5.1.6 groups AST assignment candidates; semicolons in declarations,
    // conditions and FOR headers are not assignment evidence. This is a bounded
    // source adapter, not a reconstruction of the full native AST grouping.
    const auto& statementTokens = !vhdl && preprocessed.issues.empty()
        ? activeTokens : tokens;
    std::vector<bool> forHeaderToken(statementTokens.size(), false);
    std::vector<bool> directLoopChildAssignment(statementTokens.size(), false);
    if (!vhdl && preprocessed.issues.empty())
    for (std::size_t i = 0; i + 1 < statementTokens.size(); ++i) {
        if (statementTokens[i].text != "for" || statementTokens[i + 1].text != "(") continue;
        int depth = 1;
        auto close = statementTokens.size();
        for (auto j = i + 2; j < statementTokens.size() && depth > 0; ++j) {
            forHeaderToken[j] = true;
            if (statementTokens[j].text == "(") ++depth;
            else if (statementTokens[j].text == ")" && --depth == 0) close = j;
        }
        if (close == statementTokens.size() || close + 1 >= statementTokens.size()) continue;
        const auto body = close + 1;
        const auto bodyWord = statementTokens[body].text;
        if (bodyWord == "begin" || bodyWord == "if" || bodyWord == "case" ||
            bodyWord == "casex" || bodyWord == "casez" || bodyWord == "for" ||
            bodyWord == "while" || bodyWord == "repeat" || bodyWord == "forever") continue;
        int bodyParentheses = 0;
        for (auto j = body; j < statementTokens.size(); ++j) {
            if (statementTokens[j].text == "(") ++bodyParentheses;
            else if (statementTokens[j].text == ")" && bodyParentheses > 0)
                --bodyParentheses;
            if (bodyParentheses == 0 && statementTokens[j].text == ";") break;
            if (bodyParentheses == 0 &&
                (statementTokens[j].text == "=" || statementTokens[j].text == "<=")) {
                directLoopChildAssignment[j] = true;
                break;
            }
        }
    }
    std::size_t segmentStart = 0;
    int parenthesisDepth = 0;
    std::vector<int> tokenDepth(statementTokens.size(), 0);
    for (std::size_t tokenIndex = 0; tokenIndex < statementTokens.size(); ++tokenIndex) {
        const auto& token = statementTokens[tokenIndex];
        if (token.text == "(") ++parenthesisDepth;
        tokenDepth[tokenIndex] = parenthesisDepth;
        if (token.text == ")") --parenthesisDepth;
        if (token.line == 0 || token.line > lines.size()) continue;
        auto& codeEnd = codeEnds[token.line - 1];
        codeEnd = std::max(codeEnd, token.column - 1 + token.text.size());
        if (token.text != ";") continue;
        if (vhdl) ++statementCounts[token.line - 1];
        else if (!forHeaderToken[tokenIndex]) {
            bool declaration = false;
            std::size_t assignment = statementTokens.size();
            for (auto j = segmentStart; j < tokenIndex; ++j) {
                if (forHeaderToken[j]) continue;
                if (tokenDepth[j] == 0 && statementTokens[j].kind == parser::HdlTokenKind::Identifier) {
                    const auto& word = statementTokens[j].text;
                    if (word == "parameter" || word == "localparam" || word == "wire" ||
                        word == "reg" || word == "logic" || word == "integer" ||
                        word == "int" || word == "genvar" || word == "input" ||
                        word == "output" || word == "inout" || word == "time" ||
                        word == "real" || word == "bit" || word == "tri" ||
                        word == "specparam" || word == "typedef") declaration = true;
                }
                if (tokenDepth[j] == 0 && (statementTokens[j].text == "=" || statementTokens[j].text == "<=")) {
                    if (assignment == statementTokens.size()) assignment = j;
                }
            }
            if (!declaration && assignment != statementTokens.size() &&
                !directLoopChildAssignment[assignment] &&
                statementTokens[assignment].line > 0 &&
                statementTokens[assignment].line <= lines.size()) {
                // The native pair test requires the earlier candidate's first
                // child to be AST_IDENTIFIER(0x13). Direct identifiers may
                // carry bit/part selections; concatenation or other compound
                // LHS roots do not qualify as the earlier half of a pair.
                bool directIdentifierLhs = false;
                auto lhsCursor = assignment;
                // Work backwards from the assignment operator so procedural
                // wrappers (always/begin/if/for) and the continuous-assignment
                // keyword cannot become part of the LHS.  Peel any number of
                // balanced bit/part selections, then require a base identifier.
                while (lhsCursor > segmentStart &&
                       statementTokens[lhsCursor - 1].text == "]") {
                    int brackets = 1;
                    --lhsCursor;
                    while (lhsCursor > segmentStart && brackets > 0) {
                        --lhsCursor;
                        if (statementTokens[lhsCursor].text == "]") ++brackets;
                        else if (statementTokens[lhsCursor].text == "[") --brackets;
                    }
                    if (brackets != 0) break;
                }
                if (lhsCursor > segmentStart &&
                    statementTokens[lhsCursor - 1].kind ==
                        parser::HdlTokenKind::Identifier) {
                    directIdentifierLhs = true;
                }
                assignmentCandidates[statementTokens[assignment].line - 1]
                    .push_back(directIdentifierLhs);
            }
        }
        segmentStart = tokenIndex + 1;
    }
    if (vhdl) {
        // Exact physical-line VHDL lexical scan for A-14-12 (4.14.d.1) and A-14-13 (4.14.d.2):
        // - Preserves exact 1-based physical line numbers (no 254-byte chunk drift!)
        // - Recognizes string literals ("...", with "" escape) and VHDL char literals ('x')
        //   so "--" inside strings does NOT truncate the line and ";" inside strings is ignored
        // - Tracks parenthesis nesting depth so interface-list separators in
        //   function/procedure/generic/port(...) are NOT counted as statement terminators!
        const auto stripped = stripBlockCommentsPreservingLines(source.content(), true);
        std::size_t lineNo = 1;
        std::size_t lineStart = 0;
        int parenDepth = 0;
        while (lineStart <= stripped.size()) {
            const auto nl = stripped.find('\n', lineStart);
            const std::size_t rawEnd = (nl == std::string::npos) ? stripped.size() : nl;
            std::size_t lineEnd = rawEnd;
            if (lineEnd > lineStart && stripped[lineEnd - 1] == '\r') --lineEnd;
            const std::string_view line(stripped.data() + lineStart, lineEnd - lineStart);

            bool inString = false;
            std::size_t nonblank = 0;
            std::size_t overflowColumn = 1;
            std::size_t statementSemicolons = 0;

            auto isIdentOrClose = [](char c) {
                const auto uc = static_cast<unsigned char>(c);
                return std::isalnum(uc) || c == '_' || c == ')';
            };

            for (std::size_t pos = 0; pos < line.size(); ++pos) {
                const char ch = line[pos];
                if (inString) {
                    if (ch != '\t' && ch != ' ' && ++nonblank == 73) overflowColumn = pos + 1;
                    if (ch == '"') {
                        if (pos + 1 < line.size() && line[pos + 1] == '"') {
                            ++pos;
                            if (++nonblank == 73) overflowColumn = pos + 1;
                        } else {
                            inString = false;
                        }
                    }
                    continue;
                }
                // Check line comment outside string/char literal
                if (ch == '-' && pos + 1 < line.size() && line[pos + 1] == '-') {
                    break;
                }
                // Check VHDL character literal ('c') — avoid confusing attribute tick (sig'event)
                if (ch == '\'' && pos + 2 < line.size() && line[pos + 2] == '\'' &&
                    (pos == 0 || !isIdentOrClose(line[pos - 1]))) {
                    for (std::size_t k = 0; k < 3; ++k) {
                        const char cc = line[pos + k];
                        if (cc != '\t' && cc != ' ' && ++nonblank == 73) overflowColumn = pos + k + 1;
                    }
                    pos += 2;
                    continue;
                }
                if (ch == '"') {
                    inString = true;
                    if (++nonblank == 73) overflowColumn = pos + 1;
                    continue;
                }
                if (ch != '\t' && ch != ' ' && ++nonblank == 73) overflowColumn = pos + 1;
                if (ch == '(') {
                    ++parenDepth;
                } else if (ch == ')') {
                    if (parenDepth > 0) --parenDepth;
                } else if (ch == ';' && parenDepth == 0) {
                    ++statementSemicolons;
                }
            }
            if (nonblank > 72)
                emit(result, "GJB9765.4.14.d.1", source, lineNo, overflowColumn,
                     "该物理行在注释前包含超过 72 个非空白字节");
            if (statementSemicolons > 1)
                emit(result, "GJB9765.4.14.d.2", source, lineNo, 1,
                     "该物理行包含多条独立语句");

            if (nl == std::string::npos) break;
            lineStart = nl + 1;
            ++lineNo;
        }
    }
    for (std::size_t index = 0; index < lines.size(); ++index) {
        const auto& line = lines[index];
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;

        if (!vhdl) {
            const auto& candidates = assignmentCandidates[index];
            const bool nativePair = preprocessed.issues.empty() && candidates.size() > 1 &&
                std::ranges::any_of(candidates.begin(), candidates.end() - 1,
                                    [](bool eligible) { return eligible; });
            if (nativePair)
                emit(result, "GJB10157.5.1.6", source, index + 1, 1,
                     "一行中不止一个信号赋值语句");
        }
    }
    const auto codeLines = linesOf(codeWithoutComments(source));
    if (!vhdl) {
        const auto isAbsoluteIncludePath = [](std::string_view p) -> bool {
            if (p.empty()) return false;
            if (p.front() == '/') return true;
            if (p.size() >= 2 && p[0] == '\\' && p[1] == '\\') return true;
            if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) &&
                p[1] == ':' && (p[2] == '/' || p[2] == '\\')) return true;
            return false;
        };
        std::set<std::string> activeDefines{"SYNTHESIS"};
        if (expandedFrontend) {
            for (const auto& name : expandedFrontend->initialMacroNames) {
                if (!name.empty()) activeDefines.insert(name);
            }
        }
        for (const auto& def : options.defines) {
            const auto eq = def.find('=');
            const auto name = eq == std::string::npos ? def : def.substr(0, eq);
            if (!name.empty()) activeDefines.insert(name);
        }
        struct CondFrame { bool parentActive; bool anyTaken; bool currentActive; };
        std::vector<CondFrame> condStack;
        const auto isBranchActive = [&]() {
            return condStack.empty() || condStack.back().currentActive;
        };
        for (std::size_t index = 0; index < codeLines.size(); ++index) {
            const auto& line = codeLines[index];
            bool inStr = false;
            for (std::size_t pos = 0; pos < line.size(); ++pos) {
                const char c = line[pos];
                if (inStr) {
                    if (c == '\\' && pos + 1 < line.size()) { ++pos; continue; }
                    if (c == '"') inStr = false;
                    continue;
                }
                if (c == '"') { inStr = true; continue; }
                if (c != '`') continue;
                std::size_t wStart = pos + 1;
                while (wStart < line.size() && (line[wStart] == ' ' || line[wStart] == '\t')) ++wStart;
                std::size_t wEnd = wStart;
                while (wEnd < line.size() &&
                       (std::isalnum(static_cast<unsigned char>(line[wEnd])) || line[wEnd] == '_')) ++wEnd;
                const std::string_view dir(line.data() + wStart, wEnd - wStart);
                auto readIdentAfter = [&](std::size_t start) -> std::string {
                    while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
                    std::size_t end = start;
                    while (end < line.size() &&
                           (std::isalnum(static_cast<unsigned char>(line[end])) || line[end] == '_')) ++end;
                    return std::string(line.data() + start, end - start);
                };
                if (dir == "ifdef" || dir == "ifndef") {
                    const bool parentAct = isBranchActive();
                    const std::string macro = readIdentAfter(wEnd);
                    const bool defined = !macro.empty() && activeDefines.contains(macro);
                    const bool take = parentAct && (dir == "ifdef" ? defined : !defined);
                    condStack.push_back({parentAct, take, take});
                    break;
                }
                if (dir == "elsif") {
                    if (!condStack.empty()) {
                        auto& top = condStack.back();
                        const std::string macro = readIdentAfter(wEnd);
                        const bool defined = !macro.empty() && activeDefines.contains(macro);
                        const bool take = top.parentActive && !top.anyTaken && defined;
                        top.currentActive = take;
                        top.anyTaken = top.anyTaken || take;
                    }
                    break;
                }
                if (dir == "else") {
                    if (!condStack.empty()) {
                        auto& top = condStack.back();
                        top.currentActive = top.parentActive && !top.anyTaken;
                        top.anyTaken = true;
                    }
                    break;
                }
                if (dir == "endif") {
                    if (!condStack.empty()) condStack.pop_back();
                    break;
                }
                if (!isBranchActive()) break;
                if (dir == "define") {
                    const std::string macro = readIdentAfter(wEnd);
                    if (!macro.empty()) activeDefines.insert(macro);
                    break;
                }
                if (dir == "undef") {
                    const std::string macro = readIdentAfter(wEnd);
                    if (!macro.empty()) activeDefines.erase(macro);
                    break;
                }
                if (dir == "include") {
                    std::size_t p = wEnd;
                    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                    if (p < line.size() && (line[p] == '"' || line[p] == '<')) {
                        const char closeCh = line[p] == '"' ? '"' : '>';
                        const std::size_t pathStart = p + 1;
                        const auto pathEnd = line.find(closeCh, pathStart);
                        if (pathEnd != std::string::npos) {
                            const std::string_view incPath(line.data() + pathStart, pathEnd - pathStart);
                            if (isAbsoluteIncludePath(incPath)) {
                                // Emit once per active include directive site (not multiplied by module count).
                                emit(result, "GJB10157.5.2.7", source, index + 1, 1,
                                     "文件引用时,必须使用相对路径而不是绝对路径");
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    if (vhdl) {
        auto localUnits = sourceUnits(result, source);
        if (localUnits.size() == 1) {
            std::set<std::string> outputPorts;
            for (const auto& port : localUnits.front()->ports) {
                if (port.direction == parser::PortDirection::Output)
                    outputPorts.insert(lower(port.name));
            }
            bool architectureBody = false;
            bool awaitingArchitectureBegin = false;
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                const auto word = lower(tokens[index].text);
                if (word == "architecture") {
                    architectureBody = false;
                    awaitingArchitectureBegin = true;
                } else if (awaitingArchitectureBegin && word == "begin") {
                    architectureBody = true;
                    awaitingArchitectureBegin = false;
                } else if (architectureBody && word == "end" && index + 1 < tokens.size() &&
                           lower(tokens[index + 1].text) == "architecture") {
                    architectureBody = false;
                }
                if (!architectureBody || tokens[index].text != "<=" || index == 0) continue;
                if (tokens[index - 1].kind != parser::HdlTokenKind::Identifier) continue;
                // The same VHDL token is a relational operator in conditions.
                // Only a statement-head assignment is admitted by this
                // source adapter; an earlier <= in this statement means the
                // current operator is part of its RHS expression.
                bool assignmentHead = true;
                for (auto previous = index; previous > 0;) {
                    const auto before = lower(tokens[--previous].text);
                    if (before == ";" || before == "then" || before == "else" ||
                        before == "loop" || before == "begin" || before == "=>") break;
                    if (before == "if" || before == "elsif" || before == "while" ||
                        before == "assert" || before == "wait" || before == "until" ||
                        before == "return" || before == "exit" || before == "next" ||
                        before == "<=" || before == ":=" || before == "(") {
                        assignmentHead = false;
                        break;
                    }
                }
                if (!assignmentHead) continue;
                for (auto rhs = index + 1; rhs < tokens.size() && tokens[rhs].text != ";";
                     ++rhs) {
                    if (tokens[rhs].kind != parser::HdlTokenKind::Identifier ||
                        !outputPorts.contains(lower(tokens[rhs].text))) continue;
                    if (rhs + 2 < tokens.size() && tokens[rhs + 1].text == "'") {
                        const auto attr = lower(tokens[rhs + 2].text);
                        if (attr == "event" || attr == "range" || attr == "reverse_range" ||
                            attr == "length" || attr == "left" || attr == "right" ||
                            attr == "high" || attr == "low" || attr == "ascending" ||
                            attr == "subtype" || attr == "base") continue;
                    }
                    emit(result, "GJB9765.4.2.b", source,
                         tokens[rhs].line, tokens[rhs].column,
                         "输出端口被同模块赋值表达式回读：" + tokens[rhs].text);
                }
            }
        }
        detail::checkVhdlInternalTriState(
            source, tokens, result.structure, options, vhdlTriStateProjectCtx,
            [&](std::size_t line, std::size_t column, std::string message) {
                emit(result, "GJB9765.4.2.c", source, line, column, std::move(message));
            });
        std::set<std::size_t> nativeNameLengthCandidates;
        const auto reportLongName = [&](std::size_t tokenIndex,
                                        std::string_view category,
                                        std::size_t maximum = 20) {
            if (tokenIndex >= tokens.size() ||
                !nativeNameLengthCandidates.insert(tokenIndex).second) return;
            const auto& token = tokens[tokenIndex];
            if (token.text.size() <= maximum) return;
            emit(result, "GJB9765.4.5.f.1", source,
                 token.line, token.column,
                 std::string(category) + "名称超过 20 个字符：" + token.text);
        };
        for (const auto& object : collectVhdlNamedObjects(source, tokens))
            reportLongName(object.token, vhdlNameCategoryName(object.category));

        for (std::size_t index = 0; index < tokens.size(); ++index) {
            const auto word = lower(tokens[index].text);
            if ((word == "function" || word == "procedure") &&
                (index == 0 || lower(tokens[index - 1].text) != "end")) {
                auto name = index + 1;
                while (name < tokens.size() &&
                       (lower(tokens[name].text) == "pure" ||
                        lower(tokens[name].text) == "impure")) ++name;
                if (name < tokens.size() &&
                    tokens[name].kind == parser::HdlTokenKind::Identifier)
                    reportLongName(name, word == "function" ? "函数" : "过程");
            }
            if ((word == "process" || word == "block") && index >= 2 &&
                tokens[index - 1].text == ":" &&
                tokens[index - 2].kind == parser::HdlTokenKind::Identifier) {
                // Native AST_BLOCK enters the candidate path only when its
                // stored name is longer than 0x16 bytes; 21- and 22-byte
                // labels therefore remain excluded despite the global 20-byte
                // maximum. AST_ALWAYS/process has no corresponding gate.
                reportLongName(index - 2, word == "process" ? "进程标号" : "块标号",
                               word == "block" ? 22 : 20);
            }
        }
    }

    std::map<std::string, std::map<std::string, core::SourceLocation>>
        verilogWireDeclarations;
    if (!vhdl && preprocessed.issues.empty()) {
        for (const auto& declaration :
             VerilogNamingDeclarations(preprocessed.source, activeTokens).collect()) {
            if (declaration.subject != VerilogNamingSubject::WireLike ||
                declaration.moduleName.empty()) continue;
            const auto& token = activeTokens[declaration.tokenIndex];
            verilogWireDeclarations[declaration.moduleName].try_emplace(
                declaration.normalizedName,
                core::SourceLocation{source.path(), token.line, token.column, token.offset});
        }
    }

    std::vector<std::string> unitsInFile;
    std::size_t firstUnitLine = 0;
    for (const auto* unitPtr : sourceUnits(result, source)) {
        const auto& unit = *unitPtr;
        if (!vhdl) unitsInFile.push_back(unit.name);
        if (firstUnitLine == 0 ||
            (unit.location.line != 0 && unit.location.line < firstUnitLine)) {
            firstUnitLine = unit.location.line;
        }
        const auto verilogFileStem = !vhdl ? nativeVerilogFileStem(source.path()) : std::string{};
        if (!vhdl && verilogFileStem != unit.name) {
            emit(result, "GJB10157.5.2.11", source, unit.location.line, 1,
                 "模块名" + unit.name + "与文件名" + verilogFileStem + "不匹配.");
        }
        if (vhdl && unit.ports.empty()) {
            emit(result, "GJB9765.4.2.a", source, unit.location.line, unit.location.column,
                 "设计单元没有输入或输出端口");
        }
        for (const auto& instance : unit.instances) {
            if (vhdl) {
                for (std::size_t connection = 1;
                     connection < instance.namedConnections.size(); ++connection) {
                    const auto& previous = instance.namedConnections[connection - 1];
                    const auto& current = instance.namedConnections[connection];
                    if (previous.location.line != current.location.line) continue;
                    emit(result, "GJB9765.4.14.d.3", source,
                         current.location.line, current.location.column,
                         "同一物理行映射了多个端口信号：" + previous.formal + "、" + current.formal);
                }
                if (instance.namedConnections.size() > 1) {
                    const auto& first = instance.namedConnections.front();
                    std::size_t expectedColumn = first.location.column;
                    if (first.location.line > 0 && first.location.line <= lines.size())
                        expectedColumn = tab4DisplayColumn(lines[first.location.line - 1], first.location.column);
                    for (std::size_t connection = 1;
                         connection < instance.namedConnections.size(); ++connection) {
                        const auto& current = instance.namedConnections[connection];
                        std::size_t displayColumn = current.location.column;
                        if (current.location.line > 0 && current.location.line <= lines.size())
                            displayColumn = tab4DisplayColumn(lines[current.location.line - 1], current.location.column);
                        if (displayColumn != expectedColumn)
                            emit(result, "GJB9765.4.14.b.6", source,
                                 current.location.line, current.location.column,
                                 "端口映射名称未与前一项对齐：" + current.formal);
                        expectedColumn = displayColumn;
                    }
                }
            }
            if (vhdl && instance.hasPositionalConnections) {
                emit(result, "GJB9765.4.1.a", source, instance.location.line,
                     instance.location.column,
                     "实例使用了位置端口映射：" + instance.name);
            }
        }
        std::set<std::string> checkedVhdlClockNames;
        if (vhdl) {
            for (const auto& port : unit.ports) {
                const auto name = lower(port.name);
                if (name.find("clk") == std::string::npos) continue;
                checkedVhdlClockNames.insert(name);
                if (!name.starts_with("clk_"))
                    emit(result, "GJB9765.4.5.e", source,
                         port.location.line, port.location.column,
                         "时钟相关端口名称未以 clk_ 开始：" + port.name);
            }
        }
        std::set<std::string> checkedVerilogClockNames;
        const auto moduleDeclarations = !vhdl
            ? verilogWireDeclarations.find(unit.name)
            : verilogWireDeclarations.end();
        for (const auto& clock : unit.clocks) {
            const auto clockName = lower(clock.signal);
            if (vhdl && checkedVhdlClockNames.contains(clockName)) continue;
            // Native 5.2.13 admits relation categories 2/3, normalizes an
            // escaped name, and inserts that bytewise name into one set per
            // design record before evaluating it.  Consequently the same
            // invalid signal observed on both edges reports only once. The
            // diagnostic source and physical line come from the resolved
            // AST_WIRE declaration, not the edge occurrence; its record has
            // no column, so the source adapter uses column 1.
            if (!vhdl && !checkedVerilogClockNames.insert(clock.signal).second) continue;
            const core::SourceLocation* clockDeclaration = nullptr;
            if (!vhdl && moduleDeclarations != verilogWireDeclarations.end()) {
                const auto declaration = moduleDeclarations->second.find(clock.signal);
                if (declaration != moduleDeclarations->second.end())
                    clockDeclaration = &declaration->second;
            }
            if (!vhdl && clockDeclaration == nullptr) continue;
            if (vhdl ? !clockName.starts_with("clk_") : !nativeVerilogClockName(clock.signal)) {
                emit(result, vhdl ? "GJB9765.4.5.e" : "GJB10157.5.2.13",
                     source, vhdl ? clock.location.line : clockDeclaration->line,
                     vhdl ? clock.location.column : 1,
                     vhdl ? "时钟信号名称未以 clk_ 开始：" + clock.signal :
                         "时钟信号" + clock.signal +
                             "命名应采用“clk_x”或者“Clk_X”,其中“x”代表特定含义的时钟频率");
            }
        }
        if (!vhdl) for (const auto& reset : unit.resets) {
            if (!nativeVerilogResetName(reset.signal))
                emit(result, "GJB10157.5.2.14", source,
                     reset.location.line, 1,
                     "复位信号" + reset.signal +
                         "命名应采用“RST_X”、“Reset_X”、“rst_x”或者“reset_x”，"
                         "其中“x”为“p”时代表高电平复位，“x”为“n”时代表低电平复位");
        }
    }
    if (!vhdl && unitsInFile.size() > 1) {
        std::string message = "在源文件中找到多个模块:";
        for (std::size_t index = 0; index < unitsInFile.size(); ++index) {
            message += unitsInFile[index];
            message += index + 1 == unitsInFile.size() ? '.' : ',';
        }
        emit(result, "GJB10157.5.2.5", source,
             firstUnitLine == 0 ? 1 : firstUnitLine, 1, std::move(message));
    }
}

} // namespace eval_internal
using namespace eval_internal;

std::string_view standardRuleStateName(StandardRuleState state) noexcept {
    switch (state) {
    case StandardRuleState::Passed: return "no-violation-found";
    case StandardRuleState::Violated: return "violated";
    case StandardRuleState::ProjectContextRequired: return "project-context-required";
    case StandardRuleState::ManualReviewRequired: return "manual-review-required";
    }
    return "unknown";
}

bool hasAutomatedStandardDetector(std::string_view clauseId) noexcept {
    return std::ranges::any_of(Mappings, [&](const auto& mapping) {
               return mapping.clauseId == clauseId;
           }) || std::ranges::find(DirectClauses, clauseId) != DirectClauses.end();
}

static void evaluateStandardProfile(AnalysisResult& result,
                          std::span<const core::SourceFile> sources,
                          const AnalysisOptions& options,
                          std::span<const parser::FrontendPreprocessorResult* const> frontendInputs) {
    if (options.standardId.empty() || options.countOnly) return;
    parser::ParseCacheScope sharedParseCache;
    StandardEvalCacheScope evalCache;
    evalCache.indexStructure(result.structure);
    const auto profile = findStandardProfile(options.standardId);
    if (!profile) {
        result.errors.push_back("Unknown GJB standard profile: " + options.standardId);
        return;
    }

    FrontendInputMap frontendBySource;
    for(std::size_t i=0;i<sources.size();++i)
        frontendBySource.emplace(&sources[i],i<frontendInputs.size() ? frontendInputs[i] : nullptr);

    bool hasApplicableSource = false;
    std::vector<std::size_t> applicableIndices;
    applicableIndices.reserve(sources.size());
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!applicable(sources[i], profile->id)) continue;
        hasApplicableSource = true;
        applicableIndices.push_back(i);
    }

    const unsigned hwThreads = effectiveEvalWorkerThreads();
    const std::size_t directWorkers = std::min<std::size_t>(applicableIndices.size(), hwThreads);

    // M2-03: Pre-warm ONE immutable shared ParseCache + StandardEvalCache snapshot
    // in parallel across worker threads so directChecks, all Verilog rule passes,
    // and ir::buildDesignIr share one copy of tokens, parsed units, and
    // FrontendSourceViews with zero lock contention and drastically lower RSS.
    if (applicableIndices.size() >= 4 && directWorkers >= 2) {
        std::vector<parser::ParseCacheStatePtr> workerParseStates(directWorkers);
        std::vector<std::unique_ptr<StandardEvalCacheState>> workerEvalStates(directWorkers);
        std::atomic<std::size_t> nextPrewarm{0};
        std::vector<std::thread> prewarmThreads;
        prewarmThreads.reserve(directWorkers);
        for (std::size_t w = 0; w < directWorkers; ++w) {
            prewarmThreads.emplace_back([&, w] {
                parser::ParseCacheScope wp;
                StandardEvalCacheScope we;
                for (;;) {
                    const auto slot = nextPrewarm.fetch_add(1, std::memory_order_relaxed);
                    if (slot >= applicableIndices.size()) break;
                    const auto i = applicableIndices[slot];
                    (void)standardTokensView(sources[i]);
                    if (profile->id == "GJB10157-2021") {
                        const auto* fe = i < frontendInputs.size() ? frontendInputs[i] : nullptr;
                        if (fe) {
                            std::optional<parser::FrontendSourceView> dummy;
                            const auto& view = cachedFrontendSourceView(sources[i], *fe, dummy);
                            if (fe->issues.empty()) {
                                (void)parser::parseDesignUnitsView(fe->source);
                                (void)standardTokensView(fe->source);
                            }
                            if (view.admitted()) {
                                (void)standardTokensView(view.input());
                                (void)parser::parseDesignUnitsView(view.input());
                                (void)parser::extractTimingInfoView(view.input());
                            }
                        }
                    }
                }
                workerParseStates[w] = wp.extractState();
                workerEvalStates[w] = we.extractState();
            });
        }
        for (auto& t : prewarmThreads) t.join();
        for (auto& st : workerParseStates) sharedParseCache.mergeState(std::move(st));
        for (auto& st : workerEvalStates) evalCache.mergeState(std::move(st));
    }

    // Reuse the analyzer's import session, including its exact source order and
    // clear boundary. Never independently expand the same project twice.
    std::map<std::string,std::size_t> frontendModules;
    bool frontendModuleIndexKnown=true;
    if (profile->id == "GJB10157-2021") {
        for(std::size_t i=0;i<sources.size();++i) {
            if(!applicable(sources[i],profile->id)) continue;
            const auto* input=i<frontendInputs.size() ? frontendInputs[i] : nullptr;
            if(!input || !input->issues.empty()) { frontendModuleIndexKnown=false;continue; }
            for(const auto& unit : *parser::parseDesignUnitsView(input->source))
                if(unit.kind==parser::DesignUnitKind::VerilogModule) ++frontendModules[unit.name];
        }
        std::optional<ExpandedWidthProject> widthFallback;
        (void)cachedExpandedWidthProject(sources, frontendBySource, widthFallback);
    }

    // Exported native setTopModule() returns failure unless the canonical name
    // resolves to exactly one parsed design record. Do not fall back to an
    // inferred graph root after the user explicitly selected a missing or
    // ambiguous design, because that would fabricate top-sensitive results.
    if (options.topModule) {
        const auto expectedKind = profile->id == "GJB9765-2020"
            ? parser::DesignUnitKind::VhdlEntity
            : parser::DesignUnitKind::VerilogModule;
        std::size_t matches{};
        if(profile->id=="GJB10157-2021") {
            if(!frontendModuleIndexKnown) {
                result.errors.push_back("顶层设计无法可靠确认，请先处理宏或包含文件问题："+*options.topModule);
                std::erase_if(result.violations, [](const Violation& v) {
                    return !v.ruleId.starts_with("PP-") && !v.ruleId.starts_with("SYNTAX-");
                });
                return;
            }
            const auto found=frontendModules.find(std::string(configuredVerilogTop(*options.topModule)));
            if(found!=frontendModules.end()) matches=found->second;
        } else {
            matches=static_cast<std::size_t>(std::ranges::count_if(result.structure,[&](const auto& unit) {
                return unit.kind==expectedKind && selectedTop(unit,options);
            }));
        }
        if (matches != 1) {
            result.errors.push_back(matches == 0
                ? "指定的顶层设计不存在：" + *options.topModule
                : "指定的顶层设计名称不唯一：" + *options.topModule);
            return;
        }
    }

    const auto* readOnlyParseParent = sharedParseCache.state();
    const auto* readOnlyEvalParent = evalCache.state();

    // C-CL04: Freeze pre-existing generic semantic facts (including RTL-LATCH-INFERRED)
    // BEFORE any directChecks or parallel rule passes run, so single-threaded and
    // multi-threaded paths observe the exact same immutable fact set.
    const std::vector<Violation> frozenGenericFacts = result.violations;

    // C2: Build project-wide VHDL entity/architecture hierarchy context ONCE before directChecks
    // so split-file entities/architectures, file ordering, and top vs child port boundaries resolve identically.
    std::optional<detail::VhdlTriStateProjectContext> vhdlTriStateProjectCtx;
    std::optional<parser::VhdlProjectTypeContext> vhdlTypeProjectCtx;
    if (profile->id == "GJB9765-2020" && !applicableIndices.empty()) {
        std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>> vhdlTokOwners;
        std::vector<const std::vector<parser::HdlToken>*> vhdlTokPtrs;
        vhdlTokOwners.reserve(applicableIndices.size());
        vhdlTokPtrs.reserve(applicableIndices.size());
        vhdlTypeProjectCtx.emplace();
        for (const auto i : applicableIndices) {
            auto tp = standardTokensView(sources[i]);
            parser::vhdl_cov_detail::collectRecordsAndConstantsFromTokens(*tp, *vhdlTypeProjectCtx, true);
            vhdlTokPtrs.push_back(tp.get());
            vhdlTokOwners.push_back(std::move(tp));
        }
        vhdlTriStateProjectCtx = detail::VhdlTriStateProjectContext::build(
            result.structure, vhdlTokPtrs, options);
    }
    const auto* vhdlTriStateCtxPtr = vhdlTriStateProjectCtx ? &*vhdlTriStateProjectCtx : nullptr;
    const auto* vhdlTypeCtxPtr = vhdlTypeProjectCtx ? &*vhdlTypeProjectCtx : nullptr;

    if (applicableIndices.size() >= 4 && directWorkers >= 2) {
        std::vector<std::vector<Violation>> perFileViolations(applicableIndices.size());
        std::atomic<std::size_t> nextSlot{0};
        std::vector<std::thread> threads;
        threads.reserve(directWorkers);
        for (std::size_t w = 0; w < directWorkers; ++w) {
            threads.emplace_back([&] {
                parser::ParseCacheScope workerParseCache(readOnlyParseParent);
                StandardEvalCacheScope workerEvalCache(readOnlyEvalParent);
                AnalysisResult localResult;
                localResult.structure = result.structure;
                workerEvalCache.bindStructure(&localResult.structure);
                for (;;) {
                    const auto slot = nextSlot.fetch_add(1, std::memory_order_relaxed);
                    if (slot >= applicableIndices.size()) break;
                    const auto i = applicableIndices[slot];
                    localResult.violations.clear();
                    directChecks(localResult, sources[i], profile->id, options,
                                 i < frontendInputs.size() ? frontendInputs[i] : nullptr,
                                 frontendModules, frontendModuleIndexKnown, frozenGenericFacts,
                                 vhdlTriStateCtxPtr, vhdlTypeCtxPtr);
                    perFileViolations[slot] = std::move(localResult.violations);
                }
            });
        }
        for (auto& t : threads) t.join();
        for (auto& batch : perFileViolations) {
            result.violations.insert(result.violations.end(),
                                     std::make_move_iterator(batch.begin()),
                                     std::make_move_iterator(batch.end()));
        }
    } else {
        for (const auto i : applicableIndices) {
            directChecks(result, sources[i], profile->id, options,
                         i < frontendInputs.size() ? frontendInputs[i] : nullptr,
                         frontendModules, frontendModuleIndexKnown, frozenGenericFacts,
                         vhdlTriStateCtxPtr, vhdlTypeCtxPtr);
        }
    }
    const bool parallelizeVerilogPasses =
        profile->id == "GJB10157-2021" && hasApplicableSource &&
        hwThreads >= 2 &&
        (applicableIndices.size() >= 4 ||
         std::ranges::any_of(applicableIndices, [&](std::size_t idx) {
             return sources[idx].content().size() >= 20000;
         }));

    if (parallelizeVerilogPasses) {
        // M2-03 / M3C-P1-04: Overlap the independent Verilog pass groups, the project-level
        // async-reset pass, and VerilogProjectParamEnvs::build concurrently on read-only cache
        // snapshots, then fan out checkExpandedControlAndSubprogramRules across all cores with
        // the prebuilt parameter environment. Exact pre-sort violation order is preserved.
        std::array<std::vector<Violation>, 4> passViolations;
        std::array<std::map<std::string, RuleIncompleteNote>, 4> passIncompleteNotes;
        std::vector<Violation> asyncProjViolations;
        detail::VerilogProjectParamEnvs prebuiltParamEnvs;

        auto runGroup = [&](std::size_t slot, bool needsStructure, auto fn) {
            parser::ParseCacheScope workerParseCache(readOnlyParseParent);
            StandardEvalCacheScope workerEvalCache(readOnlyEvalParent);
            AnalysisResult local;
            if (needsStructure) {
                local.structure = result.structure;
                workerEvalCache.bindStructure(&local.structure);
            }
            fn(local);
            passViolations[slot] = std::move(local.violations);
            passIncompleteNotes[slot] = std::move(local.incompleteRuleNotes);
        };
        std::thread t0([&] {
            runGroup(0, true, [&](AnalysisResult& r) {
                checkExpandedClockAndResetRules(r, sources, options, frontendBySource, false);
            });
        });
        std::thread tAsyncProj([&] {
            parser::ParseCacheScope workerParseCache(readOnlyParseParent);
            StandardEvalCacheScope workerEvalCache(readOnlyEvalParent);
            AnalysisResult local;
            runExpandedAsyncResetProjectPass(local, sources, frontendBySource);
            asyncProjViolations = std::move(local.violations);
        });
        std::thread tParam([&] {
            parser::ParseCacheScope workerParseCache(readOnlyParseParent);
            StandardEvalCacheScope workerEvalCache(readOnlyEvalParent);
            prebuiltParamEnvs = buildExpandedVerilogParamEnvs(sources, options, frontendBySource);
        });
        std::thread t1([&] {
            runGroup(1, true, [&](AnalysisResult& r) {
                checkExpandedPortAndTopRules(r, sources, options, frontendBySource);
            });
        });
        std::thread t2([&] {
            runGroup(2, false, [&](AnalysisResult& r) {
                checkNativeVerilogAssignmentWidths(r, sources, options, frontendBySource);
                checkNativeVerilogCaseFallback(r, sources, options, frontendBySource);
                checkNativeVerilogCaseOverlap(r, sources, options, frontendBySource);
                checkNativeVerilogCaseItemWidths(r, sources, options, frontendBySource);
                checkNativeVerilogConditionWidths(r, sources, frontendBySource);
                checkNativeVerilogVectorLogical(r, sources, options, frontendBySource);
            });
        });
        runGroup(3, true, [&](AnalysisResult& r) {
            checkNativeVerilogParameterReuse(r, sources, options, frontendBySource);
            checkNativeVerilogLineLength(r, sources, options, frontendBySource);
            checkNativeVerilogCommentRatio(r, sources, options, frontendBySource);
            checkNativeVerilogPortConnectionWidths(r, sources, options, frontendBySource);
            checkNativeVerilogInoutToUnidirectionalPorts(r, sources, frontendBySource);
        });
        t0.join();
        tAsyncProj.join();
        tParam.join();
        t1.join();
        t2.join();

        AnalysisResult controlResult;
        controlResult.structure = result.structure;
        checkExpandedControlAndSubprogramRules(
            controlResult, sources, options, frontendBySource,
            &frozenGenericFacts, readOnlyParseParent, readOnlyEvalParent, &prebuiltParamEnvs);

        // Preserve exact deterministic pre-sort merge order:
        // Group 0 (ClockAndReset + AsyncResetProj) -> ControlAndSubprogram -> Group 1 -> Group 2 -> Group 3.
        result.violations.insert(result.violations.end(),
                                 std::make_move_iterator(passViolations[0].begin()),
                                 std::make_move_iterator(passViolations[0].end()));
        result.violations.insert(result.violations.end(),
                                 std::make_move_iterator(asyncProjViolations.begin()),
                                 std::make_move_iterator(asyncProjViolations.end()));
        result.violations.insert(result.violations.end(),
                                 std::make_move_iterator(controlResult.violations.begin()),
                                 std::make_move_iterator(controlResult.violations.end()));
        for (std::size_t slot = 1; slot < passViolations.size(); ++slot) {
            result.violations.insert(result.violations.end(),
                                     std::make_move_iterator(passViolations[slot].begin()),
                                     std::make_move_iterator(passViolations[slot].end()));
        }
        auto mergeIncompleteNotes = [&](const std::map<std::string, RuleIncompleteNote>& notes) {
            for (const auto& [clauseId, inc] : notes) {
                auto& dst = result.incompleteRuleNotes[clauseId];
                if (dst.reasonCode.empty() || inc.reasonCode == "node_limit_exceeded") {
                    dst.reasonCode = inc.reasonCode;
                } else if (!inc.reasonCode.empty() && dst.reasonCode.find(inc.reasonCode) == std::string::npos) {
                    dst.reasonCode += "," + inc.reasonCode;
                }
                if (dst.detail.empty()) {
                    dst.detail = inc.detail;
                } else if (!inc.detail.empty() && dst.detail.find(inc.detail) == std::string::npos) {
                    dst.detail += "；" + inc.detail;
                }
            }
        };
        mergeIncompleteNotes(passIncompleteNotes[0]);
        mergeIncompleteNotes(controlResult.incompleteRuleNotes);
        for (std::size_t slot = 1; slot < passIncompleteNotes.size(); ++slot) {
            mergeIncompleteNotes(passIncompleteNotes[slot]);
        }
    } else if (profile->id == "GJB10157-2021") {
        checkExpandedClockAndResetRules(result,sources,options,frontendBySource);
        checkExpandedControlAndSubprogramRules(result,sources,options,frontendBySource,&frozenGenericFacts);
        checkExpandedPortAndTopRules(result,sources,options,frontendBySource);
        checkNativeVerilogParameterReuse(result, sources, options,frontendBySource);
        checkNativeVerilogLineLength(result, sources, options,frontendBySource);
        checkNativeVerilogCommentRatio(result, sources, options,frontendBySource);
        checkNativeVerilogPortConnectionWidths(result, sources, options,frontendBySource);
        checkNativeVerilogInoutToUnidirectionalPorts(result, sources, frontendBySource);
        checkNativeVerilogAssignmentWidths(result, sources, options,frontendBySource);
        checkNativeVerilogCaseFallback(result, sources, options,frontendBySource);
        checkNativeVerilogCaseOverlap(result, sources, options,frontendBySource);
        checkNativeVerilogCaseItemWidths(result, sources, options,frontendBySource);
        checkNativeVerilogConditionWidths(result, sources, frontendBySource);
        checkNativeVerilogVectorLogical(result, sources, options,frontendBySource);
    }
    if (hasApplicableSource) {
        std::vector<core::SourceFile> irSources;
        std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>> irTokens;
        std::vector<const parser::FrontendSourceView*> irViews;
        std::vector<std::optional<parser::FrontendSourceView>> localIrViews(sources.size());
        irSources.reserve(sources.size());
        irTokens.reserve(sources.size());
        irViews.reserve(sources.size());
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (!applicable(sources[i], profile->id)) continue;
            const auto* fe = i < frontendInputs.size() ? frontendInputs[i] : nullptr;
            if (profile->id == "GJB10157-2021" && fe && fe->issues.empty()) {
                const auto& view = cachedFrontendSourceView(sources[i], *fe, localIrViews[i]);
                if (view.admitted()) {
                    irSources.push_back(view.input());
                    irTokens.push_back(standardTokensView(view.input()));
                    irViews.push_back(&view);
                    continue;
                }
            }
            irSources.push_back(sources[i]);
            irTokens.push_back(standardTokensView(sources[i]));
            irViews.push_back(nullptr);
        }
        const auto tIrBuildStart = std::chrono::steady_clock::now();
        const auto designIr = ir::buildDesignIr(irSources, irTokens);
        const auto tIrBuildEnd = std::chrono::steady_clock::now();
        result.timings.standardRtlIrBuildMs =
            std::chrono::duration<double, std::milli>(tIrBuildEnd - tIrBuildStart).count();
        project::ConstraintModel constraintModel;
        if (!options.constraintFiles.empty()) {
            constraintModel = project::loadConstraintFiles(options.constraintFiles);
            for (const auto& err : constraintModel.errors) {
                result.errors.push_back(err);
            }
        }
        const auto* constraintsPtr = constraintModel.empty() ? nullptr : &constraintModel;
        const auto firstIrViolation = result.violations.size();
        const auto tIrRulesStart = std::chrono::steady_clock::now();
        if (profile->id == "GJB10157-2021") {
            ir::evaluateIndustrialVerilogRules(designIr, options, result, constraintsPtr);
        } else if (profile->id == "GJB9765-2020") {
            ir::evaluateIndustrialVhdlRules(designIr, options, result, constraintsPtr);
        }
        result.timings.standardRtlIrRulesMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tIrRulesStart).count();
        if (profile->id == "GJB10157-2021" && firstIrViolation < result.violations.size()) {
            std::unordered_map<std::string, const parser::FrontendSourceView*> irViewByPath;
            irViewByPath.reserve(irSources.size() * 2 + 1);
            for (std::size_t idx = 0; idx < irSources.size(); ++idx) {
                if (irViews[idx]) {
                    irViewByPath.try_emplace(core::pathToGenericUtf8(irSources[idx].path()), irViews[idx]);
                }
            }
            for (std::size_t v = firstIrViolation; v < result.violations.size(); ++v) {
                auto& viol = result.violations[v];
                if (const auto it = irViewByPath.find(core::pathToGenericUtf8(viol.file));
                    it != irViewByPath.end()) {
                    const auto mapped = it->second->reportLocation(viol.line, viol.column);
                    viol.file = mapped.location.file;
                    viol.line = mapped.location.line;
                    viol.column = mapped.location.column;
                }
            }
        }
    }
    if (!hasApplicableSource && !sources.empty()) {
        result.errors.push_back("Selected standard " + std::string(profile->id) +
            " does not apply to the provided HDL language.");
    }

    auto original = std::move(result.violations);
    result.violations.clear();
    std::vector<Violation> standardized;
    standardized.reserve(original.size());
    using MappingEntryType = std::remove_cvref_t<decltype(Mappings[0])>;
    struct IndexedMapping {
        const MappingEntryType* mapping;
        const StandardRuleEntry* entry;
        std::string summary;
    };
    std::unordered_map<std::string_view, std::vector<IndexedMapping>> mappingsByRule;
    mappingsByRule.reserve(64);
    for (const auto& mapping : Mappings) {
        if (mapping.standardId != profile->id) continue;
        if (mapping.clauseId == "GJB10157.6.2.2") continue;
        const auto* entry = inventoryEntry(mapping.clauseId);
        const auto detail = findStandardRuleDetail(mapping.clauseId);
        if (!entry || !detail) continue;
        mappingsByRule[mapping.analyzerRuleId].push_back({&mapping, entry, std::string(detail->summary)});
    }
    const auto topModuleConfigured = options.topModule ? std::optional<std::string>(configuredVerilogTop(*options.topModule)) : std::nullopt;
    for (const auto& violation : original) {
        bool mapped = false;
        if (const auto mit = mappingsByRule.find(violation.ruleId); mit != mappingsByRule.end()) {
            for (const auto& im : mit->second) {
                const auto& mapping = *im.mapping;
                if (mapping.clauseId == "GJB10157.5.2.10" && topModuleConfigured &&
                    (!violation.module || *violation.module != *topModuleConfigured)) continue;
                if (mapping.clauseId == "GJB9765.4.4.b" &&
                    nativeVhdlSignalHasAnyUse(sources, violation)) continue;
                auto translated = violation;
                translated.ruleId = std::string(mapping.clauseId);
                translated.severity = im.entry->severity;
                if (mapping.clauseId == "GJB10157.5.2.10") {
                    const std::string sigName = violation.signal.value_or(std::string{});
                    if (violation.ruleId == "RTL-WRITE-ONLY-SIGNAL") {
                        translated.message = "内部信号 " + sigName + " 被驱动但无负载（悬空/未使用）";
                    } else {
                        translated.message = "禁止顶层的输入管脚" + sigName + "悬空";
                    }
                    translated.column = 1;
                }
                if (mapping.clauseId == "GJB10157.5.2.16") {
                    translated.message = "禁止使用defparam语句";
                    translated.column = 1;
                }
                if (mapping.clauseId == "GJB10157.5.2.18") {
                    translated.message = violation.ruleId == "RTL-UNUSED-INPUT-PORT" ?
                        "冗余的端口" : "冗余的内部信号";
                }
                if (mapping.clauseId == "GJB10157.9.4.7") {
                    constexpr std::string_view genericPrefix =
                        "Combinational dependency cycle: ";
                    translated.message = "检测到组合回路";
                    if (violation.message.starts_with(genericPrefix)) {
                        auto members = violation.message.substr(genericPrefix.size());
                        for (std::size_t separator = members.find(", ");
                             separator != std::string::npos;
                             separator = members.find(", ", separator + 3)) {
                            members.replace(separator, 2, "、");
                        }
                        translated.message += members;
                    }
                } else if (mapping.clauseId == "GJB10157.9.4.8") {
                    translated.message = "信号";
                    translated.message += violation.signal.value_or("<未知>");
                    translated.message += "索引超出指定的数组范围";
                }
                translated.description = im.summary;
                translated.recommendation = "按照该 GJB 条款及标准中的遵循示例修改代码。";
                standardized.push_back(std::move(translated));
                mapped = true;
            }
        }
        if (!mapped && (violation.ruleId.starts_with("SYNTAX-") ||
                        violation.ruleId.starts_with("PP-"))) {
            if (profile->id == "GJB10157-2021")
                result.errors.push_back(core::pathToUtf8(violation.file)+":"+std::to_string(violation.line)+": "+violation.message);
            else standardized.push_back(violation);
        }
    }
    for (auto& violation : original) {
        if (violation.ruleId.starts_with("GJB")) standardized.push_back(std::move(violation));
    }
    result.violations = std::move(standardized);

    // M2-02: Precompute exact std::filesystem::path order ranks once over unique paths,
    // eliminating O(N log N * path_depth) libc++ PathParser::increment() overhead while
    // preserving a 100% mathematically isomorphic sort order.
    {
        std::unordered_map<std::filesystem::path::string_type, std::uint32_t> pathToRank;
        std::vector<std::filesystem::path> uniquePaths;
        uniquePaths.reserve(sources.size() * 2 + 16);
        auto collectPath = [&](const std::filesystem::path& p) {
            if (pathToRank.try_emplace(p.native(), 0U).second) {
                uniquePaths.push_back(p);
            }
        };
        for (const auto& v : result.violations) {
            collectPath(v.file);
            if (v.identity) collectPath(v.identity->parsedLocation.file);
        }
        std::sort(uniquePaths.begin(), uniquePaths.end());
        for (std::uint32_t r = 0; r < uniquePaths.size(); ++r) {
            pathToRank[uniquePaths[r].native()] = r;
        }
        struct SortRec {
            std::uint32_t idx;
            std::uint32_t fileRank;
            std::uint32_t idFileRank;
        };
        std::vector<SortRec> order;
        order.reserve(result.violations.size());
        for (std::uint32_t i = 0; i < result.violations.size(); ++i) {
            const auto& v = result.violations[i];
            const std::uint32_t fr = pathToRank.find(v.file.native())->second;
            const std::uint32_t ifr = v.identity
                ? pathToRank.find(v.identity->parsedLocation.file.native())->second
                : 0U;
            order.push_back({i, fr, ifr});
        }
        std::sort(order.begin(), order.end(), [&](const SortRec& a, const SortRec& b) {
            const auto& left = result.violations[a.idx];
            const auto& right = result.violations[b.idx];
            if (a.fileRank != b.fileRank) return a.fileRank < b.fileRank;
            if (left.line != right.line) return left.line < right.line;
            if (left.column != right.column) return left.column < right.column;
            if (left.ruleId != right.ruleId) return left.ruleId < right.ruleId;
            if (left.message != right.message) return left.message < right.message;
            if (left.identity.has_value() != right.identity.has_value()) return !left.identity;
            if (!left.identity) return false;
            const auto& li = *left.identity;
            const auto& ri = *right.identity;
            if (li.inputOrdinal != ri.inputOrdinal) return li.inputOrdinal < ri.inputOrdinal;
            if (li.producer != ri.producer) return li.producer < ri.producer;
            if (li.occurrence != ri.occurrence) return li.occurrence < ri.occurrence;
            if (a.idFileRank != b.idFileRank) return a.idFileRank < b.idFileRank;
            if (li.parsedLocation.line != ri.parsedLocation.line) return li.parsedLocation.line < ri.parsedLocation.line;
            if (li.parsedLocation.column != ri.parsedLocation.column) return li.parsedLocation.column < ri.parsedLocation.column;
            return li.parsedLocation.byteOffset < ri.parsedLocation.byteOffset;
        });
        std::vector<Violation> sortedViols;
        sortedViols.reserve(result.violations.size());
        for (const auto& rec : order) {
            sortedViols.push_back(std::move(result.violations[rec.idx]));
        }
        result.violations = std::move(sortedViols);
    }

    static const std::unordered_set<std::string_view> kMultiplicityRetainedRules = {
        "GJB9765.4.10.h", "GJB9765.4.8.e", "GJB9765.4.6.c",
        "GJB10157.7.1.3", "GJB10157.7.1.2",
        "GJB10157.5.1.4", "GJB10157.5.1.7",
        "GJB10157.5.2.7", "GJB10157.5.2.1", "GJB10157.5.2.2", "GJB10157.5.2.4",
        "GJB10157.5.2.16", "GJB10157.5.2.15", "GJB10157.5.2.17",
        "GJB10157.5.3.1", "GJB10157.5.3.2", "GJB10157.5.3.3", "GJB10157.5.3.4", "GJB10157.5.3.5",
        "GJB10157.6.1.2", "GJB10157.6.1.4", "GJB10157.6.1.6",
        "GJB10157.6.2.1", "GJB10157.6.2.2", "GJB10157.6.2.3", "GJB10157.6.2.7",
        "GJB10157.9.2.9"
    };
    const auto identityKey = [](const DiagnosticIdentity& value) {
        return std::tie(value.inputOrdinal, value.producer, value.occurrence,
            value.parsedLocation.file, value.parsedLocation.line, value.parsedLocation.column,
            value.parsedLocation.byteOffset);
    };
    result.violations.erase(std::unique(result.violations.begin(), result.violations.end(),
        [&](const auto& left, const auto& right) {
            if (left.line != right.line || left.column != right.column ||
                left.ruleId != right.ruleId || left.message != right.message ||
                left.file.native() != right.file.native()) return false;
            if (left.identity && right.identity)
                return identityKey(*left.identity) == identityKey(*right.identity);
            if (left.identity.has_value() != right.identity.has_value()) return false;
            if (kMultiplicityRetainedRules.contains(left.ruleId)) return false;
            return true;
        }), result.violations.end());

    if (!options.disabledRules.empty()) {
        std::unordered_set<std::string> disabledLower;
        bool disableAll = false;
        for (const auto& disabled : options.disabledRules) {
            const auto ld = lower(disabled);
            if (ld == "all") { disableAll = true; break; }
            disabledLower.insert(ld);
        }
        if (disableAll) {
            result.violations.clear();
        } else {
            std::erase_if(result.violations, [&](const auto& violation) {
                return disabledLower.contains(lower(violation.ruleId)) ||
                       disabledLower.contains(lower(standardRuleDisplayId(violation.ruleId)));
            });
        }
    }
    for (const auto& override : options.severityOverrides) {
        for (auto& violation : result.violations) {
            if (lower(override.ruleId) == lower(violation.ruleId) ||
                lower(override.ruleId) == lower(standardRuleDisplayId(violation.ruleId))) {
                violation.severity = override.severity;
            }
        }
    }

    if (profile->id == "GJB10157-2021") {
        result.severityOverrides.clear();
        std::erase_if(result.violations,[&](const auto& violation) {
            const auto id=standardRuleDisplayId(violation.ruleId);
            if(violation.ruleId.starts_with("GJB10157.") && (id.starts_with("R-")||id.starts_with("A-")))return false;
            result.errors.push_back("检测结果包含未支持的 Verilog 规则编号，请检查规则配置。");return true;
        });
        for (auto& violation : result.violations) {
            const auto id = standardRuleDisplayId(violation.ruleId);
            if (id.starts_with("R-")) violation.severity = Severity::Error;
            else if (id.starts_with("A-")) violation.severity = Severity::Suggestion;
        }
    }

    std::set<std::string> violated;
    for (const auto& violation : result.violations) {
        if (violation.ruleId.starts_with("GJB")) violated.insert(violation.ruleId);
    }
    result.standardAssessments.clear();
    for (const auto& entry : standardRuleInventory()) {
        if (entry.standardId != profile->id) continue;
        const auto detail = findStandardRuleDetail(entry.clauseId);
        StandardRuleState state = StandardRuleState::ManualReviewRequired;
        if (violated.contains(std::string(entry.clauseId))) {
            state = StandardRuleState::Violated;
        } else if (entry.clauseId == "GJB9765.4.12.d" && !options.constraintFiles.empty()) {
            state = StandardRuleState::Passed;
        } else if (detail && detail->assessmentMode == StandardAssessmentMode::ProjectContext) {
            state = StandardRuleState::ProjectContextRequired;
        }
        StandardRuleAssessment assessment;
        assessment.clauseId = std::string(entry.clauseId);
        assessment.state = state;
        if (const auto incIt = result.incompleteRuleNotes.find(std::string(entry.clauseId));
            incIt != result.incompleteRuleNotes.end()) {
            // Preserve Violated if cycles were already found; otherwise keep ManualReviewRequired (never Passed).
            if (assessment.state == StandardRuleState::Passed) {
                assessment.state = StandardRuleState::ManualReviewRequired;
            }
            assessment.incomplete = true;
            assessment.incompleteReasonCode = incIt->second.reasonCode;
            assessment.incompleteDetail = incIt->second.detail;
        }
        result.standardAssessments.push_back(std::move(assessment));
    }
}

// Existing physical-source adapters may only consume their source-bound
// model. Expanded core diagnostics have already been computed and mapped;
// do not feed their mapped byte offsets back into those legacy token models.
void applyStandardProfile(AnalysisResult& result,std::span<const core::SourceFile> sources,
    const AnalysisOptions& options,
    std::span<const parser::FrontendPreprocessorResult* const> frontendInputs,
    std::vector<parser::DesignUnitInfo> sourceBoundStructure) {
    const auto profile=findStandardProfile(options.standardId);
    if(!profile || profile->id!="GJB10157-2021") {
        evaluateStandardProfile(result,sources,options,frontendInputs);
        return;
    }
    result.severityOverrides.clear();
    AnalysisResult evaluation;
    evaluation.structure=std::move(sourceBoundStructure);
    evaluation.violations=std::move(result.violations);
    evaluation.errors=std::move(result.errors);
    evaluateStandardProfile(evaluation,sources,options,frontendInputs);
    result.violations=std::move(evaluation.violations);
    result.errors=std::move(evaluation.errors);
    result.incompleteRuleNotes=std::move(evaluation.incompleteRuleNotes);
    result.standardAssessments=std::move(evaluation.standardAssessments);
    result.timings.standardRtlIrBuildMs = evaluation.timings.standardRtlIrBuildMs;
    result.timings.standardRtlIrRulesMs = evaluation.timings.standardRtlIrRulesMs;
    // Preserve cross-module / opposite-edge CDC summaries discovered prior to standard
    // evaluation and merge with IR-level CDC summaries (IR-verified status takes precedence
    // over scalar-only legacy direct-crossing checks).
    for (auto& incoming : evaluation.cdcCrossings) {
        bool merged = false;
        for (auto& existing : result.cdcCrossings) {
            if (existing.moduleName == incoming.moduleName &&
                existing.sourceClock == incoming.sourceClock &&
                existing.destinationClock == incoming.destinationClock &&
                existing.signalName == incoming.signalName) {
                const bool existingExempt = (existing.status == "synchronous-constraint" ||
                                             existing.status == "false-path");
                if (!existingExempt) {
                    existing.status = std::move(incoming.status);
                    existing.location = incoming.location;
                }
                merged = true;
                break;
            }
        }
        if (!merged) result.cdcCrossings.push_back(std::move(incoming));
    }
    result.fsmDiagrams=std::move(evaluation.fsmDiagrams);
    result.moduleMetrics=std::move(evaluation.moduleMetrics);
    // Refresh per-module CDC risk counts now that hierarchical & IR CDC crossings are merged.
    for (auto& metric : result.moduleMetrics) {
        std::size_t risks = 0;
        for (const auto& c : result.cdcCrossings) {
            if (c.moduleName == metric.moduleName &&
                c.status != "synchronized" && c.status != "gray-synchronized" &&
                c.status != "synchronous-constraint" && c.status != "false-path") {
                ++risks;
            }
        }
        metric.cdcRiskCount = risks;
    }
}

} // namespace fpga::analysis
