#include "cli/command_line.h"
#include "analysis/analyzer.h"
#include "analysis/analysis_cache.h"
#include "analysis/auto_fixer.h"
#include "analysis/baseline.h"
#include "analysis/report_diff.h"
#include "analysis/rule_catalog.h"
#include "analysis/rule_localization.h"
#include "analysis/ruleset_io.h"
#include "analysis/standard_profiles.h"
#include "analysis/waiver_store.h"
#include "report/problem_descriptions.h"
#include "core/application_info.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "project/config_file.h"
#include "project/eda_project_importer.h"
#include "project/file_list.h"
#include "report/report_writer.h"

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fpga::cli {
namespace {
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

void help(std::ostream& out) {
    const auto info = application_info();
    out << info.name << "\n"
        << "用法：fpga_analyzer_cli [选项] <文件或目录>...\n\n"
        << "选项：\n"
        << "  -h, --help          显示此帮助\n"
        << "  --version           显示版本\n"
        << "  --list-rules        列出 Verilog 标准规则\n"
        << "  --list-standards    列出 GJB 标准规则集及当前实现覆盖\n"
        << "  --list-standard-rules ID  列出标准条款、级别、强制属性和实现映射\n"
        << "  --standard ID       选择规则集：gjb10157 或 gjb9765（默认：gjb10157）\n"
        << "  --top-module NAME   指定唯一顶层 module/entity（顶层相关规则使用）\n"
        << "  --fsm-priority P    FSM 优化目标：area（面积）、speed（速度）、unspecified（未指定，默认）\n"
        << "  --fpga-technology T 器件类型：sram、non-sram、unspecified（默认）\n"
        << "  --initial-blocks P 上电初始化 initial 策略：accept、ignore、unspecified（默认）\n"
        << "  --line-count        仅统计原始 HDL 源码行数，不运行规则检查\n"
        << "  --describe-rule ID  显示指定规则的元数据和修改建议\n"
        << "  --format FORMAT     text、json、sarif、html、csv（行数）或 docx（问题描述）；默认 text\n\n"
        << "  -o, --output FILE   将报告写入文件，而不是标准输出\n"
        << "  --fail-on LEVEL     达到指定级别时返回 1：info、warning、error、critical、none\n"
        << "                      （默认：warning）\n\n"
        << "  --config FILE       加载工程配置（默认读取当前目录的 .fpga-lint.conf）\n"
        << "                      文件头策略：header-policy；关键字：header-keyword（见项目配置文档）\n"
        << "                      命名关键字：keyword-policy、keyword-category（厂商默认类别未知）\n"
        << "  -f, --file-list F   从清单加载 HDL 输入、include 路径和宏\n"
        << "                      保留输入/清单顺序；目录内按路径排序，跨文件宏请按定义顺序列出\n"
        << "  --baseline FILE     忽略基线文件中已记录的问题\n"
        << "  --write-baseline F  写入当前问题基线并成功退出\n"
        << "  --constraints FILE  加载时序约束文件（.xdc/.sdc/.ucf），支持重复指定\n"
        << "  --eda-project FILE  导入 EDA 工程（Vivado .xpr / Quartus .qsf / Libero .prj）\n"
        << "  --waivers FILE      加载结构化豁免清单 JSON 文件（记录理由与审批人）\n"
        << "  --mandatory-only    仅执行强制要求（R 类）门禁检查\n"
        << "  --diff-base REF     增量 Git 差异检查，仅扫描相对 REF 变更的 HDL 文件\n"
        << "  --incremental-cache 启用文件级增量分析缓存加速\n"
        << "  --cache-dir DIR     启用纯静态持久化磁盘报告缓存目录（启用 Yosys 时自动旁路）\n"
        << "  --yosys-cache-dir D 启用 Yosys RTLIL 网表持久化 L2 缓存目录（默认关闭，不隐式开启 Yosys）\n"
        << "  --no-yosys-cache    显式禁用 Yosys L2 网表缓存（与 --yosys-cache-dir/--refresh-yosys-cache 互斥）\n"
        << "  --refresh-yosys-cache 跳过 L2 读取并在综合验证通过后刷新条目（需配合 --yosys-cache-dir）\n"
        << "  --yosys-cache-max-bytes N       可选 L2 总容量上限字节数（默认 2 GiB）\n"
        << "  --yosys-cache-max-entry-bytes N 可选 L2 单条上限字节数（默认 256 MiB）\n"
        << "  --yosys-timeout-ms MS           Yosys 综合超时毫秒数（默认 300000；显式指定 0 表示不限时）\n"
        << "  --require-complete-analysis     严格完整性门禁：仅限显式 CLI 参数，任一必要阶段未完整完成时返回退出码 3\n"
        << "  --compare-report F  与历史 JSON 报告对比，输出新增/已修复/存量回归分析\n"
        << "  --fail-on-regression 仅在相对 --compare-report 出现新增回归问题时返回 1\n"
        << "  --fix-dry-run       生成安全自动修复方案并预览 Unified Diff（不改写文件）\n"
        << "  --fix-apply         应用安全自动修复方案到磁盘源码文件\n"
        << "  --disable RULE      禁用规则，可重复指定\n"
        << "  --severity R=L      VHDL 等级覆盖：info、warning、error 或 critical；Verilog 等级固定\n"
        << "  --blackbox UNIT     将未解析 module/entity 作为外部 IP\n"
        << "  --exclude GLOB      排除匹配的 HDL 路径，可重复指定\n\n"
        << "  -I, --include-dir D 添加 Verilog/SystemVerilog include 目录\n"
        << "  -D, --define MACRO  定义条件编译宏 MACRO 或 MACRO=value\n\n"
        << "退出码：0 正常通过，1 触发现有违规或新增回归门禁，2 参数/运行/输入/读写错误，3 严格模式下分析未完整。\n"
        << "支持扩展名：.v .vh .sv .svh .vhd .vhdl\n";
}
std::vector<std::filesystem::path> collectGitChangedHdlFiles(
    const std::filesystem::path& startDir,
    std::string_view diffBase,
    std::string& errorOut) {
    const auto runGit = [&](const std::string& args) -> std::optional<std::string> {
        const std::string cmd = "git -c core.quotepath=false -C " +
            core::shellQuoteArg(core::pathToUtf8(startDir)) + " " + args + " 2>&1";
#ifdef _WIN32
        const std::wstring wideCmd = core::utf8ToWide(cmd);
        FILE* pipe = _wpopen(wideCmd.c_str(), L"r");
#else
        FILE* pipe = popen(cmd.c_str(), "r");
#endif
        if (!pipe) return std::nullopt;
        std::string out;
        char buf[512];
        while (std::fgets(buf, sizeof(buf), pipe)) out += buf;
#ifdef _WIN32
        const int rc = _pclose(pipe);
#else
        const int rc = pclose(pipe);
#endif
        if (rc != 0) {
            errorOut = "git 命令执行失败：" + out;
            return std::nullopt;
        }
        return out;
    };
    const auto rootOut = runGit("rev-parse --show-toplevel");
    if (!rootOut) return {};
    std::string rootStr = *rootOut;
    while (!rootStr.empty() && (rootStr.back() == '\n' || rootStr.back() == '\r')) rootStr.pop_back();
    const std::filesystem::path repoRoot = core::pathFromUtf8(rootStr);

    const auto diffOut = runGit("diff --name-only --diff-filter=ACMR " + core::shellQuoteArg(diffBase));
    if (!diffOut) return {};
    std::set<std::filesystem::path> changed;
    std::istringstream ss(*diffOut);
    for (std::string rel; std::getline(ss, rel);) {
        while (!rel.empty() && (rel.back() == '\r' || rel.back() == '\n')) rel.pop_back();
        if (rel.empty()) continue;
        const auto full = (repoRoot / core::pathFromUtf8(rel)).lexically_normal();
        if (analysis::Analyzer::languageFromPath(full) != core::HdlLanguage::Unknown) {
            changed.insert(full);
        }
    }
    return {changed.begin(), changed.end()};
}
} // namespace

int run(std::span<const std::string_view> arguments, std::ostream& out, std::ostream& err) {
    const auto info = application_info();
    if (arguments.empty() || (arguments.size() == 1 &&
        (arguments[0] == "--help" || arguments[0] == "-h"))) {
        help(out);
        return 0;
    }
    if (arguments.size() == 1 && arguments[0] == "--version") {
        out << info.name << ' ' << info.version << '\n';
        return 0;
    }
    if (arguments.size() == 1 && arguments[0] == "--list-rules") {
        out << "规则 ID\t严重级\t适用语言\t规则摘要\n";
        for (const auto& entry : analysis::standardRuleInventory()) {
            if (entry.standardId != "GJB10157-2021") continue;
            const auto detail = analysis::findStandardRuleDetail(entry.clauseId);
            out << analysis::standardRuleDisplayId(entry.clauseId) << '\t'
                << severityChinese(entry.severity) << "\tVerilog\t"
                << (detail ? detail->summary : "") << '\n';
        }
        return 0;
    }
    if (arguments.size() == 1 && arguments[0] == "--list-standards") {
        out << "标准 ID\t语言\t规则数\t强制规则\t自动检查\t工程上下文\t人工复核\t名称\n";
        for (const auto& profile : analysis::standardProfiles()) {
            std::size_t automated = 0;
            std::size_t projectContext = 0;
            std::size_t manualReview = 0;
            for (const auto& entry : analysis::standardRuleInventory()) {
                if (entry.standardId != profile.id) continue;
                const auto detail = analysis::findStandardRuleDetail(entry.clauseId);
                if (!detail) continue;
                if (detail->assessmentMode == analysis::StandardAssessmentMode::Automated) ++automated;
                else if (detail->assessmentMode == analysis::StandardAssessmentMode::ProjectContext) ++projectContext;
                else ++manualReview;
            }
            out << profile.id << '\t' << profile.language << '\t' << profile.observedRules
                << '\t' << profile.compulsoryRules << '\t' << automated << '\t'
                << projectContext << '\t' << manualReview << '\t' << profile.title << '\n';
        }
        out << "说明：" << analysis::standardRuleInventory().size()
            << " 条均登记；工程上下文与人工复核项不会被静默判定为通过。\n";
        return 0;
    }
    if (arguments.size() == 1 && arguments[0] == "--list-standard-rules") {
        err << "--list-standard-rules 缺少标准 ID。\n";
        return 2;
    }
    if (arguments.size() == 2 && arguments[0] == "--list-standard-rules") {
        const auto profile = analysis::findStandardProfile(arguments[1]);
        if (!profile) {
            err << "未知标准 ID：" << arguments[1]
                << "。请使用 --list-standards 查看标准规则集。\n";
            return 2;
        }
        out << profile->id << "（" << profile->language << "）\n"
            << "规则编号\t严重级\t强制\t评估方式\t规则摘要\n";
        for (const auto& entry : analysis::standardRuleInventory()) {
            if (entry.standardId != profile->id) continue;
            const auto detail = analysis::findStandardRuleDetail(entry.clauseId);
            out << analysis::standardRuleDisplayId(entry.clauseId) << '\t'
                << severityChinese(entry.severity) << '\t'
                << (entry.compulsory ? "是" : "否") << '\t'
                << (detail ? analysis::standardAssessmentModeName(detail->assessmentMode) : "missing")
                << '\t' << (detail ? detail->summary : "缺少规则元数据");
            out << '\n';
        }
        return 0;
    }
    if (arguments.size() == 1 && arguments[0] == "--describe-rule") {
        err << "--describe-rule 缺少规则 ID。\n";
        return 2;
    }
    if (arguments.size() == 2 && arguments[0] == "--describe-rule") {
        if(arguments[1].starts_with("GJB10157.")){err<<"Verilog 仅接受 R-X-X、A-X-X 标准规则编号。\n";return 2;}
        const auto rule = analysis::findRule(arguments[1]);
        if (!rule) {
            const auto separator = arguments[1].find(':');
            const auto detail = separator == std::string_view::npos
                ? (arguments[1].starts_with("GJB9765.") ? analysis::findStandardRuleDetail(arguments[1]) : analysis::findStandardRuleDetail("gjb10157",arguments[1]))
                : analysis::findStandardRuleDetail(arguments[1].substr(0, separator),
                      arguments[1].substr(separator + 1));
            const auto* example = separator == std::string_view::npos
                ? (arguments[1].starts_with("GJB9765.") ? analysis::findStandardRuleExample(arguments[1]) : analysis::findStandardRuleExample("gjb10157",arguments[1]))
                : analysis::findStandardRuleExample(arguments[1].substr(0, separator),
                      arguments[1].substr(separator + 1));
            if (!detail || !example) {
                err << "未知规则 ID 或跨标准歧义：" << arguments[1]
                    << "。公开编号重复时请使用 标准ID:规则ID，例如 GJB9765:R-2-1。\n";
                return 2;
            }
            out << analysis::standardRuleDisplayId(detail->clauseId) << '\n'
                << "判定方式：" << analysis::standardAssessmentModeName(detail->assessmentMode) << '\n'
                << "检测层次：" << analysis::standardRuleFactLayer(detail->clauseId) << '\n'
                << "规则摘要：" << detail->summary << '\n'
                << example->compliant << '\n'
                << example->violating << '\n'
                << "证据：" << example->evidenceBasis << '\n';
            const auto [badCode, goodCode] = analysis::findStandardRuleCodeSnippets(detail->clauseId);
            if (!badCode.empty() && !goodCode.empty()) {
                out << "--- 违规示例 ---\n" << badCode << "\n--- 合规示例 ---\n" << goodCode << '\n';
            }
            return 0;
        }
        err << "仅支持标准规则编号 R-X-X、A-X-X；请使用 --list-standard-rules 查看。\n";
        return 2;

    }
    std::optional<std::filesystem::path> configPath;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "--config") {
            if (++i == arguments.size()) {
                err << "--config 缺少文件路径。\n";
                return 2;
            }
            configPath = core::pathFromUtf8(arguments[i]);
        }
    }
    if (!configPath && std::filesystem::is_regular_file(".fpga-lint.conf")) {
        configPath = ".fpga-lint.conf";
    }
    project::ConfigFile config;
    if (configPath) {
        auto loaded = project::loadConfigFile(*configPath);
        if (!loaded.errors.empty()) {
            for (const auto& error : loaded.errors) err << error << '\n';
            return 2;
        }
        config = std::move(loaded.config);
    }

    std::string format = "text";
    std::string failOn = config.failOn.value_or("warning");
    auto analysisOptions = std::move(config.analysis);
