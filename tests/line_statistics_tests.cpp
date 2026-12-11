#include "analysis/line_statistics.h"
#include "analysis/analyzer.h"
#include "analysis/software_metrics.h"
#include "report/report_writer.h"
#include <iostream>
#include <sstream>

int main() {
    using namespace fpga;
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
    };
    const auto counts = [&](core::HdlLanguage language, const std::string& source,
                            std::size_t total, std::size_t code, std::size_t comment, std::size_t blank) {
        const auto result = analysis::countSourceLines({"test.sv", language, source});
        check(result.lines.total == total && result.lines.code == code &&
              result.lines.comment == comment && result.lines.blank == blank, "physical line classification");
        check(result.lines.total == result.lines.code + result.lines.comment + result.lines.blank,
              "each physical line belongs to exactly one category");
    };
    counts(core::HdlLanguage::Verilog, "", 0, 0, 0, 0);
    counts(core::HdlLanguage::Verilog, "\n", 1, 0, 0, 1);
    counts(core::HdlLanguage::Verilog, "\xEF\xBB\xBF  \n// comment", 2, 0, 1, 1);
    counts(core::HdlLanguage::Verilog, "module a;\nendmodule\n", 2, 2, 0, 0);
    counts(core::HdlLanguage::SystemVerilog,
           "// 中文注释\r\n  \r\n/* block\r\n\r\n end */ logic a; // mixed\r\nendmodule",
           6, 2, 3, 1);
    counts(core::HdlLanguage::SystemVerilog,
           "string s = \"// /* not comment \\\"\";\nwire \\a//b ;\n/*only*/\n/*a*/ // b\n",
           4, 2, 2, 0);
    counts(core::HdlLanguage::SystemVerilog,
           "string s = \"first\\\r\n// continuation\";\r\n// real comment\r\n", 3, 2, 1, 0);
    counts(core::HdlLanguage::Vhdl,
           "-- 注释\n\nreport \"-- with \"\"quotes\"\"\"; -- mixed\nx <= '\"'; -- mixed\n/* start\n\nend */\n",
           7, 2, 4, 1);
    analysis::AnalysisOptions options;
    options.countOnly = true;
    const auto result = analysis::Analyzer(options).analyzeSources({
        {"rtl/a.sv", core::HdlLanguage::SystemVerilog, "// test\nmodule broken"},
        {"rtl/b.vhd", core::HdlLanguage::Vhdl, "-- test\n\nentity broken"}});
    check(result.filesAnalyzed == 2 && result.lineStatistics.total.total == 5 &&
          result.lineStatistics.languages.size() == 2 && result.lineStatistics.files.size() == 2,
          "multiple files aggregate without preprocessing or duplicate counting");
    check(result.violations.empty() && result.structure.empty(), "count-only works on incomplete HDL");
    const auto normal = analysis::Analyzer().analyzeSource(
        {"a.v", core::HdlLanguage::Verilog, "// header\nmodule a;\nendmodule\n"});
    check(normal.lineStatistics.total.total == 3 && normal.lineStatistics.total.comment == 1 &&
          normal.designUnits == 1, "normal lint also includes original source statistics");
    std::ostringstream json, html, csv;
    report::writeJson(result, json); report::writeHtml(result, html); report::writeLineStatisticsCsv(result, csv);
    check(json.str().find("\"total\":5,\"code\":2,\"comment\":2,\"blank\":1") != std::string::npos,
          "JSON exports consistent physical line totals");
    check(html.str().find("逐文件行数") != std::string::npos && html.str().find("rtl/a.sv") != std::string::npos,
          "HTML contains file detail");
    check(csv.str().starts_with("\xEF\xBB\xBF") && csv.str().find("汇总,\"全部 HDL\",2,5,2,2,1") != std::string::npos,
          "CSV is UTF-8 Excel compatible");
    analysis::AnalysisResult escaping;
    escaping.lineStatistics.append({"a,\"b.sv", core::HdlLanguage::SystemVerilog, {1, 1, 0, 0}});
    std::ostringstream escapedCsv;
    report::writeLineStatisticsCsv(escaping, escapedCsv);
    check(escapedCsv.str().find("\"a,\"\"b.sv\"") != std::string::npos, "CSV escapes quotes and commas");

    // Verify all 8 software metrics (代码总行数, 有效行数, 注释率, 总模块数, >1000行模块数, 非顶层最大模块行数, 时钟域, IP核)
    {
        std::string largeSub = "module big_sub(input wire clk_a, input wire rst_n, output reg q);\n";
        for (int i = 0; i < 1005; ++i) {
            largeSub += "  wire w_" + std::to_string(i) + ";\n";
        }
        largeSub += "  always @(posedge clk_a) q <= rst_n;\nendmodule\n";

        std::string topSrc =
            "// top wrapper\n"
            "module top_wrap(input wire clk_a, input wire clk_b, input wire rst_n, output wire q);\n"
            "  big_sub u_big(.clk_a(clk_a), .rst_n(rst_n), .q(q));\n"
            "  BUFG u_bufg(.I(clk_b), .O());\n"
            "  my_custom_ip_v2_1 u_custom(.clk(clk_a));\n"
            "  fifo_gen_wrap u_fifo(.clk(clk_b));\n"
            "endmodule\n";

        std::string ipWrapSrc =
            "// (c) Copyright 2024 Xilinx, Inc.\n"
            "// IP Core: fifo_generator Version: 13.2\n"
            "module fifo_gen_wrap(input wire clk);\n"
            "  reg r;\n"
            "  always @(posedge clk) r <= 1'b0;\n"
            "endmodule\n";

        analysis::AnalysisOptions swOpts;
        swOpts.blackBoxes = {"my_custom_ip_v2_1"};
        const auto swRes = analysis::Analyzer(swOpts).analyzeSources({
            {"rtl/top_wrap.v", core::HdlLanguage::Verilog, topSrc},
            {"rtl/big_sub.v", core::HdlLanguage::Verilog, largeSub},
            {"rtl/fifo_gen_wrap.v", core::HdlLanguage::Verilog, ipWrapSrc},
        });
        const auto sw = analysis::computeSoftwareMetrics(swRes);
        check(sw.totalLines == sw.effectiveLines + sw.commentLines + sw.blankLines,
              "software metrics totalLines == effective + comment + blank");
        check(sw.totalModules == 3, "software metrics counts all 3 HDL modules");
        check(sw.modulesOver1000Lines == 1 && sw.largeModules.size() == 1 &&
              sw.largeModules[0].name == "big_sub",
              "software metrics detects module > 1000 lines");
        check(sw.maxNonTopModuleLines > 1000 && sw.maxNonTopModuleName == "big_sub",
              "software metrics excludes top-level file when computing max module lines");
        check(sw.clockDomains.size() >= 2, "software metrics collects deduplicated clock domains");
        bool foundBufg = false, foundCustom = false, foundFifo = false;
        for (const auto& ip : sw.ipCores) {
            if (ip.name == "BUFG" && ip.type == "商用") foundBufg = true;
            if (ip.name == "my_custom_ip_v2_1" && ip.type == "自研" && ip.version == "v2.1") foundCustom = true;
            if (ip.name == "fifo_gen_wrap" && ip.type == "商用" && ip.version == "v13.2") foundFifo = true;
        }
        check(foundBufg && foundCustom && foundFifo,
              "software metrics classifies commercial/custom IP cores and extracts versions");

        std::ostringstream swJson, swHtml, swCsv;
        report::writeJson(swRes, swJson);
        report::writeHtml(swRes, swHtml);
        report::writeLineStatisticsCsv(swRes, swCsv);
        check(swJson.str().find("\"softwareMetrics\":{") != std::string::npos &&
              swJson.str().find("\"modulesOver1000Lines\":1") != std::string::npos,
              "JSON report includes softwareMetrics");
        check(swHtml.str().find("软件度量信息") != std::string::npos &&
              swHtml.str().find("IP 核明细") != std::string::npos,
              "HTML report includes software metrics and IP core tables");
        check(swCsv.str().find("规模大于 1000 行的模块数") != std::string::npos &&
              swCsv.str().find("fifo_gen_wrap") != std::string::npos,
              "CSV report includes 8 software metrics and IP core rows");
    }
    return failures ? 1 : 0;
}
