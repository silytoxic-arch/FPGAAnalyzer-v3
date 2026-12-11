#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/auto_fixer.h"
#include "analysis/standard_profiles.h"
#include "analysis/waiver_store.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "project/constraints.h"
#include "project/eda_project_importer.h"
#include "report/problem_descriptions.h"
#include "report/report_writer.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* msg) {
    if (!condition) {
        std::cerr << "FAIL: " << msg << '\n';
        ++failures;
    }
}

void writeTextFile(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string readTextFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void testTimingConstraintsAndCdc(const std::filesystem::path& dir) {
    // 1. Parse XDC with generated clock, async clock groups, false path, and a conflict
    const std::string xdcText = R"(
create_clock -name sys_clk -period 10.0 [get_ports clk_a]
create_generated_clock -name div_clk -source [get_ports clk_a] -divide_by 2 [get_ports clk_b]
create_clock -name async_clk -period 25.0 [get_ports clk_c]
set_clock_groups -asynchronous -group [get_clocks sys_clk] -group [get_clocks async_clk]
set_false_path -from [get_clocks clk_fp_a] -to [get_clocks clk_fp_b]
)";
    const auto xdcPath = dir / "timing.xdc";
    writeTextFile(xdcPath, xdcText);
    const auto model = fpga::project::loadConstraintFiles({xdcPath});
    check(model.errors.empty(), "valid XDC loads with 0 errors");
    check(model.conflicts.empty(), "valid XDC has 0 conflicts");
    check(model.areClocksSynchronous("clk_a", "clk_b"),
          "generated clock clk_b is proven synchronous with master clk_a");
    check(!model.areClocksSynchronous("clk_a", "clk_c"),
          "async_clk clk_c is not synchronous with clk_a");
    check(model.areClocksExplicitlyAsync("sys_clk", "async_clk"),
          "set_clock_groups -asynchronous detected");
    check(model.isExplicitFalsePath("clk_fp_a", "clk_fp_b"),
          "set_false_path detected");
    check(model.hasPeriodConstraint("clk_a") && model.hasPeriodConstraint("clk_b"),
          "period constraint lookup matches target ports");

    // 2. UCF TIMESPEC + conflict detection (GJB9765.4.12.b) & missing period (GJB9765.4.12.d)
    const auto conflictXdc = dir / "conflict.xdc";
    writeTextFile(conflictXdc,
        "create_clock -name c1 -period 10.0 [get_ports clk_a]\n"
        "create_clock -name c1_dup -period 20.0 [get_ports clk_a]\n");
    const auto conflictModel = fpga::project::loadConstraintFiles({conflictXdc});
    check(!conflictModel.conflicts.empty(), "duplicate clock without -add reports conflict");

    const auto ucfPath = dir / "legacy.ucf";
    writeTextFile(ucfPath,
        "NET \"clk_a\" TNM_NET = \"clk_a\";\n"
        "TIMESPEC \"TS_clk_a\" = PERIOD \"clk_a\" 10 ns HIGH 50%;\n");
    const auto ucfModel = fpga::project::loadConstraintFiles({ucfPath});
    check(ucfModel.hasPeriodConstraint("clk_a"), "UCF TIMESPEC PERIOD parsed");

    // 3. Constraint-aware Verilog CDC + Gray pointer + FSM diagram summary
    const auto vFile = dir / "cdc_fsm_demo.v";
    writeTextFile(vFile, R"(
// File: cdc_fsm_demo.v
// Author: engineer
// Date: 2026-12-07
// Description: CDC and FSM demo
module cdc_fsm_demo(
    input  wire       clk_a,
    input  wire       clk_b,
    input  wire       clk_c,
    input  wire       rst_n,
    input  wire       d_in,
    input  wire       en,
    output reg        out_sync,
    output reg        out_gray
);
    reg a_reg;
    reg [3:0] wr_bin;
    reg [3:0] wr_gray;
    reg [3:0] g_s1, g_s2;
    reg [1:0] state;
    localparam S_IDLE = 2'b00;
    localparam S_RUN  = 2'b01;
    localparam S_DONE = 2'b11;
    localparam S_DEAD = 2'b10;

    always @(posedge clk_a or negedge rst_n) begin
        if (!rst_n) begin
            a_reg   <= 1'b0;
            wr_bin  <= 4'd0;
            wr_gray <= 4'd0;
        end else begin
            a_reg   <= d_in;
            wr_bin  <= wr_bin + 4'd1;
            wr_gray <= wr_bin ^ (wr_bin >> 1);
        end
    end

    // clk_b is derived from clk_a in timing.xdc -> combinational crossing should be suppressed with constraints!
    always @(posedge clk_b or negedge rst_n) begin
        if (!rst_n) out_sync <= 1'b0;
        else        out_sync <= a_reg & en;
    end

    // Gray pointer crossing clk_a -> clk_c via 2-FF sync
    always @(posedge clk_c or negedge rst_n) begin
        if (!rst_n) begin
            g_s1 <= 4'd0;
            g_s2 <= 4'd0;
            out_gray <= 1'b0;
        end else begin
            g_s1 <= wr_gray;
            g_s2 <= g_s1;
            out_gray <= g_s2[0];
        end
    end

    always @(posedge clk_a or negedge rst_n) begin
        if (!rst_n) state <= S_IDLE;
        else begin
            case (state)
                S_IDLE: state <= S_RUN;
                S_RUN:  state <= S_DONE;
                S_DONE: state <= S_IDLE;
                default: state <= S_IDLE;
            endcase
        end
    end
endmodule
)");

    fpga::analysis::AnalysisOptions noConstOpts;
    noConstOpts.standardId = "GJB10157-2021";
    const auto resNoConst = fpga::analysis::Analyzer(noConstOpts).analyzePaths({vFile});
    const bool hasR151WithoutConst = std::ranges::any_of(resNoConst.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.11.1";
    });
    check(hasR151WithoutConst, "without XDC constraints, clk_a->clk_b comb crossing triggers R-15-1");

    fpga::analysis::AnalysisOptions withConstOpts;
    withConstOpts.standardId = "GJB10157-2021";
    withConstOpts.constraintFiles = {xdcPath};
    const auto resWithConst = fpga::analysis::Analyzer(withConstOpts).analyzePaths({vFile});
    const bool hasR151WithConst = std::ranges::any_of(resWithConst.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.11.1";
    });
    check(!hasR151WithConst, "with XDC generated_clock constraint, synchronous clk_a->clk_b suppresses R-15-1");
    check(!resWithConst.cdcCrossings.empty(), "CDC crossings populated for GUI matrix");
    const bool sawSyncConst = std::ranges::any_of(resWithConst.cdcCrossings, [](const auto& c) {
        return c.status == "synchronous-constraint";
    });
    const bool sawGraySync = std::ranges::any_of(resWithConst.cdcCrossings, [](const auto& c) {
        return c.status == "gray-synchronized";
    });
    check(sawSyncConst, "CDC matrix marks constraint-proven synchronous crossing");
    check(sawGraySync, "CDC matrix recognizes Gray-coded pointer crossing");
    check(!resWithConst.fsmDiagrams.empty(), "FSM diagram summary populated");
    if (!resWithConst.fsmDiagrams.empty()) {
        check(resWithConst.fsmDiagrams.front().states.size() >= 3, "FSM states extracted");
        check(!resWithConst.fsmDiagrams.front().transitions.empty(), "FSM transitions extracted");
    }

    // 4. VHDL GJB9765.4.12.b (conflict) & 4.12.d (missing clock period)
    const auto vhdFile = dir / "timing_check.vhd";
    writeTextFile(vhdFile, R"(
library ieee;
use ieee.std_logic_1164.all;
entity timing_check is
    port (
        clk_a : in std_logic; -- constrained clock
        clk_unconstrained : in std_logic; -- missing period
        d_in : in std_logic; -- input
        q_a : out std_logic; -- output a
        q_b : out std_logic -- output b
    );
end entity;
architecture rtl of timing_check is
begin
    process(clk_a)
    begin
        if rising_edge(clk_a) then
            q_a <= d_in;
        end if;
    end process;
    process(clk_unconstrained)
    begin
        if rising_edge(clk_unconstrained) then
            q_b <= d_in;
        end if;
    end process;
end architecture;
)");
    fpga::analysis::AnalysisOptions vhdOpts;
    vhdOpts.standardId = "GJB9765-2020";
    vhdOpts.constraintFiles = {conflictXdc};
    const auto vhdRes = fpga::analysis::Analyzer(vhdOpts).analyzePaths({vhdFile});
    const bool has412b = std::ranges::any_of(vhdRes.violations, [](const auto& v) {
        return v.ruleId == "GJB9765.4.12.b";
    });
    const bool has412d = std::ranges::any_of(vhdRes.violations, [](const auto& v) {
        return v.ruleId == "GJB9765.4.12.d";
    });
    check(has412b, "GJB9765.4.12.b detects conflicting clock constraints in XDC");
    check(has412d, "GJB9765.4.12.d detects unconstrained clk_unconstrained when XDC is provided");
}

