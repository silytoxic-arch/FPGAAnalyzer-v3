#pragma once

#include "analysis/analyzer.h"
#include "core/source.h"
#include "parser/design_parser.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fpga::project { struct ConstraintModel; }

namespace fpga::analysis::ir {

// Zero-allocation ASCII case-insensitive helpers shared across IR and rules.
[[nodiscard]] inline char asciiLowerChar(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] inline bool asciiEqualInsensitive(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (asciiLowerChar(a[i]) != asciiLowerChar(b[i])) return false;
    }
    return true;
}

[[nodiscard]] inline std::string asciiLower(std::string_view text) {
    std::string out;
    out.resize(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) out[i] = asciiLowerChar(text[i]);
    return out;
}

[[nodiscard]] inline bool asciiStartsWithInsensitive(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    return asciiEqualInsensitive(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] inline bool asciiContainsInsensitive(std::string_view text, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > text.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= text.size(); ++i) {
        if (asciiEqualInsensitive(text.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// Fast O(N) precomputed token index eliminating O(N^2) bracket/block/line scans.
struct IndexedProcessSpan {
    std::size_t beginToken{0};
    std::size_t endToken{0}; // exclusive
    std::size_t startLine{0};
    std::size_t endLine{0};
    std::size_t startOffset{0};
    std::size_t endOffset{0};
    bool insideGenerateOrBlock{false};
};

struct TokenIndex {
    const std::vector<parser::HdlToken>* tokens{nullptr};
    bool caseInsensitive{false};
    // Matching closing token index for '(', '[', '{' (0 / npos if unmatched).
    std::vector<std::size_t> closeDelim;
    // Lowercased token texts (populated for VHDL).
    std::vector<std::string> lowered;
    // Pre-indexed VHDL processes / Verilog always blocks in source order.
    std::vector<IndexedProcessSpan> processes;

    [[nodiscard]] static TokenIndex build(const std::vector<parser::HdlToken>& tokens, bool vhdl);

    [[nodiscard]] std::optional<std::size_t> findTokenAt(std::size_t line, std::size_t column) const noexcept;
    [[nodiscard]] std::optional<std::size_t> findProcessContainingLine(std::size_t line) const noexcept;
    [[nodiscard]] std::string_view tokenKey(std::size_t index) const noexcept;
    [[nodiscard]] bool isWord(std::size_t index, std::string_view word) const noexcept;
};

struct SignalDeclIr {
    std::string name;
    std::string key; // exact for Verilog, lowercased for VHDL
    std::string typeName;
    bool isPort{false};
    parser::PortDirection portDirection{parser::PortDirection::Unknown};
    bool isReg{false};
    bool isWire{false};
    bool isSigned{false};
    bool isEnum{false};
    std::optional<std::size_t> width;
    std::optional<std::int64_t> msb;
    std::optional<std::int64_t> lsb;
    bool isArray{false};
    std::optional<std::int64_t> arrayLow;
    std::optional<std::int64_t> arrayHigh;
    core::SourceLocation location;
};

struct ExprSummary {
    std::optional<std::size_t> width;
    std::optional<std::int64_t> constantValue;
    bool isSigned{false};
    bool hasUnsignedTerm{false};
    bool hasSignedTerm{false};
    bool hasArithmeticOp{false};
    bool hasMixedSignedArithmetic{false};
    bool containsXZ{false};
    bool containsZ{false};
    bool isCombinationalExpr{false}; // true if uses operators (not just single identifier/literal)
    bool hasBitSelectOrSlice{false};
    std::vector<std::string> referencedKeys; // signal/port keys read
};

struct AssignmentIr {
    std::string targetKey;
    std::string targetName;
    std::size_t lhsBegin{0};
    std::size_t lhsEnd{0};
    std::size_t rhsBegin{0};
    std::size_t rhsEnd{0};
    bool isNonBlocking{false};
    bool isContinuous{false};
    bool isConditional{false};
    bool drivesZ{false};
    bool selfHoldElse{false};
    bool missingElse{false};
    bool insideAlways{false};
    bool insideResetBranch{false};
    bool insideIfCondition{false};
    // For tristate assignments: condition tokens enabling non-Z output.
    std::vector<std::string> tristateEnableKeys;
    bool tristateEnableIsCombExpr{false};
    std::vector<std::string> rhsKeys;
    bool rhsIsCombExpr{false};
    core::SourceLocation location;
};

struct SequentialRegisterIr {
    std::string regKey;
    std::string regName;
    std::string clockKey;
    std::string clockName;
    bool risingEdge{true};
    std::optional<std::string> resetKey;
    bool asyncReset{false};
    bool resetActiveHigh{true};
    bool hasEnableFeedback{false}; // e.g., if (en) q <= d; (MUX feedback from q)
    bool isShiftRegisterSync{false}; // e.g., sync_r <= {sync_r[0], async_in};
    bool directFromSingleSignal{false};
    std::string directSourceKey; // non-empty when q <= src (no comb ops)
    bool rhsHasCombLogic{false};
    std::vector<std::string> dataSourceKeys;
    std::vector<std::string> controlKeys; // signals in if/case conditions gating this register
    core::SourceLocation location;
};

struct FsmTransitionIr {
    std::string fromState;
    std::string toState;
    std::string condition;
    core::SourceLocation location;
};

struct FsmIr {
    std::string stateSignal;
    std::string nextStateSignal;
    std::string unitName;
    core::SourceLocation stateDeclLocation;
    core::SourceLocation caseLocation;
    std::map<std::string, std::int64_t> stateEncodings; // state name -> integer encoding
    std::set<std::string> declaredStates;
    std::set<std::string> initialStates;
    std::vector<FsmTransitionIr> transitions;
    bool hasDefaultBranch{false};
    bool defaultResetsToSafeState{false};
    bool hasSafeAttribute{false};
    bool isEnumType{false};
};

struct InstanceIr {
    std::string name;
    std::string target;
    std::string targetKey;
    bool isClockBufferPrimitive{false};
    bool isClockGenPrimitive{false};
    core::SourceLocation location;
    std::map<std::string, std::int64_t> paramOverrides;
    std::vector<std::pair<std::string, std::string>> portBindings; // formalKey -> actualKey
};

struct UnitIr {
    std::string name;
    std::string key;
    core::HdlLanguage language{core::HdlLanguage::Verilog};
    const core::SourceFile* source{nullptr};
    const std::vector<parser::HdlToken>* tokens{nullptr};
    std::size_t beginToken{0};
    std::size_t endToken{0};
    core::SourceLocation location;

    std::map<std::string, std::int64_t> constants; // parameter / localparam / generic / constant / enum values
    std::map<std::string, SignalDeclIr> signals;
    std::vector<AssignmentIr> continuousAssignments;
    std::vector<AssignmentIr> proceduralAssignments;
    std::vector<SequentialRegisterIr> registers;
    std::vector<InstanceIr> instances;
    std::vector<FsmIr> fsms;

    // Clocks & resets observed (including inside generate/block).
    std::set<std::string> clockKeys;
    std::set<std::string> resetKeys;
    std::set<std::string> asyncResetKeys;

    // Transitive combinational drivers: netKey -> set of source FF / port keys + whether any comb op lies on path.
    struct CombReach {
        std::set<std::string> sourceKeys;
        bool hasCombinationalOp{false};
    };
    std::unordered_map<std::string, CombReach> combReachability;

    // Signal clock domain map: regKey -> (clockKey, risingEdge).
    std::unordered_map<std::string, std::pair<std::string, bool>> registerClockDomain;
    // Set of signals driven by clock-buffer primitives (BUFG/CLKINT/etc.).
    std::set<std::string> bufferedClockNets;
    // Set of signals produced by verified 2-FF async-assert sync-deassert reset bridges.
    std::set<std::string> verifiedResetBridges;
    // Maximum if/case control nesting depth observed in this unit.
    std::size_t maxBranchDepth{0};
};

struct DesignIr {
    std::vector<UnitIr> units;
    std::unordered_map<std::string, std::size_t> unitByKey;
    // Global VHDL package constants & enum/subtype widths visible across files.
    std::map<std::string, std::int64_t> packageConstants;
    std::map<std::string, std::size_t> packageTypeWidths;
    std::map<std::string, std::set<std::string>> packageEnumTypes;
    std::set<std::string> allInstantiatedUnitKeys;
};

// Constant expression evaluator (Verilog/SV & VHDL) supporting $clog2, **, arithmetic, shifts,
// ternary, parentheses, parameters, localparams, generics, and package constants.
[[nodiscard]] std::optional<std::int64_t> evaluateConstExpr(
    const std::vector<parser::HdlToken>& tokens,
    std::size_t begin, std::size_t end,
    const std::map<std::string, std::int64_t>& constants,
    bool vhdl);

// Expression width/signedness/range/XZ analyzer.
[[nodiscard]] ExprSummary analyzeExpr(
    const UnitIr& unit,
    std::size_t begin, std::size_t end);

// Builds complete elaborated DesignIr for a project (Verilog/SV + VHDL), resolving
// package constants, parameter defaults & cross-module overrides, signals, assignments,
// registers, combinational reachability, CDC graphs, and multi-process FSMs.
[[nodiscard]] DesignIr buildDesignIr(
    std::span<const core::SourceFile> sources,
    const std::vector<std::shared_ptr<const std::vector<parser::HdlToken>>>& tokenViews);

// Evaluates enhanced industrial-grade GJB 10157-2021 rules backed by DesignIr:
// - R-2-10 (top-level floating input port)
// - R-5-4  (internal clock/reset without dedicated clock buffer)
// - A-4-2  (clock generation not in dedicated module)
// - A-5-1  (reset generation not in dedicated module)
// - R-8-1  (always-block & multi-hop combinational tristate enable)
// - R-8-2  (always-block internal tristate)
// - A-8-1  (direct assign between inout and input/output port)
// - R-10-2 (parameterized assignment width mismatch)
// - A-14-2 (FSM state transition bit-change / Hamming distance)
// - R-15-1 (combinational logic in async CDC path)
// - R-15-2 (combinational logic between 1st and 2nd sync FF)
// - R-15-3 (feedback loop on 1st-stage async sync FF)
void evaluateIndustrialVerilogRules(
    const DesignIr& design,
    const AnalysisOptions& options,
    AnalysisResult& result,
    const project::ConstraintModel* constraints = nullptr);

// Evaluates enhanced industrial-grade GJB 9765-2020 rules backed by DesignIr:
// - A-2-3  (4.2.f concurrent conditional assignment latch `x <= d when en='1' else x;`)
// - A-2-2  (4.2.e unreachable range comparisons like 4-bit `s_count = 16`)
// - R-9-5  (4.9.d.1 unsynchronized VHDL CDC across clock domains, constraint & Gray-aware)
// - A-9-2  (4.9.f generated/internal clock without global BUFG/CLKINT)
// - A-10-3 (4.10.g internal/high-fanout reset without global BUFG/CLKINT)
// - R-11-2 (4.11.b VHDL FSM missing safe synthesis attribute `syn_encoding`)
// - R-12-2 (4.12.b timing constraint conflicts in XDC/SDC/UCF)
// - A-12-1 (4.12.d missing clock period constraint in XDC/SDC/UCF)
void evaluateIndustrialVhdlRules(
    const DesignIr& design,
    const AnalysisOptions& options,
    AnalysisResult& result,
    const project::ConstraintModel* constraints = nullptr);

// Extracts CDC crossing and FSM graph summaries for GUI visualization even in generic mode.
void populateVisualDesignSummaries(
    const DesignIr& design,
    const project::ConstraintModel* constraints,
    AnalysisResult& result);

} // namespace fpga::analysis::ir