#ifndef FPGA_INTERNAL_DETECTOR_TESTS
    if (analysisOptions.standardId.empty()) analysisOptions.standardId = "GJB10157-2021";
#endif
    std::optional<std::filesystem::path> baselinePath = std::move(config.baseline);
    std::optional<std::filesystem::path> writeBaselinePath;
    std::optional<std::filesystem::path> waiversPath = std::move(config.waivers);
    std::optional<std::filesystem::path> compareReportPath;
    std::optional<std::filesystem::path> cacheDirPath;
    std::optional<std::filesystem::path> rulesetPath;
    std::optional<std::filesystem::path> exportRulesetPath;
    std::optional<std::filesystem::path> exportHierarchyXmlPath;
    std::optional<std::string> diffBaseRef;
    bool failOnRegression = false;
    bool requireCompleteAnalysis = false;
    bool fixDryRun = false;
    bool fixApply = false;
    bool explicitStandard = !config.analysis.standardId.empty();
    bool explicitBaseline = false;
    std::optional<std::filesystem::path> outputPath;
    std::vector<std::filesystem::path> inputs;
    std::vector<std::filesystem::path> loadedFileListPaths;
    std::vector<std::filesystem::path> loadedEdaProjectPaths;
    const auto appendFileList = [&](const std::filesystem::path& path) {
        loadedFileListPaths.push_back(path);
        auto loaded = project::loadFileList(path);
        if (!loaded.errors.empty()) {
            for (const auto& error : loaded.errors) err << error << '\n';
            return false;
        }
        inputs.insert(inputs.end(),
                      std::make_move_iterator(loaded.inputs.begin()),
                      std::make_move_iterator(loaded.inputs.end()));
        analysisOptions.includeDirectories.insert(
            analysisOptions.includeDirectories.end(),
            std::make_move_iterator(loaded.includeDirectories.begin()),
            std::make_move_iterator(loaded.includeDirectories.end()));
        analysisOptions.defines.insert(
            analysisOptions.defines.end(),
            std::make_move_iterator(loaded.defines.begin()),
            std::make_move_iterator(loaded.defines.end()));
        return true;
    };
    for (const auto& fileList : config.fileLists) {
        if (!appendFileList(fileList)) return 2;
    }
    // Pre-scan --standard so rule ID validation for --disable/--severity does
    // not depend on whether --standard appears before or after them on the CLI.
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto arg = arguments[i];
        if (arg == "--standard") {
            if (++i == arguments.size()) {
                err << "--standard 缺少标准 ID。\n";
                return 2;
            }
            const auto profile = analysis::findStandardProfile(arguments[i]);
            if (!profile) {
                err << "未知标准 ID：" << arguments[i]
                    << "。仅支持 gjb10157 或 gjb9765。\n";
                return 2;
            }
            analysisOptions.standardId = std::string(profile->id);
            explicitStandard = true;
        } else if (arg == "--config" || arg == "--top-module" || arg == "--fpga-technology" ||
                   arg == "--initial-blocks" || arg == "--fsm-priority" || arg == "--format" ||
                   arg == "--output" || arg == "-o" || arg == "--file-list" || arg == "-f" ||
                   arg == "--baseline" || arg == "--write-baseline" || arg == "--fail-on" ||
                   arg == "--disable" || arg == "--blackbox" || arg == "--exclude" ||
                   arg == "--include-dir" || arg == "-I" || arg == "--define" || arg == "-D" ||
                   arg == "--severity" || arg == "--constraints" || arg == "--eda-project" ||
                   arg == "--waivers" || arg == "--diff-base" || arg == "--compare-report" ||
                   arg == "--cache-dir" || arg == "--yosys-path" || arg == "--ruleset" ||
                   arg == "--yosys-cache-dir" || arg == "--yosys-cache-max-bytes" ||
                   arg == "--yosys-cache-max-entry-bytes" || arg == "--yosys-timeout-ms" ||
                   arg == "--export-ruleset" || arg == "--export-hierarchy-xml") {
            ++i;
        }
    }
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "--line-count") {
            analysisOptions.countOnly = true;
        } else if (arguments[i] == "--mandatory-only") {
            analysisOptions.mandatoryOnly = true;
        } else if (arguments[i] == "--incremental-cache") {
            analysisOptions.enableIncrementalCache = true;
        } else if (arguments[i] == "--fail-on-regression") {
            failOnRegression = true;
        } else if (arguments[i] == "--require-complete-analysis") {
            requireCompleteAnalysis = true;
        } else if (arguments[i] == "--yosys-timeout-ms") {
            if (++i == arguments.size()) { err << "--yosys-timeout-ms 缺少毫秒数。\n"; return 2; }
            const auto& s = arguments[i];
            if (s.empty() || s.front() == '-' || s.front() == '+') {
                err << "--yosys-timeout-ms 必须为非负整数（0 表示不限时）。\n";
                return 2;
            }
            std::uint64_t val = 0;
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
            if (ec != std::errc{} || ptr != s.data() + s.size()) {
                err << "--yosys-timeout-ms 数值非法或溢出：" << s << '\n';
                return 2;
            }
            analysisOptions.yosysTimeoutMs = val;
        } else if (arguments[i] == "--compare-report") {
            if (++i == arguments.size()) { err << "--compare-report 缺少历史 JSON 报告路径。\n"; return 2; }
            compareReportPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--cache-dir") {
            if (++i == arguments.size()) { err << "--cache-dir 缺少缓存目录路径。\n"; return 2; }
            cacheDirPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--yosys") {
            analysisOptions.enableYosysBackend = true;
        } else if (arguments[i] == "--yosys-path") {
            if (++i == arguments.size()) { err << "--yosys-path 缺少可执行文件路径。\n"; return 2; }
            analysisOptions.enableYosysBackend = true;
            analysisOptions.yosysPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--yosys-cache-dir") {
            if (++i == arguments.size()) { err << "--yosys-cache-dir 缺少缓存目录路径。\n"; return 2; }
            analysisOptions.yosysCacheDir = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--no-yosys-cache") {
            analysisOptions.disableYosysCache = true;
        } else if (arguments[i] == "--refresh-yosys-cache") {
            analysisOptions.refreshYosysCache = true;
        } else if (arguments[i] == "--yosys-cache-max-bytes") {
            if (++i == arguments.size()) { err << "--yosys-cache-max-bytes 缺少字节数。\n"; return 2; }
            std::uint64_t val = 0;
            const auto& s = arguments[i];
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
            if (ec != std::errc{} || ptr != s.data() + s.size() || val == 0) {
                err << "--yosys-cache-max-bytes 必须为正整数。\n";
                return 2;
            }
            analysisOptions.yosysCacheMaxTotalBytes = val;
        } else if (arguments[i] == "--yosys-cache-max-entry-bytes") {
            if (++i == arguments.size()) { err << "--yosys-cache-max-entry-bytes 缺少字节数。\n"; return 2; }
            std::uint64_t val = 0;
            const auto& s = arguments[i];
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
            if (ec != std::errc{} || ptr != s.data() + s.size() || val == 0) {
                err << "--yosys-cache-max-entry-bytes 必须为正整数。\n";
                return 2;
            }
            analysisOptions.yosysCacheMaxEntryBytes = val;
        } else if (arguments[i] == "--ruleset") {
            if (++i == arguments.size()) { err << "--ruleset 缺少规则集文件路径。\n"; return 2; }
            rulesetPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--export-ruleset") {
            if (++i == arguments.size()) { err << "--export-ruleset 缺少输出路径。\n"; return 2; }
            exportRulesetPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--export-hierarchy-xml") {
            if (++i == arguments.size()) { err << "--export-hierarchy-xml 缺少输出路径。\n"; return 2; }
            exportHierarchyXmlPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--fix-dry-run") {
            fixDryRun = true;
        } else if (arguments[i] == "--fix-apply") {
            fixApply = true;
        } else if (arguments[i] == "--constraints") {
            if (++i == arguments.size()) { err << "--constraints 缺少约束文件路径。\n"; return 2; }
            analysisOptions.constraintFiles.push_back(core::pathFromUtf8(arguments[i]));
        } else if (arguments[i] == "--waivers") {
            if (++i == arguments.size()) { err << "--waivers 缺少豁免文件路径。\n"; return 2; }
            waiversPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--diff-base") {
            if (++i == arguments.size()) { err << "--diff-base 缺少 Git 引用（如 HEAD~1 或 main）。\n"; return 2; }
            diffBaseRef = std::string(arguments[i]);
        } else if (arguments[i] == "--eda-project") {
            if (++i == arguments.size()) { err << "--eda-project 缺少工程文件路径。\n"; return 2; }
            const auto edaProjPath = core::pathFromUtf8(arguments[i]);
            loadedEdaProjectPaths.push_back(edaProjPath);
            auto imported = project::importEdaProject(edaProjPath);
            if (!imported.errors.empty()) {
                for (const auto& e : imported.errors) err << e << '\n';
                return 2;
            }
            bool allVhdl = !imported.hdlFiles.empty();
            for (const auto& f : imported.hdlFiles) {
                if (analysis::Analyzer::languageFromPath(f) != core::HdlLanguage::Vhdl) allVhdl = false;
                inputs.push_back(f);
            }
            for (const auto& c : imported.constraintFiles) analysisOptions.constraintFiles.push_back(c);
            for (const auto& inc : imported.includeDirectories) analysisOptions.includeDirectories.push_back(inc);
            for (const auto& def : imported.defines) analysisOptions.defines.push_back(def);
            if (!analysisOptions.topModule && imported.topModule) analysisOptions.topModule = imported.topModule;
            if (analysisOptions.powerOnPolicy.technology == analysis::FpgaTechnology::Unspecified &&
                imported.inferredTechnology != analysis::FpgaTechnology::Unspecified) {
                analysisOptions.powerOnPolicy.technology = imported.inferredTechnology;
            }
            if (!explicitStandard && allVhdl) {
                analysisOptions.standardId = "GJB9765-2020";
            }
        } else if (arguments[i] == "--standard") {
            if (++i == arguments.size()) {
                err << "--standard 缺少标准 ID。\n";
                return 2;
            }
            const auto profile = analysis::findStandardProfile(arguments[i]);
            if (!profile) {
                err << "未知标准 ID：" << arguments[i]
                    << "。仅支持 gjb10157 或 gjb9765。\n";
                return 2;
            }
            analysisOptions.standardId = std::string(profile->id);
        } else if (arguments[i] == "--top-module") {
            if (++i == arguments.size() || arguments[i].empty() || arguments[i].front() == '-') {
                err << "--top-module 缺少顶层设计名称。\n";
                return 2;
            }
            analysisOptions.topModule = std::string(arguments[i]);
        } else if (arguments[i] == "--fpga-technology") {
            if (++i == arguments.size()) { err << "--fpga-technology 缺少参数值。\n"; return 2; }
            const auto technology = analysis::parseFpgaTechnology(arguments[i]);
            if (!technology) { err << "器件类型须为 sram、non-sram 或 unspecified。\n"; return 2; }
            analysisOptions.powerOnPolicy.technology = *technology;
        } else if (arguments[i] == "--initial-blocks") {
            if (++i == arguments.size()) { err << "--initial-blocks 缺少参数值。\n"; return 2; }
            if (arguments[i] == "accept") analysisOptions.powerOnPolicy.acceptInitialBlocks = true;
            else if (arguments[i] == "ignore") analysisOptions.powerOnPolicy.acceptInitialBlocks = false;
            else if (arguments[i] == "unspecified") analysisOptions.powerOnPolicy.acceptInitialBlocks.reset();
            else { err << "initial 策略须为 accept、ignore 或 unspecified。\n"; return 2; }
        } else if (arguments[i] == "--fsm-priority") {
            if (++i == arguments.size()) {
                err << "--fsm-priority 缺少参数值，应为 area、speed 或 unspecified。\n";
                return 2;
            }
            const auto priority = analysis::parseFsmOptimizationPriority(arguments[i]);
            if (!priority) {
                err << "--fsm-priority 值无效，应为 area、speed 或 unspecified。\n";
                return 2;
            }
            analysisOptions.fsmOptimizationPriority = *priority;
        } else if (arguments[i] == "--format") {
            if (++i == arguments.size() ||
                (arguments[i] != "text" && arguments[i] != "json" &&
                 arguments[i] != "sarif" && arguments[i] != "html" && arguments[i] != "csv" && arguments[i] != "docx")) {
                err << "--format 值无效，应为 text、json、sarif、html、csv 或 docx。\n";
                return 2;
            }
            format = arguments[i];
        } else if (arguments[i] == "--output" || arguments[i] == "-o") {
            const auto option = arguments[i];
            if (++i == arguments.size()) {
                err << option << " 缺少参数值。\n";
                return 2;
            }
            outputPath = core::pathFromUtf8(arguments[i]);
        } else if (arguments[i] == "--config") {
            ++i;
        } else if (arguments[i] == "--file-list" || arguments[i] == "-f") {
            const auto option = arguments[i];
            if (++i == arguments.size()) {
                err << option << " 缺少参数值。\n";
                return 2;
            }
            if (!appendFileList(core::pathFromUtf8(arguments[i]))) return 2;
        } else if (arguments[i] == "--baseline" || arguments[i] == "--write-baseline") {
            const auto option = arguments[i];
            if (++i == arguments.size()) {
                err << option << " 缺少参数值。\n";
                return 2;
            }
            if (option == "--baseline") {
                baselinePath = core::pathFromUtf8(arguments[i]);
                explicitBaseline = true;
            } else {
                writeBaselinePath = core::pathFromUtf8(arguments[i]);
            }
        } else if (arguments[i] == "--fail-on") {
            if (++i == arguments.size() ||
                (arguments[i] != "info" && arguments[i] != "warning" &&
                 arguments[i] != "error" && arguments[i] != "critical" &&
                 arguments[i] != "none")) {
                err << "--fail-on 值无效，应为 info、warning、error、critical 或 none。\n";
                return 2;
            }
            failOn = arguments[i];
        } else if (arguments[i] == "--disable" || arguments[i] == "--blackbox" ||
                   arguments[i] == "--exclude" || arguments[i] == "--include-dir" ||
                   arguments[i] == "-I" || arguments[i] == "--define" || arguments[i] == "-D" ||
                   arguments[i] == "--severity") {
            const auto option = arguments[i];
            if (++i == arguments.size()) {
                err << option << " 缺少参数值。\n";
                return 2;
            }
            if (option == "--disable") {
                if (arguments[i] != "all" && !analysis::findRule(arguments[i]) &&
                    !(analysisOptions.standardId.empty() ? analysis::findStandardRuleDetail(arguments[i]) : analysis::findStandardRuleDetail(analysisOptions.standardId,arguments[i]))) {
                    err << "未知规则 ID：" << arguments[i] << "。请使用 --list-rules 查看规则。\n";
                    return 2;
                }
                analysisOptions.disabledRules.emplace_back(arguments[i]);
            } else if (option == "--severity") {
                const auto value = arguments[i];
                const auto separator = value.find('=');
                if (separator == std::string_view::npos || separator == 0 ||
                    separator + 1 == value.size() || value.find('=', separator + 1) != std::string_view::npos) {
                    err << "--severity 值无效，应为 RULE=info|warning|error|critical。\n";
                    return 2;
                }
                const auto rule = value.substr(0, separator);
                const auto severity = analysis::parseSeverity(value.substr(separator + 1));
                if (!analysis::findRule(rule) && !(analysisOptions.standardId.empty() ? analysis::findStandardRuleDetail(rule) : analysis::findStandardRuleDetail(analysisOptions.standardId,rule))) {
                    err << "未知规则 ID：" << rule << "。请使用 --list-rules 查看规则。\n";
                    return 2;
                }
                if (!severity) {
                    err << "--severity 严重级无效，应为 info、warning、error 或 critical。\n";
                    return 2;
                }
                analysisOptions.severityOverrides.push_back({std::string(rule), *severity});
            }
            else if (option == "--blackbox") analysisOptions.blackBoxes.emplace_back(arguments[i]);
            else if (option == "--exclude") analysisOptions.excludePatterns.emplace_back(arguments[i]);
            else if (option == "--include-dir" || option == "-I") {
                analysisOptions.includeDirectories.push_back(core::pathFromUtf8(arguments[i]));
            } else {
                analysisOptions.defines.emplace_back(arguments[i]);
            }
        } else if (arguments[i].starts_with("-I") && arguments[i].size() > 2) {
            analysisOptions.includeDirectories.push_back(core::pathFromUtf8(arguments[i].substr(2)));
        } else if (arguments[i].starts_with("-D") && arguments[i].size() > 2) {
            analysisOptions.defines.emplace_back(arguments[i].substr(2));
        } else if (arguments[i].starts_with("-f") && arguments[i].size() > 2) {
            if (!appendFileList(core::pathFromUtf8(arguments[i].substr(2)))) return 2;
        } else if (!arguments[i].empty() && arguments[i].front() == '-') {
            err << "未知选项：" << arguments[i] << "。请使用 --help 查看帮助。\n";
            return 2;
        } else {
            inputs.push_back(core::pathFromUtf8(arguments[i]));
        }
    }
    if (exportRulesetPath && inputs.empty()) {
        std::vector<std::filesystem::path> standaloneProt;
        if (configPath) standaloneProt.push_back(*configPath);
        if (rulesetPath) standaloneProt.push_back(*rulesetPath);
        if (waiversPath) standaloneProt.push_back(*waiversPath);
        if (baselinePath) standaloneProt.push_back(*baselinePath);
        if (compareReportPath) standaloneProt.push_back(*compareReportPath);
        if (const auto hit = core::findProtectedPathCollision(*exportRulesetPath, standaloneProt)) {
            err << "拒绝覆盖受保护文件：--export-ruleset 目标（" << core::pathToUtf8(*exportRulesetPath)
                << "）与受保护文件（" << core::pathToUtf8(*hit) << "）指向同一物理目标。\n";
            return 2;
        }
        std::string preWriteErr;
        if (!core::checkTargetWritablePrecheck(*exportRulesetPath, preWriteErr)) {
            err << "拒绝写入 --export-ruleset 目标：" << preWriteErr << '\n';
            return 2;
        }
        auto prof = analysis::buildRulesetFromOptions(analysisOptions, analysisOptions.standardId);
        if (rulesetPath) {
            std::string rsErr;
            if (const auto loaded = analysis::loadRulesetFile(*rulesetPath, &rsErr)) {
                prof = *loaded;
            } else {
                err << rsErr << '\n';
                return 2;
            }
        }
        std::string saveErr;
        if (!analysis::saveRulesetFile(*exportRulesetPath, prof, &saveErr)) {
            err << saveErr << '\n';
            return 2;
        }
        out << "已导出规则集至：" << core::pathToUtf8(*exportRulesetPath)
            << "（共 " << prof.rules.size() << " 条规则）\n";
        return 0;
    }
    if (analysisOptions.disableYosysCache &&
        (analysisOptions.yosysCacheDir.has_value() || analysisOptions.refreshYosysCache)) {
        err << "参数冲突：--no-yosys-cache 不能与 --yosys-cache-dir 或 --refresh-yosys-cache 同时使用。\n";
        return 2;
    }
    if (analysisOptions.refreshYosysCache && !analysisOptions.yosysCacheDir.has_value()) {
        err << "参数冲突：--refresh-yosys-cache 必须与 --yosys-cache-dir 配合使用。\n";
        return 2;
    }
    if (inputs.empty()) {
        err << "未提供 HDL 输入。请使用 --help 查看帮助。\n";
        return 2;
    }
