#include "analysis/analyzer.h"
#include "analysis/auto_fixer.h"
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

void check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << '\n';
        ++gFailures;
    }
}

void writeFile(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

void testSvEnumFsmAndComplexityMetrics(const std::filesystem::path& dir) {
    const auto svFsm = dir / "sv_enum_fsm.sv";
    const auto socTop = dir / "soc_top.sv";
    writeFile(svFsm, R"(
// FILE_NAME   : sv_enum_fsm.sv
// AUTHOR      : soc_team
// REV_DATE    : 1.0
// Description : SystemVerilog typedef enum FSM
// History     : init
module sv_enum_fsm(
    input  logic clk,
    input  logic rst_n,
    input  logic start,
    input  logic a,
    input  logic b,
    output logic done
);
    typedef enum logic [1:0] {
        ST_IDLE = 2'b00,
        ST_LOAD = 2'b01,
        ST_EXEC = 2'b10,
        ST_DEAD = 2'b11
    } fsm_state_t;

    fsm_state_t cur_state, next_state;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) cur_state <= ST_IDLE;
        else        cur_state <= next_state;
    end

    always_comb begin
        next_state = cur_state;
        done = 1'b0;
        case (cur_state)
            ST_IDLE: if (start) next_state = ST_LOAD;
            ST_LOAD: next_state = ST_EXEC;
            ST_EXEC: begin
                if (a) begin
                    if (b) begin
                        done = 1'b1;
                    end
                end
                next_state = ST_IDLE;
            end
            default: next_state = ST_IDLE;
        endcase
    end
endmodule
)");
    writeFile(socTop, R"(
// FILE_NAME   : soc_top.sv
// AUTHOR      : soc_team
// REV_DATE    : 1.0
// Description : SoC Top Hierarchy
// History     : init
module soc_top(
    input  logic clk,
    input  logic rst_n,
    input  logic start,
    input  logic a,
    input  logic b,
    output logic done
);
    wire clk_buf;
    BUFG u_bufg(.I(clk), .O(clk_buf));
    sv_enum_fsm u_fsm(
        .clk(clk_buf),
        .rst_n(rst_n),
        .start(start),
        .a(a),
        .b(b),
        .done(done)
    );
endmodule
)");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto res = fpga::analysis::Analyzer(opts).analyzePaths({socTop, svFsm});

    // 1. SystemVerilog typedef enum FSM detected with unreachable ST_DEAD & multi-bit ST_LOAD(01)->ST_EXEC(10)
    check(!res.fsmDiagrams.empty(), "SV typedef enum FSM extracted into fsmDiagrams");
    if (!res.fsmDiagrams.empty()) {
        const auto& f = res.fsmDiagrams.front();
        check(f.states.size() == 4, "SV typedef enum FSM includes all 4 declared enum states");
        const bool foundUnreach = std::ranges::find(f.unreachableStates, "ST_DEAD") != f.unreachableStates.end();
        check(foundUnreach, "SV typedef enum FSM BFS detects unreachable ST_DEAD");
        const bool foundHamming2 = std::ranges::any_of(f.transitions, [](const auto& tr) {
            return tr.fromState == "ST_LOAD" && tr.toState == "ST_EXEC" && tr.hammingDistance == 2;
        });
        check(foundHamming2, "SV typedef enum FSM computes Hamming distance 2 for ST_LOAD->ST_EXEC");
        const bool foundStartCond = std::ranges::any_of(f.transitions, [](const auto& tr) {
            return tr.fromState == "ST_IDLE" && tr.toState == "ST_LOAD" && tr.condition == "start";
        });
        check(foundStartCond, "SV FSM extracts real `if (start)` transition condition for ST_IDLE->ST_LOAD");
        const auto fsmSvg = fpga::report::renderFsmSvg(f, false, true);
        check(fsmSvg.find("start") != std::string::npos && fsmSvg.find("<svg") != std::string::npos,
              "renderFsmSvg renders extracted transition condition `start` inside vector SVG");
    }

    // 1b. VHDL FSM transition condition extraction (if / elsif / else)
    const auto vhdFsm = dir / "vhdl_cond_fsm.vhd";
    writeFile(vhdFsm, R"(
-- VHDL FSM with explicit transition conditions
library ieee;
use ieee.std_logic_1164.all;
entity vhdl_cond_fsm is
    port (
        clk   : in  std_logic; -- clock
        rst_n : in  std_logic; -- reset
        go    : in  std_logic; -- start trigger
        err   : in  std_logic; -- error trigger
        done  : out std_logic  -- done flag
    );
end entity;
architecture rtl of vhdl_cond_fsm is
    type state_t is (S_IDLE, S_RUN, S_ERR);
    signal cur_st : state_t; -- state register
    attribute syn_encoding : string;
    attribute syn_encoding of cur_st : signal is "safe, one-hot";
begin
    process(clk, rst_n)
    begin
        if rst_n = '0' then
            cur_st <= S_IDLE;
            done <= '0';
        elsif rising_edge(clk) then
            case cur_st is
                when S_IDLE =>
                    if go = '1' then
                        cur_st <= S_RUN;
                    elsif err = '1' then
                        cur_st <= S_ERR;
                    end if;
                when S_RUN =>
                    cur_st <= S_IDLE;
                    done <= '1';
                when S_ERR =>
                    cur_st <= S_IDLE;
                when others =>
                    cur_st <= S_IDLE;
            end case;
        end if;
    end process;
end architecture;
)");
    fpga::analysis::AnalysisOptions vhdOpts;
    vhdOpts.standardId = "GJB9765-2020";
    const auto vhdRes = fpga::analysis::Analyzer(vhdOpts).analyzePaths({vhdFsm});
    check(!vhdRes.fsmDiagrams.empty(), "VHDL FSM extracted into fsmDiagrams");
    if (!vhdRes.fsmDiagrams.empty()) {
        const auto& vf = vhdRes.fsmDiagrams.front();
        const bool vhdGo = std::ranges::any_of(vf.transitions, [](const auto& tr) {
            return tr.fromState == "s_idle" && tr.toState == "s_run" &&
                   tr.condition.find("go") != std::string::npos;
        });
        const bool vhdErr = std::ranges::any_of(vf.transitions, [](const auto& tr) {
            return tr.fromState == "s_idle" && tr.toState == "s_err" &&
                   tr.condition.find("err") != std::string::npos;
        });
        check(vhdGo && vhdErr, "VHDL FSM extracts if/elsif transition conditions accurately");
    }

    // 2. Module complexity metrics populated with accurate maxBranchDepth >= 3
    check(res.moduleMetrics.size() == 2, "moduleMetrics records both soc_top and sv_enum_fsm");
    const auto fsmMod = std::ranges::find_if(res.moduleMetrics, [](const auto& m) {
        return m.moduleName == "sv_enum_fsm";
    });
    check(fsmMod != res.moduleMetrics.end() && fsmMod->fsmCount == 1 && fsmMod->maxBranchDepth >= 3,
          "sv_enum_fsm complexity metrics capture FSM count and nested branch depth >= 3");

    // 3. Layered hierarchy SVG & HTML dashboard include hierarchy diagram + complexity heatmap
    const auto hierSvg = fpga::report::renderHierarchySvg(res, false);
    check(hierSvg.find("<svg") != std::string::npos &&
          hierSvg.find("soc_top") != std::string::npos &&
          hierSvg.find("sv_enum_fsm") != std::string::npos &&
          hierSvg.find("BUFG") != std::string::npos,
          "renderHierarchySvg renders top, child, and external primitive nodes");

    std::ostringstream html, json;
    fpga::report::writeHtml(res, html);
    fpga::report::writeJson(res, json);
    check(html.str().find("模块复杂度与风险热力表") != std::string::npos &&
          html.str().find("设计层次拓扑图") != std::string::npos,
          "HTML report includes module complexity table and hierarchy SVG diagram");
    check(json.str().find("\"moduleMetrics\":[{") != std::string::npos,
          "JSON report includes moduleMetrics array");
}

