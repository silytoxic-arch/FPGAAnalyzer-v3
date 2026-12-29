#include "analysis/report_diff.h"

#include "analysis/analyzer.h"
#include "analysis/completeness.h"
#include "analysis/standard_profiles.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace fpga::analysis {
namespace {

std::string normalizeSlashesAndDots(std::string_view raw) {
    if (raw.empty()) return "<project>";
    std::string s(raw);
    std::replace(s.begin(), s.end(), '\\', '/');
    // Collapse redundant "//" (except UNC prefix "//server")
    std::string collapsed;
    collapsed.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '/' && !collapsed.empty() && collapsed.back() == '/' && !(i == 1 && s[0] == '/')) {
            continue;
        }
        collapsed.push_back(s[i]);
    }
    while (collapsed.starts_with("./")) {
        collapsed.erase(0, 2);
    }
#ifdef _WIN32
    // Normalize Windows drive letter case (e.g., c:/ -> C:/), preserving rest of path.
    if (collapsed.size() >= 2 && collapsed[1] == ':' &&
        std::isalpha(static_cast<unsigned char>(collapsed[0]))) {
        collapsed[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(collapsed[0])));
    }
#endif
    return collapsed.empty() ? "<project>" : collapsed;
}

bool isAbsoluteGenericPath(std::string_view p) {
    if (p.empty()) return false;
    if (p.front() == '/') return true;
    if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && p[2] == '/') {
        return true;
    }
    return false;
}

std::string stripRootPrefix(std::string_view absPath, std::string_view absRoot) {
    if (absPath.empty() || absRoot.empty()) return {};
    std::string root(absRoot);
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    if (root.empty()) return {};
#ifdef _WIN32
    auto eqPrefix = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    };
    if (absPath.size() > root.size() && absPath[root.size()] == '/' &&
        eqPrefix(absPath.substr(0, root.size()), root)) {
        return std::string(absPath.substr(root.size() + 1));
    }
#else
    if (absPath.size() > root.size() && absPath[root.size()] == '/' &&
        absPath.substr(0, root.size()) == root) {
        return std::string(absPath.substr(root.size() + 1));
    }
#endif
    return {};
}

std::filesystem::path canonicalOrLexical(const std::filesystem::path& p) {
    if (p.empty()) return {};
    std::error_code ec;
    if (std::filesystem::exists(p, ec) && !ec) {
        const auto canon = std::filesystem::canonical(p, ec);
        if (!ec) return canon;
    }
    ec.clear();
    const auto abs = std::filesystem::absolute(p, ec);
    return (ec ? p : abs).lexically_normal();
}

std::string normalizeProjectRelativeIdentity(
    std::string_view rawFile,
    const std::filesystem::path& explicitRoot,
    const std::filesystem::path& canonicalRoot) {
    const std::string norm = normalizeSlashesAndDots(rawFile);
    if (norm == "<project>") return norm;

    const std::string rootGeneric = explicitRoot.empty()
        ? std::string{}
        : normalizeSlashesAndDots(core::pathToGenericUtf8(explicitRoot));
    const std::string canonRootGeneric = canonicalRoot.empty()
        ? std::string{}
        : normalizeSlashesAndDots(core::pathToGenericUtf8(canonicalRoot));

    if (!isAbsoluteGenericPath(norm)) {
        // Already relative path: normalize `a/./b` cleanly without stripping directory segments.
        const auto relPath = core::pathFromUtf8(norm).lexically_normal();
        std::string relStr = normalizeSlashesAndDots(core::pathToGenericUtf8(relPath));
        // If the relative path resolves via CWD inside explicitRoot, anchor it to explicitRoot!
        if (!rootGeneric.empty()) {
            const auto absFromCwd = canonicalOrLexical(core::pathFromUtf8(norm));
            const std::string absStr = normalizeSlashesAndDots(core::pathToGenericUtf8(absFromCwd));
            if (auto stripped = stripRootPrefix(absStr, canonRootGeneric); !stripped.empty()) {
                return normalizeSlashesAndDots(stripped);
            }
            if (auto stripped = stripRootPrefix(absStr, rootGeneric); !stripped.empty()) {
                return normalizeSlashesAndDots(stripped);
            }
        }
        return relStr;
    }

    // Absolute path: first try lexical prefix against explicitRoot (works even after whole-project move
    // where old root no longer exists on disk!).
    const std::string lexNorm = normalizeSlashesAndDots(
        core::pathToGenericUtf8(core::pathFromUtf8(norm).lexically_normal()));
    if (!rootGeneric.empty()) {
        if (auto stripped = stripRootPrefix(lexNorm, rootGeneric); !stripped.empty()) {
            return normalizeSlashesAndDots(stripped);
        }
    }
    // Next try canonical physical resolution (resolves symlinks/aliases like /var -> /private/var on macOS!).
    const auto physPath = canonicalOrLexical(core::pathFromUtf8(norm));
    const std::string physNorm = normalizeSlashesAndDots(core::pathToGenericUtf8(physPath));
    if (!canonRootGeneric.empty()) {
        if (auto stripped = stripRootPrefix(physNorm, canonRootGeneric); !stripped.empty()) {
            return normalizeSlashesAndDots(stripped);
        }
    }
    if (!rootGeneric.empty()) {
        if (auto stripped = stripRootPrefix(physNorm, rootGeneric); !stripped.empty()) {
            return normalizeSlashesAndDots(stripped);
        }
    }
    return lexNorm;
}

std::string basenameOfGeneric(std::string_view genericPath) {
    const auto slash = genericPath.rfind('/');
    return (slash == std::string_view::npos) ? std::string(genericPath)
                                             : std::string(genericPath.substr(slash + 1));
}

