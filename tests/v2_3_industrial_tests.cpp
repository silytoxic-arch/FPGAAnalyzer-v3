#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/ruleset_io.h"
#include "core/platform_path.h"
#include "analysis/standard_profiles.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "report/report_writer.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void check(bool condition, const std::string& label) {
    if (!condition) {
        std::cerr << "FAIL: " << label << "\n";
        ++gFailures;
    }
}

void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
}

void testYosysRtlilNetlistEnhancement() {
    // Representative Yosys RTLIL JSON exercising:
    // 1) blackbox module skipped, 2) $dlatch -> GJB10157.7.1.3,
    // 3) $eq width mismatch -> GJB10157.8.1, 4) $add truncation -> GJB10157.9.1.2,
    // 5) $adff + $sdff mixed reset -> GJB10157.6.2.1 & polarity conflict -> GJB10157.6.2.2,
    // 6) $memrd over-wide address -> GJB10157.9.4.8,
    // 7) combinational loop -> GJB10157.7.2.2, 8) multi-driver net -> GJB10157.9.1.1.
    const std::string rtlilJson = R"JSON({
      "modules": {
        "VENDOR_PLL_BB": {
          "attributes": { "blackbox": "00000000000000000000000000000001" },
          "ports": {},
          "cells": {}
        },
        "netlist_dut": {
          "attributes": { "src": "rtl/netlist_dut.v:1.1-80.10" },
          "netnames": {
            "latch_q": { "bits": [10] },
            "loop_a":  { "bits": [20] },
            "loop_b":  { "bits": [21] },
            "multi_y": { "bits": [30] }
          },
          "cells": {
            "$latch_0": {
              "type": "$dlatch",
              "attributes": { "src": "rtl/netlist_dut.v:15.5-17.8" },
              "connections": { "EN": [2], "D": [3], "Q": [10] }
            },
            "$eq_0": {
              "type": "$eq",
              "attributes": { "src": "rtl/netlist_dut.v:22.10-22.25" },
              "connections": { "A": [4,5,6,7,8,9,11,12], "B": [13,14,15,16], "Y": [17] }
            },
            "$add_0": {
              "type": "$add",
              "attributes": { "src": "rtl/netlist_dut.v:28.10-28.25" },
              "connections": { "A": [4,5,6,7,8,9,11,12], "B": [4,5,6,7,8,9,11,12], "Y": [13,14,15,16] }
            },
            "$adff_hi": {
              "type": "$adff",
              "attributes": { "src": "rtl/netlist_dut.v:35.5-37.8" },
              "parameters": { "ARST_POLARITY": "1" },
              "connections": { "CLK": [1], "ARST": [2], "D": [3], "Q": [40] }
            },
            "$adff_lo": {
              "type": "$adff",
              "attributes": { "src": "rtl/netlist_dut.v:40.5-42.8" },
              "parameters": { "ARST_POLARITY": "0" },
              "connections": { "CLK": [1], "ARST": [2], "D": [3], "Q": [41] }
            },
            "$sdff_0": {
              "type": "$sdff",
              "attributes": { "src": "rtl/netlist_dut.v:46.5-48.8" },
              "parameters": { "SRST_POLARITY": "1" },
              "connections": { "CLK": [1], "SRST": [2], "D": [3], "Q": [42] }
            },
            "$memrd_0": {
              "type": "$memrd",
              "attributes": { "src": "rtl/netlist_dut.v:55.5-55.30" },
              "parameters": { "SIZE": 16 },
              "connections": { "ADDR": [50,51,52,53,54,55,56,57], "DATA": [60,61,62,63] }
            },
            "$and_loop1": {
              "type": "$and",
              "attributes": { "src": "rtl/netlist_dut.v:62.5-62.20" },
              "connections": { "A": [21], "B": [2], "Y": [20] }
            },
            "$or_loop2": {
              "type": "$or",
              "attributes": { "src": "rtl/netlist_dut.v:63.5-63.20" },
              "connections": { "A": [20], "B": [3], "Y": [21] }
            },
            "$drv1": {
              "type": "$not",
              "attributes": { "src": "rtl/netlist_dut.v:70.5-70.18" },
              "connections": { "A": [2], "Y": [30] }
            },
            "$drv2": {
              "type": "$not",
              "attributes": { "src": "rtl/netlist_dut.v:71.5-71.18" },
              "connections": { "A": [3], "Y": [30] }
            }
          }
        }
      }
    })JSON";

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    fpga::analysis::AnalysisResult result;
    const auto rep = fpga::analysis::analyzeRtlilJson(rtlilJson, opts, result);

    check(rep.executed, "analyzeRtlilJson executes cleanly");
    check(rep.modulesElaborated == 1, "elaborated 1 whitebox module");
    check(rep.blackboxModules == 1, "identified 1 blackbox module");

    auto hasRule = [&](std::string_view rid) {
        return std::ranges::any_of(result.violations, [&](const auto& v) { return v.ruleId == rid; });
    };
    check(hasRule("GJB10157.7.2.1"), "netlist $dlatch maps to GJB10157.7.2.1");
    check(hasRule("GJB10157.8.1"), "netlist $eq width mismatch maps to GJB10157.8.1");
    check(hasRule("GJB10157.9.1.2"), "netlist $add truncation maps to GJB10157.9.1.2");
    check(hasRule("GJB10157.6.2.1"), "netlist mixed $adff/$sdff maps to GJB10157.6.2.1");
    check(hasRule("GJB10157.6.2.2"), "netlist ARST_POLARITY conflict maps to GJB10157.6.2.2");
    check(hasRule("GJB10157.9.4.8"), "netlist over-wide $memrd maps to GJB10157.9.4.8");
    check(hasRule("GJB10157.7.2.2"), "netlist combinational cycle maps to GJB10157.7.2.2");
    check(hasRule("GJB10157.9.1.1"), "netlist multi-driver net maps to GJB10157.9.1.1");
}