void testPersistentDiskCacheAndInvalidation(const std::filesystem::path& dir) {
    const auto cacheDir = dir / "disk_cache";
    const auto dut = dir / "cached_dut.v";
    writeFile(dut,
        "module cached_dut(input wire clk, input wire a, output reg b);\n"
        "    always @(posedge clk) b <= a;\n"
        "endmodule\n");

    const std::string cacheStr = cacheDir.string();
    const std::string dutStr = dut.string();
    const std::vector<std::string_view> args{
        "--cache-dir", cacheStr, "--format", "json", "--fail-on", "none", dutStr
    };

    // Cold run creates disk cache file
    std::ostringstream out1, err1;
    check(fpga::cli::run(args, out1, err1) == 0, "cold --cache-dir run exits 0");
    std::size_t cacheFiles = 0;
    for (const auto& ent : std::filesystem::directory_iterator(cacheDir)) {
        if (ent.path().extension() == ".cache") ++cacheFiles;
    }
    check(cacheFiles == 1, "cold --cache-dir run persists 1 .cache artifact");

    // Warm run hits disk cache with byte-identical output
    std::ostringstream out2, err2;
    check(fpga::cli::run(args, out2, err2) == 0, "warm --cache-dir run exits 0");
    check(out1.str() == out2.str(), "warm --cache-dir output is byte-identical to cold run");

    // Modify 1 line to introduce a blocking assignment in sequential always -> cache MUST invalidate!
    writeFile(dut,
        "module cached_dut(input wire clk, input wire a, output reg b);\n"
        "    always @(posedge clk) b = a;\n"
        "endmodule\n");
    std::ostringstream out3, err3;
    check(fpga::cli::run(args, out3, err3) == 0, "invalidated --cache-dir run exits 0");
    check(out3.str() != out1.str() && out3.str().find("R-10-4") != std::string::npos,
          "editing source invalidates disk cache and immediately reports new R-10-4 violation");
}