bool hasDirectoryComponent(std::string_view genericPath) {
    return genericPath.find('/') != std::string_view::npos;
}

std::string fingerprintOf(std::string_view ruleId, std::string_view fileIdentity,
                          std::size_t line, std::string_view message) {
    return std::string(ruleId) + "|" + std::string(fileIdentity) + "|" +
           std::to_string(line) + "|" + std::string(message);
}

void extractPreviousReportMetadata(std::string_view jsonText, PreviousReportLoadResult& out) {
    const auto parsed = core::parseJson(jsonText);
    if (!parsed.ok() || !parsed.value || !parsed.value->isObject()) {
        if (out.errors.empty()) {
            out.errors.push_back("对比报告 JSON 语法或根结构错误：" + parsed.error);
        }
        return;
    }
    const auto& root = *parsed.value;

    auto failContradiction = [&](const std::string& msg) {
        out.reportContradictory = true;
        if (!out.contradictionDetail.empty()) out.contradictionDetail += "；";
        out.contradictionDetail += msg;
        out.errors.push_back("对比报告存在结构非法或内部矛盾：" + msg);
    };

    // 1. Extract configuration (projectRoot, mandatoryOnly, disabledRules)
    if (const auto* cfg = root.field("configuration")) {
        if (!cfg->isObject()) {
            failContradiction("configuration 字段类型错误（应为对象）");
            return;
        }
        if (const auto* pr = cfg->field("projectRoot")) {
            if (const auto* s = pr->asString()) {
                if (!s->empty()) out.projectRoot = core::pathFromUtf8(*s);
            } else {
                failContradiction("configuration.projectRoot 类型错误（应为字符串）");
                return;
            }
        }
        if (const auto* mo = cfg->field("mandatoryOnly")) {
            if (const auto* b = mo->asBool()) {
                out.mandatoryOnly = *b;
            } else {
                failContradiction("configuration.mandatoryOnly 类型错误（应为布尔值）");
                return;
            }
        }
        if (const auto* dr = cfg->field("disabledRules")) {
            const auto* arr = dr->asArray();
            if (!arr) {
                failContradiction("configuration.disabledRules 类型错误（应为数组）");
                return;
            }
            std::vector<std::string> rules;
            for (const auto& item : *arr) {
                if (const auto* s = item.asString()) rules.push_back(*s);
                else {
                    failContradiction("configuration.disabledRules 元素类型错误（应为字符串）");
                    return;
                }
            }
            std::sort(rules.begin(), rules.end());
            rules.erase(std::unique(rules.begin(), rules.end()), rules.end());
            out.disabledRules = std::move(rules);
        }
    }

    // 1b. Extract standard.id if present
    if (const auto* stdObj = root.field("standard")) {
        if (!stdObj->isObject()) {
            failContradiction("standard 字段类型错误（应为对象）");
            return;
        }
        if (const auto* sid = stdObj->field("id")) {
            if (const auto* s = sid->asString()) {
                out.standardId = *s;
            } else {
                failContradiction("standard.id 类型错误（应为字符串）");
                return;
            }
        }
    }

    // 1c. Extract yosysBackend metadata if present
    bool hasYosysObj = false;
    bool yosysReq = false;
    bool yosysExec = false;
    std::string yosysState;
    std::string yosysParseStatus;
    std::string yosysAnalysisStatus;
    if (const auto* yb = root.field("yosysBackend")) {
        if (!yb->isObject()) {
            failContradiction("yosysBackend 字段类型错误（应为对象）");
            return;
        }
        hasYosysObj = true;
        if (const auto* v = yb->field("requested")) {
            if (const auto* b = v->asBool()) { yosysReq = *b; out.yosysRequested = *b; }
            else { failContradiction("yosysBackend.requested 类型错误（应为布尔值）"); return; }
        }
        if (const auto* v = yb->field("executed")) {
            if (const auto* b = v->asBool()) yosysExec = *b;
            else { failContradiction("yosysBackend.executed 类型错误（应为布尔值）"); return; }
        }
        if (const auto* v = yb->field("state")) {
            if (const auto* s = v->asString()) yosysState = *s;
            else { failContradiction("yosysBackend.state 类型错误（应为字符串）"); return; }
        }
        if (const auto* v = yb->field("parseStatus")) {
            if (const auto* s = v->asString()) yosysParseStatus = *s;
            else { failContradiction("yosysBackend.parseStatus 类型错误（应为字符串）"); return; }
        }
        if (const auto* v = yb->field("analysisStatus")) {
            if (const auto* s = v->asString()) yosysAnalysisStatus = *s;
            else { failContradiction("yosysBackend.analysisStatus 类型错误（应为字符串）"); return; }
        }
    }

    // 1d. Extract qualityGate metadata if present
    std::optional<bool> qgProvisional;
    if (const auto* qg = root.field("qualityGate")) {
        if (!qg->isObject()) {
            failContradiction("qualityGate 字段类型错误（应为对象）");
            return;
        }
        if (const auto* v = qg->field("eligibleForGate")) {
            if (const auto* b = v->asBool()) out.qualityGateEligibleForGate = *b;
            else { failContradiction("qualityGate.eligibleForGate 类型错误（应为布尔值）"); return; }
        }
        if (const auto* v = qg->field("provisional")) {
            if (const auto* b = v->asBool()) qgProvisional = *b;
            else { failContradiction("qualityGate.provisional 类型错误（应为布尔值）"); return; }
        }
    }

    // 1e. Extract summary.filesAnalyzed & yosysBackend/comparison cross-check context
    std::optional<std::size_t> summaryFilesAnalyzed;
    if (const auto* sumObj = root.field("summary")) {
        if (!sumObj->isObject()) {
            failContradiction("summary 字段类型错误（应为对象）");
            return;
        }
        if (const auto* fa = sumObj->field("filesAnalyzed")) {
            if (const auto n = fa->asInt(); n && *n >= 0) {
                summaryFilesAnalyzed = static_cast<std::size_t>(*n);
            } else {
                failContradiction("summary.filesAnalyzed 类型或取值错误（应为非负整数）");
                return;
            }
        }
    }
    StageCrossCheckContext stageCrossCtx;
    if (const auto* ybObj = root.field("yosysBackend")) {
        if (!ybObj->isObject()) {
            failContradiction("yosysBackend 字段类型错误（应为对象）");
            return;
        }
        if (const auto* req = ybObj->field("requested")) {
            if (const auto* b = req->asBool()) stageCrossCtx.yosysBackendRequested = *b;
            else { failContradiction("yosysBackend.requested 类型错误（应为布尔值）"); return; }
        }
        if (const auto* st = ybObj->field("state")) {
            if (const auto* s = st->asString()) stageCrossCtx.yosysBackendState = *s;
            else { failContradiction("yosysBackend.state 类型错误（应为字符串）"); return; }
        }
        if (const auto* ns = ybObj->field("netlistSource")) {
            if (const auto* s = ns->asString()) stageCrossCtx.yosysNetlistSource = *s;
            else { failContradiction("yosysBackend.netlistSource 类型错误（应为字符串）"); return; }
        }
    }
    stageCrossCtx.hasComparisonSection = (root.field("comparison") != nullptr);

    // 2. Extract top-level errors array if present
    if (const auto* errsVal = root.field("errors")) {
        if (const auto* errsArr = errsVal->asArray()) {
            for (const auto& item : *errsArr) {
                if (const auto* s = item.asString()) {
                    out.reportErrors.push_back(*s);
                } else {
                    failContradiction("errors 数组元素类型错误（应为字符串）");
                    return;
                }
            }
        } else {
            failContradiction("errors 字段类型错误（应为数组）");
            return;
        }
    }

    // 3. Extract and strictly validate analysisCompleteness (M3-B01, M3-B-R02, M3-B-R03 & M3-B-R-F02)
    // Legacy reports lacking `analysisCompleteness` remain structurally valid and are handled as `unknown`
    // (strict exit 3; default mode backward-compatible with warning).
    // Any new-schema report declaring `analysisCompleteness` MUST carry explicit, non-contradictory
    // execution evidence (`complete`, `scope`, `eligibleForProjectGate`, `requestedStages`, `stages`
    // with per-stage `evidenceSource`, and `reasons`). Missing fields are NEVER defaulted to `project` or `true`!
    const auto* acVal = root.field("analysisCompleteness");
    if (!acVal) {
        out.hasCompletenessField = false;
        out.completenessStatus = "unknown";
        return;
    }
    out.hasCompletenessField = true;
    if (!acVal->isObject()) {
        failContradiction("analysisCompleteness 字段类型错误（应为对象）");
        return;
    }
    const auto* stVal = acVal->field("status");
    if (!stVal || !stVal->asString()) {
        failContradiction("analysisCompleteness.status 缺失或类型错误（应为字符串）");
        return;
    }
    CompletenessStatus parsedStatus = CompletenessStatus::Failed;
    if (!parseCompletenessStatus(*stVal->asString(), parsedStatus)) {
        failContradiction("analysisCompleteness.status 取值非法：" + *stVal->asString());
        return;
    }
    out.completenessStatus = std::string(completenessStatusName(parsedStatus));
    const bool isComplete = (parsedStatus == CompletenessStatus::Complete);

    // Mandatory field: analysisCompleteness.complete
    const auto* compVal = acVal->field("complete");
    if (!compVal || !compVal->asBool()) {
        failContradiction("analysisCompleteness 缺少必要字段 complete 或类型错误（应为布尔值）");
        return;
    }
    out.completenessCompleteField = *compVal->asBool();
    if (*compVal->asBool() != isComplete) {
        failContradiction("analysisCompleteness.status(" + out.completenessStatus +
            ") 与 analysisCompleteness.complete(" + (*compVal->asBool() ? "true" : "false") + ") 相互矛盾");
    }

    // Mandatory field: analysisCompleteness.scope (NEVER default missing scope to "project"!)
    const auto* scopeVal = acVal->field("scope");
    if (!scopeVal || !scopeVal->asString()) {
        failContradiction("analysisCompleteness 缺少必要字段 scope 或类型错误（禁止缺省视为 project）");
        return;
    }
    const std::string effectiveScope = *scopeVal->asString();
    if (effectiveScope != "project" && effectiveScope != "count_only" && effectiveScope != "no_work") {
        failContradiction("analysisCompleteness.scope 枚举值非法：" + effectiveScope);
        return;
    }
    out.scope = effectiveScope;

    // Mandatory field: analysisCompleteness.eligibleForProjectGate (NEVER default missing eligibility to true!)
    const auto* eligVal = acVal->field("eligibleForProjectGate");
    if (!eligVal || !eligVal->asBool()) {
        failContradiction("analysisCompleteness 缺少必要资格字段 eligibleForProjectGate 或类型错误（禁止缺省推断为 true）");
        return;
    }
    out.eligibleForProjectGate = *eligVal->asBool();
    const bool expectedProjectEligible = isComplete && (effectiveScope == "project");
    if (*eligVal->asBool() && !expectedProjectEligible) {
        failContradiction("analysisCompleteness.eligibleForProjectGate=true 与 status=" +
            out.completenessStatus + "/scope=" + effectiveScope + " 矛盾");
    }

    // If qualityGate is present on a new-schema report, qualityGate.eligibleForGate is mandatory!
    if (root.field("qualityGate") != nullptr) {
        if (!out.qualityGateEligibleForGate.has_value()) {
            failContradiction("qualityGate 缺少必要资格字段 eligibleForGate（禁止缺省推断为 true）");
            return;
        }
        if (*out.qualityGateEligibleForGate &&
            (!expectedProjectEligible || !*out.eligibleForProjectGate)) {
            failContradiction("qualityGate.eligibleForGate=true 与 analysisCompleteness 门禁资格矛盾");
        }
    }
    if (qgProvisional.has_value() && !*qgProvisional && !isComplete) {
        failContradiction("qualityGate.provisional=false 与非完整状态(" + out.completenessStatus + ")矛盾");
    }

    // Cross-check top-level errors
    if (isComplete && !out.reportErrors.empty()) {
        failContradiction("analysisCompleteness.status 为 complete，但顶层 errors 非空(" +
            std::to_string(out.reportErrors.size()) + " 条)");
    }

    // Mandatory field: requestedStages
    std::set<std::string> requestedStageSet;
    const auto* reqVal = acVal->field("requestedStages");
    if (!reqVal || !reqVal->asArray()) {
        failContradiction("analysisCompleteness 缺少必要字段 requestedStages 或类型错误（应为数组）");
        return;
    }
    for (const auto& item : *reqVal->asArray()) {
        const auto* s = item.asString();
        if (!s || s->empty()) {
            failContradiction("analysisCompleteness.requestedStages 元素非法（应为非空字符串）");
            return;
        }
        if (!requestedStageSet.insert(*s).second) {
            failContradiction("analysisCompleteness.requestedStages 存在重复阶段：" + *s);
        }
    }

    // Optional field (added in M3-B-R; omitted in M3-B 2398ecc): incompleteStages
    std::set<std::string> incompleteStageSet;
    bool hasIncompleteStages = false;
    if (const auto* incVal = acVal->field("incompleteStages")) {
        const auto* arr = incVal->asArray();
        if (!arr) {
            failContradiction("analysisCompleteness.incompleteStages 类型错误（应为数组）");
            return;
        }
        hasIncompleteStages = true;
        for (const auto& item : *arr) {
            const auto* s = item.asString();
            if (!s || s->empty()) {
                failContradiction("analysisCompleteness.incompleteStages 元素非法（应为非空字符串）");
                return;
            }
            if (!incompleteStageSet.insert(*s).second) {
                failContradiction("analysisCompleteness.incompleteStages 存在重复阶段：" + *s);
            }
        }
        if (isComplete && !incompleteStageSet.empty()) {
            failContradiction("analysisCompleteness.status 为 complete，但 incompleteStages 非空（含 " +
                *incompleteStageSet.begin() + "）");
        }
    }

    // Mandatory field: reasons array
    std::size_t reasonCount = 0;
    const auto* reasonsVal = acVal->field("reasons");
    if (!reasonsVal || !reasonsVal->asArray()) {
        failContradiction("analysisCompleteness 缺少必要字段 reasons 或类型错误（应为数组）");
        return;
    }
    reasonCount = reasonsVal->asArray()->size();
    for (const auto& item : *reasonsVal->asArray()) {
        if (!item.isObject()) {
            failContradiction("analysisCompleteness.reasons 元素类型错误（应为对象）");
            return;
        }
        const auto* code = item.field("code");
        const auto* stg = item.field("stage");
        if (!code || !code->asString() || code->asString()->empty() ||
            !stg || !stg->asString() || stg->asString()->empty()) {
            failContradiction("analysisCompleteness.reasons 元素缺少有效的 code 或 stage 字符串");
            return;
        }
    }
    if (isComplete && reasonCount > 0) {
        failContradiction("analysisCompleteness.status 为 complete，但 reasons 非空(" +
            std::to_string(reasonCount) + " 条)");
    }

    // Mandatory field: stages array — uniqueness, valid enums, mandatory evidenceSource,
    // zero evidence-less succeeded/reused_verified, and zero skipped core stages!
    auto isValidStageState = [](std::string_view s) {
        return s == "succeeded" || s == "reused_verified" || s == "partial" ||
               s == "failed" || s == "cancelled" || s == "not_requested" || s == "not_applicable";
    };
    auto isValidEvidenceSource = [](std::string_view s) {
        return s == "live_execution" || s == "disk_report_cache" || s == "l2_netlist_cache" ||
               s == "incremental_file_cache" || s == "previous_report" || s == "none";
    };
    auto isCacheEvidenceSource = [](std::string_view s) {
        return s == "disk_report_cache" || s == "l2_netlist_cache" || s == "incremental_file_cache";
    };
    auto isBadStageState = [](std::string_view s) {
        return s == "partial" || s == "failed" || s == "cancelled";
    };

    const auto* stagesVal = acVal->field("stages");
    if (!stagesVal || !stagesVal->asArray() || stagesVal->asArray()->empty()) {
        failContradiction("analysisCompleteness 缺少必要执行证据字段 stages 或为空数组");
        return;
    }
    std::map<std::string, std::pair<std::string, std::string>> stageMap;
    bool anyBadStage = false;
    for (const auto& item : *stagesVal->asArray()) {
        if (!item.isObject()) {
            failContradiction("analysisCompleteness.stages 元素类型错误（应为对象）");
            return;
        }
        const auto* sName = item.field("stage");
        const auto* sState = item.field("state");
        if (!sName || !sName->asString() || sName->asString()->empty() ||
            !sState || !sState->asString() || !isValidStageState(*sState->asString())) {
            failContradiction("analysisCompleteness.stages 元素缺少有效 stage 或 state 枚举值非法");
            return;
        }
        const auto* ev = item.field("evidenceSource");
        if (!ev || !ev->asString() || !isValidEvidenceSource(*ev->asString())) {
            failContradiction("analysisCompleteness.stages[" + *sName->asString() +
                "] 缺少必要字段 evidenceSource 或取值非法");
            return;
        }
        const std::string& stName = *sName->asString();
        const std::string& stState = *sState->asString();
        const std::string& evSrc = *ev->asString();
        if (!stageMap.emplace(stName, std::make_pair(stState, evSrc)).second) {
            failContradiction("analysisCompleteness.stages 存在重复阶段：" + stName);
            continue;
        }
        // M3-B-R-F02: Reject any succeeded / reused_verified claim lacking execution/cache evidence!
        if (stState == "succeeded" && evSrc == "none") {
            failContradiction("analysisCompleteness.stages[" + stName +
                "] 声明 succeeded 但 evidenceSource 为 none（无执行证据）");
        }
        if (stState == "reused_verified" && !isCacheEvidenceSource(evSrc)) {
            failContradiction("analysisCompleteness.stages[" + stName +
                "] 声明 reused_verified 但 evidenceSource=" + evSrc + " 非可信缓存复验证据");
        }
        if (isBadStageState(stState)) {
            anyBadStage = true;
            if (isComplete) {
                failContradiction("analysisCompleteness.status 为 complete，但阶段 " +
                    stName + " 状态为 " + stState);
            }
            if (hasIncompleteStages && !incompleteStageSet.contains(stName)) {
                failContradiction("阶段 " + stName + " 状态为 " + stState +
                    "，但未列入 incompleteStages");
            }
        } else if (hasIncompleteStages && incompleteStageSet.contains(stName)) {
            failContradiction("阶段 " + stName + " 状态为 " + stState +
                "，但被错误列入 incompleteStages");
        }
    }
    // Verify every requested stage exists and is not marked not_requested
    for (const auto& reqStg : requestedStageSet) {
        if (!isKnownCompletenessStage(reqStg)) {
            failContradiction("analysisCompleteness.requestedStages 包含未知阶段：" + reqStg);
            continue;
        }
        const auto it = stageMap.find(reqStg);
        if (it == stageMap.end()) {
            failContradiction("analysisCompleteness.requestedStages 包含阶段 " + reqStg +
                "，但 stages 列表中缺失该阶段");
        } else if (it->second.first == "not_requested") {
            failContradiction("阶段 " + reqStg + " 位于 requestedStages 但状态为 not_requested");
        }
    }

    // M3-B-CLOSE-02: Validate EVERY stage against the production-shared legal
    // (stage, requested, applicability, state, evidenceSource) combination table
    // and cross-stage coherence rules (whole-report disk cache vs single-stage L2 reuse,
    // yosysBackend requested/state/netlistSource, and comparison section consistency).
    {
        std::vector<StageEvidenceObservation> observations;
        observations.reserve(stageMap.size());
        for (const auto& [stName, pairVal] : stageMap) {
            observations.push_back(StageEvidenceObservation{
                stName,
                requestedStageSet.contains(stName),
                pairVal.first,
                pairVal.second
            });
        }
        std::vector<std::string> comboErrors;
        if (!validateAllStageEvidenceCombinations(effectiveScope, observations, stageCrossCtx, comboErrors)) {
            for (const auto& ce : comboErrors) {
                failContradiction(ce);
            }
        }
    }
    // M3-B-R-F02: Real project inputs MUST NOT mark discovery (or any core project stage) as not_applicable/not_requested!
    const bool hasRealInputs = summaryFilesAnalyzed.has_value() && *summaryFilesAnalyzed > 0;
    if (hasRealInputs) {
        const auto dit = stageMap.find("discovery");
        if (dit == stageMap.end() || !requestedStageSet.contains("discovery")) {
            failContradiction("报告存在实际输入文件（filesAnalyzed=" + std::to_string(*summaryFilesAnalyzed) +
                "），但缺少必要阶段 discovery");
        } else if (dit->second.first == "not_applicable" || dit->second.first == "not_requested") {
            failContradiction("报告存在实际输入文件（filesAnalyzed=" + std::to_string(*summaryFilesAnalyzed) +
                "），禁止将必要阶段 discovery 标为 " + dit->second.first);
        }
    }
    if (effectiveScope == "project") {
        for (const char* coreStage : {"discovery", "preprocess", "parse", "semantic", "rules"}) {
            const auto it = stageMap.find(coreStage);
            if (it == stageMap.end()) {
                failContradiction("project 范围报告缺少必要核心阶段：" + std::string(coreStage));
            } else if (!requestedStageSet.contains(coreStage)) {
                failContradiction("project 范围报告 requestedStages 缺少必要核心阶段：" + std::string(coreStage));
            } else if (it->second.first == "not_applicable" || it->second.first == "not_requested") {
                failContradiction("project 范围报告禁止将必要核心阶段 " + std::string(coreStage) +
                    " 标为 " + it->second.first);
            } else if (isComplete &&
                       it->second.first != "succeeded" &&
                       it->second.first != "reused_verified") {
                failContradiction("project 范围完整报告的核心阶段 " + std::string(coreStage) +
                    " 状态必须为 succeeded 或 reused_verified，实际为 " + it->second.first);
            }
        }
    } else if (effectiveScope == "count_only") {
        for (const char* reqCnt : {"discovery", "parse"}) {
            const auto it = stageMap.find(reqCnt);
            if (it == stageMap.end() || !requestedStageSet.contains(reqCnt) ||
                it->second.first == "not_applicable" || it->second.first == "not_requested") {
                failContradiction("count_only 范围报告缺少或非法跳过必要阶段：" + std::string(reqCnt));
            }
        }
    } else if (effectiveScope == "no_work") {
        const auto it = stageMap.find("discovery");
        if (it == stageMap.end() || !requestedStageSet.contains("discovery") ||
            it->second.first == "not_applicable" || it->second.first == "not_requested") {
            failContradiction("no_work 范围报告缺少或非法跳过必要阶段：discovery");
        }
    }
    // Every entry in incompleteStages must exist in stages
    for (const auto& incStg : incompleteStageSet) {
        if (!stageMap.contains(incStg)) {
            failContradiction("analysisCompleteness.incompleteStages 引用了 stages 中不存在的阶段：" + incStg);
        }
    }
    if ((anyBadStage || !incompleteStageSet.empty()) && reasonCount == 0) {
        failContradiction("存在失败或未完整阶段，但 analysisCompleteness.reasons 为空");
    }

    // Cross-check yosysBackend against complete status and stages[yosys]
    if (hasYosysObj && yosysReq && effectiveScope == "project") {
        const auto yit = stageMap.find("yosys");
        if (yit == stageMap.end() || !requestedStageSet.contains("yosys")) {
            failContradiction("yosysBackend.requested=true 但 analysisCompleteness 缺少 yosys 阶段记录");
        } else if (isComplete) {
            const bool yosysSkipped = (yosysState == "skipped" || yosysState == "skipped-no-verilog" ||
                                       yosysAnalysisStatus == "skipped");
            const bool yosysSucceeded = yosysExec && yosysState == "succeeded" &&
                                        yosysParseStatus == "ok" && yosysAnalysisStatus == "ok";
            if (!yosysSkipped && !yosysSucceeded) {
                failContradiction("yosysBackend.requested=true 但后端未成功完成（state=" + yosysState +
                    ", executed=" + (yosysExec ? "true" : "false") + ", parseStatus=" + yosysParseStatus +
                    ", analysisStatus=" + yosysAnalysisStatus + "），与 status=complete 矛盾");
            }
            if (yosysSucceeded &&
                yit->second.first != "succeeded" && yit->second.first != "reused_verified") {
                failContradiction("yosysBackend 成功完成但 stages[yosys].state=" + yit->second.first + " 矛盾");
            }
            if (yosysSkipped && yit->second.first == "not_applicable" && yit->second.second == "none") {
                failContradiction("stages[yosys] 声明 not_applicable 但缺少合法判定证据（evidenceSource=none）");
            }
        }
    }
}

} // namespace

