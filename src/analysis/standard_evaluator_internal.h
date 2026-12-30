#pragma once

#include "analysis/analyzer.h"
#include "analysis/standard_evaluator.h"
#include "analysis/standard_profiles.h"
#include "analysis/verilog_naming_shape.h"
#include "parser/design_parser.h"
#include "parser/frontend_preprocessor.h"
#include "parser/frontend_source_view.h"
#include "parser/preprocessor.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::analysis::eval_internal {

using FrontendInputMap =
    std::map<const core::SourceFile*, const parser::FrontendPreprocessorResult*>;

struct StandardEvalCacheState;

// Thread-local RAII cache active during one evaluateStandardProfile() call.
// Caches joined standard tokens, FrontendSourceView line maps, legacy
// preprocessing projections, and read-only structure path indices across all
// rule passes without leaking state.
class StandardEvalCacheScope {
public:
    StandardEvalCacheScope();
    explicit StandardEvalCacheScope(const StandardEvalCacheState* readOnlyParent);
    ~StandardEvalCacheScope();
    StandardEvalCacheScope(const StandardEvalCacheScope&) = delete;
    StandardEvalCacheScope& operator=(const StandardEvalCacheScope&) = delete;

    [[nodiscard]] const StandardEvalCacheState* state() const noexcept;
    [[nodiscard]] std::unique_ptr<StandardEvalCacheState> extractState();
    void mergeState(std::unique_ptr<StandardEvalCacheState> other);
    void indexStructure(const std::vector<parser::DesignUnitInfo>& structure);
    void bindStructure(const std::vector<parser::DesignUnitInfo>* structure) noexcept;

private:
    std::unique_ptr<StandardEvalCacheState> impl_;
    StandardEvalCacheState* previous_{nullptr};
};

// Returns a cached FrontendSourceView when StandardEvalCacheScope is active,
// or stores into `fallback` otherwise.
const parser::FrontendSourceView& cachedFrontendSourceView(
    const core::SourceFile& original,
    const parser::FrontendPreprocessorResult& frontend,
    std::optional<parser::FrontendSourceView>& fallback);

parser::PreprocessorResult projectPreprocess(
    const core::SourceFile& source, const AnalysisOptions& options,
    const FrontendInputMap& inputs);

struct ExpandedWidthProject {
    bool inputsAvailable{true};
    std::set<std::string> overridden;
    ExpandedWidthProject() = default;
    ExpandedWidthProject(std::span<const core::SourceFile> sources,
                         const FrontendInputMap& inputs) {
        for (const auto& source : sources) {
            if (source.language() != core::HdlLanguage::Verilog &&
                source.language() != core::HdlLanguage::SystemVerilog) continue;
            const auto found = inputs.find(&source);
            if (found == inputs.end() || !found->second || !found->second->issues.empty()) {
                inputsAvailable = false;
                continue;
            }
            const auto units = parser::parseDesignUnitsView(found->second->source);
            for (const auto& unit : *units)
                for (const auto& instance : unit.instances)
                    if (instance.hasNamedParameterOverrides || instance.hasPositionalParameterOverrides)
                        overridden.insert(instance.target);
        }
    }
    bool allowDefaults(const std::string& name) const {
        return inputsAvailable && !overridden.contains(name);
    }
};

const ExpandedWidthProject& cachedExpandedWidthProject(
    std::span<const core::SourceFile> sources,
    const FrontendInputMap& inputs,
    std::optional<ExpandedWidthProject>& fallback);

struct ExpandedRuleInput {
    const core::SourceFile& source;
    const parser::FrontendSourceView& view;
    std::size_t inputOrdinal;
};

template <class Check>
void forExpandedRuleRoots(AnalysisResult& result,
                          std::span<const core::SourceFile> sources,
                          const FrontendInputMap& inputs, Check check) {
    std::size_t inputOrdinal{};
    for (const auto& original : sources) {
        const auto rootOrdinal = inputOrdinal++;
        if (original.language() != core::HdlLanguage::Verilog &&
            original.language() != core::HdlLanguage::SystemVerilog) continue;
        const auto found = inputs.find(&original);
        if (found == inputs.end() || !found->second) continue;
        std::optional<parser::FrontendSourceView> localView;
        const auto& view = cachedFrontendSourceView(original, *found->second, localView);
        if (!view.admitted()) continue;
        const auto first = result.violations.size();
        check(ExpandedRuleInput{view.input(), view, rootOrdinal});
        for (auto at = first; at < result.violations.size(); ++at) {
            auto& violation = result.violations[at];
            const auto mapped = view.reportLocation(violation.line, violation.column);
            violation.identity = DiagnosticIdentity{
                rootOrdinal, "expanded:" + violation.ruleId, at - first,
                {view.input().path(), violation.line, violation.column, 0}, !mapped.exactToken};
            violation.file = mapped.location.file;
            violation.line = mapped.location.line;
            violation.column = mapped.location.column;
        }
    }
}