void testEdaProjectImporters(const std::filesystem::path& dir) {
    const auto rtlV = dir / "eda" / "src" / "top_mod.v";
    const auto constr = dir / "eda" / "constr" / "top.xdc";
    writeTextFile(rtlV, "module top_mod(input wire clk, output wire y); assign y = clk; endmodule\n");
    writeTextFile(constr, "create_clock -period 10 [get_ports clk]\n");

    // 1. Vivado .xpr (SRAM Xilinx)
    const auto xprPath = dir / "eda" / "demo.xpr";
    writeTextFile(xprPath, R"(<?xml version="1.0" encoding="UTF-8"?>
<Project Version="7">
  <Configuration>
    <Option Name="Part" Val="xc7k325tffg900-2"/>
  </Configuration>
  <FileSets>
    <FileSet Name="sources_1" Type="DesignSrcs">
      <File Path="$PPRDIR/src/top_mod.v"/>
      <Config>
        <Option Name="TopModule" Val="top_mod"/>
        <Option Name="VerilogDefine" Val="SYNTH=1"/>
      </Config>
    </FileSet>
    <FileSet Name="constrs_1" Type="Constrs">
      <File Path="$PPRDIR/constr/top.xdc"/>
    </FileSet>
  </FileSets>
</Project>
)");
    const auto viv = fpga::project::importEdaProject(xprPath);
    check(viv.errors.empty(), "Vivado .xpr imports cleanly");
    check(viv.hdlFiles.size() == 1, "Vivado .xpr extracts 1 HDL file");
    check(viv.constraintFiles.size() == 1, "Vivado .xpr extracts 1 XDC file");
    check(viv.topModule && *viv.topModule == "top_mod", "Vivado .xpr extracts TopModule");
    check(viv.inferredTechnology == fpga::analysis::FpgaTechnology::Sram,
          "Vivado xc7k325t inferred as SRAM FPGA");

    // 2. Quartus .qsf (Altera SRAM)
    const auto qsfPath = dir / "eda" / "demo.qsf";
    writeTextFile(qsfPath,
        "set_global_assignment -name DEVICE 5CSEMA5F31C6\n"
        "set_global_assignment -name TOP_LEVEL_ENTITY top_mod\n"
        "set_global_assignment -name VERILOG_FILE src/top_mod.v\n"
        "set_global_assignment -name SDC_FILE constr/top.xdc\n");
    const auto qrt = fpga::project::importEdaProject(qsfPath);
    check(qrt.errors.empty() && qrt.hdlFiles.size() == 1 && qrt.constraintFiles.size() == 1,
          "Quartus .qsf extracts HDL and SDC files");
    check(qrt.topModule && *qrt.topModule == "top_mod", "Quartus .qsf extracts TOP_LEVEL_ENTITY");
    check(qrt.inferredTechnology == fpga::analysis::FpgaTechnology::Sram,
          "Quartus Cyclone V inferred as SRAM FPGA");

    // 3. Libero/Synplify .prj (Microsemi/Actel Non-SRAM PolarFire/ProASIC3!)
    const auto prjPath = dir / "eda" / "demo.prj";
    writeTextFile(prjPath,
        "set_option -technology PolarFire\n"
        "set_option -part MPF300T\n"
        "set_option -top_module top_mod\n"
        "add_file -verilog \"src/top_mod.v\"\n"
        "add_file -fpga_constraint \"constr/top.xdc\"\n");
    const auto lib = fpga::project::importEdaProject(prjPath);
    check(lib.errors.empty() && lib.hdlFiles.size() == 1 && lib.constraintFiles.size() == 1,
          "Libero .prj extracts HDL and constraint files");
    check(lib.inferredTechnology == fpga::analysis::FpgaTechnology::NonSram,
          "Libero PolarFire inferred as Non-SRAM (Flash) FPGA for R-5-5");
}