PreviousReportLoadResult parsePreviousJsonReportText(std::string_view jsonText) {
    PreviousReportLoadResult out;
#if defined(FPGA_HAS_RUST_KERNEL)
    const fpga::rust::ReportResultPtr raw(fpga_rust_parse_previous_report_json(
        reinterpret_cast<const std::uint8_t*>(jsonText.data()), jsonText.size()));
    if (!raw) {
        out.errors.push_back("Rust JSON 解析器返回空结果。");
        return out;
    }
    if (raw->errors && raw->errors_len > 0) {
        out.errors.reserve(raw->errors_len);
        for (std::size_t i = 0; i < raw->errors_len; ++i) {
            out.errors.emplace_back(raw->errors[i] ? raw->errors[i] : "");
        }
    }
    if (raw->violations && raw->violations_len > 0) {
        out.violations.reserve(raw->violations_len);
        for (std::size_t i = 0; i < raw->violations_len; ++i) {
            const auto& v = raw->violations[i];
            ReportViolationSnapshot snap;
            snap.ruleId = v.rule_id ? v.rule_id : "";
            snap.severity = v.severity ? v.severity : "";
            snap.file = v.file ? v.file : "";
            snap.line = static_cast<std::size_t>(v.line);
            snap.message = v.message ? v.message : "";
            out.violations.push_back(std::move(snap));
        }
    }
    if (out.errors.empty()) {
        extractPreviousReportMetadata(jsonText, out);
    }
    return out;
#else
    const auto parsed = core::parseJson(jsonText);
    if (!parsed.ok()) {
        out.errors.push_back("对比报告 JSON 语法错误：" + parsed.error);
        return out;
    }
    const auto* rootObj = parsed.value->asObject();
    if (!rootObj) {
        out.errors.push_back("对比报告不是有效的 JSON 对象。");
        return out;
    }
    const auto* violsVal = parsed.value->field("violations");
    if (violsVal) {
        const auto* violsArr = violsVal->asArray();
        if (!violsArr) {
            out.errors.push_back("对比报告 violations 字段不是数组。");
            return out;
        }
        out.violations.reserve(violsArr->size());
        for (const auto& item : *violsArr) {
            if (!item.isObject()) {
                out.errors.push_back("对比报告 violation 条目格式错误。");
                return out;
            }
            ReportViolationSnapshot snap;
            if (const auto* f = item.field("ruleId"); f && f->asString()) snap.ruleId = *f->asString();
            if (const auto* f = item.field("severity"); f && f->asString()) snap.severity = *f->asString();
            if (const auto* f = item.field("file"); f && f->asString()) snap.file = *f->asString();
            if (const auto* f = item.field("message"); f && f->asString()) snap.message = *f->asString();
            if (const auto* f = item.field("line")) {
                if (const auto iv = f->asInt(); iv && *iv >= 0) {
                    snap.line = static_cast<std::size_t>(*iv);
                }
            }
            out.violations.push_back(std::move(snap));
        }
    }
    extractPreviousReportMetadata(jsonText, out);
    return out;
#endif
}

