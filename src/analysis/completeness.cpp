#include "analysis/completeness.h"

#include "analysis/analyzer.h"
#include "core/platform_path.h"

#include <algorithm>
#include <set>
#include <tuple>

namespace fpga::analysis {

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