void testWaiversMandatoryCacheAndReports(const std::filesystem::path& dir) {
    const auto v1 = dir / "w_mod1.v";
    const auto v2 = dir / "w_mod2.v";
    writeTextFile(v1, "module w_mod1(input wire clk, input wire a, output reg b);\n"
                      "    defparam u0.P = 1;\n"
                      "    always @(posedge clk) b = a;\n"
                      "endmodule\n");
    writeTextFile(v2, "module w_mod2(input wire x, output wire y);\n"
                      "    assign y = x;\n"
                      "endmodule\n");

    // 1. Mandatory-only gate mode filters out A-* advisory violations (like missing header A-1-1)
    fpga::analysis::AnalysisOptions mandOpts;
    mandOpts.standardId = "GJB10157-2021";
    mandOpts.mandatoryOnly = true;
    const auto mandRes = fpga::analysis::Analyzer(mandOpts).analyzePaths({v1});
    const bool anyAdvisory = std::ranges::any_of(mandRes.violations, [](const auto& v) {
        return fpga::analysis::standardRuleDisplayId(v.ruleId).starts_with("A-");
    });
    const bool hasCompulsory = std::ranges::any_of(mandRes.violations, [](const auto& v) {
        return fpga::analysis::standardRuleDisplayId(v.ruleId).starts_with("R-");
    });
    check(!anyAdvisory && hasCompulsory, "--mandatory-only keeps R-* and drops A-* rules");

    // 2. Structured waiver save/load round-trip & report outputs (Text/JSON/HTML/DOCX)
    const auto waiverPath = dir / ".fpga-waivers.json";
    fpga::analysis::StructuredWaiver w;
    w.ruleId = "A-2-6"; // GJB10157.5.2.16 defparam
    w.filePattern = "w_mod1.v";
    w.line = 2;
    w.reason = "Legacy IP vendor parameter override verified by review board";
    w.author = "ZhangSan";
    w.approver = "LiSi";
    w.createdAt = "2026-12-07";
    std::string saveErr;
    check(fpga::analysis::saveWaiverFile(waiverPath, {w}, &saveErr), "saveWaiverFile succeeds");
    const auto loaded = fpga::analysis::loadWaiverFile(waiverPath);
    check(loaded.errors.empty() && loaded.waivers.size() == 1 &&
          loaded.waivers[0].approver == "LiSi", "loadWaiverFile round-trips cleanly");

    fpga::analysis::AnalysisOptions waiveOpts;
    waiveOpts.standardId = "GJB10157-2021";
    waiveOpts.waivers = loaded.waivers;
    const auto waivedRes = fpga::analysis::Analyzer(waiveOpts).analyzePaths({v1});
    check(!waivedRes.waivedViolations.empty(), "structured waiver captures matching violation");

    std::ostringstream txt, jsn, htm, doc;
    fpga::report::writeText(waivedRes, txt);
    fpga::report::writeJson(waivedRes, jsn);
    fpga::report::writeHtml(waivedRes, htm);
    check(txt.str().find("LiSi") != std::string::npos, "Text report includes waiver approver");
    check(jsn.str().find("\"waivedViolations\":[{") != std::string::npos, "JSON report includes waivedViolations");
    check(htm.str().find("豁免项及审批理由清单") != std::string::npos, "HTML report includes waiver table");
    if (!waivedRes.violations.empty()) {
        std::vector<std::size_t> sel{0};
        fpga::report::writeProblemDescriptions(waivedRes, sel, doc);
        check(doc.str().find("豁免项及审批理由清单") != std::string::npos,
              "Word DOCX report includes waiver audit table");
    }

    // 3. Incremental analysis cache hit/miss verification
    fpga::analysis::IncrementalAnalysisCache::global().clear();
    fpga::analysis::AnalysisOptions cacheOpts;
    cacheOpts.standardId = "GJB10157-2021";
    cacheOpts.enableIncrementalCache = true;
    const auto run1 = fpga::analysis::Analyzer(cacheOpts).analyzePaths({v1, v2});
    check(run1.cacheHits == 0 && run1.cacheMisses == 2, "1st cached run misses both files");
    const auto run2 = fpga::analysis::Analyzer(cacheOpts).analyzePaths({v1, v2});
    check(run2.cacheHits == 2 && run2.cacheMisses == 0, "2nd cached run hits both files");
    check(run1.violations.size() == run2.violations.size(), "cached run produces identical violation count");
    // Modify v2 only -> 1 hit, 1 miss
    writeTextFile(v2, "module w_mod2(input wire x, output wire y);\n"
                      "    assign y = ~x;\n"
                      "endmodule\n");
    const auto run3 = fpga::analysis::Analyzer(cacheOpts).analyzePaths({v1, v2});
    check(run3.cacheHits == 1 && run3.cacheMisses == 1, "modifying 1 of 2 files gives 1 cache hit and 1 miss");
}