PreviousReportLoadResult loadPreviousJsonReport(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        PreviousReportLoadResult res;
        res.errors.push_back("无法读取历史对比报告：" + core::pathToUtf8(path));
        return res;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return parsePreviousJsonReportText(buf.str());
}

ReportComparison compareWithPreviousReport(
    const AnalysisResult& current,
    const std::vector<ReportViolationSnapshot>& previous,
    const std::filesystem::path& baselinePath,
    const std::filesystem::path& previousProjectRoot,
    std::string_view previousCompletenessStatus,
    bool previousReportContradictory) {
    ReportComparison cmp;
    cmp.baselineReportPath = baselinePath;
    cmp.previousCompletenessStatus = previousCompletenessStatus.empty()
        ? "unknown" : std::string(previousCompletenessStatus);
    cmp.previousReportContradictory = previousReportContradictory;

    // Anchor current run to explicit projectRoot (fallback to CWD).
    std::filesystem::path curRoot = current.projectRoot;
    if (curRoot.empty()) {
        std::error_code ec;
        curRoot = std::filesystem::current_path(ec);
    }
    const std::filesystem::path curCanonRoot = canonicalOrLexical(curRoot);

    // Anchor previous report to its own explicit projectRoot when present;
    // otherwise fall back to current root (for legacy reports generated in the same tree).
    std::filesystem::path prevRoot = previousProjectRoot.empty() ? curRoot : previousProjectRoot;
    const std::filesystem::path prevCanonRoot = canonicalOrLexical(prevRoot);

    // Collect distinct project-relative identities in current analyzed project to detect basename ambiguity!
    std::map<std::string, std::set<std::string>> currentBasenameToRelIds;
    auto registerCurrentFile = [&](const std::filesystem::path& f) {
        if (f.empty()) return;
        const std::string rel = normalizeProjectRelativeIdentity(
            core::pathToGenericUtf8(f), curRoot, curCanonRoot);
        currentBasenameToRelIds[basenameOfGeneric(rel)].insert(rel);
    };
    for (const auto& s : current.sourceSnapshots) registerCurrentFile(s.path());
    for (const auto& lf : current.lineStatistics.files) registerCurrentFile(lf.file);
    for (const auto& v : current.violations) registerCurrentFile(v.file);

    // Detect cross-version file identity ambiguity (M3-B09):
    // 1. Legacy previous report has bare basename (no directory) while current project has >= 2 files
    //    sharing that basename.
    // 2. Previous report has NO explicit projectRoot and contains an absolute path outside curRoot
    //    whose basename matches multiple distinct files in current project.
    std::vector<std::string> prevFileIds;
    prevFileIds.reserve(previous.size());
    for (const auto& p : previous) {
        const std::string fid = normalizeProjectRelativeIdentity(p.file, prevRoot, prevCanonRoot);
        const std::string base = basenameOfGeneric(fid);
        if (const auto it = currentBasenameToRelIds.find(base);
            it != currentBasenameToRelIds.end() && it->second.size() > 1) {
            if (!hasDirectoryComponent(fid) && previousProjectRoot.empty()) {
                cmp.identityAmbiguous = true;
                cmp.identityAmbiguityDetail = "历史报告仅含无目录文件名 \"" + fid +
                    "\"，而当前工程存在多个同名文件";
            } else if (isAbsoluteGenericPath(fid) && previousProjectRoot.empty()) {
                cmp.identityAmbiguous = true;
                cmp.identityAmbiguityDetail = "历史报告缺少 projectRoot 且包含不同根目录的绝对路径 \"" + fid +
                    "\"，与当前工程多个同名文件存在映射歧义";
            }
        }
        prevFileIds.push_back(fid);
    }

    // Multiset matching by (displayRuleId, projectRelativeFileIdentity, line, message)
    // preserving exact multiplicity and distinguishing same-basename files (e.g. a/top.v vs b/top.v)!
    std::map<std::string, std::size_t> prevCounts;
    for (std::size_t i = 0; i < previous.size(); ++i) {
        const auto& p = previous[i];
        ++prevCounts[fingerprintOf(p.ruleId, prevFileIds[i], p.line, p.message)];
    }

    std::map<std::string, std::size_t> curCounts;
    for (const auto& v : current.violations) {
        const auto pubId = standardRuleDisplayId(v.ruleId);
        const auto fid = normalizeProjectRelativeIdentity(
            core::pathToGenericUtf8(v.file), curRoot, curCanonRoot);
        const auto fp = fingerprintOf(pubId, fid, v.line, v.message);
        ++curCounts[fp];
        auto it = prevCounts.find(fp);
        if (it != prevCounts.end() && it->second > 0) {
            --it->second;
            ++cmp.unchangedCount;
        } else {
            cmp.added.push_back(v);
        }
    }

    // Remaining previous entries not matched by current run are fixed!
    std::map<std::string, std::size_t> curRemaining = curCounts;
    for (std::size_t i = 0; i < previous.size(); ++i) {
        const auto& p = previous[i];
        const auto fp = fingerprintOf(p.ruleId, prevFileIds[i], p.line, p.message);
        auto it = curRemaining.find(fp);
        if (it != curRemaining.end() && it->second > 0) {
            --it->second;
        } else {
            cmp.fixed.push_back(p);
        }
    }

    return cmp;
}