void testAutoFixFullRoundTripReduction(const std::filesystem::path& dir) {
    const auto dut = dir / "roundtrip_fix.v";
    writeFile(dut,
        "module roundtrip_fix(input wire [1:0] sel, output reg y);   \n"
        "    always @(*) begin\n"
        "        case (sel)\n"
        "            2'b00: y = 1'b0;\n"
        "            2'b01: y = 1'b1;\n"
        "        endcase\n"
        "    end\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto before = fpga::analysis::Analyzer(opts).analyzePaths({dut});
    const bool hadHeader = std::ranges::any_of(before.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.5.1.1";
    });
    const bool hadDefault = std::ranges::any_of(before.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.9.2.1";
    });
    check(hadHeader && hadDefault, "before auto-fix, missing header and missing default are reported");

    const auto plan = fpga::analysis::buildAutoFixPlan(before);
    std::vector<std::string> errs;
    check(fpga::analysis::applyAutoFixPlan(plan, errs), "auto-fix applies cleanly");

    const auto after = fpga::analysis::Analyzer(opts).analyzePaths({dut});
    const bool stillHeader = std::ranges::any_of(after.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.5.1.1";
    });
    const bool stillDefault = std::ranges::any_of(after.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.9.2.1";
    });
    check(!stillHeader && !stillDefault,
          "re-analysis after auto-fix confirms both GJB10157.5.1.1 and GJB10157.9.2.1 are resolved");
}

