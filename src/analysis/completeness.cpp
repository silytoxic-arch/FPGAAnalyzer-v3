#include "analysis/completeness.h"

#include "analysis/analyzer.h"
#include "core/platform_path.h"

#include <algorithm>
#include <array>
#include <set>
#include <tuple>
#include <unordered_map>

namespace fpga::analysis {

namespace {

// M3-B-CLOSE-02: Single authoritative production table enumerating every legal
// (stage, requested, applicable, state, evidenceSource, scopeConstraint, cacheGranularity)
// combination actually emitted by reduceAnalysisCompleteness().
// Whole-report cache (`disk_report_cache`) is explicitly separated from single-stage reuse
// (`l2_netlist_cache` for yosys only; `incremental_file_cache` for parse/semantic only).
constexpr std::array<StageEvidenceRuleEntry, 44> kStageEvidenceLegalTable{{
    // --- Stage 1: discovery (always requested & applicable in all scopes) ---
    {"discovery",  true,  true,  "succeeded",       "live_execution",         "any",                  "live_or_external"},
    {"discovery",  true,  true,  "reused_verified", "disk_report_cache",      "any",                  "whole_report_cache"},
    {"discovery",  true,  true,  "partial",         "live_execution",         "any",                  "live_or_external"},
    {"discovery",  true,  true,  "failed",          "live_execution",         "any",                  "live_or_external"},
    {"discovery",  true,  true,  "cancelled",       "live_execution",         "any",                  "live_or_external"},

    // --- Stage 2: preprocess ---
    {"preprocess", false, false, "not_requested",   "none",                   "non_project",          "none"},
    {"preprocess", true,  true,  "succeeded",       "live_execution",         "project",              "live_or_external"},
    {"preprocess", true,  true,  "reused_verified", "disk_report_cache",      "project",              "whole_report_cache"},
    {"preprocess", true,  true,  "partial",         "live_execution",         "project",              "live_or_external"},
    {"preprocess", true,  true,  "failed",          "live_execution",         "project",              "live_or_external"},
    {"preprocess", true,  true,  "failed",          "none",                   "project",              "none"},
    {"preprocess", true,  true,  "cancelled",       "live_execution",         "project",              "live_or_external"},

    // --- Stage 3: parse ---
    {"parse",      false, false, "not_requested",   "none",                   "no_work",              "none"},
    {"parse",      true,  true,  "succeeded",       "live_execution",         "project_or_count_only","live_or_external"},
    {"parse",      true,  true,  "reused_verified", "disk_report_cache",      "project_or_count_only","whole_report_cache"},
    {"parse",      true,  true,  "reused_verified", "incremental_file_cache", "project_or_count_only","single_stage_reuse"},
    {"parse",      true,  true,  "partial",         "live_execution",         "project_or_count_only","live_or_external"},
    {"parse",      true,  true,  "failed",          "live_execution",         "project_or_count_only","live_or_external"},
    {"parse",      true,  true,  "failed",          "none",                   "project_or_count_only","none"},
    {"parse",      true,  true,  "cancelled",       "live_execution",         "project_or_count_only","live_or_external"},

    // --- Stage 4: semantic ---
    {"semantic",   false, false, "not_requested",   "none",                   "non_project",          "none"},
    {"semantic",   true,  true,  "succeeded",       "live_execution",         "project",              "live_or_external"},
    {"semantic",   true,  true,  "reused_verified", "disk_report_cache",      "project",              "whole_report_cache"},
    {"semantic",   true,  true,  "reused_verified", "incremental_file_cache", "project",              "single_stage_reuse"},
    {"semantic",   true,  true,  "partial",         "live_execution",         "project",              "live_or_external"},
    {"semantic",   true,  true,  "failed",          "live_execution",         "project",              "live_or_external"},
    {"semantic",   true,  true,  "failed",          "none",                   "project",              "none"},
    {"semantic",   true,  true,  "cancelled",       "live_execution",         "project",              "live_or_external"},

    // --- Stage 5: rules ---
    {"rules",      false, false, "not_requested",   "none",                   "non_project",          "none"},
    {"rules",      true,  true,  "succeeded",       "live_execution",         "project",              "live_or_external"},
    {"rules",      true,  true,  "reused_verified", "disk_report_cache",      "project",              "whole_report_cache"},
    {"rules",      true,  true,  "partial",         "live_execution",         "project",              "live_or_external"},
    {"rules",      true,  true,  "failed",          "live_execution",         "project",              "live_or_external"},
    {"rules",      true,  true,  "failed",          "none",                   "project",              "none"},
    {"rules",      true,  true,  "cancelled",       "live_execution",         "project",              "live_or_external"},

    // --- Stage 6: yosys (l2_netlist_cache is EXCLUSIVELY valid here, and ONLY when requested in project scope) ---
    {"yosys",      false, false, "not_requested",   "none",                   "any",                  "none"},
    {"yosys",      true,  true,  "succeeded",       "live_execution",         "project",              "live_or_external"},
    {"yosys",      true,  true,  "reused_verified", "l2_netlist_cache",       "project",              "single_stage_reuse"},
    {"yosys",      true,  false, "not_applicable",  "live_execution",         "project",              "live_or_external"},
    {"yosys",      true,  true,  "partial",         "live_execution",         "project",              "live_or_external"},
    {"yosys",      true,  true,  "partial",         "l2_netlist_cache",       "project",              "single_stage_reuse"},
    {"yosys",      true,  true,  "failed",          "live_execution",         "project",              "live_or_external"},
    {"yosys",      true,  true,  "failed",          "none",                   "project",              "none"},
    {"yosys",      true,  true,  "cancelled",       "live_execution",         "project",              "live_or_external"},
}};

constexpr std::array<StageEvidenceRuleEntry, 5> kComparisonLegalTable{{
    // --- Stage 7: comparison (previous_report is EXCLUSIVELY valid here; NEVER any netlist/report cache) ---
    {"comparison", false, false, "not_requested",   "none",                   "any",                  "none"},
    {"comparison", true,  true,  "succeeded",       "previous_report",        "any",                  "live_or_external"},
    {"comparison", true,  true,  "partial",         "previous_report",        "any",                  "live_or_external"},
    {"comparison", true,  true,  "failed",          "previous_report",        "any",                  "live_or_external"},
    {"comparison", true,  true,  "cancelled",       "previous_report",        "any",                  "live_or_external"},
}};

// Combined single contiguous table returned by stageEvidenceLegalCombinations().
constexpr std::array<StageEvidenceRuleEntry, 49> buildCombinedLegalTable() {
    std::array<StageEvidenceRuleEntry, 49> out{};
    std::size_t idx = 0;
    for (const auto& e : kStageEvidenceLegalTable) out[idx++] = e;
    for (const auto& e : kComparisonLegalTable) out[idx++] = e;
    return out;
}

constexpr auto kAllLegalStageEvidenceRules = buildCombinedLegalTable();

bool matchesScopeConstraint(std::string_view scope, std::string_view constraint) noexcept {
    if (constraint == "any") return true;
    if (constraint == "project") return scope == "project";
    if (constraint == "project_or_count_only") return scope == "project" || scope == "count_only";
    if (constraint == "non_project") return scope == "count_only" || scope == "no_work";
    if (constraint == "no_work") return scope == "no_work";
    return false;
}

} // namespace

std::span<const StageEvidenceRuleEntry> stageEvidenceLegalCombinations() noexcept {
    return kAllLegalStageEvidenceRules;
}

bool isKnownCompletenessStage(std::string_view stage) noexcept {
    return stage == "discovery" || stage == "preprocess" || stage == "parse" ||
           stage == "semantic" || stage == "rules" || stage == "yosys" ||
           stage == "comparison";
}

bool validateStageEvidenceCombination(
    std::string_view stage,
    bool requested,
    std::string_view scope,
    std::string_view state,
    std::string_view evidenceSource,
    std::string& errorDetailOut) {
    if (!isKnownCompletenessStage(stage)) {
        errorDetailOut = "未知分析阶段名称：" + std::string(stage);
        return false;
    }
    for (const auto& rule : kAllLegalStageEvidenceRules) {
        if (rule.stage == stage &&
            rule.requested == requested &&
            rule.state == state &&
            rule.evidenceSource == evidenceSource &&
            matchesScopeConstraint(scope, rule.scopeConstraint)) {
            return true;
        }
    }
    errorDetailOut = "阶段 " + std::string(stage) +
        " 的状态与执行证据组合非法（scope=" + std::string(scope) +
        ", requested=" + std::string(requested ? "true" : "false") +
        ", state=" + std::string(state) +
        ", evidenceSource=" + std::string(evidenceSource) + "）";
    return false;
}

bool validateAllStageEvidenceCombinations(
    std::string_view scope,
    std::span<const StageEvidenceObservation> observations,
    const StageCrossCheckContext& context,
    std::vector<std::string>& errorsOut) {
    const std::size_t initialErrors = errorsOut.size();
    std::unordered_map<std::string_view, const StageEvidenceObservation*> byStage;
    bool anyWholeReportCache = false;

    for (const auto& obs : observations) {
        std::string err;
        if (!validateStageEvidenceCombination(
                obs.stage, obs.requested, scope, obs.state, obs.evidenceSource, err)) {
            errorsOut.push_back(std::move(err));
        }
        byStage[obs.stage] = &obs;
        if (obs.evidenceSource == "disk_report_cache") {
            anyWholeReportCache = true;
        }
    }

    // Whole-report disk cache coherence:
    // Whole-report `disk_report_cache` is ONLY valid for pure-static cached reports; every
    // requested core static stage must uniformly carry (reused_verified, disk_report_cache),
    // and yosys must remain not_requested.
    if (anyWholeReportCache) {
        for (const std::string_view coreStg : {"discovery", "preprocess", "parse", "semantic", "rules"}) {
            if (const auto it = byStage.find(coreStg); it != byStage.end() && it->second->requested) {
                if (it->second->state != "reused_verified" ||
                    it->second->evidenceSource != "disk_report_cache") {
                    errorsOut.push_back(
                        "整份报告缓存（disk_report_cache）跨阶段不一致：阶段 " + std::string(coreStg) +
                        " 实际为 state=" + it->second->state + ", evidenceSource=" + it->second->evidenceSource);
                }
            }
        }
        if (const auto yit = byStage.find("yosys"); yit != byStage.end()) {
            if (yit->second->requested || yit->second->state != "not_requested" ||
                yit->second->evidenceSource != "none") {
                errorsOut.push_back(
                    "整份静态报告缓存（disk_report_cache）禁止与已请求/已执行的 yosys 阶段混用（yosys state=" +
                    yit->second->state + ", evidenceSource=" + yit->second->evidenceSource + "）");
            }
        }
    }

    // Cross-check yosys stage against yosysBackend report section when present
    if (const auto yit = byStage.find("yosys"); yit != byStage.end()) {
        const auto& yObs = *yit->second;
        if (context.yosysBackendRequested.has_value()) {
            const bool ybReq = *context.yosysBackendRequested;
            if (!ybReq && (yObs.requested || yObs.state != "not_requested" || yObs.evidenceSource != "none")) {
                errorsOut.push_back(
                    "yosysBackend.requested=false（未请求 Yosys），但阶段 yosys 声明 requested=" +
                    std::string(yObs.requested ? "true" : "false") +
                    ", state=" + yObs.state + ", evidenceSource=" + yObs.evidenceSource);
            }
            if (ybReq && scope == "project" && !yObs.requested) {
                errorsOut.push_back(
                    "yosysBackend.requested=true，但阶段 yosys 未列入 requestedStages");
            }
        }
        if (context.yosysBackendState.has_value()) {
            const auto& ybState = *context.yosysBackendState;
            const bool ybInapplicable = (ybState == "skipped" || ybState == "skipped-no-verilog");
            if (ybInapplicable && (yObs.state == "succeeded" || yObs.state == "reused_verified")) {
                errorsOut.push_back(
                    "yosysBackend.state=" + ybState + "（阶段不适用），禁止阶段 yosys 声明 " +
                    yObs.state + "（evidenceSource=" + yObs.evidenceSource + "）");
            }
            if ((ybState == "failed" || ybState == "unavailable") &&
                (yObs.state == "succeeded" || yObs.state == "reused_verified" || yObs.state == "not_applicable")) {
                errorsOut.push_back(
                    "yosysBackend.state=" + ybState + "，与阶段 yosys state=" + yObs.state + " 矛盾");
            }
        }
        if (context.yosysNetlistSource.has_value() && yObs.evidenceSource == "l2_netlist_cache") {
            if (*context.yosysNetlistSource != "l2_cache") {
                errorsOut.push_back(
                    "阶段 yosys 声明 evidenceSource=l2_netlist_cache，但 yosysBackend.netlistSource=" +
                    *context.yosysNetlistSource + "（非 l2_cache）");
            }
        }
    }

    // Cross-check comparison stage against top-level comparison section when present
    if (const auto cit = byStage.find("comparison"); cit != byStage.end() && context.hasComparisonSection.has_value()) {
        const auto& cObs = *cit->second;
        if (!*context.hasComparisonSection && cObs.requested) {
            errorsOut.push_back(
                "阶段 comparison 声明已请求（state=" + cObs.state + ", evidenceSource=" +
                cObs.evidenceSource + "），但报告缺少 comparison 对象");
        }
    }

    return errorsOut.size() == initialErrors;
}

std::string_view completenessStatusName(CompletenessStatus status) noexcept {
    switch (status) {
    case CompletenessStatus::Complete: return "complete";
    case CompletenessStatus::Partial: return "partial";
    case CompletenessStatus::Failed: return "failed";
    case CompletenessStatus::Cancelled: return "cancelled";
    }
    return "failed";
}

std::string_view stageCompletenessStateName(StageCompletenessState state) noexcept {
    switch (state) {
    case StageCompletenessState::Succeeded: return "succeeded";
    case StageCompletenessState::ReusedVerified: return "reused_verified";
    case StageCompletenessState::Partial: return "partial";
    case StageCompletenessState::Failed: return "failed";
    case StageCompletenessState::Cancelled: return "cancelled";
    case StageCompletenessState::NotRequested: return "not_requested";
    case StageCompletenessState::NotApplicable: return "not_applicable";
    }
    return "failed";
}

bool parseCompletenessStatus(std::string_view text, CompletenessStatus& out) noexcept {
    if (text == "complete") { out = CompletenessStatus::Complete; return true; }
    if (text == "partial") { out = CompletenessStatus::Partial; return true; }
    if (text == "failed") { out = CompletenessStatus::Failed; return true; }
    if (text == "cancelled") { out = CompletenessStatus::Cancelled; return true; }
    return false;
}

AnalysisCompleteness reduceAnalysisCompleteness(
    const AnalysisResult& result,
    const AnalysisOptions& options) {
    AnalysisCompleteness out;
    if (result.noWorkScope) {
        out.scope = "no_work";
    } else if (result.countOnlyScope || options.countOnly) {
        out.scope = "count_only";
    } else {
        out.scope = "project";
    }

    // Collect reasons from result.recordedReasons and structured incomplete fields.
    std::vector<CompletenessReason> reasons = result.recordedReasons;
    auto addReason = [&](std::string code, std::string stage,
                         std::string affectedScope, std::string detail) {
        reasons.push_back(CompletenessReason{
            std::move(code), std::move(stage), std::move(affectedScope), std::move(detail)
        });
    };

    // 1. Check standard rule assessments & incompleteRuleNotes (e.g. R-12-5 node_limit_exceeded,
    // unresolved_callee, rust_graph_cycles_ffi_failed).
    // Note: inherent ManualReviewRequired / ProjectContextRequired clauses with incomplete==false
    // do NOT degrade completeness (M3-B01).
    for (const auto& sa : result.standardAssessments) {
        if (!sa.incomplete) continue;
        std::string code = sa.incompleteReasonCode.empty()
            ? "rule_incomplete"
            : ("rule_incomplete_" + sa.incompleteReasonCode);
        if (sa.incompleteReasonCode.starts_with("rule_incomplete_") ||
            sa.incompleteReasonCode.starts_with("rust_")) {
            code = sa.incompleteReasonCode;
        }
        addReason(std::move(code), "rules", sa.clauseId, sa.incompleteDetail);
    }
    for (const auto& [clauseId, note] : result.incompleteRuleNotes) {
        const bool alreadyAdded = std::any_of(reasons.begin(), reasons.end(), [&](const CompletenessReason& r) {
            return r.stage == "rules" && r.affectedScope == clauseId;
        });
        if (!alreadyAdded) {
            std::string code = note.reasonCode.empty()
                ? "rule_incomplete"
                : (note.reasonCode.starts_with("rule_incomplete_") || note.reasonCode.starts_with("rust_")
                    ? note.reasonCode
                    : ("rule_incomplete_" + note.reasonCode));
            addReason(std::move(code), "rules", clauseId, note.detail);
        }
    }

    // 2. Check comparison stage issues (M3-B01, M3-B04, M3-B09).
    const bool comparisonRequested = result.comparison.has_value();
    if (result.comparison.has_value()) {
        const auto& cmp = *result.comparison;
        if (cmp.previousCompletenessStatus == "unknown" || cmp.previousCompletenessStatus.empty()) {
            addReason("comparison_previous_unknown", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      "历史对比报告缺少 analysisCompleteness 状态，无法证明基线报告完整");
        } else if (cmp.previousCompletenessStatus != "complete") {
            addReason("comparison_previous_incomplete", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      "历史对比报告状态为 " + cmp.previousCompletenessStatus + "，不可作为完整回归基线");
        }
        if (cmp.previousReportContradictory) {
            addReason("comparison_previous_contradictory", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      "历史对比报告的完整性字段存在内部矛盾");
        }
        if (cmp.previousScopeNotComparable) {
            addReason("comparison_previous_scope_not_comparable", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      cmp.comparabilityDetail.empty()
                          ? ("历史对比报告分析范围（" + cmp.previousScope + "）不可与完整工程分析对比，请重新生成完整工程报告作为基线")
                          : cmp.comparabilityDetail);
        }
        if (cmp.previousNotGateEligible) {
            addReason("comparison_previous_not_gate_eligible", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      cmp.comparabilityDetail.empty()
                          ? "历史对比报告不具备工程级质量门禁资格，请使用完整工程分析报告重建基线"
                          : cmp.comparabilityDetail);
        }
        if (cmp.previousRuleScopeIncompatible) {
            addReason("comparison_previous_rule_scope_incompatible", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      cmp.comparabilityDetail.empty()
                          ? "历史对比报告的规则标准或规则选择范围与当前配置不兼容，请使用相同配置重建基线"
                          : cmp.comparabilityDetail);
        }
        if (cmp.identityAmbiguous) {
            addReason("comparison_identity_ambiguous", "comparison",
                      core::pathToGenericUtf8(cmp.baselineReportPath),
                      cmp.identityAmbiguityDetail.empty()
                          ? "历史对比报告与当前工程存在文件路径身份歧义，无法确认无新增回归"
                          : cmp.identityAmbiguityDetail);
        }
    }

    // 3. Check Yosys stage issues (M3-B00, M3-B02).
    const bool yosysRequested = result.yosysBackendRequested || options.enableYosysBackend;
    if (yosysRequested && out.scope == "project") {
        if (result.yosysCancelled) {
            addReason("yosys_cancelled", "yosys", "yosys",
                      result.yosysBackendStatus.empty() ? "Yosys 细化分析已被取消" : result.yosysBackendStatus);
        } else if (result.yosysTimedOut) {
            addReason("yosys_timeout", "yosys", "yosys",
                      result.yosysBackendStatus.empty() ? "Yosys 细化分析超时并已终止进程树" : result.yosysBackendStatus);
        } else if (result.yosysSrcIdentityUnverified) {
            addReason("yosys_src_identity_unverified", "yosys", "yosys",
                      result.yosysBackendStatus.empty()
                          ? "Yosys 网表诊断包含无法验证物理归属的源文件路径"
                          : result.yosysBackendStatus);
        } else if (result.yosysBackendState == "unavailable") {
            addReason("yosys_missing", "yosys", "yosys",
                      result.yosysBackendStatus.empty() ? "未找到可用 Yosys 可执行文件" : result.yosysBackendStatus);
        } else if (result.yosysBackendState == "failed" ||
                   result.yosysParseStatus == "failed" ||
                   result.yosysAnalysisStatus == "failed") {
            std::string code = "yosys_synthesis_failed";
            if (!result.yosysFailureCode.empty()) {
                code = result.yosysFailureCode;
            } else if (result.yosysParseStatus == "failed") {
                code = "yosys_invalid_json";
            } else if (result.yosysAnalysisStatus == "failed") {
                code = "yosys_empty_netlist";
            }
            addReason(std::move(code), "yosys", "yosys",
                      result.yosysBackendStatus.empty() ? "Yosys RTLIL 综合细化失败" : result.yosysBackendStatus);
        }
    }

    // 4. Check cancellation.
    if (result.cancelled) {
        const bool hasCancel = std::any_of(reasons.begin(), reasons.end(), [](const CompletenessReason& r) {
            return r.code == "cancelled_by_user" || r.code == "yosys_cancelled";
        });
        if (!hasCancel) {
            addReason("cancelled_by_user", "analysis", "project", "分析任务已响应协作取消令牌并终止");
        }
    }

    // 5. Any unattributed fatal errors in result.errors (not already captured in reasons).
    if (!result.errors.empty()) {
        const bool hasErrorReason = std::any_of(reasons.begin(), reasons.end(), [](const CompletenessReason& r) {
            return r.stage == "discovery" || r.stage == "parse" || r.stage == "preprocess" ||
                   r.stage == "rules" || r.stage == "comparison" || r.stage == "analysis";
        });
        if (!hasErrorReason) {
            for (const auto& e : result.errors) {
                addReason("analysis_error", "analysis", "project", e);
            }
        }
    }

    // Deterministic sort & deduplicate reasons by (stage, code, affectedScope, detail).
    std::sort(reasons.begin(), reasons.end(), [](const CompletenessReason& a, const CompletenessReason& b) {
        return std::tie(a.stage, a.code, a.affectedScope, a.detail) <
               std::tie(b.stage, b.code, b.affectedScope, b.detail);
    });
    reasons.erase(std::unique(reasons.begin(), reasons.end()), reasons.end());
    out.reasons = std::move(reasons);

    auto hasReasonForStage = [&](std::string_view st) -> bool {
        return std::any_of(out.reasons.begin(), out.reasons.end(), [&](const CompletenessReason& r) {
            return r.stage == st;
        });
    };
    auto hasReasonCodePrefix = [&](std::string_view prefix) -> bool {
        return std::any_of(out.reasons.begin(), out.reasons.end(), [&](const CompletenessReason& r) {
            return r.code.starts_with(prefix);
        });
    };

    // Build per-stage state & evidenceSource table in canonical order.
    const bool fromDiskCache = result.fromDiskReportCache;
    const std::string defaultEvidence = fromDiskCache ? "disk_report_cache" : "live_execution";

    // Stage 1: discovery
    {
        StageCompletenessInfo st;
        st.stage = "discovery";
        out.requestedStages.push_back("discovery");
        if (result.cancelled && result.filesAnalyzed == 0 && !result.noWorkScope) {
            st.state = StageCompletenessState::Cancelled;
            st.evidenceSource = "live_execution";
        } else if (hasReasonForStage("discovery")) {
            st.state = (result.filesAnalyzed == 0 && !result.noWorkScope)
                ? StageCompletenessState::Failed
                : StageCompletenessState::Partial;
            st.evidenceSource = "live_execution";
        } else if (result.noWorkScope) {
            st.state = StageCompletenessState::Succeeded;
            st.evidenceSource = "live_execution";
        } else if (result.filesAnalyzed == 0) {
            st.state = StageCompletenessState::Failed;
            st.evidenceSource = "live_execution";
        } else {
            st.state = fromDiskCache ? StageCompletenessState::ReusedVerified : StageCompletenessState::Succeeded;
            st.evidenceSource = defaultEvidence;
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 2: preprocess
    {
        StageCompletenessInfo st;
        st.stage = "preprocess";
        if (out.scope != "project") {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("preprocess");
            if (result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "live_execution";
            } else if (result.filesAnalyzed == 0) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
            } else if (hasReasonForStage("preprocess")) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = "live_execution";
            } else {
                st.state = fromDiskCache ? StageCompletenessState::ReusedVerified : StageCompletenessState::Succeeded;
                st.evidenceSource = defaultEvidence;
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 3: parse
    {
        StageCompletenessInfo st;
        st.stage = "parse";
        if (out.scope == "no_work") {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("parse");
            if (result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "live_execution";
            } else if (result.filesAnalyzed == 0) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
            } else if (hasReasonForStage("parse")) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = "live_execution";
            } else if (fromDiskCache) {
                st.state = StageCompletenessState::ReusedVerified;
                st.evidenceSource = "disk_report_cache";
            } else if (result.cacheHits > 0 && result.cacheMisses == 0) {
                st.state = StageCompletenessState::ReusedVerified;
                st.evidenceSource = "incremental_file_cache";
            } else {
                st.state = StageCompletenessState::Succeeded;
                st.evidenceSource = "live_execution";
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 4: semantic
    {
        StageCompletenessInfo st;
        st.stage = "semantic";
        if (out.scope != "project") {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("semantic");
            if (result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "live_execution";
            } else if (result.filesAnalyzed == 0) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
            } else if (hasReasonForStage("semantic")) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = "live_execution";
            } else if (fromDiskCache) {
                st.state = StageCompletenessState::ReusedVerified;
                st.evidenceSource = "disk_report_cache";
            } else if (result.cacheHits > 0 && result.cacheMisses == 0) {
                st.state = StageCompletenessState::ReusedVerified;
                st.evidenceSource = "incremental_file_cache";
            } else {
                st.state = StageCompletenessState::Succeeded;
                st.evidenceSource = "live_execution";
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 5: rules
    {
        StageCompletenessInfo st;
        st.stage = "rules";
        if (out.scope != "project") {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("rules");
            if (result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "live_execution";
            } else if (result.filesAnalyzed == 0) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
            } else if (!result.rulesStageExecuted && !fromDiskCache) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
                if (!hasReasonForStage("rules")) {
                    out.reasons.push_back(CompletenessReason{
                        "rule_not_executed", "rules", "project",
                        "规则评估阶段未实际执行，缺少执行证据"
                    });
                }
            } else if (hasReasonForStage("rules")) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = "live_execution";
            } else {
                st.state = fromDiskCache ? StageCompletenessState::ReusedVerified : StageCompletenessState::Succeeded;
                st.evidenceSource = defaultEvidence;
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 6: yosys
    {
        StageCompletenessInfo st;
        st.stage = "yosys";
        if (!yosysRequested || out.scope != "project") {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("yosys");
            if (result.yosysCancelled || result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "live_execution";
            } else if (result.yosysBackendState == "skipped" ||
                       result.yosysBackendState == "skipped-no-verilog" ||
                       result.yosysAnalysisStatus == "skipped") {
                st.state = StageCompletenessState::NotApplicable;
                st.evidenceSource = "live_execution";
            } else if (result.yosysSrcIdentityUnverified) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = result.yosysNetlistSource == "l2_cache" ? "l2_netlist_cache" : "live_execution";
            } else if (result.yosysBackendState == "succeeded" &&
                       result.yosysBackendExecuted &&
                       result.yosysParseStatus == "ok" &&
                       result.yosysAnalysisStatus == "ok") {
                if (result.yosysNetlistSource == "l2_cache" && result.yosysCache.outcome == "hit") {
                    st.state = StageCompletenessState::ReusedVerified;
                    st.evidenceSource = "l2_netlist_cache";
                } else {
                    st.state = StageCompletenessState::Succeeded;
                    st.evidenceSource = "live_execution";
                }
            } else if (result.yosysTimedOut ||
                       result.yosysBackendState == "unavailable" ||
                       result.yosysBackendState == "failed" ||
                       hasReasonForStage("yosys")) {
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "live_execution";
            } else {
                // Requested but no verified execution evidence! Never infer success!
                st.state = StageCompletenessState::Failed;
                st.evidenceSource = "none";
                out.reasons.push_back(CompletenessReason{
                    "yosys_missing_evidence", "yosys", "yosys",
                    "已请求 Yosys 阶段但缺少可信执行或复验证据"
                });
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Stage 7: comparison (only requested when `--compare-report` attached)
    {
        StageCompletenessInfo st;
        st.stage = "comparison";
        if (!comparisonRequested) {
            st.state = StageCompletenessState::NotRequested;
            st.evidenceSource = "none";
        } else {
            out.requestedStages.push_back("comparison");
            if (result.cancelled) {
                st.state = StageCompletenessState::Cancelled;
                st.evidenceSource = "previous_report";
            } else if (hasReasonForStage("comparison")) {
                st.state = StageCompletenessState::Partial;
                st.evidenceSource = "previous_report";
            } else {
                st.state = StageCompletenessState::Succeeded;
                st.evidenceSource = "previous_report";
            }
        }
        out.stages.push_back(std::move(st));
    }

    // Re-sort reasons if any missing-evidence reason was added during stage evaluation.
    std::sort(out.reasons.begin(), out.reasons.end(), [](const CompletenessReason& a, const CompletenessReason& b) {
        return std::tie(a.stage, a.code, a.affectedScope, a.detail) <
               std::tie(b.stage, b.code, b.affectedScope, b.detail);
    });
    out.reasons.erase(std::unique(out.reasons.begin(), out.reasons.end()), out.reasons.end());

    // Final top-level status reduction (strictly per M3-B01 table):
    const bool anyCancelled = result.cancelled ||
        std::any_of(out.stages.begin(), out.stages.end(), [](const StageCompletenessInfo& s) {
            return s.state == StageCompletenessState::Cancelled;
        });
    const bool fatalNoBody = result.fatalFailure ||
        (out.scope != "no_work" && result.filesAnalyzed == 0) ||
        hasReasonCodePrefix("git_diff_base_failed");
    const bool anyStageIncomplete = std::any_of(out.stages.begin(), out.stages.end(), [](const StageCompletenessInfo& s) {
        return s.state == StageCompletenessState::Partial ||
               s.state == StageCompletenessState::Failed;
    });

    if (anyCancelled) {
        out.status = CompletenessStatus::Cancelled;
    } else if (fatalNoBody) {
        out.status = CompletenessStatus::Failed;
    } else if (anyStageIncomplete || !out.reasons.empty()) {
        out.status = CompletenessStatus::Partial;
    } else {
        out.status = CompletenessStatus::Complete;
    }

    out.complete = (out.status == CompletenessStatus::Complete);
    out.eligibleForProjectGate = out.complete && (out.scope == "project");
    return out;
}

} // namespace fpga::analysis