ReportComparison compareWithPreviousReport(
    const AnalysisResult& current,
    const PreviousReportLoadResult& previousReport,
    const std::filesystem::path& baselinePath) {
    auto cmp = compareWithPreviousReport(
        current,
        previousReport.violations,
        baselinePath,
        previousReport.projectRoot,
        previousReport.completenessStatus,
        previousReport.reportContradictory);
    cmp.previousScope = previousReport.scope;

    // M3-B-R02: Independently validate scope comparability, project-gate eligibility, and rule-scope compatibility!
    // Allowed differences (NOT flagged): projectRoot relocation, output format, timings, cache source, fail-on threshold.
    auto appendDetail = [&](const std::string& msg) {
        if (!cmp.comparabilityDetail.empty()) cmp.comparabilityDetail += "；";
        cmp.comparabilityDetail += msg;
    };

    const std::string curScope = current.noWorkScope ? "no_work" : (current.countOnlyScope ? "count_only" : "project");
    if (previousReport.hasCompletenessField) {
        // M3-B-R-F02: NEVER default missing scope to "project" and NEVER infer missing eligibility as true!
        if (previousReport.scope.empty()) {
            cmp.previousScopeNotComparable = true;
            appendDetail("历史报告缺少 analysisCompleteness.scope 字段，禁止缺省视为 project，请重新生成完整工程报告作为基线");
        } else if (curScope == "project" && previousReport.scope != "project") {
            cmp.previousScopeNotComparable = true;
            appendDetail("历史报告分析范围为 " + previousReport.scope + "（非完整工程分析 project），请使用完整工程分析报告重建对比基线");
        }
        const bool acEligible = previousReport.eligibleForProjectGate.has_value() && *previousReport.eligibleForProjectGate;
        const bool qgEligible = !previousReport.qualityGateEligibleForGate.has_value() || *previousReport.qualityGateEligibleForGate;
        if (curScope == "project" && (!acEligible || !qgEligible)) {
            cmp.previousNotGateEligible = true;
            appendDetail("历史报告缺少或未获得工程级质量门禁资格（eligibleForProjectGate=false/缺失），请重新生成完整工程基线报告");
        }
    }

    // Rule & standard comparability (only when current is a project analysis and previous recorded rule scope)
    if (curScope == "project") {
        if (!previousReport.standardId.empty() && !current.standardId.empty() &&
            previousReport.standardId != current.standardId) {
            cmp.previousRuleScopeIncompatible = true;
            appendDetail("历史报告规则标准（" + previousReport.standardId + "）与当前标准（" +
                current.standardId + "）不一致，请使用相同标准重建对比基线");
        }
        if (previousReport.mandatoryOnly.has_value() && *previousReport.mandatoryOnly != current.mandatoryOnly) {
            cmp.previousRuleScopeIncompatible = true;
            appendDetail(std::string("历史报告 mandatoryOnly=") + (*previousReport.mandatoryOnly ? "true" : "false") +
                " 与当前 mandatoryOnly=" + (current.mandatoryOnly ? "true" : "false") + " 不一致，请使用相同规则范围重建基线");
        }
        if (previousReport.disabledRules.has_value()) {
            std::vector<std::string> curDisabled = current.disabledRules;
            std::sort(curDisabled.begin(), curDisabled.end());
            curDisabled.erase(std::unique(curDisabled.begin(), curDisabled.end()), curDisabled.end());
            if (*previousReport.disabledRules != curDisabled) {
                cmp.previousRuleScopeIncompatible = true;
                appendDetail("历史报告禁用规则集合（disabledRules）与当前配置不一致，请使用相同规则配置重建基线");
            }
        }
        if (previousReport.yosysRequested.has_value() &&
            *previousReport.yosysRequested != current.yosysBackendRequested) {
            cmp.previousRuleScopeIncompatible = true;
            appendDetail(std::string("历史报告 Yosys 启用状态（") + (*previousReport.yosysRequested ? "ON" : "OFF") +
                "）与当前状态（" + (current.yosysBackendRequested ? "ON" : "OFF") + "）不一致，请使用相同分析范围重建基线");
        }
    }

    return cmp;
}