#ifndef FPGA_INTERNAL_DETECTOR_TESTS
    if (analysisOptions.standardId == "GJB10157-2021" && !analysisOptions.countOnly) {
        for(const auto& id:analysisOptions.disabledRules) if(id!="all" &&
            (!(id.starts_with("R-")||id.starts_with("A-")) || !analysis::findStandardRuleDetail("gjb10157",id))) {
            err << "Verilog 仅接受 R-X-X、A-X-X 标准规则编号。\n";return 2;
        }
        if(!analysisOptions.severityOverrides.empty()) {err << "Verilog 规则等级固定：R 类为错误，A 类为建议，不能覆盖。\n";return 2;}
    }
#endif
    if (rulesetPath) {
        std::string rsErr;
        const auto loaded = analysis::loadRulesetFile(*rulesetPath, &rsErr);
        if (!loaded) {
            err << rsErr << '\n';
            return 2;
        }
        analysis::applyRulesetToOptions(*loaded, analysisOptions);
    }
    if (analysisOptions.countOnly) {
        if (explicitBaseline || writeBaselinePath) {
            err << "--line-count 不能与 --baseline 或 --write-baseline 同时使用。\n";
            return 2;
        }
        baselinePath.reset();
    }
    if (explicitBaseline && writeBaselinePath) {
        err << "--baseline 与 --write-baseline 不能同时使用。\n";
        return 2;
    }
    if (writeBaselinePath) baselinePath.reset();
    if (analysisOptions.disableYosysCache &&
        (analysisOptions.yosysCacheDir.has_value() || analysisOptions.refreshYosysCache)) {
        err << "参数冲突：--no-yosys-cache 不能与 --yosys-cache-dir 或 --refresh-yosys-cache 同时使用。\n";
        return 2;
    }
    if (analysisOptions.refreshYosysCache && !analysisOptions.yosysCacheDir.has_value()) {
        err << "参数冲突：--refresh-yosys-cache 必须与 --yosys-cache-dir 配合使用。\n";
        return 2;
    }

    // M3-B-R01 / M3-B-R04 / M3-B-R-F01: Unified input + dependency write guard.
    // Protects explicit inputs, HDL files in input directories (NOT arbitrary report files like result.json),
    // direct/nested/macro-expanded `include headers, external -I headers, literal/parameter/localparam/override/concat
    // $readmemh/$readmemb ROM/init files, Yosys -E runtime deps, configs, waivers, rulesets, baselines, compare reports,
    // filelists, EDA project files, and constraints.
    // When dependency discovery is genuinely incomplete (e.g. unresolvable dynamic $readmem or unreadable dir),
    // fail-closed refuses overwriting ANY existing file/symlink and guides the user to a safe non-existent path or stdout.
    auto pathExistsOrSymlink = [](const std::filesystem::path& p) -> bool {
        if (p.empty()) return false;
        std::error_code lsec;
        const auto lst = std::filesystem::symlink_status(p, lsec);
        if (lsec) {
            if (lsec != std::errc::no_such_file_or_directory) return true; // ambiguous/permission error -> fail closed
        } else if (lst.type() != std::filesystem::file_type::not_found) {
            return true;
        }
        std::error_code stec;
        const auto st = std::filesystem::status(p, stec);
        if (stec) {
            if (stec != std::errc::no_such_file_or_directory) return true;
        } else if (st.type() != std::filesystem::file_type::not_found) {
            return true;
        }
        return false;
    };

    auto buildProtectedPaths = [&](const std::vector<std::filesystem::path>& curInputs,
                                   const std::vector<std::filesystem::path>& extraResolvedDeps,
                                   bool* discoveryIncompleteOut = nullptr,
                                   std::string* incompleteReasonOut = nullptr) {
        const auto disc = analysis::discoverProtectedInputsAndDependencies(curInputs, analysisOptions);
        if (discoveryIncompleteOut) *discoveryIncompleteOut = disc.incomplete;
        if (incompleteReasonOut) *incompleteReasonOut = disc.incompleteReason;
        std::vector<std::filesystem::path> prot = disc.protectedFiles;
        for (const auto& d : extraResolvedDeps) prot.push_back(d);
        if (configPath) prot.push_back(*configPath);
        if (baselinePath) prot.push_back(*baselinePath);
        if (compareReportPath) prot.push_back(*compareReportPath);
        if (waiversPath) prot.push_back(*waiversPath);
        if (rulesetPath) prot.push_back(*rulesetPath);
        for (const auto& fl : loadedFileListPaths) prot.push_back(fl);
        for (const auto& ep : loadedEdaProjectPaths) prot.push_back(ep);
        for (const auto& cf : analysisOptions.constraintFiles) prot.push_back(cf);
        return prot;
    };

    bool activeDiscoveryIncomplete = false;
    std::string activeDiscoveryIncompleteReason;

    auto checkNamedOutputsAgainstProtected = [&](const std::vector<std::filesystem::path>& prot,
                                                 bool failClosedOnIncomplete) -> bool {
        struct NamedOut { const char* flag; std::filesystem::path path; };
        std::vector<NamedOut> outs;
        if (outputPath) outs.push_back({"--output", *outputPath});
        if (writeBaselinePath) outs.push_back({"--write-baseline", *writeBaselinePath});
        if (exportHierarchyXmlPath) outs.push_back({"--export-hierarchy-xml", *exportHierarchyXmlPath});
        if (exportRulesetPath) outs.push_back({"--export-ruleset", *exportRulesetPath});
        if (outs.empty()) return true;

        // Pairwise output alias / parent-child / real-volume uncreated sibling collision check (M3-C-RF02)
        for (std::size_t i = 0; i < outs.size(); ++i) {
            for (std::size_t j = i + 1; j < outs.size(); ++j) {
                std::string conflictReason;
                if (core::checkOutputPathPairConflict(outs[i].path, outs[j].path, conflictReason)) {
                    err << "输出路径冲突（" << outs[i].flag << " 与 " << outs[j].flag
                        << "）：" << conflictReason << "。\n";
                    return false;
                }
            }
        }
        // Output vs protected input/dependency/config/baseline/compare collision check (OS physical identity)
        for (const auto& o : outs) {
            if (const auto hit = core::findProtectedPathCollision(o.path, prot)) {
                err << "拒绝覆盖受保护文件：" << o.flag << " 目标（" << core::pathToUtf8(o.path)
                    << "）与输入或依赖文件（" << core::pathToUtf8(*hit) << "）指向同一物理目标。\n";
                return false;
            }
        }
        // M3-B-R-F01: Fail-closed protection when dependency discovery is incomplete (dynamic $readmem /
        // unresolvable `include / unreadable dir): refuse overwriting ANY existing file/symlink!
        if (failClosedOnIncomplete && activeDiscoveryIncomplete) {
            for (const auto& o : outs) {
                if (pathExistsOrSymlink(o.path)) {
                    err << "拒绝覆盖已存在文件（依赖发现不完整，原因："
                        << (activeDiscoveryIncompleteReason.empty() ? "unresolved_dynamic_dependency" : activeDiscoveryIncompleteReason)
                        << "）：" << o.flag << " 目标（" << core::pathToUtf8(o.path)
                        << "）可能为工程隐式依赖。请改用尚不存在的新文件路径、工程外部独立输出目录，或省略 -o 输出至标准输出。\n";
                    return false;
                }
            }
        }
        // M3-C-R02: Unified non-destructive effective permission & parent-directory pre-check across
        // ALL enabled output targets BEFORE analysis or ANY disk write (prevents partial writes!).
        for (const auto& o : outs) {
            std::string preWriteErr;
            if (!core::checkTargetWritablePrecheck(o.path, preWriteErr)) {
                err << "输出目标写前预检失败（" << o.flag << "）：" << preWriteErr << '\n';
                return false;
            }
        }
        return true;
    };

    const bool hasAnyOutputTarget =
        outputPath.has_value() || writeBaselinePath.has_value() ||
        exportHierarchyXmlPath.has_value() || exportRulesetPath.has_value();

