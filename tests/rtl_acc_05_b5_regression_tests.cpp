#include "analysis/analyzer.h"
#include "report/report_writer.h"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

fpga::analysis::AnalysisResult runSingle(const std::string& code,
                                         fpga::core::HdlLanguage lang,
                                         const std::string& standardId,
                                         const std::string& filename) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = standardId;
    fpga::analysis::Analyzer analyzer(opts);
    fpga::core::SourceFile src(std::filesystem::path(filename), lang, code);
    return analyzer.analyzeSources({src});
}

std::size_t countRule(const fpga::analysis::AnalysisResult& res,
                      const std::string& internalId,
                      const std::string& publicId,
                      std::size_t line = 0) {
    std::size_t n = 0;
    for (const auto& v : res.violations) {
        if ((v.ruleId == internalId || v.ruleId == publicId) && (line == 0 || v.line == line)) {
            ++n;
        }
    }
    return n;
}

} // namespace

int main() {
    // 1. G01: Separation between A-7-1 (mixed latch + comb) and R-7-1 (latch)
    //    Clean dead-on-exit concat temp => 0 A-7-1 and 0 R-7-1
    {
        const std::string cleanCode =
            "module g01_clean(input wire en, input wire [3:0] a, input wire [3:0] b, output reg [3:0] y, output reg z);\n"
            "  reg ovf;\n"
            "  always @* begin\n"
            "    y = a;\n"
            "    z = 1'b0;\n"
            "    if (en) begin\n"
            "      {ovf, y} = a + b;\n"
            "      if (ovf) z = 1'b1;\n"
            "    end\n"
            "  end\n"
            "endmodule\n";
        const auto res = runSingle(cleanCode, fpga::core::HdlLanguage::Verilog, "GJB10157-2021", "g01_clean.v");
        check(countRule(res, "GJB10157.7.2.3", "A-7-1") == 0, "G01 clean dead-on-exit temp has 0 A-7-1");
        check(countRule(res, "GJB10157.7.2.1", "R-7-1") == 0, "G01 clean dead-on-exit temp has 0 R-7-1");
    }
    //    Active-branch live incomplete latch => hits BOTH R-7-1 (on live latch) and A-7-1 (on comb targets) separately!
    {
        const std::string mixedCode =
            "module g01_mixed(input wire en, input wire [3:0] a, input wire [3:0] b, output reg [3:0] y, output reg z, output reg live_l);\n"
            "  always @* begin\n"
            "    y = a;\n"
            "    z = 1'b0;\n"
            "    if (en) begin\n"
            "      y = b;\n"
            "      live_l = 1'b1;\n"
            "    end\n"
            "  end\n"
            "endmodule\n";
        const auto res = runSingle(mixedCode, fpga::core::HdlLanguage::Verilog, "GJB10157-2021", "g01_mixed.v");
        check(countRule(res, "GJB10157.7.2.1", "R-7-1") >= 1, "G01 active-branch live latch hits R-7-1");
        check(countRule(res, "GJB10157.7.2.3", "A-7-1") >= 2, "G01 co-resident comb targets hit A-7-1");
    }

    // 2. G03: Strict separation of A-14-13 (same-line multi-statement) vs A-14-14 (same-line port map)
    //    and silence on formal-parameter lists
    {
        const std::string formalOnly =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "package p_formal is\n"
            "  function f(a : std_logic; b : std_logic; c : std_logic) return std_logic;\n"
            "end package;\n";
        const auto res = runSingle(formalOnly, fpga::core::HdlLanguage::Vhdl, "GJB9765-2020", "p_formal.vhd");
        check(countRule(res, "GJB9765.4.14.d.2", "A-14-13", 4) == 0, "G03 formal parameter list is silent on A-14-13");
        check(countRule(res, "GJB9765.4.14.d.3", "A-14-14", 4) == 0, "G03 formal parameter list is silent on A-14-14");
    }
    {
        const std::string multiStmtOnly =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity m_only is\n"
            "  port(a, b : in std_logic; y, z : out std_logic);\n"
            "end entity;\n"
            "architecture rtl of m_only is\n"
            "begin\n"
            "  y <= a; z <= b;\n"
            "end architecture;\n";
        const auto res = runSingle(multiStmtOnly, fpga::core::HdlLanguage::Vhdl, "GJB9765-2020", "m_only.vhd");
        check(countRule(res, "GJB9765.4.14.d.2", "A-14-13", 8) == 1, "G03 multi-statement hits A-14-13 at line 8");
        check(countRule(res, "GJB9765.4.14.d.3", "A-14-14") == 0, "G03 multi-statement does NOT hit A-14-14");
    }
    {
        const std::string portMapOnly =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity sub_x is\n"
            "  port(p1 : in std_logic; p2 : out std_logic);\n"
            "end entity;\n"
            "entity pm_only is\n"
            "  port(a : in std_logic; y : out std_logic);\n"
            "end entity;\n"
            "architecture rtl of pm_only is\n"
            "begin\n"
            "  u0: sub_x port map(\n"
            "    p1 => a, p2 => y\n"
            "  );\n"
            "end architecture;\n";
        const auto res = runSingle(portMapOnly, fpga::core::HdlLanguage::Vhdl, "GJB9765-2020", "pm_only.vhd");
        check(countRule(res, "GJB9765.4.14.d.2", "A-14-13") == 0, "G03 port-map-only does NOT hit A-14-13");
        check(countRule(res, "GJB9765.4.14.d.3", "A-14-14", 12) == 1, "G03 port-map-only hits A-14-14 at line 12");
    }

    // 3. G03: Physical UTF-8 byte column parity between AnalysisResult and SARIF 2.1.0
    {
        const std::string utf8Vhdl =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity utf8_sarif is\n"
            "  port(a, b : in integer; q : out integer);\n"
            "end entity;\n"
            "architecture rtl of utf8_sarif is\n"
            "  constant s : string := \"中文\";\n"
            "begin\n"
            "  p0: process(a, b) begin\n"
            "    if s = \"中文\" then q <= a+b; end if;\n"
            "  end process;\n"
            "end architecture;\n";
        const auto res = runSingle(utf8Vhdl, fpga::core::HdlLanguage::Vhdl, "GJB9765-2020", "utf8_sarif.vhd");
        bool foundA1411Col32 = false;
        for (const auto& v : res.violations) {
            if ((v.ruleId == "GJB9765.4.14.c.3" || v.ruleId == "A-14-11") && v.line == 10 && v.column == 32) {
                foundA1411Col32 = true;
            }
        }
        check(foundA1411Col32, "G03 UTF-8 physical byte col 32 preserved in AnalysisResult");
        std::ostringstream sarif;
        fpga::report::writeSarif(res, sarif);
        const auto sarifStr = sarif.str();
        check(sarifStr.find("\"startLine\":10,\"startColumn\":32") != std::string::npos,
              "G03 UTF-8 physical byte col 32 preserved identically in SARIF region");
    }

    if (gFailures > 0) {
        std::cerr << "rtl_acc_05_b5_regression_tests FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "rtl_acc_05_b5_regression_tests PASSED (all G01/G03 separation & SARIF coordinate checks).\n";
    return 0;
}
