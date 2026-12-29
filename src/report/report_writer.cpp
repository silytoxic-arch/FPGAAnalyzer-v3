#include "report/report_writer.h"
#include "analysis/report_diff.h"
#include "analysis/rule_catalog.h"
#include "analysis/rule_localization.h"
#include "analysis/software_metrics.h"
#include "analysis/standard_evaluator.h"
#include "analysis/standard_profiles.h"
#include "core/application_info.h"
#include "core/platform_path.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace fpga::report {
using analysis::lineStatisticsLanguageName;
namespace {
std::string_view diagnosticSummary(std::string_view ruleId) {
    if (const auto detail = analysis::findStandardRuleDetail(ruleId)) return detail->summary;
    return analysis::chineseRuleSummary(ruleId);
}

std::string reportedRuleId(std::string_view ruleId) {
    return analysis::standardRuleDisplayId(ruleId);
}

std::string statisticsPath(const std::filesystem::path& path) {
    return core::pathToGenericUtf8(path);
}
void appendJsonString(std::string& out, std::string_view text) {
    out.push_back('"');
    std::size_t spanStart = 0;
    const std::size_t n = text.size();
    auto validUtf8Len = [&](std::size_t pos) noexcept -> std::size_t {
        const unsigned char b0 = static_cast<unsigned char>(text[pos]);
        if (b0 < 0x80) return 1;
        if (b0 >= 0xC2 && b0 <= 0xDF && pos + 1 < n) {
            if ((static_cast<unsigned char>(text[pos + 1]) & 0xC0) == 0x80) return 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF && pos + 2 < n) {
            const unsigned char b1 = static_cast<unsigned char>(text[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[pos + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
                !(b0 == 0xE0 && b1 < 0xA0) && !(b0 == 0xED && b1 >= 0xA0)) return 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4 && pos + 3 < n) {
            const unsigned char b1 = static_cast<unsigned char>(text[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[pos + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[pos + 3]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80 &&
                !(b0 == 0xF0 && b1 < 0x90) && !(b0 == 0xF4 && b1 > 0x8F)) return 4;
        }
        return 0;
    };
    for (std::size_t i = 0; i < n;) {
        const unsigned char character = static_cast<unsigned char>(text[i]);
        if (character >= 0x80) {
            const std::size_t seqLen = validUtf8Len(i);
            if (seqLen > 0) {
                i += seqLen;
                continue;
            }
            if (i > spanStart) {
                out.append(text.data() + spanStart, i - spanStart);
            }
            out.append("\xEF\xBF\xBD", 3);
            ++i;
            spanStart = i;
            continue;
        }
        const char* escaped = nullptr;
        switch (character) {
        case '"': escaped = "\\\""; break;
        case '\\': escaped = "\\\\"; break;
        case '\b': escaped = "\\b"; break;
        case '\f': escaped = "\\f"; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: break;
        }
        if (escaped || character < 0x20) {
            if (i > spanStart) {
                out.append(text.data() + spanStart, i - spanStart);
            }
            if (escaped) {
                out.append(escaped, 2);
            } else {
                constexpr char digits[] = "0123456789abcdef";
                char ubuf[6]{'\\', 'u', '0', '0', digits[character >> 4], digits[character & 0x0f]};
                out.append(ubuf, 6);
            }
            spanStart = i + 1;
        }
        ++i;
    }
    if (n > spanStart) {
        out.append(text.data() + spanStart, n - spanStart);
    }
    out.push_back('"');
}

template <typename IntT>
void appendInt(std::string& out, IntT value) {
    char buf[32];
    const auto res = std::to_chars(buf, buf + sizeof(buf), value);
    if (res.ec == std::errc{}) {
        out.append(buf, static_cast<std::size_t>(res.ptr - buf));
    } else {
        out.append(std::to_string(value));
    }
}

void jsonString(std::ostream& output, std::string_view text) {
    output.put('"');
    std::size_t spanStart = 0;
    const std::size_t n = text.size();
    auto validUtf8Len = [&](std::size_t pos) noexcept -> std::size_t {
        const unsigned char b0 = static_cast<unsigned char>(text[pos]);
        if (b0 < 0x80) return 1;
        if (b0 >= 0xC2 && b0 <= 0xDF && pos + 1 < n) {
            if ((static_cast<unsigned char>(text[pos + 1]) & 0xC0) == 0x80) return 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF && pos + 2 < n) {
            const unsigned char b1 = static_cast<unsigned char>(text[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[pos + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
                !(b0 == 0xE0 && b1 < 0xA0) && !(b0 == 0xED && b1 >= 0xA0)) return 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4 && pos + 3 < n) {
            const unsigned char b1 = static_cast<unsigned char>(text[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[pos + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[pos + 3]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80 &&
                !(b0 == 0xF0 && b1 < 0x90) && !(b0 == 0xF4 && b1 > 0x8F)) return 4;
        }
        return 0;
    };
    for (std::size_t i = 0; i < n;) {
        const unsigned char character = static_cast<unsigned char>(text[i]);
        if (character >= 0x80) {
            const std::size_t seqLen = validUtf8Len(i);
            if (seqLen > 0) {
                i += seqLen;
                continue;
            }
            if (i > spanStart) {
                output.write(text.data() + spanStart, static_cast<std::streamsize>(i - spanStart));
            }
            output.write("\xEF\xBF\xBD", 3);
            ++i;
            spanStart = i;
            continue;
        }
        const char* escaped = nullptr;
        switch (character) {
        case '"': escaped = "\\\""; break;
        case '\\': escaped = "\\\\"; break;
        case '\b': escaped = "\\b"; break;
        case '\f': escaped = "\\f"; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: break;
        }
        if (escaped || character < 0x20) {
            if (i > spanStart) {
                output.write(text.data() + spanStart, static_cast<std::streamsize>(i - spanStart));
            }
            if (escaped) {
                output.write(escaped, 2);
            } else {
                constexpr char digits[] = "0123456789abcdef";
                char ubuf[6]{'\\', 'u', '0', '0', digits[character >> 4], digits[character & 0x0f]};
                output.write(ubuf, 6);
            }
            spanStart = i + 1;
        }
        ++i;
    }
    if (n > spanStart) {
        output.write(text.data() + spanStart, static_cast<std::streamsize>(n - spanStart));
    }
    output.put('"');
}

void htmlText(std::ostream& output, std::string_view text) {
    std::size_t spanStart = 0;
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        const char* escaped = nullptr;
        std::streamsize escLen = 0;
        switch (text[i]) {
        case '&': escaped = "&amp;"; escLen = 5; break;
        case '<': escaped = "&lt;"; escLen = 4; break;
        case '>': escaped = "&gt;"; escLen = 4; break;
        case '"': escaped = "&quot;"; escLen = 6; break;
        case '\'': escaped = "&#39;"; escLen = 5; break;
        default: break;
        }
        if (escaped) {
            if (i > spanStart) {
                output.write(text.data() + spanStart, static_cast<std::streamsize>(i - spanStart));
            }
            output.write(escaped, escLen);
            spanStart = i + 1;
        }
    }
    if (n > spanStart) {
        output.write(text.data() + spanStart, static_cast<std::streamsize>(n - spanStart));
    }
}

std::string sarifLevel(analysis::Severity severity) {
    switch (severity) {
    case analysis::Severity::Critical:
    case analysis::Severity::Error: return "error";
    case analysis::Severity::Warning: return "warning";
    case analysis::Severity::Suggestion:
    case analysis::Severity::Info: return "note";
    }
    return "none";
}

std::string_view severityChinese(analysis::Severity severity) {
    switch (severity) {
    case analysis::Severity::Critical: return "严重";
    case analysis::Severity::Error: return "错误";
    case analysis::Severity::Warning: return "警告";
    case analysis::Severity::Suggestion: return "建议";
    case analysis::Severity::Info: return "提示";
    }
    return "未知";
}

std::string_view designUnitKindChinese(parser::DesignUnitKind kind) {
    switch (kind) {
    case parser::DesignUnitKind::VerilogModule: return "Verilog 模块";
    case parser::DesignUnitKind::VhdlEntity: return "VHDL 实体";
    }
    return "未知";
}

std::string_view portDirectionChinese(parser::PortDirection direction) {
    switch (direction) {
    case parser::PortDirection::Input: return "输入";
    case parser::PortDirection::Output: return "输出";
    case parser::PortDirection::Inout: return "双向";
    case parser::PortDirection::Unknown: return "未知";
    }
    return "未知";
}

std::string uriReference(const std::filesystem::path& path) {
    const auto value = core::pathToGenericUtf8(path);
    std::ostringstream encoded;
    constexpr char digits[] = "0123456789ABCDEF";
    for (const unsigned char character : value) {
        if (std::isalnum(character) || character == '/' || character == ':' ||
            character == '.' || character == '_' || character == '-' || character == '~') {
            encoded << static_cast<char>(character);
        } else {
            encoded << '%' << digits[character >> 4] << digits[character & 0x0f];
        }
    }
    return encoded.str();
}

struct RuleMetadata {
    analysis::Severity severity;
    std::string message;
    std::string description;
    std::string recommendation;
};

struct ViolationSummary {
    std::size_t critical{0};
    std::size_t error{0};
    std::size_t warning{0};
    std::size_t info{0};
    std::size_t suggestion{0};
    std::map<std::string, std::size_t> rules;
};

ViolationSummary summarizeViolations(const analysis::AnalysisResult& result) {
    ViolationSummary summary;
    for (const auto& violation : result.violations) {
        switch (violation.severity) {
        case analysis::Severity::Critical: ++summary.critical; break;
        case analysis::Severity::Error: ++summary.error; break;
        case analysis::Severity::Warning: ++summary.warning; break;
        case analysis::Severity::Suggestion: ++summary.suggestion; break;
        case analysis::Severity::Info: ++summary.info; break;
        }
        ++summary.rules[reportedRuleId(violation.ruleId)];
    }
    return summary;
}

std::map<std::string, RuleMetadata> ruleMetadata(const analysis::AnalysisResult& result) {
    std::map<std::string, RuleMetadata> rules;
    if (result.standardId.empty()) for (const auto& rule : analysis::ruleCatalog()) {
        rules.emplace(rule.id, RuleMetadata{rule.severity, std::string(rule.title),
                      std::string(rule.description), std::string(rule.recommendation)});
    }
    for (const auto& violation : result.violations) {
        rules.try_emplace(reportedRuleId(violation.ruleId), RuleMetadata{violation.severity, violation.message,
                          violation.description, violation.recommendation});
    }
    return rules;
}
} // namespace

void writeLineStatisticsCsv(const analysis::AnalysisResult& result, std::ostream& output) {
    // UTF-8 BOM lets Windows Excel recognize Chinese column names.
    output << "\xEF\xBB\xBF分类,文件或语言,文件数,总行数,代码行,注释行,空白行\r\n";
    const auto row = [&](std::string_view category, std::string_view name,
                         std::size_t files, const analysis::LineCounts& lines) {
        output << category << ",\"";
        for (char c : name) { if (c == '"') output << '"'; output << c; }
        output << "\"," << files << ',' << lines.total << ',' << lines.code << ','
               << lines.comment << ',' << lines.blank << "\r\n";
    };
    row("汇总", "全部 HDL", result.lineStatistics.files.size(), result.lineStatistics.total);
    for (const auto& language : result.lineStatistics.languages)
        row("语言", lineStatisticsLanguageName(language.language), language.files, language.lines);
    for (const auto& file : result.lineStatistics.files)
        row("文件", statisticsPath(file.file), 1, file.lines);

    const auto sw = analysis::computeSoftwareMetrics(result);
    const auto csvEscape = [&](std::string_view value) {
        output << '"';
        for (char c : value) { if (c == '"') output << '"'; output << c; }
        output << '"';
    };
    const auto metricRow = [&](int idx, std::string_view name, std::string_view val, std::string_view desc) {
        output << idx << ',';
        csvEscape(name); output << ',';
        csvEscape(val); output << ',';
        csvEscape(desc); output << "\r\n";
    };
    std::ostringstream rateBuf;
    rateBuf << std::fixed << std::setprecision(1) << sw.commentRate << '%';
    output << "\r\n序号,度量数据,度量值,采集说明\r\n";
    metricRow(1, "代码总行数", std::to_string(sw.totalLines),
              "代码总行数=有效行数+单独注释行+空行");
    metricRow(2, "代码有效行数", std::to_string(sw.effectiveLines), "—");
    metricRow(3, "注释率", rateBuf.str(), "单独注释行 / 代码总行数");
    metricRow(4, "总模块数", std::to_string(sw.totalModules),
              "统计硬件描述语言代码模块/实体数");
    {
        std::string largeDesc = "统计规模超过 1000 行的硬件描述语言模块数";
        if (!sw.largeModules.empty()) {
            largeDesc += "：";
            for (std::size_t i = 0; i < sw.largeModules.size(); ++i) {
                if (i) largeDesc += "、";
                largeDesc += sw.largeModules[i].name + "(" + std::to_string(sw.largeModules[i].lineCount) + "行)";
            }
        }
        metricRow(5, "规模大于 1000 行的模块数", std::to_string(sw.modulesOver1000Lines), largeDesc);
    }
    {
        const std::string maxVal = sw.maxNonTopModuleLines > 0
            ? (std::to_string(sw.maxNonTopModuleLines) + " (" + sw.maxNonTopModuleName + ")")
            : std::string("0");
        metricRow(6, "最大模块的代码行数", maxVal,
                  "统计除顶层文件外的硬件描述语言最大模块行数");
    }
    {
        std::string clkDesc;
        for (std::size_t i = 0; i < sw.clockDomains.size(); ++i) {
            if (i) clkDesc += ", ";
            clkDesc += sw.clockDomains[i];
        }
        if (clkDesc.empty()) clkDesc = "未识别到显式时钟域";
        metricRow(7, "时钟域", std::to_string(sw.clockDomains.size()), clkDesc);
    }
    {
        std::string ipDesc;
        for (std::size_t i = 0; i < sw.ipCores.size(); ++i) {
            if (i) ipDesc += "；";
            ipDesc += sw.ipCores[i].name + " [" + sw.ipCores[i].type + ", " + sw.ipCores[i].version + "]";
        }
        if (ipDesc.empty()) ipDesc = "未检出外部/封装 IP 核";
        metricRow(8, "IP 核", std::to_string(sw.ipCores.size()), ipDesc);
    }
    if (!sw.ipCores.empty()) {
        output << "\r\nIP 核名称,类型,版本,来源,例化次数\r\n";
        for (const auto& ip : sw.ipCores) {
            csvEscape(ip.name); output << ',';
            csvEscape(ip.type); output << ',';
            csvEscape(ip.version); output << ',';
            csvEscape(ip.source); output << ',';
            output << ip.instanceCount << "\r\n";
        }
    }
}

void writeText(const analysis::AnalysisResult& result, std::ostream& output) {
    const auto violationSummary = summarizeViolations(result);
    const auto& statistics = result.lineStatistics;
    const auto& ac = result.completeness;
    const auto qgHeader = analysis::computeQualityGateSummary(result);
    auto statusZh = [](analysis::CompletenessStatus st) -> std::string_view {
        switch (st) {
        case analysis::CompletenessStatus::Complete: return "完整";
        case analysis::CompletenessStatus::Partial: return "部分完成";
        case analysis::CompletenessStatus::Failed: return "失败";
        case analysis::CompletenessStatus::Cancelled: return "已取消";
        }
        return "失败";
    };
    output << "分析完整性：" << statusZh(ac.status)
           << "（status=" << analysis::completenessStatusName(ac.status)
           << "，scope=" << ac.scope
           << "，complete=" << (ac.complete ? "true" : "false")
           << "，eligibleForGate=" << (qgHeader.eligibleForGate ? "true" : "false")
           << "，provisional=" << (qgHeader.provisional ? "true" : "false") << "）\n";
    if (!ac.reasons.empty()) {
        output << "完整性降级原因（" << ac.reasons.size() << " 项）：\n";
        for (const auto& r : ac.reasons) {
            output << "  - [" << r.stage << "/" << r.code << "] " << r.affectedScope
                   << "：" << r.detail << '\n';
        }
    }
    output << "代码行数统计：总行数 " << statistics.total.total << "，代码行 "
           << statistics.total.code << "，注释行 " << statistics.total.comment
           << "，空白行 " << statistics.total.blank << "。\n";
    output << "统计口径：混合代码/注释行计为代码行；统计原始源码，包含条件编译分支。\n";
    for (const auto& language : statistics.languages) {
        output << lineStatisticsLanguageName(language.language) << "：" << language.files
               << " 个文件，总行数 " << language.lines.total << "，代码行 " << language.lines.code
               << "，注释行 " << language.lines.comment << "，空白行 " << language.lines.blank << "。\n";
    }
    for (const auto& file : statistics.files) {
        output << statisticsPath(file.file) << "：总行数 " << file.lines.total << "，代码行 "
               << file.lines.code << "，注释行 " << file.lines.comment << "，空白行 " << file.lines.blank << "。\n";
    }
    for (const auto& violation : result.violations) {
        const auto summary = diagnosticSummary(violation.ruleId);
        output << core::pathToUtf8(violation.file) << ':' << violation.line << ':' << violation.column
               << ": " << severityChinese(violation.severity) << ' '
               << reportedRuleId(violation.ruleId) << ": " << summary;
        if (!violation.message.empty() && violation.message != summary) {
            output << " — " << violation.message;
        }
        output << '\n';
    }
    for (const auto& error : result.errors) output << "错误：" << error << '\n';
    std::size_t instanceCount = 0;
    std::size_t topLevelCount = 0;
    std::size_t clockCount = 0;
    std::size_t resetCount = 0;
    std::size_t sequentialProcessCount = 0;
    std::size_t cdcSynchronizerCount = 0;
    for (const auto& unit : result.structure) {
        instanceCount += unit.instances.size();
        clockCount += unit.clocks.size();
        resetCount += unit.resets.size();
        sequentialProcessCount += unit.sequentialProcesses.size();
        cdcSynchronizerCount += unit.cdcSynchronizers.size();
        if (unit.topLevel) ++topLevelCount;
    }
    output << "已分析 " << result.filesAnalyzed << " 个文件，发现 "
           << result.designUnits << " 个设计单元和 " << result.violations.size()
           << " 个问题。\n";
    output << "级别统计：严重 " << violationSummary.critical
           << "，错误 " << violationSummary.error
           << "，警告 " << violationSummary.warning
           << "，建议 " << violationSummary.suggestion << "，提示 " << violationSummary.info << "。\n";
    if (!result.standardId.empty()) {
        std::size_t passed = 0, violated = 0, project = 0, manual = 0;
        for (const auto& assessment : result.standardAssessments) {
            switch (assessment.state) {
            case analysis::StandardRuleState::Passed: ++passed; break;
            case analysis::StandardRuleState::Violated: ++violated; break;
            case analysis::StandardRuleState::ProjectContextRequired: ++project; break;
            case analysis::StandardRuleState::ManualReviewRequired: ++manual; break;
            }
        }
        output << "规则集：" << result.standardId << "；自动检查未检出 " << passed
               << "，违反 " << violated << "，需工程上下文 " << project
               << "，需人工复核 " << manual << "（未检出不代表标准合规）。\n";
        bool printedIncompleteHeader = false;
        for (const auto& assessment : result.standardAssessments) {
            if (!assessment.incomplete) continue;
            if (!printedIncompleteHeader) {
                output << "检查未完成提示（需人工复核）：\n";
                printedIncompleteHeader = true;
            }
            output << "  - " << reportedRuleId(assessment.clauseId)
                   << " [" << analysis::standardRuleStateName(assessment.state) << "]"
                   << " (reason=" << assessment.incompleteReasonCode << ")："
                   << assessment.incompleteDetail << "\n";
        }
    }
    if (!violationSummary.rules.empty()) {
        output << "规则统计：";
        for (const auto& [rule, count] : violationSummary.rules) {
            output << ' ' << rule << '=' << count;
        }
        output << "。\n";
    }
    if (result.suppressedViolations) {
        output << "已豁免 " << result.suppressedViolations << " 个问题。\n";
    }
    if (!result.waivedViolations.empty()) {
        output << "结构化豁免 " << result.waivedViolations.size() << " 个问题：\n";
        for (const auto& w : result.waivedViolations) {
            output << "  [豁免] " << reportedRuleId(w.violation.ruleId) << ' '
                   << core::pathToUtf8(w.violation.file) << ':' << w.violation.line
                   << " | 理由：" << w.waiver.reason;
            if (!w.waiver.author.empty()) output << " | 申请人：" << w.waiver.author;
            if (!w.waiver.approver.empty()) output << " | 审批人：" << w.waiver.approver;
            if (!w.waiver.createdAt.empty()) output << " | 日期：" << w.waiver.createdAt;
            output << '\n';
        }
    }
    if (result.cacheHits || result.cacheMisses) {
        output << "增量分析缓存：命中 " << result.cacheHits << " 个文件，重新分析 "
               << result.cacheMisses << " 个文件。\n";
    }
    const auto qg = analysis::computeQualityGateSummary(result);
    {
        std::ostringstream qline;
        qline << std::fixed << std::setprecision(1)
              << "质量评级：" << qg.grade
              << "（强制条款通过率 " << qg.mandatoryPassRate << "%，缺陷密度 "
              << qg.densityPerKloc << " / 千行代码）。\n";
        output << qline.str();
    }
    if (result.comparison) {
        const auto& cmp = *result.comparison;
        output << "历史对比（基线：" << core::pathToUtf8(cmp.baselineReportPath.filename())
               << "）：新增回归 +" << cmp.added.size() << "，已修复 -" << cmp.fixed.size()
               << "，存量未变 " << cmp.unchangedCount << "。\n";
        for (const auto& v : cmp.added) {
            output << "  [新增] " << reportedRuleId(v.ruleId) << ' '
                   << core::pathToUtf8(v.file.filename()) << ':' << v.line
                   << " — " << v.message << '\n';
        }
    }
    if (result.baselinedViolations) {
        output << "基线命中 " << result.baselinedViolations << " 个既有问题。\n";
    }
    for (const auto& override : result.severityOverrides) {
        output << "级别覆盖：" << reportedRuleId(override.ruleId) << '='
               << severityChinese(override.severity) << "。\n";
    }
    output << "设计层次：" << topLevelCount << " 个顶层单元，"
           << instanceCount << " 个实例。\n";
    output << "时序结构：" << clockCount << " 个时钟事件，"
           << resetCount << " 个复位域，" << sequentialProcessCount
           << " 个时序过程，" << cdcSynchronizerCount
           << " 个已认证 CDC 同步器。\n";
    if (result.yosysBackendRequested) {
        if (result.yosysBackendExecuted) {
            output << "RTLIL 综合细化校验：" << result.yosysBackendStatus << "。\n";
        } else if (result.yosysBackendState == "skipped") {
            output << "RTLIL 综合细化校验（已跳过）：" << result.yosysBackendStatus << "。\n";
        } else {
            output << "RTLIL 综合细化校验未完成（已降级，保留内置静态分析结果）："
                   << (result.yosysBackendStatus.empty() ? std::string("未知后端错误") : result.yosysBackendStatus)
                   << "。\n";
        }
        if (result.yosysCache.enabled) {
            output << "Yosys L2 网表缓存：来源=" << result.yosysNetlistSource
                   << "，结果=" << result.yosysCache.outcome
                   << "，本次启动综合=" << (result.yosysProcessSpawned ? "是" : "否")
                   << "（综合启动 " << result.yosysCache.synthesisSpawns
                   << " 次，工具探测 " << result.yosysCache.toolProbeSpawns << " 次）";
            if (!result.yosysCache.reason.empty()) {
                output << "，原因=" << result.yosysCache.reason;
            }
            output << "。\n";
        }
    }
}

std::string renderJson(const analysis::AnalysisResult& result) {
    const auto violationSummary = summarizeViolations(result);
    std::size_t instanceCount = 0;
    std::size_t topLevelCount = 0;
    std::size_t clockCount = 0;
    std::size_t resetCount = 0;
    std::size_t sequentialProcessCount = 0;
    std::size_t cdcSynchronizerCount = 0;
    for (const auto& unit : result.structure) {
        instanceCount += unit.instances.size();
        clockCount += unit.clocks.size();
        resetCount += unit.resets.size();
        sequentialProcessCount += unit.sequentialProcesses.size();
        cdcSynchronizerCount += unit.cdcSynchronizers.size();
        if (unit.topLevel) ++topLevelCount;
    }

    std::string out;
    out.reserve(std::max<std::size_t>(
        4096, result.violations.size() * 640 + result.structure.size() * 1024 + 16384));

    const auto countsJson = [&](const analysis::LineCounts& lines) {
        out.append("{\"total\":");
        appendInt(out, lines.total);
        out.append(",\"code\":");
        appendInt(out, lines.code);
        out.append(",\"comment\":");
        appendInt(out, lines.comment);
        out.append(",\"blank\":");
        appendInt(out, lines.blank);
        out.push_back('}');
    };

    out.append("{\"schemaVersion\":5,\"lineStatistics\":{\"total\":");
    countsJson(result.lineStatistics.total);
    out.append(",\"languages\":[");
    for (std::size_t i = 0; i < result.lineStatistics.languages.size(); ++i) {
        if (i) out.push_back(',');
        const auto& language = result.lineStatistics.languages[i];
        out.append("{\"language\":");
        appendJsonString(out, lineStatisticsLanguageName(language.language));
        out.append(",\"files\":");
        appendInt(out, language.files);
        out.append(",\"lines\":");
        countsJson(language.lines);
        out.push_back('}');
    }
    out.append("],\"files\":[");
    for (std::size_t i = 0; i < result.lineStatistics.files.size(); ++i) {
        if (i) out.push_back(',');
        const auto& file = result.lineStatistics.files[i];
        out.append("{\"file\":");
        appendJsonString(out, statisticsPath(file.file));
        out.append(",\"language\":");
        appendJsonString(out, lineStatisticsLanguageName(file.language));
        out.append(",\"lines\":");
        countsJson(file.lines);
        out.push_back('}');
    }
    out.append("]},\"softwareMetrics\":{");
    {
        const auto sw = analysis::computeSoftwareMetrics(result);
        std::ostringstream rateBuf;
        rateBuf << std::fixed << std::setprecision(2) << sw.commentRate;
        out.append("\"totalLines\":");
        appendInt(out, sw.totalLines);
        out.append(",\"effectiveLines\":");
        appendInt(out, sw.effectiveLines);
        out.append(",\"commentLines\":");
        appendInt(out, sw.commentLines);
        out.append(",\"blankLines\":");
        appendInt(out, sw.blankLines);
        out.append(",\"commentRate\":");
        out.append(rateBuf.str());
        out.append(",\"totalModules\":");
        appendInt(out, sw.totalModules);
        out.append(",\"modulesOver1000Lines\":");
        appendInt(out, sw.modulesOver1000Lines);
        out.append(",\"maxNonTopModuleLines\":");
        appendInt(out, sw.maxNonTopModuleLines);
        out.append(",\"maxNonTopModuleName\":");
        appendJsonString(out, sw.maxNonTopModuleName);
        out.append(",\"clockDomains\":[");
        for (std::size_t i = 0; i < sw.clockDomains.size(); ++i) {
            if (i) out.push_back(',');
            appendJsonString(out, sw.clockDomains[i]);
        }
        out.append("],\"ipCores\":[");
        for (std::size_t i = 0; i < sw.ipCores.size(); ++i) {
            if (i) out.push_back(',');
            out.append("{\"name\":");
            appendJsonString(out, sw.ipCores[i].name);
            out.append(",\"type\":");
            appendJsonString(out, sw.ipCores[i].type);
            out.append(",\"version\":");
            appendJsonString(out, sw.ipCores[i].version);
            out.append(",\"source\":");
            appendJsonString(out, sw.ipCores[i].source);
            out.append(",\"instanceCount\":");
            appendInt(out, sw.ipCores[i].instanceCount);
            out.push_back('}');
        }
        out.append("]}");
    }
    out.append(",\"summary\":{\"filesAnalyzed\":");
    appendInt(out, result.filesAnalyzed);
    out.append(",\"designUnits\":");
    appendInt(out, result.designUnits);
    out.append(",\"violations\":");
    appendInt(out, result.violations.size());
    out.append(",\"topLevelUnits\":");
    appendInt(out, topLevelCount);
    out.append(",\"instances\":");
    appendInt(out, instanceCount);
    out.append(",\"clocks\":");
    appendInt(out, clockCount);
    out.append(",\"resets\":");
    appendInt(out, resetCount);
    out.append(",\"sequentialProcesses\":");
    appendInt(out, sequentialProcessCount);
    out.append(",\"cdcSynchronizers\":");
    appendInt(out, cdcSynchronizerCount);
    out.append(",\"suppressedViolations\":");
    appendInt(out, result.suppressedViolations);
    out.append(",\"waivedViolations\":");
    appendInt(out, result.waivedViolations.size());
    out.append(",\"baselinedViolations\":");
    appendInt(out, result.baselinedViolations);
    {
        std::ostringstream tBuf;
        tBuf << std::fixed << std::setprecision(2)
             << ",\"timingsMs\":{\"preprocess\":" << result.timings.preprocessMs
             << ",\"parseAndFileRules\":" << result.timings.parseAndFileRulesMs
             << ",\"standardRules\":" << result.timings.standardRulesMs
             << ",\"standardRtlIrBuild\":" << result.timings.standardRtlIrBuildMs
             << ",\"standardRtlIrRules\":" << result.timings.standardRtlIrRulesMs
             << ",\"yosys\":" << result.timings.yosysMs
             << ",\"yosysPrepare\":" << result.timings.yosysPrepareMs
             << ",\"yosysProcess\":" << result.timings.yosysProcessMs
             << ",\"yosysReadJson\":" << result.timings.yosysReadJsonMs
             << ",\"yosysParseJson\":" << result.timings.yosysParseJsonMs
             << ",\"yosysNetlist\":" << result.timings.yosysNetlistMs
             << ",\"yosysCleanup\":" << result.timings.yosysCleanupMs
             << ",\"yosysCacheLookup\":" << result.timings.yosysCacheLookupMs
             << ",\"yosysCacheDepVerify\":" << result.timings.yosysCacheDepVerifyMs
             << ",\"yosysCacheHash\":" << result.timings.yosysCacheHashMs
             << ",\"yosysCacheLockWait\":" << result.timings.yosysCacheLockWaitMs
             << ",\"yosysCacheRead\":" << result.timings.yosysCacheReadMs
             << ",\"yosysCacheWrite\":" << result.timings.yosysCacheWriteMs
             << ",\"yosysJsonBytes\":" << result.timings.yosysJsonBytes
             << ",\"yosysCacheHit\":" << (result.timings.yosysCacheHit ? "true" : "false")
             << ",\"total\":" << result.timings.totalMs << '}';
        out.append(tBuf.str());
    }
    out.append(",\"severityCounts\":{\"critical\":");
    appendInt(out, violationSummary.critical);
    out.append(",\"error\":");
    appendInt(out, violationSummary.error);
    out.append(",\"warning\":");
    appendInt(out, violationSummary.warning);
    out.append(",\"info\":");
    appendInt(out, violationSummary.info);
    if (violationSummary.suggestion) {
        out.append(",\"suggestion\":");
        appendInt(out, violationSummary.suggestion);
    }
    out.append("},\"ruleCounts\":[");
    std::size_t summaryRuleIndex = 0;
    for (const auto& [rule, count] : violationSummary.rules) {
        if (summaryRuleIndex++) out.push_back(',');
        out.append("{\"ruleId\":");
        appendJsonString(out, rule);
        out.append(",\"count\":");
        appendInt(out, count);
        out.push_back('}');
    }
    out.append("]},\"yosysBackend\":{\"requested\":");
    out.append(result.yosysBackendRequested ? "true" : "false");
    out.append(",\"executed\":");
    out.append(result.yosysBackendExecuted ? "true" : "false");
    out.append(",\"state\":");
    appendJsonString(out, result.yosysBackendState.empty()
        ? (result.yosysBackendRequested ? (result.yosysBackendExecuted ? "succeeded" : "failed") : "not-requested")
        : result.yosysBackendState);
    out.append(",\"status\":");
    appendJsonString(out, result.yosysBackendStatus);
    out.append(",\"netlistSource\":");
    appendJsonString(out, result.yosysNetlistSource);
    out.append(",\"processSpawned\":");
    out.append(result.yosysProcessSpawned ? "true" : "false");
    out.append(",\"parseStatus\":");
    appendJsonString(out, result.yosysParseStatus);
    out.append(",\"analysisStatus\":");
    appendJsonString(out, result.yosysAnalysisStatus);
    out.append("},\"yosysCache\":{\"enabled\":");
    out.append(result.yosysCache.enabled ? "true" : "false");
    out.append(",\"mode\":");
    appendJsonString(out, result.yosysCache.mode);
    out.append(",\"outcome\":");
    appendJsonString(out, result.yosysCache.outcome);
    out.append(",\"reason\":");
    appendJsonString(out, result.yosysCache.reason);
    out.append(",\"synthKeySha256\":");
    appendJsonString(out, result.yosysCache.synthKeySha256);
    out.append(",\"toolKeySha256\":");
    appendJsonString(out, result.yosysCache.toolKeySha256);
    out.append(",\"payloadSha256\":");
    appendJsonString(out, result.yosysCache.payloadSha256);
    out.append(",\"dependencyCount\":");
    appendInt(out, result.yosysCache.dependencyCount);
    out.append(",\"negativeProbeCount\":");
    appendInt(out, result.yosysCache.negativeProbeCount);
    out.append(",\"toolProbeSpawns\":");
    appendInt(out, result.yosysCache.toolProbeSpawns);
    out.append(",\"synthesisSpawns\":");
    appendInt(out, result.yosysCache.synthesisSpawns);
    out.append(",\"readBytes\":");
    appendInt(out, result.yosysCache.readBytes);
    out.append(",\"writtenBytes\":");
    appendInt(out, result.yosysCache.writtenBytes);
    out.append(",\"totalCacheBytes\":");
    appendInt(out, result.yosysCache.totalCacheBytes);
    out.append(",\"evictedEntries\":");
    appendInt(out, result.yosysCache.evictedEntries);
    {
        std::ostringstream cBuf;
        cBuf << std::fixed << std::setprecision(2)
             << ",\"lookupMs\":" << result.yosysCache.lookupMs
             << ",\"depVerifyMs\":" << result.yosysCache.depVerifyMs
             << ",\"hashMs\":" << result.yosysCache.hashMs
             << ",\"lockWaitMs\":" << result.yosysCache.lockWaitMs
             << ",\"readMs\":" << result.yosysCache.readMs
             << ",\"writeMs\":" << result.yosysCache.writeMs;
        out.append(cBuf.str());
    }
    out.append("},\"configuration\":{\"projectRoot\":");
    appendJsonString(out, core::pathToGenericUtf8(result.projectRoot));
    out.append(",\"mandatoryOnly\":");
    out.append(result.mandatoryOnly ? "true" : "false");
    out.append(",\"disabledRules\":[");
    {
        std::vector<std::string> sortedDisabled = result.disabledRules;
        std::sort(sortedDisabled.begin(), sortedDisabled.end());
        sortedDisabled.erase(std::unique(sortedDisabled.begin(), sortedDisabled.end()), sortedDisabled.end());
        for (std::size_t i = 0; i < sortedDisabled.size(); ++i) {
            if (i) out.push_back(',');
            appendJsonString(out, sortedDisabled[i]);
        }
    }
    out.append("],\"powerOnPolicy\":{\"technology\":");
    appendJsonString(out, analysis::fpgaTechnologyName(result.powerOnPolicy.technology));
    out.append(",\"acceptInitialBlocks\":");
    out.append(!result.powerOnPolicy.acceptInitialBlocks ? "null" :
               *result.powerOnPolicy.acceptInitialBlocks ? "true" : "false");
    out.append("},\"severityOverrides\":[");
    for (std::size_t i = 0; i < result.severityOverrides.size(); ++i) {
        if (i) out.push_back(',');
        out.append("{\"ruleId\":");
        appendJsonString(out, reportedRuleId(result.severityOverrides[i].ruleId));
        out.append(",\"severity\":");
        appendJsonString(out, analysis::severityName(result.severityOverrides[i].severity));
        out.push_back('}');
    }
    out.append("],\"verilogHeaderPolicy\":{\"origin\":");
    const bool documentedVhdlCommentPolicy =
        !result.verilogHeaderPolicy.configurationKnown && result.standardId == "GJB9765-2020";
    const auto& reportedHeaderPolicy = documentedVhdlCommentPolicy
        ? analysis::Gjb9765DocumentedCommentPolicy : result.verilogHeaderPolicy;
    appendJsonString(out, documentedVhdlCommentPolicy ? "documented-comment-default" :
        !result.verilogHeaderPolicy.configurationKnown ? "product-template" :
        result.verilogHeaderPolicy.requirements.empty() ? "disabled" : "explicit-project");
    out.append(",\"requirements\":[");
    for (std::size_t i = 0; i < reportedHeaderPolicy.requirements.size(); ++i) {
        if (i) out.push_back(',');
        const auto& keyword = reportedHeaderPolicy.requirements[i];
        out.append("{\"keyword\":");
        appendJsonString(out, keyword.keyword);
        out.append(",\"caseSensitive\":");
        out.append(keyword.caseSensitive ? "true" : "false");
        out.push_back('}');
    }
    out.append("]},\"verilogKeywordPolicy\":{\"origin\":");
    const auto& reportedKeywordPolicy = result.verilogKeywordPolicy.configurationKnown
        ? result.verilogKeywordPolicy : analysis::Gjb10157DocumentedKeywordPolicy;
    appendJsonString(out, result.verilogKeywordPolicy.configurationKnown
        ? "explicit-project" : "documented-standard-default");
    out.append(",\"categories\":[");
    for (std::size_t i = 0; i < reportedKeywordPolicy.enabled.size(); ++i) {
        if (i) out.push_back(',');
        out.append("{\"category\":");
        appendJsonString(out, analysis::VerilogKeywordCategoryNames[i]);
        out.append(",\"enabled\":");
        out.append(reportedKeywordPolicy.enabled[i] ? "true" : "false");
        out.push_back('}');
    }
    out.append("]}},\"standard\":{\"id\":");
    appendJsonString(out, result.standardId);
    out.append(",\"assessments\":[");
    for (std::size_t i = 0; i < result.standardAssessments.size(); ++i) {
        if (i) out.push_back(',');
        const auto& assessment = result.standardAssessments[i];
        out.append("{\"ruleId\":");
        appendJsonString(out, reportedRuleId(assessment.clauseId));
        out.append(",\"state\":");
        appendJsonString(out, analysis::standardRuleStateName(assessment.state));
        if (assessment.incomplete) {
            out.append(",\"incomplete\":true,\"incompleteReason\":");
            appendJsonString(out, assessment.incompleteReasonCode);
            out.append(",\"detail\":");
            appendJsonString(out, assessment.incompleteDetail);
        }
        out.push_back('}');
    }

    std::unordered_map<std::filesystem::path::string_type, std::string> quotedFileCache;
    quotedFileCache.reserve(result.lineStatistics.files.size() * 2 + 16);
    const auto appendCachedFile = [&](const std::filesystem::path& path) {
        const auto& nativeFile = path.native();
        auto fIt = quotedFileCache.find(nativeFile);
        if (fIt == quotedFileCache.end()) {
            std::string encoded;
            const auto genericUtf8 = core::pathToGenericUtf8(path);
            encoded.reserve(genericUtf8.size() + 8);
            appendJsonString(encoded, genericUtf8);
            fIt = quotedFileCache.emplace(nativeFile, std::move(encoded)).first;
        }
        out.append(fIt->second);
    };

    out.append("]},\"design\":{\"units\":[");
    for (std::size_t i = 0; i < result.structure.size(); ++i) {
        if (i) out.push_back(',');
        const auto& unit = result.structure[i];
        out.append("{\"name\":");
        appendJsonString(out, unit.name);
        out.append(",\"kind\":");
        appendJsonString(out, parser::designUnitKindName(unit.kind));
        out.append(",\"file\":");
        appendCachedFile(unit.location.file);
        out.append(",\"line\":");
        appendInt(out, unit.location.line);
        out.append(",\"column\":");
        appendInt(out, unit.location.column);
        out.append(",\"topLevel\":");
        out.append(unit.topLevel ? "true" : "false");
        out.append(",\"ports\":[");
        for (std::size_t j = 0; j < unit.ports.size(); ++j) {
            if (j) out.push_back(',');
            const auto& port = unit.ports[j];
            out.append("{\"name\":");
            appendJsonString(out, port.name);
            out.append(",\"direction\":");
            appendJsonString(out, parser::portDirectionName(port.direction));
            out.append(",\"hasDefault\":");
            out.append(port.hasDefault ? "true" : "false");
            out.append(",\"file\":");
            appendCachedFile(port.location.file);
            out.append(",\"line\":");
            appendInt(out, port.location.line);
            out.append(",\"column\":");
            appendInt(out, port.location.column);
            out.push_back('}');
        }
        out.append("],\"parameters\":[");
        for (std::size_t j = 0; j < unit.parameters.size(); ++j) {
            if (j) out.push_back(',');
            const auto& parameter = unit.parameters[j];
            out.append("{\"name\":");
            appendJsonString(out, parameter.name);
            out.append(",\"hasDefault\":");
            out.append(parameter.hasDefault ? "true" : "false");
            out.append(",\"file\":");
            appendCachedFile(parameter.location.file);
            out.append(",\"line\":");
            appendInt(out, parameter.location.line);
            out.append(",\"column\":");
            appendInt(out, parameter.location.column);
            out.push_back('}');
        }
        out.append("],\"clocks\":[");
        for (std::size_t j = 0; j < unit.clocks.size(); ++j) {
            if (j) out.push_back(',');
            const auto& clock = unit.clocks[j];
            out.append("{\"signal\":");
            appendJsonString(out, clock.signal);
            out.append(",\"edge\":");
            out.append(clock.risingEdge ? "\"rising\"" : "\"falling\"");
            out.append(",\"file\":");
            appendCachedFile(clock.location.file);
            out.append(",\"line\":");
            appendInt(out, clock.location.line);
            out.append(",\"column\":");
            appendInt(out, clock.location.column);
            out.push_back('}');
        }
        out.append("],\"resets\":[");
        for (std::size_t j = 0; j < unit.resets.size(); ++j) {
            if (j) out.push_back(',');
            const auto& reset = unit.resets[j];
            out.append("{\"signal\":");
            appendJsonString(out, reset.signal);
            out.append(",\"activeLevel\":");
            out.append(reset.activeHigh ? "\"high\"" : "\"low\"");
            out.append(",\"asynchronous\":");
            out.append(reset.asynchronous ? "true" : "false");
            out.append(",\"synchronousObserved\":");
            out.append(reset.synchronousObserved ? "true" : "false");
            out.append(",\"asynchronousObserved\":");
            out.append(reset.asynchronousObserved ? "true" : "false");
            out.append(",\"activeHighObserved\":");
            out.append(reset.activeHighObserved ? "true" : "false");
            out.append(",\"activeLowObserved\":");
            out.append(reset.activeLowObserved ? "true" : "false");
            out.append(",\"file\":");
            appendCachedFile(reset.location.file);
            out.append(",\"line\":");
            appendInt(out, reset.location.line);
            out.append(",\"column\":");
            appendInt(out, reset.location.column);
            out.push_back('}');
        }
        out.append("],\"sequentialProcesses\":[");
        for (std::size_t j = 0; j < unit.sequentialProcesses.size(); ++j) {
            if (j) out.push_back(',');
            const auto& process = unit.sequentialProcesses[j];
            out.append("{\"clock\":");
            appendJsonString(out, process.clock);
            out.append(",\"edge\":");
            out.append(process.risingEdge ? "\"rising\"" : "\"falling\"");
            out.append(",\"file\":");
            appendCachedFile(process.location.file);
            out.append(",\"line\":");
            appendInt(out, process.location.line);
            out.append(",\"column\":");
            appendInt(out, process.location.column);
            out.append(",\"reads\":[");
            for (std::size_t k = 0; k < process.reads.size(); ++k) {
                if (k) out.push_back(',');
                appendJsonString(out, process.reads[k]);
            }
            out.append("],\"writes\":[");
            for (std::size_t k = 0; k < process.writes.size(); ++k) {
                if (k) out.push_back(',');
                appendJsonString(out, process.writes[k]);
            }
            out.append("],\"indexedSignals\":[");
            for (std::size_t k = 0; k < process.indexedSignals.size(); ++k) {
                if (k) out.push_back(',');
                appendJsonString(out, process.indexedSignals[k]);
            }
            out.append("],\"resets\":[");
            for (std::size_t k = 0; k < process.resets.size(); ++k) {
                if (k) out.push_back(',');
                const auto& reset = process.resets[k];
                out.append("{\"signal\":");
                appendJsonString(out, reset.signal);
                out.append(",\"activeLevel\":");
                out.append(reset.activeHigh ? "\"high\"" : "\"low\"");
                out.append(",\"asynchronous\":");
                out.append(reset.asynchronous ? "true" : "false");
                out.append(",\"file\":");
                appendCachedFile(reset.location.file);
                out.append(",\"line\":");
                appendInt(out, reset.location.line);
                out.append(",\"column\":");
                appendInt(out, reset.location.column);
                out.push_back('}');
            }
            out.append("],\"clockEvents\":[");
            for (std::size_t k = 0; k < process.clockEvents.size(); ++k) {
                if (k) out.push_back(',');
                const auto& clock = process.clockEvents[k];
                out.append("{\"signal\":");
                appendJsonString(out, clock.signal);
                out.append(",\"edge\":");
                out.append(clock.risingEdge ? "\"rising\"" : "\"falling\"");
                out.append(",\"file\":");
                appendCachedFile(clock.location.file);
                out.append(",\"line\":");
                appendInt(out, clock.location.line);
                out.append(",\"column\":");
                appendInt(out, clock.location.column);
                out.push_back('}');
            }
            out.append("]}");
        }
        out.append("],\"cdcSynchronizers\":[");
        for (std::size_t j = 0; j < unit.cdcSynchronizers.size(); ++j) {
            if (j) out.push_back(',');
            const auto& synchronizer = unit.cdcSynchronizers[j];
            out.append("{\"sourceSignal\":");
            appendJsonString(out, synchronizer.sourceSignal);
            out.append(",\"firstStage\":");
            appendJsonString(out, synchronizer.firstStage);
            out.append(",\"secondStage\":");
            appendJsonString(out, synchronizer.secondStage);
            out.append(",\"destinationClock\":");
            appendJsonString(out, synchronizer.destinationClock);
            out.append(",\"edge\":");
            out.append(synchronizer.risingEdge ? "\"rising\"" : "\"falling\"");
            out.append(",\"file\":");
            appendCachedFile(synchronizer.location.file);
            out.append(",\"line\":");
            appendInt(out, synchronizer.location.line);
            out.append(",\"column\":");
            appendInt(out, synchronizer.location.column);
            out.push_back('}');
        }
        out.append("],\"instances\":[");
        for (std::size_t j = 0; j < unit.instances.size(); ++j) {
            if (j) out.push_back(',');
            const auto& instance = unit.instances[j];
            out.append("{\"name\":");
            appendJsonString(out, instance.name);
            out.append(",\"target\":");
            appendJsonString(out, instance.target);
            out.append(",\"file\":");
            appendCachedFile(instance.location.file);
            out.append(",\"line\":");
            appendInt(out, instance.location.line);
            out.append(",\"column\":");
            appendInt(out, instance.location.column);
            out.append(",\"resolved\":");
            out.append(instance.resolved ? "true" : "false");
            out.append(",\"external\":");
            out.append(instance.external ? "true" : "false");
            out.append(",\"namedParameterOverrides\":[");
            for (std::size_t k = 0; k < instance.namedParameterOverrides.size(); ++k) {
                if (k) out.push_back(',');
                const auto& override = instance.namedParameterOverrides[k];
                out.append("{\"formal\":");
                appendJsonString(out, override.formal);
                out.append(",\"file\":");
                appendCachedFile(override.location.file);
                out.append(",\"line\":");
                appendInt(out, override.location.line);
                out.append(",\"column\":");
                appendInt(out, override.location.column);
                out.push_back('}');
            }
            out.append("],\"parameterOverrideCount\":");
            appendInt(out, instance.parameterOverrideCount);
            out.append(",\"parameterOverrideStyle\":");
            out.append(
                instance.hasNamedParameterOverrides && instance.hasPositionalParameterOverrides ?
                    "\"mixed\"" : instance.hasNamedParameterOverrides ? "\"named\"" :
                    instance.hasPositionalParameterOverrides ? "\"positional\"" : "\"none\"");
            out.append(",\"namedConnections\":[");
            for (std::size_t k = 0; k < instance.namedConnections.size(); ++k) {
                if (k) out.push_back(',');
                const auto& connection = instance.namedConnections[k];
                out.append("{\"formal\":");
                appendJsonString(out, connection.formal);
                out.append(",\"actualConnected\":");
                out.append(connection.actualConnected ? "true" : "false");
                out.append(",\"file\":");
                appendCachedFile(connection.location.file);
                out.append(",\"line\":");
                appendInt(out, connection.location.line);
                out.append(",\"column\":");
                appendInt(out, connection.location.column);
                out.push_back('}');
            }
            out.append("],\"positionalConnections\":[");
            for (std::size_t k = 0; k < instance.positionalConnections.size(); ++k) {
                if (k) out.push_back(',');
                const auto& connection = instance.positionalConnections[k];
                out.append("{\"actualConnected\":");
                out.append(connection.actualConnected ? "true" : "false");
                out.append(",\"file\":");
                appendCachedFile(connection.location.file);
                out.append(",\"line\":");
                appendInt(out, connection.location.line);
                out.append(",\"column\":");
                appendInt(out, connection.location.column);
                out.push_back('}');
            }
            out.append("],\"portConnectionCount\":");
            appendInt(out, instance.portConnectionCount);
            out.append(",\"hasPortConnectionList\":");
            out.append(instance.hasPortConnectionList ? "true" : "false");
            out.append(",\"connectionStyle\":");
            out.append(
                instance.hasNamedConnections && instance.hasPositionalConnections ? "\"mixed\"" :
                instance.hasNamedConnections ? "\"named\"" :
                instance.hasPositionalConnections ? "\"positional\"" : "\"none\"");
            out.append(",\"hasWildcardConnection\":");
            out.append(instance.hasWildcardConnection ? "true" : "false");
            out.append(",\"invalidPortAssociationOrder\":");
            out.append(instance.invalidPortAssociationOrder ? "true" : "false");
            out.append(",\"invalidParameterAssociationOrder\":");
            out.append(instance.invalidParameterAssociationOrder ? "true" : "false");
            out.push_back('}');
        }
        out.append("]}");
    }
    out.append("]},\"violations\":[");
    {
        std::unordered_map<std::string, std::string> quotedRuleIdCache;
        quotedRuleIdCache.reserve(64);
        for (std::size_t i = 0; i < result.violations.size(); ++i) {
            if (i) out.push_back(',');
            const auto& violation = result.violations[i];
            auto rIt = quotedRuleIdCache.find(violation.ruleId);
            if (rIt == quotedRuleIdCache.end()) {
                std::string encoded;
                const auto disp = reportedRuleId(violation.ruleId);
                encoded.reserve(disp.size() + 4);
                appendJsonString(encoded, disp);
                rIt = quotedRuleIdCache.emplace(violation.ruleId, std::move(encoded)).first;
            }
            out.append("{\"ruleId\":");
            out.append(rIt->second);
            out.append(",\"severity\":");
            appendJsonString(out, analysis::severityName(violation.severity));
            out.append(",\"message\":");
            appendJsonString(out, violation.message);
            out.append(",\"description\":");
            appendJsonString(out, violation.description);
            out.append(",\"recommendation\":");
            appendJsonString(out, violation.recommendation);
            out.append(",\"file\":");
            appendCachedFile(violation.file);
            out.append(",\"line\":");
            appendInt(out, violation.line);
            out.append(",\"column\":");
            appendInt(out, violation.column);
            if (violation.module) {
                out.append(",\"designUnit\":");
                appendJsonString(out, *violation.module);
            }
            if (violation.signal) {
                out.append(",\"signal\":");
                appendJsonString(out, *violation.signal);
            }
            out.push_back('}');
        }
    }
    out.append("],\"waivedViolations\":[");
    for (std::size_t i = 0; i < result.waivedViolations.size(); ++i) {
        if (i) out.push_back(',');
        const auto& w = result.waivedViolations[i];
        out.append("{\"ruleId\":");
        appendJsonString(out, reportedRuleId(w.violation.ruleId));
        out.append(",\"file\":");
        appendCachedFile(w.violation.file);
        out.append(",\"line\":");
        appendInt(out, w.violation.line);
        out.append(",\"column\":");
        appendInt(out, w.violation.column);
        out.append(",\"message\":");
        appendJsonString(out, w.violation.message);
        out.append(",\"reason\":");
        appendJsonString(out, w.waiver.reason);
        out.append(",\"author\":");
        appendJsonString(out, w.waiver.author);
        out.append(",\"approver\":");
        appendJsonString(out, w.waiver.approver);
        out.append(",\"date\":");
        appendJsonString(out, w.waiver.createdAt);
        out.push_back('}');
    }
    out.append("],\"cdcCrossings\":[");
    for (std::size_t i = 0; i < result.cdcCrossings.size(); ++i) {
        if (i) out.push_back(',');
        const auto& c = result.cdcCrossings[i];
        out.append("{\"module\":");
        appendJsonString(out, c.moduleName);
        out.append(",\"sourceClock\":");
        appendJsonString(out, c.sourceClock);
        out.append(",\"destinationClock\":");
        appendJsonString(out, c.destinationClock);
        out.append(",\"signal\":");
        appendJsonString(out, c.signalName);
        out.append(",\"status\":");
        appendJsonString(out, c.status);
        out.append(",\"file\":");
        appendCachedFile(c.location.file);
        out.append(",\"line\":");
        appendInt(out, c.location.line);
        out.push_back('}');
    }
    out.append("],\"fsmDiagrams\":[");
    for (std::size_t i = 0; i < result.fsmDiagrams.size(); ++i) {
        if (i) out.push_back(',');
        const auto& f = result.fsmDiagrams[i];
        out.append("{\"module\":");
        appendJsonString(out, f.moduleName);
        out.append(",\"stateSignal\":");
        appendJsonString(out, f.stateSignal);
        out.append(",\"hasSafeAttribute\":");
        out.append(f.hasSafeAttribute ? "true" : "false");
        out.append(",\"states\":[");
        for (std::size_t j = 0; j < f.states.size(); ++j) {
            if (j) out.push_back(',');
            appendJsonString(out, f.states[j]);
        }
        out.append("],\"unreachableStates\":[");
        for (std::size_t j = 0; j < f.unreachableStates.size(); ++j) {
            if (j) out.push_back(',');
            appendJsonString(out, f.unreachableStates[j]);
        }
        out.append("],\"deadlockStates\":[");
        for (std::size_t j = 0; j < f.deadlockStates.size(); ++j) {
            if (j) out.push_back(',');
            appendJsonString(out, f.deadlockStates[j]);
        }
        out.append("],\"transitions\":[");
        for (std::size_t j = 0; j < f.transitions.size(); ++j) {
            if (j) out.push_back(',');
            out.append("{\"from\":");
            appendJsonString(out, f.transitions[j].fromState);
            out.append(",\"to\":");
            appendJsonString(out, f.transitions[j].toState);
            out.append(",\"hammingDistance\":");
            appendInt(out, f.transitions[j].hammingDistance);
            if (!f.transitions[j].condition.empty()) {
                out.append(",\"condition\":");
                appendJsonString(out, f.transitions[j].condition);
            }
            out.push_back('}');
        }
        out.append("]}");
    }
    const auto qg = analysis::computeQualityGateSummary(result);
    out.append("],\"moduleMetrics\":[");
    for (std::size_t i = 0; i < result.moduleMetrics.size(); ++i) {
        if (i) out.push_back(',');
        const auto& m = result.moduleMetrics[i];
        out.append("{\"module\":");
        appendJsonString(out, m.moduleName);
        out.append(",\"registers\":");
        appendInt(out, m.registerCount);
        out.append(",\"combAssignments\":");
        appendInt(out, m.combAssignCount);
        out.append(",\"clocks\":");
        appendInt(out, m.clockCount);
        out.append(",\"resets\":");
        appendInt(out, m.resetCount);
        out.append(",\"instances\":");
        appendInt(out, m.instanceCount);
        out.append(",\"fsms\":");
        appendInt(out, m.fsmCount);
        out.append(",\"cdcRisks\":");
        appendInt(out, m.cdcRiskCount);
        out.append(",\"maxBranchDepth\":");
        appendInt(out, m.maxBranchDepth);
        out.push_back('}');
    }
    out.append("],\"cacheStats\":{\"hits\":");
    appendInt(out, result.cacheHits);
    out.append(",\"misses\":");
    appendInt(out, result.cacheMisses);
    out.append("},\"analysisCompleteness\":{\"status\":");
    appendJsonString(out, analysis::completenessStatusName(result.completeness.status));
    out.append(",\"complete\":");
    out.append(result.completeness.complete ? "true" : "false");
    out.append(",\"scope\":");
    appendJsonString(out, result.completeness.scope);
    out.append(",\"eligibleForProjectGate\":");
    out.append(result.completeness.eligibleForProjectGate ? "true" : "false");
    out.append(",\"requestedStages\":[");
    for (std::size_t i = 0; i < result.completeness.requestedStages.size(); ++i) {
        if (i) out.push_back(',');
        appendJsonString(out, result.completeness.requestedStages[i]);
    }
    out.append("],\"incompleteStages\":[");
    {
        bool firstInc = true;
        for (const auto& st : result.completeness.stages) {
            if (st.state == analysis::StageCompletenessState::Partial ||
                st.state == analysis::StageCompletenessState::Failed ||
                st.state == analysis::StageCompletenessState::Cancelled) {
                if (!firstInc) out.push_back(',');
                firstInc = false;
                appendJsonString(out, st.stage);
            }
        }
    }
    out.append("],\"stages\":[");
    for (std::size_t i = 0; i < result.completeness.stages.size(); ++i) {
        if (i) out.push_back(',');
        const auto& st = result.completeness.stages[i];
        out.append("{\"stage\":");
        appendJsonString(out, st.stage);
        out.append(",\"state\":");
        appendJsonString(out, analysis::stageCompletenessStateName(st.state));
        out.append(",\"evidenceSource\":");
        appendJsonString(out, st.evidenceSource);
        out.push_back('}');
    }
    out.append("],\"reasons\":[");
    for (std::size_t i = 0; i < result.completeness.reasons.size(); ++i) {
        if (i) out.push_back(',');
        const auto& r = result.completeness.reasons[i];
        out.append("{\"code\":");
        appendJsonString(out, r.code);
        out.append(",\"stage\":");
        appendJsonString(out, r.stage);
        out.append(",\"affectedScope\":");
        appendJsonString(out, r.affectedScope);
        out.append(",\"detail\":");
        appendJsonString(out, r.detail);
        out.push_back('}');
    }
    out.append("]},\"qualityGate\":{\"grade\":\"");
    out.push_back(qg.grade);
    {
        std::ostringstream qnum;
        qnum << std::fixed << std::setprecision(2)
             << "\",\"provisional\":" << (qg.provisional ? "true" : "false")
             << ",\"eligibleForGate\":" << (qg.eligibleForGate ? "true" : "false")
             << ",\"mandatoryPassRate\":" << qg.mandatoryPassRate
             << ",\"densityPerKloc\":" << qg.densityPerKloc
             << ",\"mandatoryViolations\":" << qg.mandatoryViolations
             << ",\"advisoryViolations\":" << qg.advisoryViolations << '}';
        out.append(qnum.str());
    }
    if (result.comparison) {
        const auto& cmp = *result.comparison;
        out.append(",\"comparison\":{\"baselineReport\":");
        appendJsonString(out, core::pathToGenericUtf8(cmp.baselineReportPath));
        out.append(",\"previousCompletenessStatus\":");
        appendJsonString(out, cmp.previousCompletenessStatus);
        if (!cmp.previousScope.empty()) {
            out.append(",\"previousScope\":");
            appendJsonString(out, cmp.previousScope);
        }
        out.append(",\"previousScopeNotComparable\":");
        out.append(cmp.previousScopeNotComparable ? "true" : "false");
        out.append(",\"previousNotGateEligible\":");
        out.append(cmp.previousNotGateEligible ? "true" : "false");
        out.append(",\"previousRuleScopeIncompatible\":");
        out.append(cmp.previousRuleScopeIncompatible ? "true" : "false");
        out.append(",\"identityAmbiguous\":");
        out.append(cmp.identityAmbiguous ? "true" : "false");
        out.append(",\"addedCount\":");
        appendInt(out, cmp.added.size());
        out.append(",\"fixedCount\":");
        appendInt(out, cmp.fixed.size());
        out.append(",\"unchangedCount\":");
        appendInt(out, cmp.unchangedCount);
        out.append(",\"added\":[");
        for (std::size_t i = 0; i < cmp.added.size(); ++i) {
            if (i) out.push_back(',');
            const auto& v = cmp.added[i];
            out.append("{\"ruleId\":");
            appendJsonString(out, reportedRuleId(v.ruleId));
            out.append(",\"file\":");
            appendCachedFile(v.file);
            out.append(",\"line\":");
            appendInt(out, v.line);
            out.append(",\"message\":");
            appendJsonString(out, v.message);
            out.push_back('}');
        }
        out.append("],\"fixed\":[");
        for (std::size_t i = 0; i < cmp.fixed.size(); ++i) {
            if (i) out.push_back(',');
            const auto& fv = cmp.fixed[i];
            out.append("{\"ruleId\":");
            appendJsonString(out, fv.ruleId);
            out.append(",\"file\":");
            appendJsonString(out, fv.file);
            out.append(",\"line\":");
            appendInt(out, fv.line);
            out.append(",\"message\":");
            appendJsonString(out, fv.message);
            out.push_back('}');
        }
        out.append("]}");
    }
    out.append(",\"errors\":[");
    for (std::size_t i = 0; i < result.errors.size(); ++i) {
        if (i) out.push_back(',');
        appendJsonString(out, result.errors[i]);
    }
    out.append("]}\n");
    return out;
}

void writeJson(const analysis::AnalysisResult& result, std::ostream& output) {
    const std::string payload = renderJson(result);
    output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
}

void writeSarif(const analysis::AnalysisResult& result, std::ostream& output) {
    const auto info = application_info();
    const auto rules = ruleMetadata(result);
    const auto violationSummary = summarizeViolations(result);
    std::size_t cdcSynchronizerCount = 0;
    for (const auto& unit : result.structure) {
        cdcSynchronizerCount += unit.cdcSynchronizers.size();
    }
    output << "{\"$schema\":\"https://docs.oasis-open.org/sarif/sarif/v2.1.0/errata01/os/"
              "schemas/sarif-schema-2.1.0.json\",\"version\":\"2.1.0\",\"runs\":[{"
              "\"tool\":{\"driver\":{\"name\":";
    jsonString(output, info.name);
    output << ",\"version\":"; jsonString(output, info.version);
    output << ",\"rules\":[";
    std::size_t ruleIndex = 0;
    for (const auto& [id, metadata] : rules) {
        if (ruleIndex++) output << ',';
        output << "{\"id\":"; jsonString(output, id);
        output << ",\"shortDescription\":{\"text\":"; jsonString(output, metadata.message);
        output << "},\"fullDescription\":{\"text\":"; jsonString(output, metadata.description);
        output << "},\"help\":{\"text\":"; jsonString(output, metadata.recommendation);
        output << "},\"defaultConfiguration\":{\"level\":";
        jsonString(output, sarifLevel(metadata.severity));
        output << "}}";
    }
    output << "]}},\"results\":[";
    for (std::size_t i = 0; i < result.violations.size(); ++i) {
        if (i) output << ',';
        const auto& violation = result.violations[i];
        output << "{\"ruleId\":"; jsonString(output, reportedRuleId(violation.ruleId));
        output << ",\"level\":"; jsonString(output, sarifLevel(violation.severity));
        output << ",\"message\":{\"text\":"; jsonString(output, violation.message);
        output << "},\"locations\":[{\"physicalLocation\":{\"artifactLocation\":{\"uri\":";
        jsonString(output, uriReference(violation.file));
        output << '}';
        // A native line of zero means unknown, not SARIF's first source line.
        // Retain the file location without inventing a region.
        if (violation.line > 0) {
            output << ",\"region\":{\"startLine\":" << violation.line;
            if (violation.column > 0) output << ",\"startColumn\":" << violation.column;
            output << '}';
        }
        output << "}}]";
        if (violation.module || violation.signal) {
            output << ",\"properties\":{";
            bool property = false;
            if (violation.module) {
                if (property) output << ',';
                output << "\"designUnit\":";
                jsonString(output, *violation.module);
                property = true;
            }
            if (violation.signal) {
                if (property) output << ',';
                output << "\"signal\":";
                jsonString(output, *violation.signal);
            }
            output << '}';
        }
        output << '}';
    }
    output << "],\"invocations\":[{\"executionSuccessful\":"
           << (result.errors.empty() && result.completeness.complete ? "true" : "false")
           << ",\"toolExecutionNotifications\":[";
    for (std::size_t i = 0; i < result.completeness.reasons.size(); ++i) {
        if (i) output << ',';
        const auto& r = result.completeness.reasons[i];
        output << "{\"descriptor\":{\"id\":"; jsonString(output, r.code);
        output << "},\"level\":";
        jsonString(output, result.completeness.status == analysis::CompletenessStatus::Failed ? "error" : "warning");
        output << ",\"message\":{\"text\":";
        jsonString(output, "[" + r.stage + "] " + r.affectedScope + ": " + r.detail);
        output << "}}";
    }
    output << "],\"properties\":{\"analysisCompleteness\":{\"status\":";
    jsonString(output, analysis::completenessStatusName(result.completeness.status));
    output << ",\"complete\":" << (result.completeness.complete ? "true" : "false")
           << ",\"scope\":";
    jsonString(output, result.completeness.scope);
    output << ",\"eligibleForProjectGate\":"
           << (result.completeness.eligibleForProjectGate ? "true" : "false")
           << "}}}],\"properties\":{"
           << "\"filesAnalyzed\":" << result.filesAnalyzed
           << ",\"lineStatistics\":{\"total\":" << result.lineStatistics.total.total
           << ",\"code\":" << result.lineStatistics.total.code
           << ",\"comment\":" << result.lineStatistics.total.comment
           << ",\"blank\":" << result.lineStatistics.total.blank << '}'
           << ",\"designUnits\":" << result.designUnits
           << ",\"cdcSynchronizers\":" << cdcSynchronizerCount
           << ",\"suppressedViolations\":" << result.suppressedViolations
           << ",\"baselinedViolations\":" << result.baselinedViolations
           << ",\"severityCounts\":{\"critical\":" << violationSummary.critical
           << ",\"error\":" << violationSummary.error
           << ",\"warning\":" << violationSummary.warning
           << ",\"info\":" << violationSummary.info;
    if(violationSummary.suggestion)output<<",\"suggestion\":"<<violationSummary.suggestion;
    output << "},\"ruleCounts\":[";
    std::size_t sarifRuleCountIndex = 0;
    for (const auto& [rule, count] : violationSummary.rules) {
        if (sarifRuleCountIndex++) output << ',';
        output << "{\"ruleId\":"; jsonString(output, rule);
        output << ",\"count\":" << count << '}';
    }
    output << "],\"severityOverrides\":[";
    for (std::size_t i = 0; i < result.severityOverrides.size(); ++i) {
        if (i) output << ',';
        output << "{\"ruleId\":";
        jsonString(output, reportedRuleId(result.severityOverrides[i].ruleId));
        output << ",\"severity\":";
        jsonString(output, analysis::severityName(result.severityOverrides[i].severity));
        output << '}';
    }
    output << "],\"analysisCompleteness\":{\"status\":";
    jsonString(output, analysis::completenessStatusName(result.completeness.status));
    output << ",\"complete\":" << (result.completeness.complete ? "true" : "false")
           << ",\"scope\":";
    jsonString(output, result.completeness.scope);
    output << ",\"eligibleForProjectGate\":"
           << (result.completeness.eligibleForProjectGate ? "true" : "false")
           << "}}}]}\n";
}

void writeHtml(const analysis::AnalysisResult& result, std::ostream& output) {
    const auto violationSummary = summarizeViolations(result);
    std::size_t instanceCount = 0;
    std::size_t topLevelCount = 0;
    std::size_t clockCount = 0;
    std::size_t resetCount = 0;
    std::size_t sequentialProcessCount = 0;
    std::size_t cdcSynchronizerCount = 0;
    for (const auto& unit : result.structure) {
        instanceCount += unit.instances.size();
        clockCount += unit.clocks.size();
        resetCount += unit.resets.size();
        sequentialProcessCount += unit.sequentialProcesses.size();
        cdcSynchronizerCount += unit.cdcSynchronizers.size();
        if (unit.topLevel) ++topLevelCount;
    }
    output << R"(<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>FPGA HDL 静态分析报告</title><style>
:root{color-scheme:light dark;--bg:#f5f7fb;--panel:#fff;--text:#172033;--muted:#667085;--line:#d9dfeb;--error:#b42318;--warning:#b54708;--info:#175cd3}
@media(prefers-color-scheme:dark){:root{--bg:#101521;--panel:#171e2d;--text:#ecf0f8;--muted:#a5afc2;--line:#303a4d;--error:#ff8a80;--warning:#ffc46b;--info:#84adff}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font:14px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif}.page{max-width:1440px;margin:auto;padding:32px}h1{margin:0 0 4px;font-size:28px}h2{margin:32px 0 12px;font-size:19px}.sub{color:var(--muted)}.cards{display:grid;grid-template-columns:repeat(6,minmax(120px,1fr));gap:12px;margin:24px 0}.card,.panel{background:var(--panel);border:1px solid var(--line);border-radius:10px}.card{padding:15px}.card b{display:block;font-size:24px}.card span{color:var(--muted)}.panel{overflow:auto}.toolbar{display:flex;flex-wrap:wrap;gap:8px;align-items:center;padding:12px;border-bottom:1px solid var(--line)}.toolbar input{flex:1;min-width:220px;padding:7px 10px;border:1px solid var(--line);border-radius:7px;background:var(--bg);color:var(--text);font:inherit}.toolbar button{padding:6px 12px;border:1px solid var(--line);border-radius:7px;background:var(--panel);color:var(--text);cursor:pointer;font:inherit}.toolbar button.active{border-color:var(--info);color:var(--info);font-weight:600}.detail{color:var(--muted);font-size:12px;margin-top:3px}table{width:100%;border-collapse:collapse}th,td{padding:10px 12px;text-align:left;vertical-align:top;border-bottom:1px solid var(--line)}th{white-space:nowrap;color:var(--muted);font-size:12px;text-transform:uppercase}.sev{font-weight:700}.critical,.error{color:var(--error)}.warning{color:var(--warning)}.info,.suggestion{color:var(--info)}code{font-family:ui-monospace,SFMono-Regular,Consolas,monospace}.empty{padding:22px;color:var(--muted)}@media(max-width:800px){.page{padding:18px}.cards{grid-template-columns:repeat(2,1fr)}}
</style></head><body><main class="page"><h1>FPGA HDL 静态分析报告</h1><div class="sub">静态分析、编码规则检查与设计层次报告</div>)";
    // M3-B05: Prominent first-screen completeness status banner & reasons
    {
        const auto& ac = result.completeness;
        const auto qgBanner = analysis::computeQualityGateSummary(result);
        const char* bg = "#ecfdf3";
        const char* border = "#15803d";
        const char* textCol = "#14532d";
        const char* titleZh = "分析完整（可参与质量门禁）";
        if (ac.status == analysis::CompletenessStatus::Complete && !qgBanner.eligibleForGate) {
            bg = "#eff8ff"; border = "#175cd3"; textCol = "#1849a9";
            titleZh = "范围执行完成（非全工程范围，不授予工程质量评级资格）";
        } else if (ac.status == analysis::CompletenessStatus::Partial) {
            bg = "#fffaeb"; border = "#b54708"; textCol = "#7a2e0e";
            titleZh = "分析部分完成（暂定结果，不可作为放行门禁依据）";
        } else if (ac.status == analysis::CompletenessStatus::Failed) {
            bg = "#fef3f2"; border = "#b42318"; textCol = "#7a271a";
            titleZh = "分析失败（结果不可信，禁止作为放行依据）";
        } else if (ac.status == analysis::CompletenessStatus::Cancelled) {
            bg = "#f2f4f7"; border = "#667085"; textCol = "#344054";
            titleZh = "分析已取消（剩余产物非完整结果）";
        }
        output << "<div style=\"margin:16px 0;padding:12px 16px;border-radius:10px;border:1px solid "
               << border << ";background:" << bg << ";color:" << textCol << "\">"
               << "<div style=\"font-weight:700\">完整性状态：";
        htmlText(output, titleZh);
        output << "（status=" << analysis::completenessStatusName(ac.status)
               << " · scope=";
        htmlText(output, ac.scope);
        output << " · eligibleForGate=" << (qgBanner.eligibleForGate ? "true" : "false") << "）</div>";
        if (!ac.reasons.empty()) {
            output << "<ul style=\"margin:6px 0 0 18px;padding:0\">";
            for (const auto& r : ac.reasons) {
                output << "<li><code>";
                htmlText(output, r.stage + "/" + r.code);
                output << "</code>（";
                htmlText(output, r.affectedScope);
                output << "）：";
                htmlText(output, r.detail);
                output << "</li>";
            }
            output << "</ul>";
        }
        output << "</div>";
    }
    output << "<div class=\"cards\">";
    const auto card = [&](std::string_view label, std::size_t value) {
        output << "<div class=\"card\"><b>" << value << "</b><span>";
        htmlText(output, label);
        output << "</span></div>";
    };
    card("文件", result.filesAnalyzed);
    card("总行数", result.lineStatistics.total.total);
    card("代码行", result.lineStatistics.total.code);
    card("注释行", result.lineStatistics.total.comment);
    card("空白行", result.lineStatistics.total.blank);
    card("设计单元", result.designUnits);
    card("顶层单元", topLevelCount);
    card("实例", instanceCount);
    card("时钟", clockCount);
    card("复位", resetCount);
    card("时序过程", sequentialProcessCount);
    card("CDC 同步器", cdcSynchronizerCount);
    card("问题", result.violations.size());
    card("严重", violationSummary.critical);
    card("错误", violationSummary.error);
    card("警告", violationSummary.warning);
    card("建议", violationSummary.suggestion);
    card("提示", violationSummary.info);
    card("已抑制", result.suppressedViolations);
    if (!result.waivedViolations.empty()) card("结构化豁免", result.waivedViolations.size());
    card("基线内", result.baselinedViolations);
    output << "</div>";
    // Quality Gate SVG Dashboard + Top Rule Distribution Bar Chart (100% offline pure SVG)
    {
        const auto qg = analysis::computeQualityGateSummary(result);
        const char* gradeColor = (qg.provisional || !qg.eligibleForGate) ? "#b54708"
                               : (qg.grade == 'A') ? "#15803d" : (qg.grade == 'B') ? "#175cd3"
                               : (qg.grade == 'C') ? "#b54708" : "#b42318";
        constexpr double kCircumference = 2.0 * 3.14159265358979323846 * 40.0;
        const double dash = kCircumference * std::clamp(qg.mandatoryPassRate, 0.0, 100.0) / 100.0;
        std::ostringstream dashBuf;
        dashBuf << std::fixed << std::setprecision(1) << dash << ' ' << kCircumference;
        std::ostringstream rateBuf, densBuf;
        rateBuf << std::fixed << std::setprecision(1) << qg.mandatoryPassRate << "%";
        densBuf << std::fixed << std::setprecision(1) << qg.densityPerKloc << " / KLOC";

        output << "<h2>质量门禁与分布概览</h2><div style=\"display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:14px\">";
        output << "<div class=\"panel\" style=\"padding:16px;display:flex;align-items:center;gap:18px\">"
               << "<svg width=\"104\" height=\"104\" viewBox=\"0 0 104 104\" aria-label=\"强制条款通过率\">"
               << "<circle cx=\"52\" cy=\"52\" r=\"40\" fill=\"none\" stroke=\"var(--line)\" stroke-width=\"10\"/>"
               << "<circle cx=\"52\" cy=\"52\" r=\"40\" fill=\"none\" stroke=\"" << gradeColor
               << "\" stroke-width=\"10\" stroke-linecap=\"round\" stroke-dasharray=\"" << dashBuf.str()
               << "\" transform=\"rotate(-90 52 52)\"/>"
               << "<text x=\"52\" y=\"50\" text-anchor=\"middle\" font-size=\"22\" font-weight=\"700\" fill=\""
               << gradeColor << "\">" << qg.grade << "</text>"
               << "<text x=\"52\" y=\"67\" text-anchor=\"middle\" font-size=\"11\" fill=\"var(--muted)\">"
               << rateBuf.str() << "</text></svg>"
               << "<div><div style=\"font-size:16px;font-weight:700\">综合质量评级：" << qg.grade << " 级"
               << (qg.provisional ? "（暂定 · 非完整）" : (!qg.eligibleForGate ? "（非全工程门禁范围）" : ""))
               << "</div>"
               << "<div class=\"sub\" style=\"margin-top:4px\">强制条款通过率：" << rateBuf.str() << "</div>"
               << "<div class=\"sub\">门禁资格：" << (qg.eligibleForGate ? "具备" : "不具备")
               << " · 暂定标记：" << (qg.provisional ? "是" : "否") << "</div>"
               << "<div class=\"sub\">强制项违规：" << qg.mandatoryViolations
               << " · 建议项违规：" << qg.advisoryViolations << "</div>"
               << "<div class=\"sub\">代码缺陷密度：" << densBuf.str() << "</div></div></div>";

        if (!violationSummary.rules.empty()) {
            std::vector<std::pair<std::string, std::size_t>> topRules(
                violationSummary.rules.begin(), violationSummary.rules.end());
            std::ranges::sort(topRules, [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
            });
            if (topRules.size() > 6) topRules.resize(6);
            const std::size_t maxCnt = std::max<std::size_t>(1, topRules.front().second);
            const std::size_t svgH = 20 + topRules.size() * 24;
            output << "<div class=\"panel\" style=\"padding:14px\"><div style=\"font-weight:600;margin-bottom:6px\">高频规则分布 (Top "
                   << topRules.size() << ")</div>"
                   << "<svg width=\"100%\" height=\"" << svgH << "\" viewBox=\"0 0 420 " << svgH << "\">";
            for (std::size_t i = 0; i < topRules.size(); ++i) {
                const std::size_t y = 8 + i * 24;
                const double w = 240.0 * static_cast<double>(topRules[i].second) / static_cast<double>(maxCnt);
                const bool isR = topRules[i].first.starts_with("R-");
                output << "<text x=\"4\" y=\"" << (y + 13) << "\" font-size=\"12\" fill=\"var(--text)\" font-family=\"ui-monospace,monospace\">";
                htmlText(output, topRules[i].first);
                output << "</text><rect x=\"110\" y=\"" << (y + 2) << "\" width=\""
                       << std::max(4, static_cast<int>(w)) << "\" height=\"14\" rx=\"4\" fill=\""
                       << (isR ? "#b42318" : "#175cd3") << "\" opacity=\"0.85\"/>"
                       << "<text x=\"" << (118 + static_cast<int>(w)) << "\" y=\"" << (y + 13)
                       << "\" font-size=\"12\" fill=\"var(--muted)\">" << topRules[i].second << "</text>";
            }
            output << "</svg></div>";
        }
        output << "</div>";
    }
    if (result.comparison) {
        const auto& cmp = *result.comparison;
        output << "<h2>历史报告回归对比</h2><div class=\"panel\" style=\"padding:14px\">"
               << "<div class=\"sub\" style=\"margin-bottom:8px\">对比基线：<code>";
        htmlText(output, core::pathToGenericUtf8(cmp.baselineReportPath.filename()));
        output << "</code> &nbsp;|&nbsp; <b style=\"color:var(--error)\">新增回归 +" << cmp.added.size()
               << "</b> &nbsp;|&nbsp; <b style=\"color:#15803d\">已修复 -" << cmp.fixed.size()
               << "</b> &nbsp;|&nbsp; 存量未变 " << cmp.unchangedCount << "</div>";
        if (!cmp.added.empty()) {
            output << "<table><thead><tr><th>新增规则</th><th>位置</th><th>问题描述</th></tr></thead><tbody>";
            for (const auto& v : cmp.added) {
                output << "<tr><td><code class=\"error\">"; htmlText(output, reportedRuleId(v.ruleId));
                output << "</code></td><td><code>"; htmlText(output, core::pathToGenericUtf8(v.file.filename()));
                output << ':' << v.line << "</code></td><td>"; htmlText(output, v.message);
                output << "</td></tr>";
            }
            output << "</tbody></table>";
        } else {
            output << "<div class=\"empty\">相对历史基线无新增回归问题。</div>";
        }
        output << "</div>";
    }
    {
        const auto sw = analysis::computeSoftwareMetrics(result);
        std::ostringstream rateBuf;
        rateBuf << std::fixed << std::setprecision(1) << sw.commentRate << '%';
        output << "<h2>软件度量信息</h2><div class=\"panel\"><table><thead><tr>"
                  "<th>序号</th><th>度量数据</th><th>度量值</th><th>采集说明 / 明细</th>"
                  "</tr></thead><tbody>";
        const auto smRow = [&](int idx, std::string_view name, std::string_view val, std::string_view desc) {
            output << "<tr><td>" << idx << "</td><td>"; htmlText(output, name);
            output << "</td><td><b>"; htmlText(output, val);
            output << "</b></td><td>"; htmlText(output, desc);
            output << "</td></tr>";
        };
        smRow(1, "代码总行数", std::to_string(sw.totalLines),
              "代码总行数 = 有效行数 + 单独注释行 + 空行");
        smRow(2, "代码有效行数", std::to_string(sw.effectiveLines), "—");
        smRow(3, "注释率", rateBuf.str(), "单独注释行 / 代码总行数");
        smRow(4, "总模块数", std::to_string(sw.totalModules),
              "统计硬件描述语言代码模块/实体数");
        {
            std::string largeDesc = "统计规模超过 1000 行的硬件描述语言模块数";
            if (!sw.largeModules.empty()) {
                largeDesc += "：";
                for (std::size_t i = 0; i < sw.largeModules.size(); ++i) {
                    if (i) largeDesc += "、";
                    largeDesc += sw.largeModules[i].name + " (" + std::to_string(sw.largeModules[i].lineCount) + " 行)";
                }
            }
            smRow(5, "规模大于 1000 行的模块数", std::to_string(sw.modulesOver1000Lines), largeDesc);
        }
        {
            const std::string maxVal = sw.maxNonTopModuleLines > 0
                ? (std::to_string(sw.maxNonTopModuleLines) + " 行 (" + sw.maxNonTopModuleName + ")")
                : std::string("0");
            smRow(6, "最大模块的代码行数", maxVal,
                  "统计除顶层文件外的硬件描述语言最大模块行数");
        }
        {
            std::string clkDesc;
            for (std::size_t i = 0; i < sw.clockDomains.size(); ++i) {
                if (i) clkDesc += ", ";
                clkDesc += sw.clockDomains[i];
            }
            if (clkDesc.empty()) clkDesc = "未识别到显式时钟域";
            smRow(7, "时钟域", std::to_string(sw.clockDomains.size()) + " 个", clkDesc);
        }
        {
            output << "<tr><td>8</td><td>IP 核</td><td><b>" << sw.ipCores.size() << " 个</b></td><td>";
            if (sw.ipCores.empty()) {
                output << "未检出外部/封装 IP 核";
            } else {
                for (std::size_t i = 0; i < sw.ipCores.size(); ++i) {
                    if (i) output << "<br>";
                    output << (i + 1) << ". ";
                    htmlText(output, sw.ipCores[i].name);
                    output << " [";
                    htmlText(output, sw.ipCores[i].type);
                    output << " · ";
                    htmlText(output, sw.ipCores[i].version);
                    output << "]";
                }
            }
            output << "</td></tr>";
        }
        output << "</tbody></table></div>";
        if (!sw.ipCores.empty()) {
            output << "<h2>IP 核明细</h2><div class=\"panel\"><table><thead><tr>"
                      "<th>IP 核名称</th><th>类型（商用/自研）</th><th>版本</th><th>来源</th><th>例化次数</th>"
                      "</tr></thead><tbody>";
            for (const auto& ip : sw.ipCores) {
                output << "<tr><td><code>"; htmlText(output, ip.name);
                output << "</code></td><td>"; htmlText(output, ip.type);
                output << "</td><td>"; htmlText(output, ip.version);
                output << "</td><td>"; htmlText(output, ip.source);
                output << "</td><td>" << ip.instanceCount << "</td></tr>";
            }
            output << "</tbody></table></div>";
        }
    }
    output << "<h2>代码行数统计</h2><p class=\"sub\">统计原始源码，包含条件编译分支。"
              "混合代码/注释行计为代码行；总行数 = 代码行 + 注释行 + 空白行。</p>"
              "<div class=\"panel\"><table><thead><tr><th>语言</th><th>文件数</th>"
              "<th>总行数</th><th>代码行</th><th>注释行</th><th>空白行</th></tr></thead><tbody>";
    for (const auto& language : result.lineStatistics.languages) {
        output << "<tr><td>"; htmlText(output, lineStatisticsLanguageName(language.language));
        output << "</td><td>" << language.files << "</td><td>" << language.lines.total
               << "</td><td>" << language.lines.code << "</td><td>" << language.lines.comment
               << "</td><td>" << language.lines.blank << "</td></tr>";
    }
    output << "</tbody></table></div><h2>逐文件行数</h2><div class=\"panel\"><table><thead><tr>"
              "<th>文件</th><th>语言</th><th>总行数</th><th>代码行</th><th>注释行</th><th>空白行</th>"
              "</tr></thead><tbody>";
    for (const auto& file : result.lineStatistics.files) {
        output << "<tr><td><code>"; htmlText(output, statisticsPath(file.file));
        output << "</code></td><td>"; htmlText(output, lineStatisticsLanguageName(file.language));
        output << "</td><td>" << file.lines.total << "</td><td>" << file.lines.code
               << "</td><td>" << file.lines.comment << "</td><td>" << file.lines.blank << "</td></tr>";
    }
    output << "</tbody></table></div>";
    if (!result.severityOverrides.empty()) {
        output << "<h2>严重级覆盖</h2><div class=\"panel\"><table><thead><tr>"
                  "<th>规则</th><th>生效严重级</th></tr></thead><tbody>";
        for (const auto& override : result.severityOverrides) {
            output << "<tr><td><code>"; htmlText(output, reportedRuleId(override.ruleId));
            output << "</code></td><td>"; htmlText(output, severityChinese(override.severity));
            output << "</td></tr>";
        }
        output << "</tbody></table></div>";
    }
    if (!violationSummary.rules.empty()) {
        output << "<h2>规则汇总</h2><div class=\"panel\"><table><thead><tr>"
                  "<th>规则</th><th>数量</th></tr></thead><tbody>";
        for (const auto& [rule, count] : violationSummary.rules) {
            output << "<tr><td><code>"; htmlText(output, rule);
            output << "</code></td><td>" << count << "</td></tr>";
        }
        output << "</tbody></table></div>";
    }
    output << "<h2>问题列表</h2><div class=\"panel\">";
    if (result.violations.empty()) {
        output << "<div class=\"empty\">未发现活动问题。</div>";
    } else {
        output << "<div class=\"toolbar\">"
                  "<input id=\"issueSearch\" type=\"search\" placeholder=\"按规则、文件、信号或说明筛选…\">"
                  "<button type=\"button\" class=\"active\" data-sev=\"all\">全部</button>"
                  "<button type=\"button\" data-sev=\"error\">错误</button>"
                  "<button type=\"button\" data-sev=\"warning\">警告</button>"
                  "<button type=\"button\" data-sev=\"other\">建议 / 提示</button>"
                  "<span id=\"issueCount\" class=\"sub\"></span></div>"
                  "<table id=\"issueTable\"><thead><tr><th>严重级</th><th>规则</th><th>位置</th>"
                  "<th>问题说明</th><th>修改建议</th></tr></thead><tbody>";
        for (const auto& violation : result.violations) {
            const auto sevGroup =
                (violation.severity == analysis::Severity::Critical ||
                 violation.severity == analysis::Severity::Error) ? "error" :
                (violation.severity == analysis::Severity::Warning) ? "warning" : "other";
            output << "<tr data-sev=\"" << sevGroup << "\"><td><span class=\"sev ";
            htmlText(output, analysis::severityName(violation.severity));
            output << "\">"; htmlText(output, severityChinese(violation.severity));
            output << "</span></td><td><code>"; htmlText(output, reportedRuleId(violation.ruleId));
            output << "</code></td><td><code>"; htmlText(output, core::pathToGenericUtf8(violation.file));
            output << ':' << violation.line << ':' << violation.column << "</code></td><td>";
            const auto summary = diagnosticSummary(violation.ruleId);
            htmlText(output, summary);
            if (!violation.message.empty() && violation.message != summary) {
                output << "<div class=\"detail\">";
                htmlText(output, violation.message);
                output << "</div>";
            }
            output << "</td><td>";
            if (!violation.recommendation.empty()) {
                htmlText(output, violation.recommendation);
            } else {
                output << "请根据规则要求检查并修正相关 HDL 代码；如果该结构属于明确的设计意图，"
                          "可在评审后添加局部规则豁免。";
            }
            output << "</td></tr>";
        }
        output << "</tbody></table>"
                  "<script>(function(){const q=document.getElementById('issueSearch'),"
                  "rows=Array.from(document.querySelectorAll('#issueTable tbody tr')),"
                  "btns=Array.from(document.querySelectorAll('.toolbar button')),"
                  "cnt=document.getElementById('issueCount');let sev='all';"
                  "function apply(){const needle=(q.value||'').trim().toLowerCase();let n=0;"
                  "rows.forEach(r=>{const ok=(sev==='all'||r.dataset.sev===sev)&&"
                  "(!needle||r.textContent.toLowerCase().indexOf(needle)>=0);"
                  "r.style.display=ok?'':'none';if(ok)++n;});"
                  "cnt.textContent='显示 '+n+' / '+rows.length+' 条';}"
                  "btns.forEach(b=>b.addEventListener('click',()=>{sev=b.dataset.sev;"
                  "btns.forEach(x=>x.classList.toggle('active',x===b));apply();}));"
                  "q.addEventListener('input',apply);apply();})();</script>";
    }
    output << "</div><h2>设计层次</h2><div class=\"panel\">";
    if (result.structure.empty()) {
        output << "<div class=\"empty\">未找到设计单元。</div>";
    } else {
        output << "<table><thead><tr><th>设计单元</th><th>类型</th><th>顶层</th><th>位置</th>"
                  "<th>参数 / 端口</th><th>时钟 / 复位</th><th>直接实例</th></tr></thead><tbody>";
        for (const auto& unit : result.structure) {
            output << "<tr><td><code>"; htmlText(output, unit.name);
            output << "</code></td><td>"; htmlText(output, designUnitKindChinese(unit.kind));
            output << "</td><td>" << (unit.topLevel ? "是" : "否") << "</td><td><code>";
            htmlText(output, core::pathToGenericUtf8(unit.location.file));
            output << ':' << unit.location.line << "</code></td><td>";
            if (unit.parameters.empty() && unit.ports.empty()) {
                output << "<span class=\"sub\">无</span>";
            }
            bool interfaceLine = false;
            for (const auto& parameter : unit.parameters) {
                if (interfaceLine) output << "<br>";
                output << "参数 <code>"; htmlText(output, parameter.name);
                output << "</code>" << (parameter.hasDefault ? "（有默认值）" : "");
                interfaceLine = true;
            }
            for (std::size_t i = 0; i < unit.ports.size(); ++i) {
                if (interfaceLine || i) output << "<br>";
                output << "<code>"; htmlText(output, unit.ports[i].name); output << "</code>（";
                htmlText(output, portDirectionChinese(unit.ports[i].direction));
                if (unit.ports[i].hasDefault) output << "，有默认值";
                output << "）";
            }
            output << "</td><td>";
            if (unit.clocks.empty() && unit.resets.empty()) output << "<span class=\"sub\">无</span>";
            bool timingLine = false;
            for (const auto& clock : unit.clocks) {
                if (timingLine) output << "<br>";
                output << "时钟 <code>"; htmlText(output, clock.signal); output << "</code>（"
                       << (clock.risingEdge ? "上升沿" : "下降沿") << "）";
                timingLine = true;
            }
            for (const auto& reset : unit.resets) {
                if (timingLine) output << "<br>";
                output << "复位 <code>"; htmlText(output, reset.signal); output << "</code>（"
                       << (reset.activeHighObserved && reset.activeLowObserved ? "混合极性，" :
                           reset.activeHigh ? "高电平有效，" : "低电平有效，")
                       << (reset.synchronousObserved && reset.asynchronousObserved ? "同步/异步混合" :
                           reset.asynchronous ? "异步" : "同步") << "）";
                timingLine = true;
            }
            for (const auto& process : unit.sequentialProcesses) {
                if (timingLine) output << "<br>";
                output << "时序过程 <code>"; htmlText(output, process.clock); output << "</code>（"
                       << (process.risingEdge ? "上升沿" : "下降沿") << "，读取 "
                       << process.reads.size() << "，写入 " << process.writes.size()
                       << "，复位 " << process.resets.size() << "，时钟事件 "
                       << process.clockEvents.size() << "）";
                timingLine = true;
            }
            for (const auto& synchronizer : unit.cdcSynchronizers) {
                if (timingLine) output << "<br>";
                output << "CDC 同步器 <code>"; htmlText(output, synchronizer.sourceSignal);
                output << "</code> → <code>"; htmlText(output, synchronizer.firstStage);
                output << "</code> → <code>"; htmlText(output, synchronizer.secondStage);
                output << "</code>（<code>"; htmlText(output, synchronizer.destinationClock);
                output << "</code> " << (synchronizer.risingEdge ? "上升沿" : "下降沿")
                       << "）";
                timingLine = true;
            }
            output << "</td><td>";
            if (unit.instances.empty()) output << "<span class=\"sub\">无</span>";
            for (std::size_t i = 0; i < unit.instances.size(); ++i) {
                if (i) output << "<br>";
                const auto& instance = unit.instances[i];
                output << "<code>"; htmlText(output, instance.name); output << "</code> → <code>";
                htmlText(output, instance.target); output << "</code> <span class=\"sub\">（";
                output << (instance.external ? "外部" : instance.resolved ? "已解析" : "未解析")
                       << "，参数覆盖 " << instance.parameterOverrideCount << "，"
                       << (instance.hasNamedParameterOverrides && instance.hasPositionalParameterOverrides ?
                           "混合关联" : instance.hasNamedParameterOverrides ? "命名关联" :
                           instance.hasPositionalParameterOverrides ? "位置关联" : "无关联")
                       << (instance.invalidParameterAssociationOrder ? "，参数顺序无效" : "")
                       << "，端口连接 " << instance.portConnectionCount << "，"
                       << (instance.hasNamedConnections && instance.hasPositionalConnections ? "混合关联" :
                           instance.hasNamedConnections ? "命名关联" :
                           instance.hasPositionalConnections ? "位置关联" : "无关联")
                       << (instance.hasWildcardConnection ? "，通配连接" : "")
                       << (instance.invalidPortAssociationOrder ? "，端口顺序无效" : "")
                       << "）</span>";
            }
            output << "</td></tr>";
        }
        output << "</tbody></table>";
    }
    output << "</div>";
    if (!result.waivedViolations.empty()) {
        output << "<h2>豁免项及审批理由清单</h2><div class=\"panel\"><table><thead><tr>"
                  "<th>规则</th><th>位置</th><th>问题描述</th><th>豁免理由</th>"
                  "<th>申请人</th><th>审批人</th><th>日期</th></tr></thead><tbody>";
        for (const auto& w : result.waivedViolations) {
            output << "<tr><td><code>"; htmlText(output, reportedRuleId(w.violation.ruleId));
            output << "</code></td><td><code>"; htmlText(output, core::pathToGenericUtf8(w.violation.file));
            output << ':' << w.violation.line << "</code></td><td>";
            htmlText(output, w.violation.message);
            output << "</td><td>"; htmlText(output, w.waiver.reason);
            output << "</td><td>"; htmlText(output, w.waiver.author);
            output << "</td><td>"; htmlText(output, w.waiver.approver);
            output << "</td><td>"; htmlText(output, w.waiver.createdAt);
            output << "</td></tr>";
        }
        output << "</tbody></table></div>";
    }
    if (!result.moduleMetrics.empty()) {
        output << "<h2>模块复杂度与风险热力表</h2><div class=\"panel\"><table><thead><tr>"
                  "<th>模块</th><th>寄存器数</th><th>组合赋值</th><th>时钟域</th><th>复位域</th>"
                  "<th>子实例</th><th>状态机</th><th>最大分支深度</th>"
                  "</tr></thead><tbody>";
        for (const auto& m : result.moduleMetrics) {
            const char* depthCls = m.maxBranchDepth >= 5 ? "error" : (m.maxBranchDepth >= 4 ? "warning" : "");
            output << "<tr><td><code>"; htmlText(output, m.moduleName);
            output << "</code></td><td>" << m.registerCount
                   << "</td><td>" << m.combAssignCount
                   << "</td><td>" << m.clockCount
                   << "</td><td>" << m.resetCount
                   << "</td><td>" << m.instanceCount
                   << "</td><td>" << m.fsmCount
                   << "</td><td class=\"" << depthCls << "\">" << m.maxBranchDepth
                   << "</td></tr>";
        }
        output << "</tbody></table></div>";
    }
    if (instanceCount > 0 && !result.structure.empty()) {
        output << "<h2>设计层次拓扑图</h2><div class=\"panel\" style=\"padding:14px\">"
               << renderHierarchySvg(result, false) << "</div>";
    }
    if (!result.fsmDiagrams.empty()) {
        output << "<h2>状态机 (FSM) 状态转移图</h2><div style=\"display:grid;grid-template-columns:repeat(auto-fit,minmax(460px,1fr));gap:14px\">";
        for (const auto& fsm : result.fsmDiagrams) {
            output << "<div class=\"panel\" style=\"padding:14px\"><div style=\"font-weight:600;margin-bottom:6px\"><code>";
            htmlText(output, fsm.moduleName);
            output << " :: ";
            htmlText(output, fsm.stateSignal);
            output << "</code> <span class=\"sub\">（状态 " << fsm.states.size()
                   << "，转移边 " << fsm.transitions.size()
                   << "，不可达 " << fsm.unreachableStates.size()
                   << "，死锁 " << fsm.deadlockStates.size() << "）</span></div>"
                   << renderFsmSvg(fsm, false) << "</div>";
        }
        output << "</div>";
    }
    if (!result.errors.empty()) {
        output << "<h2>分析错误</h2><div class=\"panel\"><ul>";
        for (const auto& error : result.errors) { output << "<li>"; htmlText(output, error); output << "</li>"; }
        output << "</ul></div>";
    }
    output << "</main></body></html>\n";
}

std::string renderFsmSvg(const analysis::FsmDiagramSummary& fsm, bool dark, bool showConditions) {
    constexpr double kPi = 3.14159265358979323846;
    const std::size_t n = fsm.states.size();
    const std::size_t edgeCount = fsm.transitions.size();
    // Dynamically size vector canvas so dense 7+ state / 15+ edge FSMs stay clean & legible
    const double kW = (n >= 7 || edgeCount >= 14) ? 1040.0 : (n >= 5 || edgeCount >= 8) ? 900.0 : 760.0;
    const double kH = (n >= 7 || edgeCount >= 14) ? 660.0  : (n >= 5 || edgeCount >= 8) ? 560.0 : 460.0;
    const std::string bg = dark ? "#151820" : "#fafbfe";
    const std::string border = dark ? "#2f3646" : "#d8dfec";
    const std::string ink = dark ? "#f1f5f9" : "#1e293b";
    const std::string muted = dark ? "#94a3b8" : "#64748b";
    const std::string edgeNorm = dark ? "#64748b" : "#475569";
    const std::string edgeWarn = dark ? "#fbbf24" : "#d97706";
    const std::string pillBg = dark ? "#1e2534" : "#ffffff";
    const std::string pillBorder = dark ? "#3b475e" : "#cbd5e1";
    const std::string pillWarnBg = dark ? "#3a2a10" : "#fffbeb";
    const std::string pillWarnBorder = dark ? "#b45309" : "#f59e0b";

    std::ostringstream svg;
    svg << std::fixed << std::setprecision(1);
    svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " << kW << ' ' << kH
        << "\" width=\"" << kW << "\" height=\"" << kH
        << "\" style=\"width:100%;height:auto;display:block;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif\">";
    svg << "<defs>"
        << "<marker id=\"fsmArrN\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" markerWidth=\"7\" markerHeight=\"7\" orient=\"auto-start-reverse\">"
        << "<path d=\"M 0 1.2 L 10 5 L 0 8.8 z\" fill=\"" << edgeNorm << "\"/></marker>"
        << "<marker id=\"fsmArrW\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" markerWidth=\"7\" markerHeight=\"7\" orient=\"auto-start-reverse\">"
        << "<path d=\"M 0 1.2 L 10 5 L 0 8.8 z\" fill=\"" << edgeWarn << "\"/></marker></defs>";
    svg << "<rect x=\"1\" y=\"1\" width=\"" << (kW - 2.0) << "\" height=\"" << (kH - 2.0)
        << "\" rx=\"10\" fill=\"" << bg << "\" stroke=\"" << border << "\" stroke-width=\"1.2\"/>";

    if (fsm.states.empty()) {
        svg << "<text x=\"" << (kW * 0.5) << "\" y=\"" << (kH * 0.5)
            << "\" text-anchor=\"middle\" font-size=\"14\" fill=\"" << muted << "\">无可绘制状态</text></svg>";
        return svg.str();
    }

    const double cx = kW * 0.5;
    const double cy = kH * 0.53;
    const double rx = kW * 0.35;
    const double ry = kH * 0.34;
    const double nodeR = std::clamp(38.0 - static_cast<double>(n) * 0.6, 26.0, 38.0);

    std::map<std::string, std::pair<double, double>> pos;
    for (std::size_t i = 0; i < n; ++i) {
        const double ang = -kPi / 2.0 + (2.0 * kPi * static_cast<double>(i)) / static_cast<double>(n);
        pos[fsm.states[i]] = {cx + rx * std::cos(ang), cy + ry * std::sin(ang)};
    }

    const std::set<std::string> initials(fsm.initialStates.begin(), fsm.initialStates.end());
    const std::set<std::string> unreach(fsm.unreachableStates.begin(), fsm.unreachableStates.end());
    const std::set<std::string> deadlocks(fsm.deadlockStates.begin(), fsm.deadlockStates.end());

    // Pre-index directed pairs to detect bidirectional edges (A->B and B->A)
    std::set<std::pair<std::string, std::string>> directedSet;
    for (const auto& tr : fsm.transitions) {
        directedSet.emplace(tr.fromState, tr.toState);
    }

    struct LabelPill {
        double x{0.0};
        double y{0.0};
        double w{0.0};
        double h{18.0};
        std::string text;
        std::string fullTooltip;
        bool warn{false};
    };
    std::vector<LabelPill> pills;
    std::vector<std::array<double, 4>> placedBoxes; // {x1, y1, x2, y2}
    // Reserve state node bounding boxes so condition pills avoid covering state circles!
    for (const auto& [stName, pt] : pos) {
        static_cast<void>(stName);
        placedBoxes.push_back({pt.first - nodeR - 6.0, pt.second - nodeR - 6.0,
                               pt.first + nodeR + 6.0, pt.second + nodeR + 6.0});
    }

    auto formatPillLabel = [&](const analysis::FsmEdgeSummary& tr) -> std::string {
        std::string text;
        if (showConditions) {
            if (!tr.condition.empty()) {
                text = tr.condition;
                if (text.size() > 24) text = text.substr(0, 23) + "…";
            } else if (tr.fromState != tr.toState) {
                text = "always";
            }
        }
        if (tr.hammingDistance > 1) {
            const std::string hTag = "ΔH=" + std::to_string(tr.hammingDistance);
            text = text.empty() ? hTag : (text + " [" + hTag + "]");
        }
        return text;
    };

    // Draw edges first (pills & state nodes draw cleanly on top)
    for (std::size_t idx = 0; idx < fsm.transitions.size(); ++idx) {
        const auto& tr = fsm.transitions[idx];
        const auto fIt = pos.find(tr.fromState);
        const auto tIt = pos.find(tr.toState);
        if (fIt == pos.end() || tIt == pos.end()) continue;
        const auto [ax, ay] = fIt->second;
        const auto [bx, by] = tIt->second;
        const bool multiBit = tr.hammingDistance > 1;
        const std::string& col = multiBit ? edgeWarn : edgeNorm;
        const std::string fullTip = tr.fromState + " -> " + tr.toState +
            (tr.condition.empty() ? " (always)" : (" : " + tr.condition)) +
            (multiBit ? (" [ΔH=" + std::to_string(tr.hammingDistance) + "]") : "");

        if (tr.fromState == tr.toState) {
            double dx = ax - cx, dy = ay - cy;
            const double len = std::hypot(dx, dy);
            if (len > 1e-3) { dx /= len; dy /= len; } else { dx = 0.0; dy = -1.0; }
            const double px = -dy, py = dx;
            const double s1x = ax + (dx * 0.82 - px * 0.57) * nodeR;
            const double s1y = ay + (dy * 0.82 - py * 0.57) * nodeR;
            const double s2x = ax + (dx * 0.82 + px * 0.57) * (nodeR + 2.0);
            const double s2y = ay + (dy * 0.82 + py * 0.57) * (nodeR + 2.0);
            const double c1x = ax + (dx * 2.15 - px * 1.15) * nodeR;
            const double c1y = ay + (dy * 2.15 - py * 1.15) * nodeR;
            const double c2x = ax + (dx * 2.15 + px * 1.15) * nodeR;
            const double c2y = ay + (dy * 2.15 + py * 1.15) * nodeR;
            svg << "<path d=\"M " << s1x << ' ' << s1y << " C " << c1x << ' ' << c1y
                << ", " << c2x << ' ' << c2y << ", " << s2x << ' ' << s2y
                << "\" fill=\"none\" stroke=\"" << col << "\" stroke-width=\"1.5\" marker-end=\"url(#"
                << (multiBit ? "fsmArrW" : "fsmArrN") << ")\"><title>";
            htmlText(svg, fullTip);
            svg << "</title></path>";
            const std::string lbl = formatPillLabel(tr);
            if (!lbl.empty()) {
                const double lx = ax + dx * (nodeR + 34.0);
                const double ly = ay + dy * (nodeR + 34.0);
                const double pw = std::max(34.0, static_cast<double>(lbl.size()) * 6.2 + 12.0);
                pills.push_back({lx, ly, pw, 18.0, lbl, fullTip, multiBit});
            }
            continue;
        }

        const double dx = bx - ax, dy = by - ay;
        const double dist = std::hypot(dx, dy);
        if (dist < 1e-3) continue;
        const double ux = dx / dist, uy = dy / dist;
        const double px = -uy, py = ux;
        const bool hasReverse = directedSet.contains({tr.toState, tr.fromState});
        const double curve = hasReverse ? std::clamp(dist * 0.19, 26.0, 56.0)
                                        : std::clamp(dist * 0.13, 18.0, 42.0);

        // Anchor start/end along tangent of quadratic curve so arrowheads enter cleanly!
        const double midX = (ax + bx) * 0.5 + px * curve;
        const double midY = (ay + by) * 0.5 + py * curve;
        double sdx = midX - ax, sdy = midY - ay;
        const double slen = std::max(1e-3, std::hypot(sdx, sdy));
        sdx /= slen; sdy /= slen;
        double edx = bx - midX, edy = by - midY;
        const double elen = std::max(1e-3, std::hypot(edx, edy));
        edx /= elen; edy /= elen;

        const double sx = ax + sdx * nodeR, sy = ay + sdy * nodeR;
        const double ex = bx - edx * (nodeR + 4.0), ey = by - edy * (nodeR + 4.0);

        svg << "<path d=\"M " << sx << ' ' << sy << " Q " << midX << ' ' << midY << ' ' << ex << ' ' << ey
            << "\" fill=\"none\" stroke=\"" << col << "\" stroke-width=\"" << (multiBit ? "1.9" : "1.45")
            << "\" opacity=\"0.92\" marker-end=\"url(#" << (multiBit ? "fsmArrW" : "fsmArrN") << ")\"><title>";
        htmlText(svg, fullTip);
        svg << "</title></path>";

        const std::string lbl = formatPillLabel(tr);
        if (!lbl.empty()) {
            // Try candidate positions along the quadratic curve to avoid overlaps
            constexpr std::array<double, 5> tCandidates{0.44, 0.56, 0.34, 0.66, 0.50};
            const double pw = std::max(36.0, static_cast<double>(lbl.size()) * 6.0 + 12.0);
            const double ph = 18.0;
            double bestX = 0.25 * sx + 0.5 * midX + 0.25 * ex;
            double bestY = 0.25 * sy + 0.5 * midY + 0.25 * ey;
            auto overlapsAny = [&](double x, double y) {
                const double x1 = x - pw * 0.5 - 2.0, y1 = y - ph * 0.5 - 2.0;
                const double x2 = x + pw * 0.5 + 2.0, y2 = y + ph * 0.5 + 2.0;
                if (x1 < 14.0 || x2 > kW - 14.0 || y1 < 34.0 || y2 > kH - 12.0) return true;
                for (const auto& b : placedBoxes) {
                    if (x1 < b[2] && x2 > b[0] && y1 < b[3] && y2 > b[1]) return true;
                }
                return false;
            };
            bool placed = false;
            for (const double t : tCandidates) {
                const double omt = 1.0 - t;
                const double bxPt = omt * omt * sx + 2.0 * omt * t * midX + t * t * ex;
                const double byPt = omt * omt * sy + 2.0 * omt * t * midY + t * t * ey;
                for (const double shift : {0.0, 14.0, -14.0, 26.0, -26.0}) {
                    const double candX = bxPt + px * shift;
                    const double candY = byPt + py * shift;
                    if (!overlapsAny(candX, candY)) {
                        bestX = candX; bestY = candY;
                        placed = true;
                        break;
                    }
                }
                if (placed) break;
            }
            if (!placed) {
                // Gentle vertical fallback stagger based on edge index
                bestY += ((idx % 2 == 0) ? -1.0 : 1.0) * 14.0;
            }
            bestX = std::clamp(bestX, pw * 0.5 + 14.0, kW - pw * 0.5 - 14.0);
            bestY = std::clamp(bestY, 42.0, kH - 18.0);
            placedBoxes.push_back({bestX - pw * 0.5, bestY - ph * 0.5, bestX + pw * 0.5, bestY + ph * 0.5});
            pills.push_back({bestX, bestY, pw, ph, lbl, fullTip, multiBit});
        }
    }

    // Draw condition pill labels above edges
    for (const auto& pill : pills) {
        svg << "<g><title>";
        htmlText(svg, pill.fullTooltip);
        svg << "</title><rect x=\"" << (pill.x - pill.w * 0.5) << "\" y=\"" << (pill.y - pill.h * 0.5)
            << "\" width=\"" << pill.w << "\" height=\"" << pill.h << "\" rx=\"5\" fill=\""
            << (pill.warn ? pillWarnBg : pillBg) << "\" stroke=\""
            << (pill.warn ? pillWarnBorder : pillBorder) << "\" stroke-width=\"0.9\" opacity=\"0.94\"/>"
            << "<text x=\"" << pill.x << "\" y=\"" << (pill.y + 3.5)
            << "\" text-anchor=\"middle\" font-size=\"10\" font-weight=\"500\" fill=\""
            << (pill.warn ? edgeWarn : ink) << "\">";
        htmlText(svg, pill.text);
        svg << "</text></g>";
    }

    // Draw state nodes on top
    for (const auto& st : fsm.states) {
        const auto [x, y] = pos[st];
        const bool isInit = initials.contains(st);
        const bool isBad = unreach.contains(st) || deadlocks.contains(st);
        const char* fill = isBad ? (dark ? "#451a1a" : "#fef2f2")
                         : isInit ? (dark ? "#143326" : "#ecfdf5")
                                  : (dark ? "#1e293b" : "#ffffff");
        const char* stroke = isBad ? (dark ? "#f87171" : "#dc2626")
                           : isInit ? (dark ? "#34d399" : "#059669")
                                    : (dark ? "#60a5fa" : "#2563eb");
        svg << "<g><title>";
        htmlText(svg, st);
        svg << "</title><circle cx=\"" << x << "\" cy=\"" << y << "\" r=\"" << nodeR
            << "\" fill=\"" << fill << "\" stroke=\"" << stroke << "\" stroke-width=\"2.2\"/>";
        if (isInit) {
            svg << "<circle cx=\"" << x << "\" cy=\"" << y << "\" r=\"" << (nodeR + 4.8)
                << "\" fill=\"none\" stroke=\"" << stroke << "\" stroke-width=\"1.3\"/>";
        }
        std::string label = st.size() > 12 ? (st.substr(0, 11) + "…") : st;
        svg << "<text x=\"" << x << "\" y=\"" << (y + 4.0)
            << "\" text-anchor=\"middle\" font-size=\"11\" font-weight=\"700\" fill=\"" << ink << "\">";
        htmlText(svg, label);
        svg << "</text></g>";
    }

    svg << "<text x=\"16\" y=\"22\" font-size=\"11\" fill=\"" << muted
        << "\">矢量状态转移图 · 图例：双环绿色=初始态  红色=不可达/死锁态  橙色边=多位翻转(ΔH&gt;1)  白底标签=转移条件（悬停/下表可看完整条件）</text></svg>";
    return svg.str();
}

std::string renderHierarchySvg(const analysis::AnalysisResult& result, bool dark) {
    const std::string bg = dark ? "#151820" : "#fafbfe";
    const std::string border = dark ? "#2f3646" : "#d8dfec";
    const std::string ink = dark ? "#f1f5f9" : "#1e293b";
    const std::string muted = dark ? "#94a3b8" : "#64748b";
    const std::string edgeCol = dark ? "#64748b" : "#475569";

    // Build unit nodes + directed edges (parent -> target) with multiplicity
    std::set<std::string> knownUnits;
    std::set<std::string> topUnits;
    std::map<std::string, std::map<std::string, std::size_t>> edges;
    std::set<std::string> allNodes;
    std::set<std::string> hasIncoming;
    for (const auto& u : result.structure) {
        knownUnits.insert(u.name);
        allNodes.insert(u.name);
        if (u.topLevel) topUnits.insert(u.name);
        for (const auto& inst : u.instances) {
            ++edges[u.name][inst.target];
            allNodes.insert(inst.target);
            hasIncoming.insert(inst.target);
        }
    }
    if (allNodes.empty()) {
        return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 600 120\"><text x=\"300\" y=\"64\" text-anchor=\"middle\" font-size=\"13\" fill=\"#64748b\">无可绘制层次拓扑</text></svg>";
    }

    // BFS layering from top-level / root units
    std::map<std::string, std::size_t> depth;
    std::vector<std::string> queue;
    for (const auto& n : allNodes) {
        if (topUnits.contains(n) || !hasIncoming.contains(n)) {
            depth[n] = 0;
            queue.push_back(n);
        }
    }
    if (queue.empty()) {
        depth[*allNodes.begin()] = 0;
        queue.push_back(*allNodes.begin());
    }
    for (std::size_t q = 0; q < queue.size(); ++q) {
        const auto cur = queue[q];
        const std::size_t d = depth[cur];
        if (d >= 6) continue; // Guard against cycles
        if (const auto it = edges.find(cur); it != edges.end()) {
            for (const auto& [child, cnt] : it->second) {
                static_cast<void>(cnt);
                if (!depth.contains(child) || depth[child] < d + 1) {
                    depth[child] = d + 1;
                    queue.push_back(child);
                }
            }
        }
    }
    for (const auto& n : allNodes) {
        if (!depth.contains(n)) depth[n] = 0;
    }

    std::map<std::size_t, std::vector<std::string>> layers;
    std::size_t maxPerLayer = 1;
    for (const auto& [n, d] : depth) {
        layers[d].push_back(n);
        maxPerLayer = std::max(maxPerLayer, layers[d].size());
    }

    const double nodeW = 148.0;
    const double nodeH = 40.0;
    const double gapX = 28.0;
    const double gapY = 66.0;
    const double canvasW = std::max(640.0, static_cast<double>(maxPerLayer) * (nodeW + gapX) + 60.0);
    const double canvasH = std::max(180.0, static_cast<double>(layers.size()) * (nodeH + gapY) + 50.0);

    std::map<std::string, std::pair<double, double>> center;
    for (const auto& [layerIdx, nodes] : layers) {
        const double rowW = static_cast<double>(nodes.size()) * nodeW +
                            static_cast<double>(nodes.size() > 0 ? nodes.size() - 1 : 0) * gapX;
        const double startX = (canvasW - rowW) * 0.5 + nodeW * 0.5;
        const double y = 44.0 + static_cast<double>(layerIdx) * (nodeH + gapY);
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            center[nodes[i]] = {startX + static_cast<double>(i) * (nodeW + gapX), y};
        }
    }

    std::ostringstream svg;
    svg << std::fixed << std::setprecision(1);
    svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " << canvasW << ' ' << canvasH
        << "\" style=\"width:100%;max-height:460px;height:auto;display:block\">"
        << "<defs><marker id=\"hierArr\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" markerWidth=\"7\" markerHeight=\"7\" orient=\"auto\">"
        << "<path d=\"M 0 1 L 10 5 L 0 9 z\" fill=\"" << edgeCol << "\"/></marker></defs>"
        << "<rect x=\"1\" y=\"1\" width=\"" << (canvasW - 2.0) << "\" height=\"" << (canvasH - 2.0)
        << "\" rx=\"8\" fill=\"" << bg << "\" stroke=\"" << border << "\" stroke-width=\"1\"/>";

    for (const auto& [parent, targets] : edges) {
        const auto [px, py] = center[parent];
        for (const auto& [child, cnt] : targets) {
            const auto [cx, cy] = center[child];
            const double sy = py + nodeH * 0.5;
            const double ey = cy - nodeH * 0.5 - 3.0;
            const double my = (sy + ey) * 0.5;
            svg << "<path d=\"M " << px << ' ' << sy << " C " << px << ' ' << my << ", "
                << cx << ' ' << my << ", " << cx << ' ' << ey
                << "\" fill=\"none\" stroke=\"" << edgeCol << "\" stroke-width=\"1.4\" marker-end=\"url(#hierArr)\"/>";
            if (cnt > 1) {
                svg << "<text x=\"" << ((px + cx) * 0.5 + 6.0) << "\" y=\"" << my
                    << "\" font-size=\"10\" fill=\"" << muted << "\">×" << cnt << "</text>";
            }
        }
    }

    for (const auto& [name, pt] : center) {
        const auto [x, y] = pt;
        const bool isTop = topUnits.contains(name);
        const bool isExternal = !knownUnits.contains(name);
        const char* fill = isTop ? (dark ? "#143326" : "#ecfdf5")
                         : isExternal ? (dark ? "#1e1f26" : "#f8fafc")
                                      : (dark ? "#1e293b" : "#ffffff");
        const char* stroke = isTop ? (dark ? "#34d399" : "#059669")
                           : isExternal ? (dark ? "#64748b" : "#94a3b8")
                                        : (dark ? "#60a5fa" : "#2563eb");
        svg << "<rect x=\"" << (x - nodeW * 0.5) << "\" y=\"" << (y - nodeH * 0.5)
            << "\" width=\"" << nodeW << "\" height=\"" << nodeH << "\" rx=\"8\" fill=\""
            << fill << "\" stroke=\"" << stroke << "\" stroke-width=\"" << (isTop ? "2.0" : "1.5") << "\"";
        if (isExternal) svg << " stroke-dasharray=\"5 3\"";
        svg << "/>";
        std::string label = name.size() > 18 ? (name.substr(0, 17) + "…") : name;
        svg << "<text x=\"" << x << "\" y=\"" << (y + 4.0)
            << "\" text-anchor=\"middle\" font-size=\"11\" font-weight=\"" << (isTop ? "700" : "500")
            << "\" fill=\"" << ink << "\">";
        htmlText(svg, label);
        svg << "</text>";
    }

    svg << "<text x=\"14\" y=\"" << (canvasH - 10.0) << "\" font-size=\"10\" fill=\"" << muted
        << "\">图例：绿框=顶层模块  蓝框=工程子模块  虚线灰框=外部 IP / 原语</text></svg>";
    return svg.str();
}

std::string renderHierarchyXml(const analysis::AnalysisResult& result) {
    auto xmlEsc = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
            switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(c); break;
            }
        }
        return out;
    };

    std::unordered_map<std::string, const parser::DesignUnitInfo*> unitByName;
    for (const auto& u : result.structure) unitByName[u.name] = &u;

    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        << "<DesignHierarchy units=\"" << result.structure.size() << "\">\n";

    std::function<void(const parser::DesignUnitInfo&, const std::string&, int, std::set<std::string>&)>
    writeUnit = [&](const parser::DesignUnitInfo& u, const std::string& instName, int depth,
                    std::set<std::string>& stack) {
        const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
        xml << indent << "<Module celltype=\"" << xmlEsc(u.name) << "\" instancename=\""
            << xmlEsc(instName) << "\" whitebox=\"true\" blackbox=\"false\" srcfile=\""
            << xmlEsc(core::pathToGenericUtf8(u.location.file)) << ":" << u.location.line
            << "\" ports=\"" << u.ports.size() << "\" clocks=\"" << u.clocks.size()
            << "\" resets=\"" << u.resets.size() << "\">\n";
        for (const auto& clk : u.clocks) {
            xml << indent << "  <Clock signal=\"" << xmlEsc(clk.signal)
                << "\" line=\"" << clk.location.line << "\"/>\n";
        }
        for (const auto& rst : u.resets) {
            xml << indent << "  <Reset signal=\"" << xmlEsc(rst.signal)
                << "\" async=\"" << (rst.asynchronous ? "true" : "false")
                << "\" activeHigh=\"" << (rst.activeHigh ? "true" : "false")
                << "\" line=\"" << rst.location.line << "\"/>\n";
        }
        if (stack.insert(u.name).second) {
            for (const auto& inst : u.instances) {
                if (inst.resolved && !inst.external) {
                    if (const auto it = unitByName.find(inst.target); it != unitByName.end()) {
                        writeUnit(*it->second, inst.name, depth + 1, stack);
                        continue;
                    }
                }
                const bool isBb = inst.external;
                xml << indent << "  <Instance celltype=\"" << xmlEsc(inst.target)
                    << "\" instancename=\"" << xmlEsc(inst.name)
                    << "\" whitebox=\"false\" blackbox=\"" << (isBb ? "true" : "false")
                    << "\" unresolved=\"" << (!inst.resolved ? "true" : "false")
                    << "\" position=\"" << xmlEsc(core::pathToGenericUtf8(inst.location.file))
                    << ":" << inst.location.line << "\"/>\n";
            }
            stack.erase(u.name);
        }
        xml << indent << "</Module>\n";
    };

    std::size_t emittedTops = 0;
    for (const auto& u : result.structure) {
        if (!u.topLevel) continue;
        std::set<std::string> stack;
        writeUnit(u, u.name, 1, stack);
        ++emittedTops;
    }
    if (emittedTops == 0) {
        for (const auto& u : result.structure) {
            std::set<std::string> stack;
            writeUnit(u, u.name, 1, stack);
        }
    }
    xml << "</DesignHierarchy>\n";
    return xml.str();
}

} // namespace fpga::report