#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
    // M3-B-CLOSE-03: Isolated test-only build hook (NEVER compiled into formal Release binaries).
    // Enables controlling precheck visibility and recording real CLI cache-hit / dependency-merge /
    // secondary-check / write-call sequence, plus optional mutant verification of test sensitivity.
    struct TestCacheSecondaryTrace {
        std::string traceFilePath;
        std::string omitBasename;
        bool mutantSkipSecondary{false};
        std::vector<std::string> events;
        std::string cacheEntryPath;
        std::vector<std::string> mergedDeps;
        std::size_t writeCalls{0};
        int exitCode{-1};

        TestCacheSecondaryTrace() {
            if (const char* tf = std::getenv("FPGA_TEST_CACHE_TRACE_FILE"); tf && *tf) {
                traceFilePath = tf;
            }
            if (const char* ob = std::getenv("FPGA_TEST_OMIT_PRECHECK_DEP_BASENAME"); ob && *ob) {
                omitBasename = ob;
            }
            if (const char* ms = std::getenv("FPGA_TEST_MUTANT_SKIP_CACHE_SECONDARY_CHECK");
                ms && std::string_view(ms) == "1") {
                mutantSkipSecondary = true;
            }
        }
        static std::string esc(std::string_view s) {
            std::string out;
            out.reserve(s.size() + 4);
            for (char c : s) {
                if (c == '\\') out += "\\\\";
                else if (c == '"') out += "\\\"";
                else if (c == '\n') out += "\\n";
                else if (c == '\r') out += "\\r";
                else out.push_back(c);
            }
            return out;
        }
        ~TestCacheSecondaryTrace() {
            if (traceFilePath.empty()) return;
            std::ofstream ofs(core::pathFromUtf8(traceFilePath), std::ios::binary | std::ios::trunc);
            if (!ofs) return;
            ofs << "{\"precheck_omitted_basename\":\"" << esc(omitBasename) << "\","
                << "\"mutant_skip_secondary_check\":" << (mutantSkipSecondary ? "true" : "false") << ","
                << "\"cache_entry_path\":\"" << esc(cacheEntryPath) << "\","
                << "\"cache_merged_deps_count\":" << mergedDeps.size() << ","
                << "\"cache_merged_deps\":[";
            for (std::size_t idx = 0; idx < mergedDeps.size(); ++idx) {
                if (idx > 0) ofs << ",";
                ofs << "\"" << esc(mergedDeps[idx]) << "\"";
            }
            ofs << "],\"write_calls\":" << writeCalls
                << ",\"exit_code\":" << exitCode
                << ",\"events\":[";
            for (std::size_t idx = 0; idx < events.size(); ++idx) {
                if (idx > 0) ofs << ",";
                ofs << "\"" << esc(events[idx]) << "\"";
            }
            ofs << "]}\n";
        }
    } testCacheTrace;