void testRulesetIoAndDecoupledSeverity(const std::filesystem::path& dir) {
    check(fpga::analysis::clauseIdToXmlTag("GJB10157.5.1.1") == "GJB10157_VLOG_5_1_1_NUM",
          "clauseIdToXmlTag converts GJB10157 clause");
    check(fpga::analysis::xmlTagToClauseId("GJB9765_VHDL_4_10_c_NUM") == "GJB9765.4.10.c",
          "xmlTagToClauseId converts GJB9765 tag");

    fpga::analysis::RulesetProfile prof;
    prof.name = "custom_review";
    prof.standardId = "GJB10157-2021";
    prof.rules["GJB10157.5.1.1"] = {false, fpga::analysis::Severity::Suggestion};
    prof.rules["GJB10157.9.1.4"] = {true, fpga::analysis::Severity::Warning};
    prof.rules["GJB9765.4.10.c"] = {true, fpga::analysis::Severity::Error};

    for (const auto& ext : std::vector<std::string>{".toml", ".json", ".xml"}) {
        const auto file = dir / ("ruleset_rt" + ext);
        std::string err;
        check(fpga::analysis::saveRulesetFile(file, prof, &err), "saveRulesetFile succeeds for " + ext);
        const auto loaded = fpga::analysis::loadRulesetFile(file, &err);
        check(loaded.has_value(), "loadRulesetFile succeeds for " + ext);
        if (loaded) {
            check(loaded->rules.contains("GJB10157.5.1.1") && !loaded->rules.at("GJB10157.5.1.1").enabled,
                  ext + " preserves disabled state");
            check(loaded->rules.contains("GJB10157.9.1.4") &&
                      loaded->rules.at("GJB10157.9.1.4").severity == fpga::analysis::Severity::Warning,
                  ext + " preserves decoupled severity override");
        }
    }

    // Verify CLI --ruleset applies custom severity override on real Verilog source
    const auto dut = dir / "rs_dut.v";
    writeFile(dut,
        "module rs_dut(input wire clk, input wire d, output reg q);\n"
        "    always @(posedge clk) q = d;\n"
        "endmodule\n");
    const auto tomlPath = dir / "ruleset_rt.toml";
    const std::string rsStr = tomlPath.string();
    const std::string dutStr = dut.string();
    std::ostringstream out, errStream;
    const std::vector<std::string_view> cliArgs{
        "--standard", "gjb10157", "--ruleset", rsStr, "--format", "json", "--fail-on", "none", dutStr
    };
    const int rc = fpga::cli::run(cliArgs, out, errStream);
    check(rc == 0, "CLI --ruleset exits 0");
    check(out.str().find("\"ruleId\":\"R-10-4\",\"severity\":\"warning\"") != std::string::npos,
          "CLI --ruleset overrides R-10-4 severity from error to warning");
}