enum class VhdlNameCategory {
    Signal,
    Variable,
    Constant,
    Type,
    Subtype,
    Entity,
    Architecture,
    Port,
    Generic,
};

struct VhdlNamedObject {
    std::size_t token{};
    VhdlNameCategory category{};
};

// --- Shared helpers implemented in standard_evaluator.cpp ---
std::string lower(std::string value);
std::string_view configuredVerilogTop(std::string_view name);
bool selectedTop(const parser::DesignUnitInfo& unit, const AnalysisOptions& options);
void emit(AnalysisResult& result, std::string_view clauseId, const core::SourceFile& source,
          std::size_t line, std::size_t column, std::string message,
          std::optional<std::string> signal = std::nullopt);
void emitAtLocation(AnalysisResult& result, std::string_view clauseId,
                    const core::SourceLocation& location, std::string message);
std::vector<std::string> linesOf(const std::string& content);
std::string codeWithoutComments(const core::SourceFile& source);
std::vector<parser::HdlToken> standardTokens(const core::SourceFile& source);
std::shared_ptr<const std::vector<parser::HdlToken>>
standardTokensView(const core::SourceFile& source);
std::size_t closeParen(const std::vector<parser::HdlToken>& tokens, std::size_t open);
std::size_t statementEnd(const std::vector<parser::HdlToken>& tokens, std::size_t start);
std::vector<std::size_t> vhdlArchitectureOrdinals(const std::vector<parser::HdlToken>& tokens);
std::size_t vhdlEndConstruct(const std::vector<parser::HdlToken>& tokens, std::size_t begin,
                             std::size_t limit, std::string_view construct);
std::size_t vhdlNextBranchBoundary(const std::vector<parser::HdlToken>& tokens, std::size_t begin,
                                   std::size_t limit);
std::size_t vhdlThenToken(const std::vector<parser::HdlToken>& tokens, std::size_t begin,
                          std::size_t limit);
bool verilogUnknown(const parser::HdlToken& token, bool xOnly = false);
bool vhdlForbiddenComparisonValue(const parser::HdlToken& token);
std::size_t matchingNativeCaseEnd(const std::vector<parser::HdlToken>& tokens, std::size_t caseToken);
bool nativeCaseSelectorIsIdentifier(const std::vector<parser::HdlToken>& tokens, std::size_t caseToken);
bool nativeDirectCaseDefault(const std::vector<parser::HdlToken>& tokens,
                             std::size_t caseToken, std::size_t candidate);
bool nativeDirectIdentifierRhs(const std::vector<parser::HdlToken>& tokens,
                               std::size_t begin, std::size_t end);
std::optional<std::string> nativeResetAliasSource(const std::vector<parser::HdlToken>& tokens,
                                                  std::size_t begin, std::size_t end);
bool nativeWildcardCaseHasItem(const std::vector<parser::HdlToken>& tokens, std::size_t caseToken);
std::vector<VhdlNamedObject> collectVhdlNamedObjects(
    const core::SourceFile& source, const std::vector<parser::HdlToken>& tokens);

// --- VHDL naming, header, unsynthesizable & declaration rules ---
// Implemented in standard_vhdl_naming_rules.cpp
void checkVhdlPortlessComponents(AnalysisResult& result, const core::SourceFile& source,
                                 const std::vector<parser::HdlToken>& tokens);
void checkVhdlEntityPortDirectionSuffixes(AnalysisResult& result, const core::SourceFile& source,
                                          const std::vector<parser::HdlToken>& tokens);
std::string_view vhdlNameCategoryName(VhdlNameCategory category);
void checkVhdlIdentifierFoundation(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens);
void checkVhdlDeclarationPrefixes(AnalysisResult& result, const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens);
void checkVhdlConstantAndDesignUnitNames(AnalysisResult& result, const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens);
void checkVhdlSemanticSignalNames(AnalysisResult& result, const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens);
void checkVhdlStatementLabelSuffixes(AnalysisResult& result, const core::SourceFile& source,
                                     const std::vector<parser::HdlToken>& tokens);
void configuredVerilogHeaderChecks(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens,
                                   const VerilogHeaderPolicy& policy);
void configuredVhdlHeaderChecks(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens,
                                const VerilogHeaderPolicy& policy);
std::vector<std::pair<std::string, core::SourceLocation>> declaredNames(
    const AnalysisResult& result, const core::SourceFile& source);
void checkVhdlUnsynthesizableConstructs(AnalysisResult& result, const core::SourceFile& source,
                                        const std::vector<parser::HdlToken>& tokens);