void testAutoFixer(const std::filesystem::path& dir) {
    const auto fixV = dir / "fixme.v";
    writeTextFile(fixV,
        "module fixme(input wire [1:0] sel, output reg y);   \n"
        "    always @(*) begin\n"
        "        case (sel)\n"
        "            2'b00: y = 1'b0;\n"
        "            2'b01: y = 1'b1;\n"
        "        endcase\n"
        "    end\n"
        "endmodule\n");
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto before = fpga::analysis::Analyzer(opts).analyzePaths({fixV});
    const auto plan = fpga::analysis::buildAutoFixPlan(before);
    std::string combinedDiff;
    for (const auto& patch : plan.patches) combinedDiff += patch.unifiedDiff;
    check(!plan.patches.empty() && plan.totalEdits >= 2, "auto-fixer plans header/default/trailing fixes");
    check(combinedDiff.find("default:") != std::string::npos, "unified diff adds missing default branch");
    check(combinedDiff.find("AUTHOR") != std::string::npos, "unified diff adds GJB file header");

    std::vector<std::string> errs;
    check(fpga::analysis::applyAutoFixPlan(plan, errs), "applyAutoFixPlan writes patched source");
    const auto patched = readTextFile(fixV);
    check(patched.find("default:") != std::string::npos, "patched file contains default branch");
    check(patched.find(");   \n") == std::string::npos, "patched file removes trailing whitespace");
}