#endif

    auto validateAllOutputTargets = [&](const std::vector<std::filesystem::path>& curInputs,
                                        const std::vector<std::filesystem::path>& extraResolvedDeps,
                                        std::vector<std::filesystem::path>* activeProtectedOut = nullptr,
                                        bool* discoveryIncompleteOut = nullptr) -> bool {
        if (!hasAnyOutputTarget) {
            if (discoveryIncompleteOut) *discoveryIncompleteOut = false;
            return true;
        }
        bool incFlag = false;
        std::string incReason;
        auto prot = buildProtectedPaths(curInputs, extraResolvedDeps, &incFlag, &incReason);
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
        if (!testCacheTrace.omitBasename.empty()) {
            prot.erase(std::remove_if(prot.begin(), prot.end(), [&](const std::filesystem::path& p) {
                return core::pathToUtf8(p.filename()) == testCacheTrace.omitBasename;
            }), prot.end());
        }
#endif
        activeDiscoveryIncomplete = activeDiscoveryIncomplete || incFlag;
        if (activeDiscoveryIncompleteReason.empty() && !incReason.empty()) {
            activeDiscoveryIncompleteReason = incReason;
        }
        if (activeProtectedOut) *activeProtectedOut = prot;
        if (discoveryIncompleteOut) *discoveryIncompleteOut = activeDiscoveryIncomplete;
        // When Yosys is OFF, enforce fail-closed immediately at pre-check; when Yosys is ON, allow Yosys -E deps.d
        // to first discover exact physical runtime dependencies (ZERO files are written before post-check!),
        // and then enforce BOTH exact collision AND fail-closed before ANY disk write.
        const bool ok = checkNamedOutputsAgainstProtected(prot, !analysisOptions.enableYosysBackend);
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
        testCacheTrace.events.push_back(ok ? "precheck_passed" : "precheck_rejected");
#endif
        return ok;
    };

    std::vector<std::filesystem::path> activeProtectedPaths;
    bool preDiscoveryIncomplete = false;
    auto revalidateOutputsWithExtraDeps = [&](const std::vector<std::filesystem::path>& extraResolvedDeps,
                                              bool extraIncomplete = false,
                                              std::string_view extraIncompleteReason = {}) -> bool {
        if (!hasAnyOutputTarget) return true;
        if (extraIncomplete) {
            activeDiscoveryIncomplete = true;
            if (activeDiscoveryIncompleteReason.empty() && !extraIncompleteReason.empty()) {
                activeDiscoveryIncompleteReason = std::string(extraIncompleteReason);
            }
        }
        if (!extraResolvedDeps.empty()) {
            activeProtectedPaths.insert(
                activeProtectedPaths.end(), extraResolvedDeps.begin(), extraResolvedDeps.end());
        }
        return checkNamedOutputsAgainstProtected(activeProtectedPaths, true);
    };
    if (!validateAllOutputTargets(inputs, {}, &activeProtectedPaths, &preDiscoveryIncomplete)) {
        return 2;
    }

    if (waiversPath) {
        auto loadedWaivers = analysis::loadWaiverFile(*waiversPath);
        if (!loadedWaivers.errors.empty()) {
            for (const auto& error : loadedWaivers.errors) err << error << '\n';
            return 2;
        }
        analysisOptions.waivers.insert(analysisOptions.waivers.end(),
            std::make_move_iterator(loadedWaivers.waivers.begin()),
            std::make_move_iterator(loadedWaivers.waivers.end()));
    }

    auto renderReportToString = [&](const analysis::AnalysisResult& res,
                                    std::string& payloadOut,
                                    std::string& renderErrOut) -> bool {
        if (format == "docx" && res.violations.empty()) {
            renderErrOut = "没有可导出的问题描述。";
            return false;
        }
        if (format == "json") {
            payloadOut = report::renderJson(res);
            return true;
        }
        std::ostringstream ss;
        if (format == "docx") {
            std::vector<std::size_t> selected;
            selected.reserve(res.violations.size());
            for (std::size_t i = 0; i < res.violations.size(); ++i) selected.push_back(i);
            try {
                report::writeProblemDescriptions(res, selected, ss);
            } catch (const std::exception& error) {
                renderErrOut = error.what();
                return false;
            }
        } else if (format == "sarif") {
            report::writeSarif(res, ss);
        } else if (format == "html") {
            report::writeHtml(res, ss);
        } else if (format == "csv") {
            report::writeLineStatisticsCsv(res, ss);
        } else {
            report::writeText(res, ss);
        }
        payloadOut = ss.str();
        return true;
    };

    auto emitRenderedPayload = [&](std::string_view payload) -> bool {
        if (outputPath) {
            // M3-B-R01 / M3-B-R-F01: Re-verify OS physical file identity and incomplete-discovery
            // fail-closed guard right before atomic replacement!
            bool skipEmitGuard = false;
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
            skipEmitGuard = testCacheTrace.mutantSkipSecondary;
#endif
            if (!skipEmitGuard) {
                if (const auto hit = core::findProtectedPathCollision(*outputPath, activeProtectedPaths)) {
                    err << "拒绝覆盖受保护文件（写前复核）：--output 目标（" << core::pathToUtf8(*outputPath)
                        << "）与输入或依赖文件（" << core::pathToUtf8(*hit) << "）指向同一物理目标。\n";
                    return false;
                }
                if (activeDiscoveryIncomplete && pathExistsOrSymlink(*outputPath)) {
                    err << "拒绝覆盖已存在文件（写前复核，依赖发现不完整，原因："
                        << (activeDiscoveryIncompleteReason.empty() ? "unresolved_dynamic_dependency" : activeDiscoveryIncompleteReason)
                        << "）：--output 目标（" << core::pathToUtf8(*outputPath)
                        << "）可能为工程隐式依赖。请改用尚不存在的新文件路径、独立输出目录或标准输出。\n";
                    return false;
                }
            }
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
            ++testCacheTrace.writeCalls;
            testCacheTrace.events.push_back("atomic_write_called");
#endif
            std::string writeErr;
            if (!core::atomicWriteFile(*outputPath, payload, writeErr)) {
                err << "无法写入报告文件：" << writeErr << '\n';
                return false;
            }
            return true;
        }
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.flush();
        if (!out) {
            err << "写入分析报告到标准输出失败。\n";
            return false;
        }
        return true;
    };

    // M3-B-R03: Pre-validate --compare-report BEFORE --diff-base / disk cache hit / analysis so an
    // invalid/contradictory previous report ALWAYS returns exit code 2 to stderr without polluting
    // JSON stdout or touching outputs/cache!
    std::optional<analysis::PreviousReportLoadResult> preloadedPreviousReport;
    if (compareReportPath) {
        auto prev = analysis::loadPreviousJsonReport(*compareReportPath);
        if (!prev.errors.empty()) {
            for (const auto& error : prev.errors) err << error << '\n';
            return 2;
        }
        preloadedPreviousReport = std::move(prev);
    }

    if (diffBaseRef) {
        std::filesystem::path gitProbeDir = std::filesystem::current_path();
        if (!inputs.empty()) {
            std::error_code ec;
            gitProbeDir = std::filesystem::is_directory(inputs.front(), ec)
                ? inputs.front() : inputs.front().parent_path();
            if (gitProbeDir.empty()) gitProbeDir = std::filesystem::current_path();
        }
        std::string gitError;
        const auto changedFiles = collectGitChangedHdlFiles(gitProbeDir, *diffBaseRef, gitError);
        if (!gitError.empty()) {
            err << gitError << '\n';
            return 2;
        }
        std::set<std::filesystem::path> changedNorm;
        for (const auto& f : changedFiles) changedNorm.insert(std::filesystem::weakly_canonical(f));
        std::vector<std::filesystem::path> filtered;
        for (const auto& in : inputs) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(in, ec)) {
                if (changedNorm.contains(std::filesystem::weakly_canonical(in, ec))) {
                    filtered.push_back(in);
                }
            } else if (std::filesystem::is_directory(in, ec)) {
                const auto dirCanon = std::filesystem::weakly_canonical(in, ec);
                for (const auto& cf : changedFiles) {
                    const auto cfCanon = std::filesystem::weakly_canonical(cf, ec);
                    const auto rel = cfCanon.lexically_relative(dirCanon);
                    const auto relUtf8 = core::pathToGenericUtf8(rel);
                    if (!relUtf8.empty() && !relUtf8.starts_with("..")) {
                        filtered.push_back(cf);
                    }
                }
            }
        }
        inputs = std::move(filtered);
        if (inputs.empty()) {
            // M3-B03: Confirmed 0 changed HDL files under --diff-base -> emit structured no_work report
            // (eligibleForProjectGate = false; keep JSON stdout valid JSON; explanation to stderr).
            if (writeBaselinePath || fixApply) {
                err << "--diff-base 无变更文件时不支持 --write-baseline 或 --fix-apply。\n";
                return 2;
            }
            analysis::AnalysisResult noWorkResult;
            noWorkResult.standardId = analysisOptions.standardId;
            noWorkResult.noWorkScope = true;
            noWorkResult.projectRoot = gitProbeDir;
            noWorkResult.completeness = analysis::reduceAnalysisCompleteness(noWorkResult, analysisOptions);
            std::string payload, renderErr;
            if (!renderReportToString(noWorkResult, payload, renderErr)) {
                err << renderErr << '\n';
                return 2;
            }
            if (!emitRenderedPayload(payload)) return 2;
            err << "相对 " << *diffBaseRef << " 未检测到变更的 HDL 文件（scope=no_work，不授予工程级质量评级）。\n";
            return 0;
        }
    }

    const analysis::AnalysisOptions optionsSnapshot = analysisOptions;

    std::optional<std::uint64_t> diskCacheFingerprint;
    auto formatHexU64 = [](std::uint64_t value) -> std::string {
        std::ostringstream oss;
        oss << std::hex << std::setw(16) << std::setfill('0') << value;
        return oss.str();
    };
    std::string staticCacheEvent = "bypassed";
    std::string staticCacheReason = "not_requested";
    std::string staticCacheEntryPath = "none";
    auto emitStaticCacheEvidence = [&](std::string_view event, std::string_view reason,
                                       bool recomputed, bool committed, std::size_t depCount,
                                       std::string_view entryPath) {
        if (!cacheDirPath.has_value()) return;
        err << "[FPGA-STATIC-CACHE] event=" << event
            << " reason=" << (reason.empty() ? "none" : reason)
            << " recomputed=" << (recomputed ? 1 : 0)
            << " committed=" << (committed ? 1 : 0)
            << " fingerprint=" << (diskCacheFingerprint ? formatHexU64(*diskCacheFingerprint) : std::string("none"))
            << " deps=" << depCount
            << " entry=" << (entryPath.empty() ? "none" : entryPath)
            << '\n';
    };

    // M0.5-03 / M3-B04 / C-CR03: Pure-static FPGACACHE6 disk cache (bypassed when Yosys enabled or writing derived artifacts).
    // Never blindly inherit old exit code on hit; recompute exit code against current gate policy!
    const bool useDiskCache = cacheDirPath.has_value() && !analysisOptions.enableYosysBackend &&
                              !writeBaselinePath && !fixDryRun && !fixApply &&
                              !exportHierarchyXmlPath && !exportRulesetPath && !preDiscoveryIncomplete;
    if (cacheDirPath.has_value() && !useDiskCache) {
        staticCacheEvent = "bypassed";
        if (analysisOptions.enableYosysBackend) staticCacheReason = "yosys_enabled";
        else if (preDiscoveryIncomplete) staticCacheReason = "pre_discovery_incomplete";
        else staticCacheReason = "derived_artifact_or_fix_mode";
    }
    if (useDiskCache) {
        diskCacheFingerprint = analysis::computeProjectDiskFingerprint(
            inputs, analysisOptions, format, failOn, failOnRegression, baselinePath, compareReportPath,
            requireCompleteAnalysis);
        if (!diskCacheFingerprint) {
            staticCacheEvent = "fingerprint_unverifiable";
            staticCacheReason = "unverifiable_inputs_or_deps";
        } else {
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
            testCacheTrace.events.push_back("cache_lookup");
#endif
            const auto lookup = analysis::tryLoadDiskReportCacheDetailed(*cacheDirPath, *diskCacheFingerprint, format);
            staticCacheEntryPath = lookup.cacheFilePath.empty() ? "none" : lookup.cacheFilePath;
            if (lookup.outcome == analysis::DiskCacheLookupOutcome::Hit && lookup.entry &&
                lookup.entry->completenessStatus == "complete") {
                const auto& hit = lookup.entry;
                // M3-B-R01 / M3-B-CLOSE-03: Re-validate ALL outputs against cached resolved dependencies BEFORE writing!
                std::vector<std::filesystem::path> cachedDepPaths;
                cachedDepPaths.reserve(hit->dependencies.size());
                for (const auto& dep : hit->dependencies) {
                    if (!dep.normalizedPath.empty()) {
                        cachedDepPaths.push_back(core::pathFromUtf8(dep.normalizedPath));
                    }
                }
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
                testCacheTrace.events.push_back("cache_hit");
                testCacheTrace.cacheEntryPath = core::pathToUtf8(hit->cacheFilePath);
                for (const auto& dep : hit->dependencies) {
                    if (!dep.normalizedPath.empty()) testCacheTrace.mergedDeps.push_back(dep.normalizedPath);
                }
                testCacheTrace.events.push_back("deps_merged");
                if (!testCacheTrace.mutantSkipSecondary) {
                    if (!revalidateOutputsWithExtraDeps(cachedDepPaths)) {
                        testCacheTrace.events.push_back("secondary_check_rejected");
                        testCacheTrace.exitCode = 2;
                        emitStaticCacheEvidence("hit_rejected_output_collision", "protected_dependency_collision",
                                                false, false, hit->dependencies.size(), staticCacheEntryPath);
                        return 2;
                    }
                    testCacheTrace.events.push_back("secondary_check_passed");
                } else {
                    testCacheTrace.events.push_back("mutant_secondary_check_skipped");
                }
#else
                if (!revalidateOutputsWithExtraDeps(cachedDepPaths)) {
                    emitStaticCacheEvidence("hit_rejected_output_collision", "protected_dependency_collision",
                                            false, false, hit->dependencies.size(), staticCacheEntryPath);
                    return 2;
                }
#endif
                if (!emitRenderedPayload(hit->payload)) {
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
                    testCacheTrace.exitCode = 2;
#endif
                    emitStaticCacheEvidence("hit_emit_failed", "output_write_failed",
                                            false, false, hit->dependencies.size(), staticCacheEntryPath);
                    return 2;
                }
                // Recompute exit code per M3-B03 / M3-B04 priority (2 > 3 > 1 > 0)
                const int hitRc = (requireCompleteAnalysis && hit->completenessStatus != "complete")
                    ? 3
                    : (hit->hasGateViolation ? 1 : 0);
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
                testCacheTrace.exitCode = hitRc;
#endif
                emitStaticCacheEvidence("hit", lookup.reason, false, false,
                                        hit->dependencies.size(), staticCacheEntryPath);
                return hitRc;
            }
            switch (lookup.outcome) {
            case analysis::DiskCacheLookupOutcome::Miss:
                staticCacheEvent = "miss";
                break;
            case analysis::DiskCacheLookupOutcome::DependencyInvalidated:
                staticCacheEvent = "dep_invalidated";
                break;
            case analysis::DiskCacheLookupOutcome::CorruptFallback:
                staticCacheEvent = "corrupt_fallback";
                break;
            case analysis::DiskCacheLookupOutcome::Hit:
                staticCacheEvent = "corrupt_fallback";
                break;
            }
            staticCacheReason = lookup.reason;
        }
    }

    const analysis::Analyzer analyzer(std::move(analysisOptions));
    auto result = analyzer.analyzePaths(inputs);
    if (baselinePath) {
        auto baseline = analysis::loadBaseline(*baselinePath);
        if (!baseline.errors.empty()) {
            for (const auto& error : baseline.errors) err << error << '\n';
            return 2;
        }
        analysis::applyBaseline(result, baseline.entries);
    }
    if (compareReportPath) {
        if (!preloadedPreviousReport) {
            auto prev = analysis::loadPreviousJsonReport(*compareReportPath);
            if (!prev.errors.empty()) {
                for (const auto& error : prev.errors) err << error << '\n';
                return 2;
            }
            preloadedPreviousReport = std::move(prev);
        }
        result.comparison = analysis::compareWithPreviousReport(
            result, *preloadedPreviousReport, *compareReportPath);
    }
    // M3-B01: Authoritative completeness re-reduction AFTER comparison/baseline attachment,
    // BEFORE quality-gate grading, report rendering, or ANY protected write!
    result.completeness = analysis::reduceAnalysisCompleteness(result, optionsSnapshot);

    // M3-B-R01 / M3-B-R-F01: Merge ALL real dependencies discovered during analysis (preprocessor includes,
    // macro/parameter/override/concat ROM/init files, and Yosys -E deps.d live/L2-hit dependencies) and
    // re-validate ALL output targets (including fail-closed incomplete-discovery guard) BEFORE ANY disk write!
    {
        std::vector<std::filesystem::path> allResolvedDeps;
        allResolvedDeps.reserve(result.resolvedIncludes.size() + result.resolvedAssetFiles.size());
        for (const auto& p : result.resolvedIncludes) allResolvedDeps.push_back(p);
        for (const auto& p : result.resolvedAssetFiles) allResolvedDeps.push_back(p);
        if (!revalidateOutputsWithExtraDeps(
                allResolvedDeps,
                result.dependencyDiscoveryIncomplete,
                result.dependencyDiscoveryIncompleteReason)) {
            return 2;
        }
    }

    // M3-B03 & M3-B11: Compute strict gate verdict BEFORE any derived/source write!
    const bool hasOperationalError =
        !result.errors.empty() || (!result.noWorkScope && !result.cancelled && result.filesAnalyzed == 0);
    const bool strictIncomplete = requireCompleteAnalysis && !result.completeness.complete;

    // M3-C-R02: Validate ALL gate/completeness refusals and pre-check ALL enabled outputs BEFORE
    // committing ANY file on disk, then stage and commit all file targets as a unified batch!
    if (fixDryRun || fixApply) {
        if (fixApply && (!result.completeness.complete || hasOperationalError)) {
            err << "拒绝应用自动修复（--fix-apply）：当前分析状态为 "
                << analysis::completenessStatusName(result.completeness.status)
                << "，仅完整分析结果允许修改源码。\n";
            return hasOperationalError ? 2 : (requireCompleteAnalysis ? 3 : 2);
        }
        if (fixDryRun && strictIncomplete) {
            err << "严格完整性门禁未通过（状态："
                << analysis::completenessStatusName(result.completeness.status)
                << "），--fix-dry-run 返回退出码 3。\n";
            return hasOperationalError ? 2 : 3;
        }
        if (exportRulesetPath) {
            const auto prof = analysis::buildRulesetFromOptions(optionsSnapshot, optionsSnapshot.standardId);
            std::string saveErr;
            if (!analysis::saveRulesetFile(*exportRulesetPath, prof, &saveErr)) {
                err << saveErr << '\n';
                return 2;
            }
        }
        const auto plan = analysis::buildAutoFixPlan(result);
        std::ostringstream fixOut;
        if (plan.patches.empty()) {
            fixOut << "未发现可安全自动修复的问题。\n";
        } else {
            std::string combinedDiff;
            for (const auto& patch : plan.patches) combinedDiff += patch.unifiedDiff;
            if (fixApply) {
                std::vector<std::string> applyErrs;
                if (!analysis::applyAutoFixPlan(plan, applyErrs)) {
                    for (const auto& e : applyErrs) err << "应用自动修复失败：" << e << '\n';
                    return 2;
                }
                fixOut << "已安全自动修复 " << plan.patches.size() << " 个文件（共 "
                       << plan.totalEdits << " 处修改）：\n" << combinedDiff;
            } else {
                fixOut << "安全自动修复预览（共 " << plan.patches.size() << " 个文件，"
                       << plan.totalEdits << " 处修改，未写入磁盘）：\n" << combinedDiff;
            }
        }
        if (!emitRenderedPayload(fixOut.str())) return 2;
        return hasOperationalError ? 2 : 0;
    }

    // M3-B11: Forbid writing baseline whenever analysis is not complete or errored (check BEFORE any write)!
    if (writeBaselinePath && (!result.completeness.complete || hasOperationalError)) {
        err << "拒绝生成基线文件（--write-baseline）：当前分析状态为 "
            << analysis::completenessStatusName(result.completeness.status)
            << "，仅完整分析结果可写入可信基线。\n";
        std::string diagPayload, diagErr;
        if (renderReportToString(result, diagPayload, diagErr)) {
            (void)emitRenderedPayload(diagPayload);
        }
        return hasOperationalError ? 2 : (requireCompleteAnalysis ? 3 : 2);
    }

    // M3-B03 & M3-B11: Forbid writing protected derived hierarchy XML on strict failure or cancellation!
    if (exportHierarchyXmlPath && (strictIncomplete || hasOperationalError || result.cancelled)) {
        err << "拒绝导出层次结构 XML（--export-hierarchy-xml）：当前分析未满足完整性要求（状态："
            << analysis::completenessStatusName(result.completeness.status) << "）。\n";
        std::string diagPayload, diagErr;
        if (renderReportToString(result, diagPayload, diagErr)) {
            (void)emitRenderedPayload(diagPayload);
        }
        return hasOperationalError ? 2 : 3;
    }

    // Render all enabled payloads in memory first (zero disk writes yet!).
    std::string renderedPayload, renderErr;
    if (!renderReportToString(result, renderedPayload, renderErr)) {
        err << renderErr << '\n';
        return 2;
    }

    std::vector<core::StagedFileWrite> stagedWrites;
    if (exportRulesetPath) {
        const auto prof = analysis::buildRulesetFromOptions(optionsSnapshot, optionsSnapshot.standardId);
        stagedWrites.push_back({"--export-ruleset", *exportRulesetPath,
                                analysis::serializeRulesetFile(*exportRulesetPath, prof)});
    }
    if (writeBaselinePath) {
        stagedWrites.push_back({"--write-baseline", *writeBaselinePath,
                                analysis::serializeBaseline(result, *writeBaselinePath)});
    }
    if (exportHierarchyXmlPath) {
        stagedWrites.push_back({"--export-hierarchy-xml", *exportHierarchyXmlPath,
                                report::renderHierarchyXml(result)});
    }
    if (outputPath) {
        if (!useDiskCache) {
            stagedWrites.push_back({"--output", *outputPath, std::move(renderedPayload)});
        } else {
            stagedWrites.push_back({"--output", *outputPath, renderedPayload});
        }
    }

    // Final write-time re-check across ALL enabled file targets (physical identity, incomplete guard,
    // pairwise alias, and effective write permissions) right before staged batch commit!
    if (!stagedWrites.empty()) {
        bool skipFinalGuard = false;
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
        skipFinalGuard = testCacheTrace.mutantSkipSecondary;
#endif
        if (!skipFinalGuard) {
            if (!checkNamedOutputsAgainstProtected(activeProtectedPaths, true)) {
                return 2;
            }
        }
#if defined(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK)
        if (outputPath) {
            ++testCacheTrace.writeCalls;
            testCacheTrace.events.push_back("atomic_write_called");
        }
#endif
        std::string batchErr;
        if (!core::atomicWriteFilesBatch(stagedWrites, batchErr)) {
            err << "无法写入输出文件：" << batchErr << '\n';
            return 2;
        }
    }
    if (!outputPath) {
        if (!emitRenderedPayload(renderedPayload)) {
            return 2;
        }
    }

    // Determine whether violation/regression gate triggers (independent of strict completeness check)
    bool hasGateViolation = false;
    if (!writeBaselinePath) {
        if (failOnRegression) {
            hasGateViolation = (result.comparison && !result.comparison->added.empty());
        } else if (failOn != "none") {
            const auto rank = [](analysis::Severity severity) {
                switch (severity) {
                case analysis::Severity::Suggestion:
                case analysis::Severity::Info: return 0;
                case analysis::Severity::Warning: return 1;
                case analysis::Severity::Error: return 2;
                case analysis::Severity::Critical: return 3;
                }
                return 4;
            };
            const int threshold = failOn == "info" ? 0 : failOn == "warning" ? 1 :
                                  failOn == "error" ? 2 : 3;
            for (const auto& violation : result.violations) {
                if (rank(violation.severity) >= threshold) { hasGateViolation = true; break; }
            }
        }
    }

    // M3-B03 Exit Code Priority (strictly top-to-bottom: 2 > 3 > 1 > 0):
    int exitCode = 0;
    if (hasOperationalError) {
        exitCode = 2;
        for (const auto& opErr : result.errors) {
            err << "错误：" << opErr << '\n';
        }
    } else if (strictIncomplete) {
        exitCode = 3;
        err << "严格完整性门禁未通过（status="
            << analysis::completenessStatusName(result.completeness.status)
            << "，原因数=" << result.completeness.reasons.size() << "）。\n";
    } else if (hasGateViolation) {
        exitCode = 1;
    } else {
        exitCode = 0;
    }

    // M3-B04 / M3-B-PATCH-01 / C-CR03: Only persist strictly COMPLETE reports with closed dependency discovery
    // to pure-static FPGACACHE6 disk cache, and emit verifiable live execution evidence on stderr!
    bool staticCacheCommitted = false;
    std::size_t staticCacheDepCount = 0;
    if (useDiskCache && diskCacheFingerprint && exitCode != 2 &&
        result.completeness.complete && result.errors.empty() &&
        !result.dependencyDiscoveryIncomplete && !activeDiscoveryIncomplete) {
        analysis::DiskReportCacheEntry entry;
        entry.exitCode = exitCode;
        entry.completenessStatus = std::string(analysis::completenessStatusName(result.completeness.status));
        entry.eligibleForProjectGate = result.completeness.eligibleForProjectGate;
        entry.hasGateViolation = hasGateViolation;
        entry.payload = std::move(renderedPayload);
        std::vector<std::filesystem::path> cacheDeps = result.resolvedIncludes;
        for (const auto& asset : result.resolvedAssetFiles) cacheDeps.push_back(asset);
        entry.dependencies = analysis::buildDiskCacheDependencies(cacheDeps);
        staticCacheDepCount = entry.dependencies.size();
        std::string savedPath;
        std::string saveErr;
        staticCacheCommitted = analysis::trySaveDiskReportCache(
            *cacheDirPath, *diskCacheFingerprint, format, entry, &savedPath, &saveErr);
        if (!savedPath.empty()) staticCacheEntryPath = savedPath;
    }
    emitStaticCacheEvidence(staticCacheEvent, staticCacheReason, true, staticCacheCommitted,
                            staticCacheDepCount, staticCacheEntryPath);
    return exitCode;
}
}