void checkNativeVerilogForbiddenTypes(AnalysisResult& result, const core::SourceFile& source,
                                      const std::vector<parser::HdlToken>& tokens);
void checkVhdlResetNames(AnalysisResult& result, const core::SourceFile& source,
                         const std::vector<parser::HdlToken>& tokens);
void caseOnlyDeclarationChecks(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens,
                               const VerilogNamingShapeScan& scan,
                               const std::map<std::string, std::size_t>& moduleMultiplicity);

// --- Verilog clock, reset, tristate, hierarchy, loop & expression rules ---
// Implemented in standard_verilog_clock_reset_rules.cpp
void checkTopLevelVerilogGlueLogic(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens,
                                   const AnalysisOptions& options);
void checkNonTopVerilogHierarchyLogic(AnalysisResult& result, const core::SourceFile& source,
                                      const std::vector<parser::HdlToken>& tokens,
                                      const AnalysisOptions& options,
                                      const parser::FrontendSourceView& view);
void checkRegisteredVerilogModuleOutputs(AnalysisResult& result, const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens);
void checkRegisterOutputUsedAsClock(AnalysisResult& result, const core::SourceFile& source);
void checkSequentiallyGeneratedAsyncReset(AnalysisResult& result, const core::SourceFile& source,
                                          const std::vector<parser::HdlToken>& tokens);
void checkResetConditionEdgePolarity(AnalysisResult& result, const core::SourceFile& source,
                                     const std::vector<parser::HdlToken>& tokens);
enum class SvSymbolKind { Constant, NonConstant };

struct SvPackageSymbols {
    std::map<std::string, SvSymbolKind> members;
};

struct SvPackageSymbolIndex {
    std::map<std::string, SvPackageSymbols> packages;
};

void collectSvPackageSymbols(const std::vector<parser::HdlToken>& tokens,
                             SvPackageSymbolIndex& index);

void checkFlipFlopAsyncResetCoverage(AnalysisResult& result, const core::SourceFile& source,
                                     const std::vector<parser::HdlToken>& tokens,
                                     const SvPackageSymbolIndex* projectPackages = nullptr);
void checkInternalVerilogTristate(AnalysisResult& result, const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens);
void checkCombinationalTristateEnable(AnalysisResult& result, const core::SourceFile& source,
                                      const std::vector<parser::HdlToken>& tokens,
                                      const ExpandedWidthProject& widthProject);
void checkLatchMixedWithCombinationalLogic(AnalysisResult& result, const core::SourceFile& source,
                                           const std::vector<parser::HdlToken>& tokens);
void checkAsyncResetConnectedToNonResetUse(AnalysisResult& result, const core::SourceFile& source,
                                           const std::vector<parser::HdlToken>& tokens);
void checkSynchronousUseOfAsynchronousReset(AnalysisResult& result, const core::SourceFile& source,
                                            const std::vector<parser::HdlToken>& tokens);
void checkClockUsedAsData(AnalysisResult& result, const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens);
void checkCombinationalOutputUsedAsClock(AnalysisResult& result, const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens);
struct ExpandedAsyncResetFile {
    const core::SourceFile* source{nullptr};
    const parser::FrontendSourceView* view{nullptr};
    std::size_t inputOrdinal{0};
    std::shared_ptr<const std::vector<parser::HdlToken>> tokens;
    std::vector<parser::DesignUnitInfo> structure;
};

void checkCombinationalOutputUsedAsAsyncReset(AnalysisResult& result, const core::SourceFile& source,
                                              const std::vector<parser::HdlToken>& tokens);
void checkCombinationalOutputUsedAsAsyncResetProject(
    AnalysisResult& result,
    const std::vector<ExpandedAsyncResetFile>& files);
void checkMixedClockEdges(AnalysisResult& result, const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens);
void checkGatedClocks(AnalysisResult& result, const core::SourceFile& source,
                      const std::vector<parser::HdlToken>& tokens);
void checkMultipleClockDomains(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens,
                               const AnalysisOptions& options);
void checkMixedAsynchronousSetReset(AnalysisResult& result, const core::SourceFile& source,
                                    const std::vector<parser::HdlToken>& tokens);
void checkAlwaysIfElseNative(AnalysisResult& result, const core::SourceFile& source,
                             const std::vector<parser::HdlToken>& tokens);
void checkDefinitelyEmptyVerilogFor(AnalysisResult& result, const core::SourceFile& source,
                                    const std::vector<parser::HdlToken>& tokens);
void checkForBodyRuntimeArithmetic(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens);
void checkForHeaderConsistency(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens);
void checkResetBranchInsideFor(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens);
void expressionChecks(AnalysisResult& result, const core::SourceFile& source,
                      const std::vector<parser::HdlToken>& tokens, bool vhdl,
                      const parser::FrontendSourceView* sourceView = nullptr);