void testHierarchicalAndIntraModuleCdcMatrix(const std::filesystem::path& dir) {
    const auto txFile = dir / "tx_domain.v";
    const auto rxFile = dir / "rx_domain.v";
    const auto topFile = dir / "cdc_multi_top.v";
    const auto intraFile = dir / "intra_cdc_modes.v";

    writeFile(txFile,
        "module tx_domain(\n"
        "    input wire clk_tx,\n"
        "    input wire rst_n,\n"
        "    input wire din,\n"
        "    output wire raw_out,\n"
        "    output reg synced_src\n"
        ");\n"
        "    reg raw_r;\n"
        "    always @(posedge clk_tx or negedge rst_n) begin\n"
        "        if (!rst_n) begin\n"
        "            raw_r <= 1'b0;\n"
        "            synced_src <= 1'b0;\n"
        "        end else begin\n"
        "            raw_r <= din;\n"
        "            synced_src <= din;\n"
        "        end\n"
        "    end\n"
        "    assign raw_out = raw_r;\n"
        "endmodule\n");

    writeFile(rxFile,
        "module rx_domain(\n"
        "    input wire clk_rx,\n"
        "    input wire rst_n,\n"
        "    input wire raw_in,\n"
        "    input wire synced_in,\n"
        "    output reg raw_q,\n"
        "    output reg synced_q\n"
        ");\n"
        "    reg s1;\n"
        "    always @(posedge clk_rx or negedge rst_n) begin\n"
        "        if (!rst_n) begin\n"
        "            raw_q <= 1'b0;\n"
        "            s1 <= 1'b0;\n"
        "            synced_q <= 1'b0;\n"
        "        end else begin\n"
        "            raw_q <= raw_in;\n"
        "            s1 <= synced_in;\n"
        "            synced_q <= s1;\n"
        "        end\n"
        "    end\n"
        "endmodule\n");

    writeFile(topFile,
        "module cdc_multi_top(\n"
        "    input wire clk_a,\n"
        "    input wire clk_b,\n"
        "    input wire rst_n,\n"
        "    input wire din,\n"
        "    output wire out_raw,\n"
        "    output wire out_synced\n"
        ");\n"
        "    wire w_raw;\n"
        "    wire w_synced;\n"
        "    tx_domain u_tx(\n"
        "        .clk_tx(clk_a), .rst_n(rst_n), .din(din),\n"
        "        .raw_out(w_raw), .synced_src(w_synced)\n"
        "    );\n"
        "    rx_domain u_rx(\n"
        "        .clk_rx(clk_b), .rst_n(rst_n),\n"
        "        .raw_in(w_raw), .synced_in(w_synced),\n"
        "        .raw_q(out_raw), .synced_q(out_synced)\n"
        "    );\n"
        "endmodule\n");

    writeFile(intraFile,
        "module intra_cdc_modes(\n"
        "    input wire clk1,\n"
        "    input wire clk2,\n"
        "    input wire d,\n"
        "    output reg unsync_q,\n"
        "    output reg [1:0] shift_sync_r\n"
        ");\n"
        "    reg src_a;\n"
        "    reg src_b;\n"
        "    always @(posedge clk1) begin\n"
        "        src_a <= d;\n"
        "        src_b <= d;\n"
        "    end\n"
        "    always @(posedge clk2) begin\n"
        "        unsync_q <= src_a;\n"
        "        shift_sync_r <= {shift_sync_r[0], src_b};\n"
        "    end\n"
        "endmodule\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto res = fpga::analysis::Analyzer(opts).analyzePaths({txFile, rxFile, topFile, intraFile});

    auto findStatus = [&](std::string_view mod, std::string_view sig) -> std::string {
        for (const auto& c : res.cdcCrossings) {
            if (c.moduleName == mod && c.signalName == sig) return c.status;
        }
        return "";
    };

    check(findStatus("cdc_multi_top", "w_raw") == "unsynchronized",
          "cross-module assign-bridged unsynchronized path appears in cdcCrossings as unsynchronized");
    check(findStatus("cdc_multi_top", "w_synced") == "synchronized",
          "cross-module 2-FF synchronized path appears in cdcCrossings as synchronized");
    check(findStatus("intra_cdc_modes", "src_a") == "unsynchronized",
          "intra-module 1-FF crossing truthfully reported as unsynchronized (not falsely synchronized)");
    check(findStatus("intra_cdc_modes", "src_b") == "synchronized",
          "intra-module shift-register 2-FF synchronizer reported as synchronized");
    const bool falseFeedbackOnShiftSync = std::ranges::any_of(res.violations, [](const auto& v) {
        return v.ruleId == "GJB10157.11.3" && v.module == "intra_cdc_modes" && v.signal == "shift_sync_r";
    });
    check(!falseFeedbackOnShiftSync, "shift-register 2-FF synchronizer does not trigger false R-15-3 feedback");
}

} // namespace

int main() {
    const auto root = std::filesystem::temp_directory_path() / "fpga_v2_soc_stress_tests";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    testSvEnumFsmAndComplexityMetrics(root);
    testPersistentDiskCacheAndInvalidation(root);
    testAutoFixFullRoundTripReduction(root);
    testHierarchicalAndIntraModuleCdcMatrix(root);

    std::filesystem::remove_all(root, ec);
    if (gFailures != 0) {
        std::cerr << gFailures << " SoC stress check(s) failed.\n";
        return 1;
    }
    return 0;
}