void testCliV2Flags(const std::filesystem::path& dir) {
    const auto xprPath = dir / "eda" / "demo.xpr";
    std::ostringstream out, err;
    const std::string xprStr = xprPath.string();
    const std::vector<std::string_view> args{
        "--eda-project", xprStr, "--mandatory-only", "--incremental-cache", "--format", "json", "--fail-on", "none"
    };
    const int rc = fpga::cli::run(args, out, err);
    check(rc == 0, "CLI --eda-project --mandatory-only --incremental-cache exits 0");
    check(out.str().find("\"cacheStats\"") != std::string::npos, "CLI JSON output includes cacheStats");

    // Test --fix-dry-run
    const auto dryV = dir / "cli_dry.v";
    writeTextFile(dryV, "module cli_dry(input wire a, output wire b);  \nassign b = a;\nendmodule\n");
    std::ostringstream out2, err2;
    const std::string dryStr = dryV.string();
    const std::vector<std::string_view> dryArgs{"--fix-dry-run", dryStr};
    const int rc2 = fpga::cli::run(dryArgs, out2, err2);
    check(rc2 == 0 && out2.str().find("+++") != std::string::npos, "CLI --fix-dry-run outputs unified diff");
    check(readTextFile(dryV).find(");  \n") != std::string::npos, "--fix-dry-run does not modify file on disk");

    // Test --diff-base in an isolated temporary Git repository
    const auto gitDir = dir / "git_diff_repo";
    writeTextFile(gitDir / "unchanged.v", "module unchanged(input wire a, output wire b); assign b = a; endmodule\n");
    writeTextFile(gitDir / "changed.v", "module changed(input wire a, output wire b); assign b = a; endmodule\n");
    const std::string qDir = fpga::core::shellQuoteArg(fpga::core::pathToUtf8(gitDir));
    const std::string initCmd =
        "git -C " + qDir + " init -q && "
        "git -C " + qDir + " config user.email test@example.com && "
        "git -C " + qDir + " config user.name Tester && "
        "git -C " + qDir + " add . && "
        "git -C " + qDir + " commit -q -m init";
    if (std::system(initCmd.c_str()) == 0) {
        writeTextFile(gitDir / "changed.v",
            "module changed(input wire a, output wire b);\n"
            "    assign b = ~a;\n"
            "endmodule\n");
        std::ostringstream out3, err3;
        const std::string gStr = fpga::core::pathToUtf8(gitDir);
        const std::vector<std::string_view> diffArgs{
            "--diff-base", "HEAD", "--format", "json", "--fail-on", "none", gStr
        };
        const int rc3 = fpga::cli::run(diffArgs, out3, err3);
        check(rc3 == 0, "CLI --diff-base HEAD exits 0");
        check(out3.str().find("\"filesAnalyzed\":1") != std::string::npos,
              "CLI --diff-base HEAD analyzes only the 1 modified HDL file");
    }
}