bool startsWithHeaderComment(const std::vector<std::string>& lines, bool vhdl);
bool documentedHeader(const core::SourceFile& source, const std::vector<parser::HdlToken>& tokens);

// --- VHDL clock, control, latch, case, constant & conversion rules ---
// Implemented in standard_vhdl_clock_rules.cpp
void checkVhdlMultipleEventControls(AnalysisResult& result, const core::SourceFile& source,
                                    const std::vector<parser::HdlToken>& tokens);
void checkVhdlCombinationalIfElse(AnalysisResult& result, const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens);
void checkVhdlNativeLatchRisks(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens);
void checkVhdlStaticCaseChoices(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens);
void checkVhdlForVariableWrites(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens);
void checkVhdlConstantStaticInitializers(AnalysisResult& result, const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens);
void checkVhdlImplicitNumericConversions(AnalysisResult& result, const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens);
void checkVhdlConstantControlConditions(AnalysisResult& result, const core::SourceFile& source,
                                        const std::vector<parser::HdlToken>& tokens);
std::vector<bool> vhdlDirectArchitectureTokenMask(const std::vector<parser::HdlToken>& tokens,
                                                  std::size_t architecture, std::size_t limit);
void checkVhdlGatedClocks(AnalysisResult& result, const core::SourceFile& source,
                          const std::vector<parser::HdlToken>& tokens);
void checkVhdlRippleClocks(AnalysisResult& result, const core::SourceFile& source,
                           const std::vector<parser::HdlToken>& tokens);
void checkVhdlMultipleClockDomains(AnalysisResult& result, const core::SourceFile& source,
                                   const AnalysisOptions& options);
void checkVhdlClockAsControl(AnalysisResult& result, const core::SourceFile& source,
                             const std::vector<parser::HdlToken>& tokens);

// --- Verilog native width, case, port, parameter & style rules ---
// Implemented in standard_verilog_native_rules.cpp
bool nativeVhdlSignalHasAnyUse(std::span<const core::SourceFile> sources,
                               const Violation& violation);
std::map<std::string, std::size_t> nativeResetSignalWidths(
    const parser::DesignUnitInfo& unit, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens);
std::map<std::string, std::pair<std::int64_t, std::int64_t>> nativeTristateSignalRanges(
    const parser::DesignUnitInfo& unit, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens, bool allowParameterDefaults,
    std::set<std::string>* signedSignals, std::set<std::string>* unsupportedSignals);
void checkNativeVerilogVectorLogical(AnalysisResult& result,
                                     std::span<const core::SourceFile> sources,
                                     const AnalysisOptions& options,
                                     const FrontendInputMap& frontendInputs);
void checkNativeVerilogConditionWidths(AnalysisResult& result,
                                       std::span<const core::SourceFile> sources,
                                       const FrontendInputMap& frontendInputs);
void checkNativeVerilogAssignmentWidths(AnalysisResult& result,
                                        std::span<const core::SourceFile> sources,
                                        const AnalysisOptions& options,
                                        const FrontendInputMap& frontendInputs);
void checkNativeVerilogCaseFallback(AnalysisResult& result,
                                    std::span<const core::SourceFile> sources,
                                    const AnalysisOptions& options,
                                    const FrontendInputMap& frontendInputs);
void checkNativeVerilogCaseOverlap(AnalysisResult& result,
                                   std::span<const core::SourceFile> sources,
                                   const AnalysisOptions& options,
                                   const FrontendInputMap& frontendInputs);
void checkNativeVerilogCaseItemWidths(AnalysisResult& result,
                                      std::span<const core::SourceFile> sources,
                                      const AnalysisOptions& options,
                                      const FrontendInputMap& frontendInputs);
void checkNativeVerilogPortConnectionWidths(AnalysisResult& result,
                                            std::span<const core::SourceFile> sources,
                                            const AnalysisOptions& options,
                                            const FrontendInputMap& frontendInputs);
void checkNativeVerilogInoutToUnidirectionalPorts(AnalysisResult& result,
                                                  std::span<const core::SourceFile> sources,
                                                  const FrontendInputMap& frontendInputs);
void checkNativeVerilogParameterReuse(AnalysisResult& result,
                                      std::span<const core::SourceFile> sources,
                                      const AnalysisOptions& options,
                                      const FrontendInputMap& frontendInputs);
void checkNativeVerilogLineLength(AnalysisResult& result,
                                  std::span<const core::SourceFile> sources,
                                  const AnalysisOptions& options,
                                  const FrontendInputMap& frontendInputs);
void checkNativeVerilogCommentRatio(AnalysisResult& result,
                                    std::span<const core::SourceFile> sources,
                                    const AnalysisOptions& options,
                                    const FrontendInputMap& frontendInputs);

} // namespace fpga::analysis::eval_internal
