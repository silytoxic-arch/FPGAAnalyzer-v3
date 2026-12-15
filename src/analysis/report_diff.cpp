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

    // 1. Extract configuration.projectRoot if present
    if (const auto* cfg = root.field("configuration"); cfg && cfg->isObject()) {
        if (const auto* pr = cfg->field("projectRoot"); pr && pr->asString() && !pr->asString()->empty()) {
            out.projectRoot = core::pathFromUtf8(*pr->asString());
        }
    }

    // 2. Extract top-level errors array if present
    if (const auto* errsVal = root.field("errors")) {
        if (const auto* errsArr = errsVal->asArray()) {
            for (const auto& item : *errsArr) {
                if (const auto* s = item.asString()) {
                    out.reportErrors.push_back(*s);
                } else {
                    out.errors.push_back("对比报告 errors 数组元素类型错误（应为字符串）。");
                    return;
                }
            }
        } else {
            out.errors.push_back("对比报告 errors 字段类型错误（应为数组）。");
            return;
        }
    }

    // 3. Extract and strictly validate analysisCompleteness (M3-B01 & M3-B04 #4)
    const auto* acVal = root.field("analysisCompleteness");
    if (!acVal) {
        out.hasCompletenessField = false;
        out.completenessStatus = "unknown";
        return;
    }
    out.hasCompletenessField = true;
    if (!acVal->isObject()) {
        out.errors.push_back("对比报告 analysisCompleteness 字段类型错误（应为对象）。");
        return;
    }
    const auto* stVal = acVal->field("status");
    if (!stVal || !stVal->asString()) {
        out.errors.push_back("对比报告 analysisCompleteness.status 缺失或类型错误（应为字符串）。");
        return;
    }
    CompletenessStatus parsedStatus = CompletenessStatus::Failed;
    if (!parseCompletenessStatus(*stVal->asString(), parsedStatus)) {
        out.errors.push_back("对比报告 analysisCompleteness.status 取值非法：" + *stVal->asString());
        return;
    }
    out.completenessStatus = std::string(completenessStatusName(parsedStatus));

    if (const auto* compVal = acVal->field("complete")) {
        const auto* b = compVal->asBool();
        if (!b) {
            out.errors.push_back("对比报告 analysisCompleteness.complete 类型错误（应为布尔值）。");
            return;
        }
        out.completenessCompleteField = *b;
        const bool expectedBool = (parsedStatus == CompletenessStatus::Complete);
        if (*b != expectedBool) {
            out.reportContradictory = true;
            out.contradictionDetail = "analysisCompleteness.status(" + out.completenessStatus +
                ") 与 analysisCompleteness.complete(" + (*b ? "true" : "false") + ") 相互矛盾";
        }
    }

    if (parsedStatus == CompletenessStatus::Complete && !out.reportErrors.empty()) {
        out.reportContradictory = true;
        if (!out.contradictionDetail.empty()) out.contradictionDetail += "；";
        out.contradictionDetail += "analysisCompleteness.status 为 complete，但顶层 errors 非空(" +
            std::to_string(out.reportErrors.size()) + " 条)";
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