void testV21DeepAnalysisAndRegression(const std::filesystem::path& dir) {
    // 1. Cross-module per-instance parameter elaboration for R-10-2
    const auto childFile = dir / "param_child.v";
    const auto parentBad = dir / "param_parent_bad.v";
    const auto parentOk = dir / "param_parent_ok.v";
    writeTextFile(childFile, R"(
module param_child #(parameter WIDTH = 8) (
    input  wire [WIDTH-1:0] din,
    output wire [7:0]       dout
);
    assign dout = din;
endmodule
)");
    writeTextFile(parentBad, R"(
module param_parent_bad(input wire [15:0] x, output wire [7:0] y);
    param_child #(.WIDTH(16)) u_bad (.din(x), .dout(y));
endmodule
)");
    writeTextFile(parentOk, R"(
module param_parent_ok(input wire [7:0] x, output wire [7:0] y);
    param_child #(.WIDTH(8)) u_ok (.din(x), .dout(y));
endmodule
)");
    fpga::analysis::AnalysisOptions vOpts;
    vOpts.standardId = "GJB10157-2021";
    const auto elabBad = fpga::analysis::Analyzer(vOpts).analyzePaths({childFile, parentBad});
    const bool caughtInstMismatch = std::ranges::any_of(elabBad.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.9.1.2" && v.message.find("u_bad") != std::string::npos;
    });
    check(caughtInstMismatch, "cross-module parameter elaboration catches WIDTH=16 vs 8 mismatch in u_bad");

    const auto elabOk = fpga::analysis::Analyzer(vOpts).analyzePaths({childFile, parentOk});
    const bool cleanInstMatch = std::ranges::none_of(elabOk.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.9.1.2";
    });
    check(cleanInstMatch, "cross-module parameter elaboration passes cleanly for WIDTH=8 in u_ok");

    // 2. Verified 2-FF reset bridge recognition & multi-bit non-Gray CDC skew warning
    const auto bridgeFile = dir / "rst_bridge_and_bus.v";
    writeTextFile(bridgeFile, R"(
module rst_bridge_and_bus(
    input  wire       clk_a,
    input  wire       clk_b,
    input  wire       ext_rst_n,
    input  wire [7:0] din,
    output reg  [7:0] dout
);
    reg rst_s1, rst_s2;
    always @(posedge clk_b or negedge ext_rst_n) begin
        if (!ext_rst_n) begin
            rst_s1 <= 1'b0;
            rst_s2 <= 1'b0;
        end else begin
            rst_s1 <= 1'b1;
            rst_s2 <= rst_s1;
        end
    end
    reg [7:0] src_bus, bus_s1, bus_s2;
    always @(posedge clk_a or negedge ext_rst_n) begin
        if (!ext_rst_n) src_bus <= 8'd0;
        else            src_bus <= din;
    end
    always @(posedge clk_b or negedge rst_s2) begin
        if (!rst_s2) begin
            bus_s1 <= 8'd0;
            bus_s2 <= 8'd0;
            dout   <= 8'd0;
        end else begin
            bus_s1 <= src_bus;
            bus_s2 <= bus_s1;
            dout   <= bus_s2;
        end
    end
endmodule
)");
    const auto bridgeRes = fpga::analysis::Analyzer(vOpts).analyzePaths({bridgeFile});
    const bool noFalseR54OnBridge = std::ranges::none_of(bridgeRes.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.6.2.4" && v.signal && *v.signal == "rst_s2";
    });
    const bool hasMultiBitSkew = std::ranges::any_of(bridgeRes.cdcCrossings, [](const auto& c) {
        return c.signalName == "src_bus" && c.status == "multi-bit-skew-risk";
    });
    check(noFalseR54OnBridge, "verified 2-FF async-assert sync-deassert reset bridge avoids false R-5-4");
    check(hasMultiBitSkew, "multi-bit non-Gray CDC bus flagged as multi-bit-skew-risk in CDC matrix");

    // 3. Report comparison (--compare-report & --fail-on-regression) + HTML SVG charts & FSM SVG
    const auto regFile = dir / "reg_dut.v";
    const auto prevJson = dir / "prev_report.json";
    writeTextFile(regFile,
        "module reg_dut(input wire clk, input wire a, output reg b);\n"
        "    always @(posedge clk) b <= a;\n"
        "endmodule\n");
    {
        std::ostringstream o1, e1;
        const std::string regStr = regFile.string();
        const std::string prevStr = prevJson.string();
        const std::vector<std::string_view> a1{
            "--format", "json", "--output", prevStr, "--fail-on", "none", regStr
        };
        check(fpga::cli::run(a1, o1, e1) == 0, "baseline JSON report generated");
    }
    // Unchanged run with --fail-on-regression -> exit 0
    {
        std::ostringstream o2, e2;
        const std::string regStr = regFile.string();
        const std::string prevStr = prevJson.string();
        const std::vector<std::string_view> a2{
            "--compare-report", prevStr, "--fail-on-regression", "--format", "json", regStr
        };
        const int rc = fpga::cli::run(a2, o2, e2);
        check(rc == 0, "--fail-on-regression exits 0 when no new violations are added");
        check(o2.str().find("\"qualityGate\"") != std::string::npos, "JSON report contains qualityGate");
        check(o2.str().find("\"addedCount\":0") != std::string::npos, "JSON comparison shows 0 regressions");
    }
    // Introduce a new blocking assignment regression -> exit 1 + HTML comparison & SVG dashboard
    writeTextFile(regFile,
        "module reg_dut(input wire clk, input wire a, output reg b);\n"
        "    always @(posedge clk) b = a;\n"
        "endmodule\n");
    {
        std::ostringstream o3, e3;
        const std::string regStr = regFile.string();
        const std::string prevStr = prevJson.string();
        const std::vector<std::string_view> a3{
            "--compare-report", prevStr, "--fail-on-regression", "--format", "html", regStr
        };
        const int rc = fpga::cli::run(a3, o3, e3);
        check(rc == 1, "--fail-on-regression exits 1 when new regression violation is introduced");
        check(o3.str().find("质量门禁与分布概览") != std::string::npos &&
              o3.str().find("<svg") != std::string::npos,
              "HTML report renders pure inline SVG quality dashboard");
        check(o3.str().find("历史报告回归对比") != std::string::npos,
              "HTML report renders historical regression comparison section");
    }

    // 4. Standalone FSM SVG renderer
    fpga::analysis::FsmDiagramSummary fsm;
    fsm.moduleName = "demo";
    fsm.stateSignal = "state";
    fsm.states = {"S_IDLE", "S_RUN", "S_ERR"};
    fsm.initialStates = {"S_IDLE"};
    fsm.unreachableStates = {"S_ERR"};
    fsm.transitions = {{"S_IDLE", "S_RUN", 1, "start"}, {"S_RUN", "S_IDLE", 2, "done"}};
    const auto svg = fpga::report::renderFsmSvg(fsm, false, true);
    check(svg.find("<svg") != std::string::npos && svg.find("S_IDLE") != std::string::npos &&
          svg.find("start") != std::string::npos && svg.find("ΔH=2") != std::string::npos,
          "renderFsmSvg generates valid vector SVG with state nodes, conditions, and Hamming labels");
}

