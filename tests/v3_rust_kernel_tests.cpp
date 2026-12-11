#include "analysis/analyzer.h"
#include "analysis/line_statistics.h"
#include "analysis/native_comparison_bits.h"
#include "analysis/native_multiplicative_bits.h"
#include "analysis/native_reduction_bits.h"
#include "analysis/native_shift_bits.h"
#include "analysis/report_diff.h"
#include "analysis/ruleset_io.h"
#include "analysis/verilog_header_policy.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

void testRustAbiAndUnicodeReportDiff() {
#if defined(FPGA_HAS_RUST_KERNEL)
    check(fpga_rust_abi_version() == kFpgaRustExpectedAbiVersion,
          "Rust FFI ABI version must equal expected version 3");
#endif
    // Exact Unicode escape regression case reproduced in V3.0.0:
    // Same report serialized with UTF-8 Chinese vs \uXXXX escapes must yield 0 regression.
    const std::string utf8Report = R"({
        "schemaVersion": 5,
        "violations": [
            {
                "ruleId": "A-1-1",
                "severity": "info",
                "file": "rtl/时钟模块.v",
                "line": 1,
                "message": "建议采用标准文件头。"
            }
        ]
    })";
    const std::string escapedReport = R"({
        "schemaVersion": 5,
        "violations": [
            {
                "ruleId": "A-1-1",
                "severity": "info",
                "file": "rtl/\u65f6\u949f\u6a21\u5757.v",
                "line": 1,
                "message": "\u5efa\u8bae\u91c7\u7528\u6807\u51c6\u6587\u4ef6\u5934\u3002"
            }
        ]
    })";

    const auto a = fpga::analysis::parsePreviousJsonReportText(utf8Report);
    const auto b = fpga::analysis::parsePreviousJsonReportText(escapedReport);
    check(a.errors.empty(), "UTF-8 report parses cleanly");
    check(b.errors.empty(), "Unicode-escaped report parses cleanly");
    check(a.violations.size() == 1 && b.violations.size() == 1,
          "Both reports yield 1 violation");
    if (a.violations.size() == 1 && b.violations.size() == 1) {
        check(a.violations[0].message == b.violations[0].message,
              "Unicode-escaped message decodes identically to UTF-8");
        check(a.violations[0].file == b.violations[0].file,
              "Unicode-escaped file decodes identically to UTF-8");
    }

    fpga::analysis::AnalysisResult current;
    fpga::analysis::Violation v;
    v.ruleId = "A-1-1";
    v.severity = fpga::analysis::Severity::Info;
    v.file = fpga::core::pathFromUtf8("rtl/时钟模块.v");
    v.line = 1;
    v.message = "建议采用标准文件头。";
    current.violations.push_back(v);

    const auto diff = fpga::analysis::compareWithPreviousReport(current, b.violations, "prev.json");
    check(diff.added.empty(), "Unicode-escaped baseline must not cause false added regressions");
    check(diff.fixed.empty(), "Unicode-escaped baseline must not cause false fixed deltas");
    check(diff.unchangedCount == 1, "Unicode-escaped baseline must match as 1 unchanged issue");
}

void testRustJsonRulesetArbitraryFormatting() {
    const auto tmpFile = std::filesystem::temp_directory_path() / "fpga_v3_rust_ruleset_test.json";
    {
        std::ofstream out(tmpFile, std::ios::binary);
        out << "{\n"
            << "  \"name\"   :   \"\\u519b\\u7528\\u6807\\u51c6\\u6a21\\u677f\",\n"
            << "  \"standard\" : \"GJB10157-2021\",\n"
            << "  \"mandatoryOnly\"\n"
            << "      :\n"
            << "      true,\n"
            << "  \"rules\" : {\n"
            << "    \"R-2-1\" : {\n"
            << "      \"enabled\"   :   false,\n"
            << "      \"severity\"  :   \"warning\"\n"
            << "    }\n"
            << "  }\n"
            << "}\n";
    }
    const auto loaded = fpga::analysis::loadRulesetFile(tmpFile);
    std::error_code ec;
    std::filesystem::remove(tmpFile, ec);

    check(loaded.has_value(), "Arbitrarily formatted & Unicode-escaped JSON ruleset loads cleanly");
    if (loaded) {
        check(loaded->name == "军用标准模板", "JSON ruleset Unicode name decoded");
        check(loaded->standardId == "GJB10157-2021", "JSON ruleset standard preserved");
        check(loaded->mandatoryOnly, "JSON ruleset multiline mandatoryOnly=true parsed");
        const auto it = loaded->rules.find("GJB10157.5.2.1");
        check(it != loaded->rules.end(), "R-2-1 resolved to canonical GJB10157.5.2.1");
        if (it != loaded->rules.end()) {
            check(!it->second.enabled, "R-2-1 enabled=false parsed despite extra whitespace");
            check(it->second.severity == fpga::analysis::Severity::Warning,
                  "R-2-1 severity override parsed");
        }
    }
}

