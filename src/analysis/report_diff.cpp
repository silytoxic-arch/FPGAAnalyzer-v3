#include "analysis/report_diff.h"

#include "analysis/analyzer.h"
#include "analysis/standard_profiles.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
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

#if !defined(FPGA_HAS_RUST_KERNEL)
// M3-A06: Uses shared strict RFC-8259 core::parseJson (UTF-8 + \uXXXX + UTF-16 surrogates).
#endif

std::string normalizeFilename(std::string_view p) {
    const auto path = core::pathFromUtf8(p);
    return core::pathToGenericUtf8(path.filename());
}

std::string fingerprintOf(std::string_view ruleId, std::string_view file,
                          std::size_t line, std::string_view message) {
    return std::string(ruleId) + "|" + normalizeFilename(file) + "|" +
           std::to_string(line) + "|" + std::string(message);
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
    if (!violsVal) return out;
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
    const std::filesystem::path& baselinePath) {
    ReportComparison cmp;
    cmp.baselineReportPath = baselinePath;

    // Multiset matching by (displayRuleId, filename, line, message) so duplicate occurrences stay accurate.
    std::map<std::string, std::size_t> prevCounts;
    for (const auto& p : previous) {
        ++prevCounts[fingerprintOf(p.ruleId, p.file, p.line, p.message)];
    }

    std::map<std::string, std::size_t> curCounts;
    for (const auto& v : current.violations) {
        const auto pubId = standardRuleDisplayId(v.ruleId);
        const auto fp = fingerprintOf(pubId, core::pathToGenericUtf8(v.file), v.line, v.message);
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
    for (const auto& p : previous) {
        const auto fp = fingerprintOf(p.ruleId, p.file, p.line, p.message);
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

    return q;
}

} // namespace fpga::analysis