void testFactLayersSnippetsAndGjb9765_4_10_g(const std::filesystem::path& dir) {
    // Every single one of the 222 rules must have a non-empty fact layer
    for (const auto& entry : fpga::analysis::standardRuleInventory()) {
        check(!fpga::analysis::standardRuleFactLayer(entry.clauseId).empty(),
              "fact layer non-empty for " + std::string(entry.clauseId));
    }
    const auto [bad, good] = fpga::analysis::findStandardRuleCodeSnippets("GJB10157.7.2.1");
    check(!bad.empty() && !good.empty(), "code snippets present for GJB10157.7.2.1");

    // Positive & Negative test for GJB9765.4.10.g (achieving 222 / 222 = 100% rule test coverage!)
    const auto badVhdl = dir / "gjb9765_4_10_g_bad.vhd";
    writeFile(badVhdl,
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity rst_gen_bad is\n"
        "  port (clk : in std_logic; ext_rst : in std_logic; d : in std_logic; q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of rst_gen_bad is\n"
        "  signal int_rst : std_logic;\n"
        "begin\n"
        "  int_rst <= ext_rst and d;\n"
        "  process(clk, int_rst) begin\n"
        "    if int_rst = '1' then q <= '0';\n"
        "    elsif rising_edge(clk) then q <= d;\n"
        "    end if;\n"
        "  end process;\n"
        "end architecture;\n");

    const auto goodVhdl = dir / "gjb9765_4_10_g_good.vhd";
    writeFile(goodVhdl,
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity rst_gen_good is\n"
        "  port (clk : in std_logic; ext_rst : in std_logic; d : in std_logic; q : out std_logic);\n"
        "end entity;\n"
        "architecture rtl of rst_gen_good is\n"
        "  signal int_rst_raw : std_logic;\n"
        "  signal int_rst_buf : std_logic;\n"
        "begin\n"
        "  int_rst_raw <= ext_rst and d;\n"
        "  u_bufg : BUFG port map (I => int_rst_raw, O => int_rst_buf);\n"
        "  process(clk, int_rst_buf) begin\n"
        "    if int_rst_buf = '1' then q <= '0';\n"
        "    elsif rising_edge(clk) then q <= d;\n"
        "    end if;\n"
        "  end process;\n"
        "end architecture;\n");

    fpga::analysis::AnalysisOptions vhdlOpts;
    vhdlOpts.standardId = "GJB9765-2020";
    vhdlOpts.blackBoxes = {"BUFG"};
    const auto badRes = fpga::analysis::Analyzer(vhdlOpts).analyzePaths({badVhdl});
    const auto goodRes = fpga::analysis::Analyzer(vhdlOpts).analyzePaths({goodVhdl});
    const bool hitBad = std::ranges::any_of(badRes.violations, [](const auto& v) {
        return v.ruleId == "GJB9765.4.10.g";
    });
    const bool hitGood = std::ranges::any_of(goodRes.violations, [](const auto& v) {
        return v.ruleId == "GJB9765.4.10.g";
    });
    check(hitBad, "GJB9765.4.10.g triggers on unbuffered internally generated VHDL async reset");
    check(!hitGood, "GJB9765.4.10.g does not false-trigger when buffered through BUFG");
}