void testYosysVirtualNodeCombinationalLoop() {
    // Wide multi-bit combinational cell ($add) forming a true combinational loop
    // verifies that O(O + I) virtual cell junction nodes preserve exact cycle detection.
    const std::string rtlilJson = R"({
        "modules": {
            "loop_mod": {
                "attributes": { "src": "loop.v:1.1-10.10" },
                "netnames": {
                    "loop_sig": { "bits": [2, 3, 4, 5] }
                },
                "cells": {
                    "$add$1": {
                        "type": "$add",
                        "attributes": { "src": "loop.v:5.5-5.20" },
                        "port_directions": { "A": "input", "B": "input", "Y": "output" },
                        "connections": {
                            "A": [2, 3, 4, 5],
                            "B": [6, 7, 8, 9],
                            "Y": [2, 3, 4, 5]
                        }
                    }
                }
            }
        }
    })";
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::AnalysisResult res;
    const auto rep = fpga::analysis::analyzeRtlilJson(rtlilJson, opts, res);
    check(rep.executed, "Yosys RTLIL JSON analysis executed");
    bool foundLoop = false;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB10157.7.2.2" || v.ruleId == "RTL-COMBINATIONAL-LOOP") {
            foundLoop = true;
            break;
        }
    }
    check(foundLoop, "Virtual cell-node bipartite graph detects multi-bit combinational loop");

    // Verify Unicode-escaped src path in Yosys RTLIL JSON decodes properly via Rust serde_json
    const std::string unicodeRtlil = R"({
        "modules": {
            "clk_mod": {
                "attributes": { "src": "rtl/\u65f6\u949f\u6a21\u5757.v:1.1-10.1" },
                "netnames": { "q": { "bits": [2] } },
                "cells": {
                    "$dlatch$1": {
                        "type": "$dlatch",
                        "attributes": { "src": "rtl/\u65f6\u949f\u6a21\u5757.v:6.3-6.15" },
                        "connections": { "D": [3], "EN": [4], "Q": [2] }
                    }
                }
            }
        }
    })";
    fpga::analysis::AnalysisResult ures;
    const auto urep = fpga::analysis::analyzeRtlilJson(unicodeRtlil, opts, ures);
    check(urep.executed && ures.violations.size() == 1, "Unicode Yosys RTLIL JSON yields 1 latch finding");
    if (!ures.violations.empty()) {
        check(fpga::core::pathToGenericUtf8(ures.violations[0].file) == "rtl/时钟模块.v",
              "Yosys RTLIL Unicode-escaped src path decodes to UTF-8");
    }
}

void testRustBits4096AndTarjanGraph() {
    // 256-bit exact multiply -> divide round-trip via Rust fpga_bits limb kernel
    std::vector<std::int64_t> a(256, 0);
    a[200] = 1; a[3] = 1; a[0] = 1; // 2^200 + 9
    std::vector<std::int64_t> b(256, 0);
    b[2] = 1; b[0] = 1; // 5
    const auto prod = fpga::analysis::detail::nativeMultiplicativeBits(a, b, '*', false);
    check(prod.has_value(), "256-bit Rust multiply succeeds");
    if (prod) {
        const auto quot = fpga::analysis::detail::nativeMultiplicativeBits(*prod, b, '/', false);
        const auto rem = fpga::analysis::detail::nativeMultiplicativeBits(*prod, b, '%', false);
        check(quot.has_value() && *quot == a, "256-bit Rust divide recovers exact dividend");
        check(rem.has_value() && std::all_of(rem->begin(), rem->end(), [](auto x) { return x == 0; }),
              "256-bit Rust modulo is exact zero");
    }

    // 4096-bit signed negative division (-16 / 4 = -4)
    std::vector<std::int64_t> bigNeg(4096, 1);
    bigNeg[0] = 0; bigNeg[1] = 0; bigNeg[2] = 0; bigNeg[3] = 0; // -16
    std::vector<std::int64_t> four(4096, 0);
    four[2] = 1; // 4
    const auto bigQ = fpga::analysis::detail::nativeMultiplicativeBits(bigNeg, four, '/', true);
    check(bigQ.has_value() && (*bigQ)[0] == 0 && (*bigQ)[1] == 0 && (*bigQ)[2] == 1 && (*bigQ)[4095] == 1,
          "4096-bit signed negative division via Rust limb kernel is exact");

#if defined(FPGA_HAS_RUST_KERNEL)
    // Iterative Tarjan SCC + cycle detection FFI test (self-loop 0->0 + mutual 1<->2)
    const std::uint32_t froms[] = {0, 1, 2, 3};
    const std::uint32_t tos[] = {0, 2, 1, 1};
    const fpga::rust::GraphCyclesPtr cyc(fpga_rust_find_graph_cycles(4, froms, tos, 4));
    check(cyc && cyc->cycles && cyc->cycles_len == 2, "Rust Tarjan graph finds exact 2 cycles");
#endif
}