QualityGateSummary computeQualityGateSummary(const AnalysisResult& result) {
    QualityGateSummary q;
    std::set<std::string> violatedCompulsoryRules;
    std::size_t totalCompulsoryRules = 0;

    if (!result.standardId.empty()) {
        for (const auto& entry : standardRuleInventory()) {
            if (entry.standardId == result.standardId && entry.compulsory) {
                ++totalCompulsoryRules;
            }
        }
    }

    for (const auto& v : result.violations) {
        const auto pub = standardRuleDisplayId(v.ruleId);
        const bool isMandatory = pub.starts_with("R-") ||
            v.severity == Severity::Error || v.severity == Severity::Critical;
        if (isMandatory) {
            ++q.mandatoryViolations;
            violatedCompulsoryRules.insert(pub);
        } else {
            ++q.advisoryViolations;
        }
    }

    if (totalCompulsoryRules > 0) {
        const std::size_t passed = (totalCompulsoryRules > violatedCompulsoryRules.size())
            ? (totalCompulsoryRules - violatedCompulsoryRules.size()) : 0;
        q.mandatoryPassRate = 100.0 * static_cast<double>(passed) / static_cast<double>(totalCompulsoryRules);
    } else {
        q.mandatoryPassRate = q.mandatoryViolations == 0 ? 100.0 : 0.0;
    }

    const std::size_t codeLines = std::max<std::size_t>(1, result.lineStatistics.total.code);
    q.densityPerKloc = 1000.0 * static_cast<double>(result.violations.size()) / static_cast<double>(codeLines);

    if (q.mandatoryViolations == 0 && q.advisoryViolations <= 3) q.grade = 'A';
    else if (q.mandatoryViolations == 0) q.grade = 'B';
    else if (q.mandatoryViolations <= 3 && q.mandatoryPassRate >= 90.0) q.grade = 'C';
    else q.grade = 'D';

    // M3-B Decision 2 & M3-B05: Express provisional status and gate eligibility explicitly
    // directly from the single unified AnalysisCompleteness model (never re-inferred!).
    q.provisional = !result.completeness.complete;
    q.eligibleForGate = result.completeness.eligibleForProjectGate;

    return q;
}

} // namespace fpga::analysis
