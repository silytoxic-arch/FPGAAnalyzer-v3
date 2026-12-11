#include "analysis/analyzer.h"
#include "analysis/report_diff.h"
#include "analysis/ruleset_io.h"
#include "analysis/yosys_backend.h"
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
          "Rust FFI ABI version must equal expected version 1");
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
    v.file = std::filesystem::path("rtl/时钟模块.v");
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
}

} // namespace

int main() {
    testRustAbiAndUnicodeReportDiff();
    testRustJsonRulesetArbitraryFormatting();
    testYosysVirtualNodeCombinationalLoop();
    if (gFailures > 0) {
        std::cerr << gFailures << " V3 Rust kernel / optimization check(s) failed.\n";
        return 1;
    }
    std::cout << "All V3 Rust kernel & optimization tests passed.\n";
    return 0;
}