void testRustFileEngineBatchAndDifferential() {
#if defined(FPGA_HAS_RUST_KERNEL)
    const std::string verilogSrc =
        "\xEF\xBB\xBF// Author: Alice\r\n"
        "/* block comment\r\n"
        "   still comment */\r\n"
        "\r\n"
        "module top_test; // inline comment\r\n"
        "  wire \\esc//notcomment = 1'b0;\r\n"
        "  localparam S = \"http://example.com /* not comment */\";\r\n"
        "  wire " + std::string(78, 'a') + " = 1'b1;\r\n"
        "  wire short_ok; // " + std::string(100, 'c') + "\r\n"
        "endmodule\r\n";

    const std::string vhdlSrc =
        "-- Header comment\n"
        "/* VHDL-2008 block\n"
        "   comment */\n"
        "entity e is end entity;\n";

    const auto vlStats = fpga::analysis::countSourceLines({"top_test.v", fpga::core::HdlLanguage::Verilog, verilogSrc});
    check(vlStats.lines.total == 10, "Rust countSourceLines Verilog total==10");
    check(vlStats.lines.code == 6, "Rust countSourceLines Verilog code==6");
    check(vlStats.lines.comment == 3, "Rust countSourceLines Verilog comment==3");
    check(vlStats.lines.blank == 1, "Rust countSourceLines Verilog blank==1");

    const auto vhStats = fpga::analysis::countSourceLines({"e.vhd", fpga::core::HdlLanguage::Vhdl, vhdlSrc});
    check(vhStats.lines.total == 4 && vhStats.lines.code == 1 && vhStats.lines.comment == 3 && vhStats.lines.blank == 0,
          "Rust countSourceLines VHDL-2008 exact match");

    // Batch FFI call across both files in ONE crossing
    FpgaFileBatchInputC batchInputs[2] = {
        {reinterpret_cast<const std::uint8_t*>(verilogSrc.data()), verilogSrc.size(), 0, 1, 80},
        {reinterpret_cast<const std::uint8_t*>(vhdlSrc.data()), vhdlSrc.size(), 2, 0, 80},
    };
    const fpga::rust::BatchFileResultPtr batchRes(fpga_rust_analyze_files_batch(batchInputs, 2));
    check(batchRes && batchRes->items && batchRes->items_len == 2, "Batch FFI returns 2 items");
    if (batchRes && batchRes->items && batchRes->items_len == 2) {
        const auto& b0 = batchRes->items[0];
        check(b0.line_counts.total == 10 && b0.line_counts.code == 6, "Batch Verilog line counts match");
        check(b0.long_lines_len == 1 && b0.long_lines[0].line == 8 && b0.long_lines[0].needs_acp_check == 0,
              "Batch long-line rule flags exact line 8 while ignoring 100-char comment on line 9");
        const auto& b1 = batchRes->items[1];
        check(b1.line_counts.total == 4 && b1.line_counts.comment == 3, "Batch VHDL line counts match");
    }

    // Header policy via Rust FFI
    fpga::analysis::VerilogHeaderPolicy pol;
    pol.configurationKnown = true;
    pol.requirements = {{"Author", false}, {"Revision", false}};
    const auto hres = fpga::analysis::evaluateVerilogHeaderPolicy(
        {"top_test.v", fpga::core::HdlLanguage::Verilog, "// Author: Alice\nmodule top_test; endmodule\n"},
        2, pol);
    check(hres.status == fpga::analysis::VerilogHeaderPolicyStatus::Complete, "Rust header policy status Complete");
    check(!hres.missingHeader && hres.missingKeywords.size() == 1 && hres.missingKeywords[0] == "Revision",
          "Rust header policy reports exact missing keyword Revision");
#endif
}

} // namespace

int main() {
    testRustAbiAndUnicodeReportDiff();
    testRustJsonRulesetArbitraryFormatting();
    testYosysVirtualNodeCombinationalLoop();
    testRustFileEngineBatchAndDifferential();
    testRustBits4096AndTarjanGraph();
    if (gFailures > 0) {
        std::cerr << gFailures << " V3 Rust kernel / optimization check(s) failed.\n";
        return 1;
    }
    std::cout << "All V3 Rust kernel & optimization tests passed.\n";
    return 0;
}