void testWhiteboxBlackboxHierarchyXml(const std::filesystem::path& dir) {
    const auto sub = dir / "sub_wb.v";
    const auto top = dir / "top_wb.v";
    writeFile(sub, "module sub_wb(input wire clk, input wire d, output reg q); always @(posedge clk) q <= d; endmodule\n");
    writeFile(top,
        "module top_wb(input wire clk, input wire d, output wire q);\n"
        "    wire clk_buf;\n"
        "    BUFG u_bb (.I(clk), .O(clk_buf));\n"
        "    sub_wb u_wb (.clk(clk_buf), .d(d), .q(q));\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.blackBoxes = {"BUFG"};
    const auto res = fpga::analysis::Analyzer(opts).analyzePaths({sub, top});
    const auto xml = fpga::report::renderHierarchyXml(res);
    check(xml.find("celltype=\"top_wb\"") != std::string::npos &&
          xml.find("whitebox=\"true\"") != std::string::npos,
          "hierarchy.xml marks top_wb as whitebox");
    check(xml.find("celltype=\"BUFG\"") != std::string::npos &&
          xml.find("blackbox=\"true\"") != std::string::npos,
          "hierarchy.xml marks BUFG instance as blackbox");
    check(xml.find("celltype=\"sub_wb\"") != std::string::npos,
          "hierarchy.xml includes resolved whitebox submodule sub_wb");
}

void testCommentedRtlCodeIgnored(const std::filesystem::path& dir) {
    // 1. Verilog/SV: single-line commented code, block-commented code, and inactive `ifdef 0 block.
    const auto vFile = dir / "commented_code_test.v";
    writeFile(vFile,
        "// File: commented_code_test.v\n"
        "// Author: tester\n"
        "// Description: commented RTL isolation test\n"
        "// History: 2026-12-09 init\n"
        "module commented_code_test(\n"
        "    input wire clk,\n"
        "    input wire d,\n"
        "    output reg q\n"
        ");\n"
        "    // assign long_commented_wire = " + std::string(130, 'a') + ";   \n"
        "    // input rst; // synopsys async_set_reset \"rst\"\n"
        "    // // synopsys sync_set_reset \"rst\"\n"
        "    /*\n"
        "    `define FAKE_CONST 16\n"
        "    `include \"C:/fake/path.vh\"\n"
        "    // synopsys async_set_reset \"rst\"\n"
        "    always @(posedge clk) begin q <= d; q <= ~d; end   \n"
        "    wire " + std::string(130, 'b') + ";\n"
        "    */\n"
        "    always @(posedge clk) begin\n"
        "        q <= d;\n"
        "    end\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions genericOpts;
    genericOpts.enableYosysBackend = false;
    const auto genericRes = fpga::analysis::Analyzer(genericOpts).analyzePaths({vFile});
    const bool anyStyleOnComment = std::ranges::any_of(genericRes.violations, [](const auto& v) {
        return (v.ruleId == "STYLE-001" || v.ruleId == "STYLE-002") && v.line >= 10 && v.line <= 19;
    });
    check(!anyStyleOnComment, "STYLE-001/STYLE-002 ignore commented-out Verilog lines");

    fpga::analysis::AnalysisOptions gjbVOpts;
    gjbVOpts.standardId = "GJB10157-2021";
    gjbVOpts.enableYosysBackend = false;
    const auto gjbVRes = fpga::analysis::Analyzer(gjbVOpts).analyzePaths({vFile});
    const bool anyGjbVOnComment = std::ranges::any_of(gjbVRes.violations, [](const auto& v) {
        return v.line >= 10 && v.line <= 19;
    });
    check(!anyGjbVOnComment, "GJB10157 rules ignore commented-out Verilog code");

    // 2. VHDL: VHDL-2008 /* ... */ block-commented code and -- single-line commented code.
    const auto vhdlFile = dir / "commented_code_test.vhd";
    writeFile(vhdlFile,
        "-- File: commented_code_test.vhd\n"
        "-- Author: tester\n"
        "-- Description: commented VHDL isolation test\n"
        "-- History: 2026-12-09 init\n"
        "library ieee;\n"
        "use ieee.std_logic_1164.all;\n"
        "entity commented_code_test is\n"
        "\tport(\n"
        "\t\tclk_i : in std_logic; -- clock\n"
        "\t\td_i : in std_logic; -- data\n"
        "\t\tq_o : out std_logic -- output\n"
        "\t);\n"
        "end entity;\n"
        "architecture rtl of commented_code_test is\n"
        "begin\n"
        "    -- signal bad_sig:std_logic; q_o<=d_i;   \n"
        "    /*\n"
        "    entity broken_commented_entity is port(a:in bit; b:out bit); end entity;\n"
        "    p_bad: process(clk_i) begin q_o<=d_i; q_o<=not d_i; if(d_i='1') then null; end if; end process;   \n"
        "    " + std::string(100, 'x') + ";\n"
        "    */\n"
        "\tp_main : process(clk_i)\n"
        "\tbegin\n"
        "\t\tif rising_edge(clk_i) then\n"
        "\t\t\tq_o <= d_i;\n"
        "\t\tend if;\n"
        "\tend process;\n"
        "end architecture;\n");

    fpga::analysis::AnalysisOptions gjbVhdlOpts;
    gjbVhdlOpts.standardId = "GJB9765-2020";
    gjbVhdlOpts.enableYosysBackend = false;
    const auto gjbVhdlRes = fpga::analysis::Analyzer(gjbVhdlOpts).analyzePaths({vhdlFile});
    const bool anyVhdlOnComment = std::ranges::any_of(gjbVhdlRes.violations, [](const auto& v) {
        return v.line >= 16 && v.line <= 21;
    });
    check(!anyVhdlOnComment, "GJB9765 rules ignore VHDL -- and /* ... */ commented-out code");
}

void testIncludeMacroAndAttributeFsmCaseWidth(const std::filesystem::path& dir) {
    const auto defFile = dir / "flash_ctrl_define.v";
    const auto ctrlFile = dir / "flash_spi_ctrl.v";
    const auto topFile = dir / "flash_top.v";
    writeFile(defFile,
        "`define STATE_W 8\n"
        "`define IDLE 8'h00\n"
        "`define RDID_WAIT 8'h01\n"
        "`define RDID_ING 8'h02\n");
    writeFile(ctrlFile,
        "`include \"flash_ctrl_define.v\"\n"
        "module flash_spi_ctrl #(\n"
        "    parameter ADDR_WIDTH = 3\n"
        ")(\n"
        "    input wire clk,\n"
        "    input wire rst,\n"
        "    output reg [ADDR_WIDTH-1:0] addr_o\n"
        ");\n"
        "    always @(posedge clk) begin\n"
        "        addr_o <= {ADDR_WIDTH{1'b0}};\n"
        "    end\n"
        "    /***************FSM**********************/\n"
        "    (* fsm_safe_state = \"auto_safe_state\" *)reg [7:0] current_state=`IDLE;\n"
        "    (* fsm_safe_state = \"auto_safe_state\" *)reg [7:0] next_state=`IDLE;\n"
        "    localparam ST2_W = 8;\n"
        "    reg [ST2_W-1:0] aux_state;\n"
        "    always @(posedge clk or posedge rst) begin\n"
        "        if (rst) begin\n"
        "            current_state <= `IDLE;\n"
        "            aux_state <= `IDLE;\n"
        "            addr_o <= {ADDR_WIDTH{1'b0}};\n"
        "        end else begin\n"
        "            current_state <= next_state;\n"
        "            aux_state <= next_state;\n"
        "        end\n"
        "    end\n"
        "    always @(*) begin\n"
        "        if (rst) next_state = `IDLE;\n"
        "        else case (current_state)\n"
        "            `IDLE: next_state = `RDID_WAIT;\n"
        "            `RDID_WAIT: next_state = `RDID_ING;\n"
        "            default: next_state = `IDLE;\n"
        "        endcase\n"
        "    end\n"
        "    always @(*) begin\n"
        "        case (aux_state)\n"
        "            `IDLE: addr_o = {ADDR_WIDTH{1'b0}};\n"
        "            default: addr_o = {ADDR_WIDTH{1'b0}};\n"
        "        endcase\n"
        "    end\n"
        "endmodule\n");
    writeFile(topFile,
        "module flash_top(input wire clk, input wire rst, output wire [3:0] addr_o);\n"
        "    flash_spi_ctrl #(.ADDR_WIDTH(4)) u_ctrl(.clk(clk), .rst(rst), .addr_o(addr_o));\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.enableYosysBackend = false;
    opts.includeDirectories = {dir};
    const auto res = fpga::analysis::Analyzer(opts).analyzePaths({ctrlFile, topFile});
    const bool anyR11_3 = std::ranges::any_of(res.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.9.2.3";
    });
    check(!anyR11_3, "GJB10157.9.2.3 resolves 8-bit FSM state width with `include macros, attributes, and localparam in parameterized modules");
}

void testCacheCorrectnessAndIntegrityP1(const std::filesystem::path& dir) {
    const auto runCli = [](std::initializer_list<std::string> args, std::ostream& out, std::ostream& err) {
        std::vector<std::string> owned(args);
        std::vector<std::string_view> views;
        views.reserve(owned.size());
        for (const auto& s : owned) views.emplace_back(s);
        return fpga::cli::run(views, out, err);
    };

    // P1-1: Same-directory `include "local.vh"` + nested include must invalidate disk cache
    {
        const auto incDir = dir / "p1_inc";
        const auto cacheDir = dir / "p1_inc_cache";
        std::filesystem::create_directories(incDir);
        const auto nestedVh = incDir / "nested.vh";
        const auto localVh = incDir / "local.vh";
        const auto probeV = incDir / "probe.v";
        writeFile(nestedVh, "`define VAL_INIT 1'b0\n");
        writeFile(localVh, "`include \"nested.vh\"\n`define DRV_VAL `VAL_INIT\n");
        writeFile(probeV,
            "module probe(input wire clk, output reg y);\n"
            "  `include \"local.vh\"\n"
            "  always @(posedge clk) y <= `DRV_VAL;\n"
            "endmodule\n");

        std::ostringstream out1, err1;
        const int rc1 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(probeV)
        }, out1, err1);
        check(rc1 == 0, "P1-1 initial cached CLI run succeeds");
        check(out1.str().find("\"ruleId\":\"R-10-2\",\"severity\":") == std::string::npos,
              "P1-1 initial run has 0 R-10-2 violations");

        // Modify nested same-directory header to trigger width mismatch (1-bit <= 8-bit)
        writeFile(nestedVh, "`define VAL_INIT 8'hff\n");
        std::ostringstream out2, err2;
        const int rc2 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(probeV)
        }, out2, err2);
        check(rc2 == 0, "P1-1 second CLI run after nested same-dir include edit succeeds");
        check(out2.str().find("\"ruleId\":\"R-10-2\",\"severity\":") != std::string::npos,
              "P1-1 editing nested same-dir include invalidates disk cache and reports R-10-2");
    }

    // P1-1b: Higher-priority CWD shadow header must invalidate disk cache (matching vendorpp CWD -> parent -> -I order)
    {
        const auto shadowBase = dir / "p1_shadow";
        const auto srcDir = shadowBase / "src";
        const auto runCwd = shadowBase / "run_cwd";
        const auto cacheDir = shadowBase / "cache";
        std::filesystem::create_directories(srcDir);
        std::filesystem::create_directories(runCwd);

        const auto srcLocalVh = srcDir / "local.vh";
        const auto srcProbeV = srcDir / "probe.v";
        const auto cwdShadowVh = runCwd / "local.vh";
        writeFile(srcLocalVh, "`define DRV_VAL 8'hff\n");
        writeFile(srcProbeV,
            "module probe(input wire clk, output reg y);\n"
            "  `include \"local.vh\"\n"
            "  always @(posedge clk) y <= `DRV_VAL;\n"
            "endmodule\n");

        const auto savedCwd = std::filesystem::current_path();
        struct CwdGuard {
            std::filesystem::path prev;
            ~CwdGuard() {
                std::error_code ec;
                std::filesystem::current_path(prev, ec);
            }
        } cwdGuard{savedCwd};
        std::filesystem::current_path(runCwd);

        // 1. Prime cache: no local.vh in CWD -> resolves src/local.vh (8'hff -> R-10-2)
        std::ostringstream out1, err1;
        const int rc1 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(srcProbeV)
        }, out1, err1);
        check(rc1 == 0 && out1.str().find("\"ruleId\":\"R-10-2\",\"severity\":") != std::string::npos,
              "P1-1b initial cached run resolves src/local.vh and reports R-10-2");

        // 2. Create higher-priority same-name header in CWD -> must invalidate cache and drop R-10-2
        writeFile(cwdShadowVh, "`define DRV_VAL 1'b0\n");
        std::ostringstream out2, err2;
        const int rc2 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(srcProbeV)
        }, out2, err2);
        check(rc2 == 0 && out2.str().find("\"ruleId\":\"R-10-2\",\"severity\":") == std::string::npos,
              "P1-1b adding higher-priority CWD shadow header invalidates disk cache and clears R-10-2");

        // 3. Remove CWD shadow header -> reverts cleanly to src/local.vh and reports R-10-2 again
        std::error_code rmEc;
        std::filesystem::remove(cwdShadowVh, rmEc);
        std::ostringstream out3, err3;
        const int rc3 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(srcProbeV)
        }, out3, err3);
        check(rc3 == 0 && out3.str().find("\"ruleId\":\"R-10-2\",\"severity\":") != std::string::npos,
              "P1-1b removing CWD shadow header restores src/local.vh and reports R-10-2 again");
    }

    // P1-2: In-process incremental cache must reflect cross-file macro propagation
    {
        fpga::analysis::IncrementalAnalysisCache::global().clear();
        const auto macroDir = dir / "p1_macro";
        std::filesystem::create_directories(macroDir);
        const auto fileA = macroDir / "a_defs.v";
        const auto fileB = macroDir / "b_user.v";
        writeFile(fileA, "`define USE_A 1\n");
        writeFile(fileB,
            "module b_user(input wire a, input wire b, output wire y);\n"
            "`ifdef USE_A\n"
            "  assign y = a & b;\n"
            "`else\n"
            "  assign y = b;\n"
            "`endif\n"
            "endmodule\n");

        fpga::analysis::AnalysisOptions incOpts;
        incOpts.enableIncrementalCache = true;
        const auto res1 = fpga::analysis::Analyzer(incOpts).analyzePaths({fileA, fileB});
        const bool unused1 = std::ranges::any_of(res1.violations, [](const auto& v) {
            return v.ruleId == "RTL-UNUSED-INPUT-PORT";
        });
        check(!unused1, "P1-2 initial run uses input a when USE_A is defined in A");

        // Modify only A so B no longer uses input a
        writeFile(fileA, "// USE_A removed\n");
        const auto res2 = fpga::analysis::Analyzer(incOpts).analyzePaths({fileA, fileB});
        const bool unused2 = std::ranges::any_of(res2.violations, [](const auto& v) {
            return v.ruleId == "RTL-UNUSED-INPUT-PORT";
        });
        check(unused2, "P1-2 editing cross-file macro in A invalidates B in incremental cache and reports RTL-UNUSED-INPUT-PORT");
        fpga::analysis::IncrementalAnalysisCache::global().clear();
    }

    // P1-3: Disk cache must never skip explicit --export-hierarchy-xml artifact
    {
        const auto xmlDir = dir / "p1_xml";
        const auto cacheDir = dir / "p1_xml_cache";
        std::filesystem::create_directories(xmlDir);
        const auto src = xmlDir / "top_xml.v";
        const auto hxml = xmlDir / "out_hierarchy.xml";
        writeFile(src, "module top_xml(input wire clk, output reg q); always @(posedge clk) q <= 1'b0; endmodule\n");

        std::ostringstream out1, err1;
        const int rc1 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(src)
        }, out1, err1);
        check(rc1 == 0, "P1-3 prime JSON disk cache succeeds");

        std::ostringstream out2, err2;
        const int rc2 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            "--export-hierarchy-xml", fpga::core::pathToUtf8(hxml),
            fpga::core::pathToUtf8(src)
        }, out2, err2);
        check(rc2 == 0 && std::filesystem::exists(hxml) && std::filesystem::file_size(hxml) > 20,
              "P1-3 --export-hierarchy-xml always generates XML file even with warm --cache-dir");
    }

    // P1-4: Truncated/corrupted disk cache payload must be rejected and healed
    {
        const auto corDir = dir / "p1_corrupt";
        const auto cacheDir = dir / "p1_corrupt_cache";
        std::filesystem::create_directories(corDir);
        const auto src = corDir / "cor.v";
        writeFile(src, "module cor(input wire clk, output reg q); always @(posedge clk) q <= 1'b0; endmodule\n");

        std::ostringstream out1, err1;
        const int rc1 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(src)
        }, out1, err1);
        check(rc1 == 0 && out1.str().find("\"schemaVersion\":5") != std::string::npos,
              "P1-4 initial disk cache produces valid JSON");

        // Corrupt cache file by truncating payload after header to a single '{'
        bool corruptedOne = false;
        for (const auto& ent : std::filesystem::directory_iterator(cacheDir)) {
            if (ent.path().extension() == ".cache") {
                std::ifstream in(ent.path(), std::ios::binary);
                std::string header;
                for (int i = 0; i < 6; ++i) {
                    std::string line;
                    std::getline(in, line);
                    header += line + "\n";
                }
                in.close();
                writeFile(ent.path(), header + "{");
                corruptedOne = true;
            }
        }
        check(corruptedOne, "P1-4 located and truncated disk cache payload");

        std::ostringstream out2, err2;
        const int rc2 = runCli({
            "--standard", "gjb10157", "--format", "json",
            "--fail-on", "none", "--cache-dir", fpga::core::pathToUtf8(cacheDir),
            fpga::core::pathToUtf8(src)
        }, out2, err2);
        check(rc2 == 0 && out2.str().find("\"schemaVersion\":5") != std::string::npos &&
              out2.str() != "{",
              "P1-4 truncated disk cache is rejected and re-analyzed cleanly");
    }

    // Key completeness: Yosys toggle, header/keyword policies, FSM priority, and inputOrdinal must change cache keys
    {
        const auto keyDir = dir / "p1_keys";
        std::filesystem::create_directories(keyDir);
        const auto src = keyDir / "k.v";
        writeFile(src, "module k(input wire clk); endmodule\n");
        const fpga::core::SourceFile sf(src, fpga::core::HdlLanguage::Verilog, "module k(input wire clk); endmodule\n");

        fpga::analysis::AnalysisOptions base;
        base.standardId = "GJB10157-2021";
        const auto diskBase = fpga::analysis::computeProjectDiskFingerprint({src}, base, "json", "none", false, std::nullopt, std::nullopt);
        const auto memBase = fpga::analysis::computeFileCacheKey(sf, base, nullptr, 0);

        auto optYosys = base; optYosys.enableYosysBackend = true;
        const auto diskYosys = fpga::analysis::computeProjectDiskFingerprint({src}, optYosys, "json", "none", false, std::nullopt, std::nullopt);
        check(diskBase && diskYosys && *diskBase != *diskYosys, "Disk cache key encodes enableYosysBackend");

        auto optHeader = base; optHeader.verilogHeaderPolicy.configurationKnown = true;
        const auto diskHeader = fpga::analysis::computeProjectDiskFingerprint({src}, optHeader, "json", "none", false, std::nullopt, std::nullopt);
        const auto memHeader = fpga::analysis::computeFileCacheKey(sf, optHeader, nullptr, 0);
        check(diskBase && diskHeader && *diskBase != *diskHeader && memBase != memHeader,
              "Disk and memory cache keys encode verilogHeaderPolicy");

        auto optKw = base; optKw.verilogKeywordPolicy = fpga::analysis::Gjb10157DocumentedKeywordPolicy;
        const auto diskKw = fpga::analysis::computeProjectDiskFingerprint({src}, optKw, "json", "none", false, std::nullopt, std::nullopt);
        const auto memKw = fpga::analysis::computeFileCacheKey(sf, optKw, nullptr, 0);
        check(diskBase && diskKw && *diskBase != *diskKw && memBase != memKw,
              "Disk and memory cache keys encode verilogKeywordPolicy");

        const auto memOrd1 = fpga::analysis::computeFileCacheKey(sf, base, nullptr, 1);
        check(memBase != memOrd1, "Memory cache key encodes source inputOrdinal");
    }
}

} // namespace

int main() {
    const auto root = std::filesystem::temp_directory_path() / "fpga_v2_3_industrial_tests";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    testYosysRtlilNetlistEnhancement();
    testRulesetIoAndDecoupledSeverity(root);
    testFactLayersSnippetsAndGjb9765_4_10_g(root);
    testWhiteboxBlackboxHierarchyXml(root);
    testCommentedRtlCodeIgnored(root);
    testIncludeMacroAndAttributeFsmCaseWidth(root);
    testCacheCorrectnessAndIntegrityP1(root);

    std::filesystem::remove_all(root, ec);
    if (gFailures != 0) {
        std::cerr << gFailures << " v2.3 industrial check(s) failed.\n";
        return 1;
    }
    return 0;
}
