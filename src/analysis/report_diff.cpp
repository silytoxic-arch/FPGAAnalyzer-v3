#include "analysis/report_diff.h"

#include "analysis/analyzer.h"
#include "analysis/standard_profiles.h"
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
struct JsonCursor {
    std::string_view text;
    std::size_t pos{0};

    void skipWs() noexcept {
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
    }
    bool consume(char c) noexcept {
        skipWs();
        if (pos < text.size() && text[pos] == c) { ++pos; return true; }
        return false;
    }
    bool parseString(std::string& out) {
        skipWs();
        if (pos >= text.size() || text[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < text.size()) {
            const char c = text[pos++];
            if (c == '"') return true;
            if (c == '\\' && pos < text.size()) {
                const char esc = text[pos++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= text.size()) pos += 4;
                    out.push_back('?');
                    break;
                default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parseUint(std::size_t& out) {
        skipWs();
        if (pos >= text.size() || !std::isdigit(static_cast<unsigned char>(text[pos]))) return false;
        std::size_t v = 0;
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
            v = v * 10 + static_cast<std::size_t>(text[pos++] - '0');
        }
        out = v;
        return true;
    }
    bool skipValue() {
        skipWs();
        if (pos >= text.size()) return false;
        const char c = text[pos];
        if (c == '"') { std::string dummy; return parseString(dummy); }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            for (;;) {
                std::string k;
                if (!parseString(k) || !consume(':') || !skipValue()) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            for (;;) {
                if (!skipValue()) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        // number, true, false, null
        while (pos < text.size()) {
            const char ch = text[pos];
            if (ch == ',' || ch == '}' || ch == ']' || std::isspace(static_cast<unsigned char>(ch))) break;
            ++pos;
        }
        return true;
    }
};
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
    JsonCursor cur{jsonText, 0};
    if (!cur.consume('{')) {
        out.errors.push_back("对比报告不是有效的 JSON 对象。");
        return out;
    }
    if (cur.consume('}')) return out;

    for (;;) {
        std::string key;
        if (!cur.parseString(key) || !cur.consume(':')) {
            out.errors.push_back("对比报告 JSON 语法错误。");
            return out;
        }
        if (key == "violations") {
            if (!cur.consume('[')) {
                out.errors.push_back("对比报告 violations 字段不是数组。");
                return out;
            }
            if (!cur.consume(']')) {
                for (;;) {
                    if (!cur.consume('{')) {
                        out.errors.push_back("对比报告 violation 条目格式错误。");
                        return out;
                    }
                    ReportViolationSnapshot snap;
                    if (!cur.consume('}')) {
                        for (;;) {
                            std::string fkey;
                            if (!cur.parseString(fkey) || !cur.consume(':')) {
                                out.errors.push_back("对比报告 violation 字段格式错误。");
                                return out;
                            }
                            if (fkey == "ruleId") { cur.parseString(snap.ruleId); }
                            else if (fkey == "severity") { cur.parseString(snap.severity); }
                            else if (fkey == "file") { cur.parseString(snap.file); }
                            else if (fkey == "message") { cur.parseString(snap.message); }
                            else if (fkey == "line") { cur.parseUint(snap.line); }
                            else { cur.skipValue(); }
                            if (cur.consume('}')) break;
                            if (!cur.consume(',')) {
                                out.errors.push_back("对比报告 violation 对象缺少逗号。");
                                return out;
                            }
                        }
                    }
                    out.violations.push_back(std::move(snap));
                    if (cur.consume(']')) break;
                    if (!cur.consume(',')) {
                        out.errors.push_back("对比报告 violations 数组缺少逗号。");
                        return out;
                    }
                }
            }
        } else {
            if (!cur.skipValue()) {
                out.errors.push_back("对比报告 JSON 解析中断。");
                return out;
            }
        }
        if (cur.consume('}')) break;
        if (!cur.consume(',')) {
            out.errors.push_back("对比报告顶层 JSON 缺少逗号。");
            return out;
        }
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