void testCrossPlatformPathAndEncoding(const std::filesystem::path& dir) {
    const auto zhDir = dir / fpga::core::pathFromUtf8("中文工程 目录");
    const auto zhFile = zhDir / fpga::core::pathFromUtf8("顶层模块.v");
    writeTextFile(zhFile, "module zh_top(input wire clk, output reg q);\ninitial q = 1'b0;\nendmodule\n");
    const std::string utf8Path = fpga::core::pathToUtf8(zhFile);
    const auto roundTripped = fpga::core::pathFromUtf8(utf8Path);
    check(roundTripped == zhFile, "pathFromUtf8/pathToUtf8 preserves Chinese paths with spaces");
    const std::string genericUtf8 = fpga::core::pathToGenericUtf8(zhFile);
    check(genericUtf8.find("中文工程 目录/顶层模块.v") != std::string::npos,
          "pathToGenericUtf8 emits forward-slash UTF-8 path");
    const std::string quoted = fpga::core::shellQuoteArg("C:\\FPGA 工程\\top.v");
    check(!quoted.empty() && quoted.find("FPGA 工程") != std::string::npos,
          "shellQuoteArg quotes paths with spaces and Chinese characters");

    std::ostringstream out, err;
    const std::vector<std::string_view> args{"--standard", "gjb10157", "--format", "json", "--fail-on", "none", utf8Path};
    const int rc = fpga::cli::run(args, out, err);
    check(rc == 0, "CLI analyzes Chinese-path HDL file without errors");
    check(out.str().find("顶层模块.v") != std::string::npos,
          "JSON report preserves UTF-8 Chinese filename");
}

} // namespace

int main() {
    const auto tempRoot = std::filesystem::temp_directory_path() / "fpga_analyzer_v2_tests";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);

    testTimingConstraintsAndCdc(tempRoot);
    testEdaProjectImporters(tempRoot);
    testWaiversMandatoryCacheAndReports(tempRoot);
    testAutoFixer(tempRoot);
    testCliV2Flags(tempRoot);
    testV21DeepAnalysisAndRegression(tempRoot);
    testCrossPlatformPathAndEncoding(tempRoot);

    std::filesystem::remove_all(tempRoot, ec);
    if (failures != 0) {
        std::cerr << failures << " v2 feature check(s) failed.\n";
        return 1;
    }
    return 0;
}
