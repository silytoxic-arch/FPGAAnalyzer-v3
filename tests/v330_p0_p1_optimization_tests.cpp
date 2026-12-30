#include "analysis/analyzer.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool cond, const std::string& label) {
    ++gChecks;
    if (!cond) {
        ++gFailures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

int countRule(const fpga::analysis::AnalysisResult& res, const std::string& ruleId) {
    int n = 0;
    for (const auto& v : res.violations) {
        if (v.ruleId == ruleId) ++n;
    }
    return n;
}

fpga::analysis::AnalysisResult runGjb10157(const std::vector<fpga::core::SourceFile>& sources,
                                           std::optional<std::string> topModule = std::nullopt,
                                           std::vector<std::filesystem::path> incDirs = {}) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    opts.topModule = std::move(topModule);
    opts.includeDirectories = std::move(incDirs);
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources(sources);
}

fpga::analysis::AnalysisResult runGjb9765(const std::vector<fpga::core::SourceFile>& sources) {
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB9765-2020";
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources(sources);
}

} // namespace

int main() {
    // -------------------------------------------------------------------------
    // P0-1: VHDL character literals `'"'`, `'''`, `'('`, `')'` must NOT trigger SYNTAX-UNTERMINATED-STRING
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile src(
            "latin1_probe.vhdl", fpga::core::HdlLanguage::Vhdl,
            "package latin1_probe is\n"
            "  constant Quotation : character := '\"';\n"
            "  constant Apostrophe : character := '''';\n"
            "  constant LParen : character := '(';\n"
            "  constant RParen : character := ')';\n"
            "end package;\n");
        const auto res = runGjb9765({src});
        check(countRule(res, "SYNTAX-UNTERMINATED-STRING") == 0,
              "P0-1: VHDL character literal '\"' does not trigger SYNTAX-UNTERMINATED-STRING");
        check(countRule(res, "SYNTAX-UNMATCHED-DELIMITER") == 0 &&
              countRule(res, "SYNTAX-UNCLOSED-DELIMITER") == 0,
              "P0-1: VHDL '(' and ')' char literals do not corrupt delimiter stack");
        check(res.completeness.complete, "P0-1: analysis completeness remains complete");

        // Positive control: genuinely unterminated VHDL string still triggers
        const fpga::core::SourceFile bad(
            "bad_str.vhdl", fpga::core::HdlLanguage::Vhdl,
            "package bad_str is\n"
            "  constant s : string := \"unterminated\n"
            "end package;\n");
        check(countRule(runGjb9765({bad}), "SYNTAX-UNTERMINATED-STRING") == 1,
              "P0-1 positive: real unterminated VHDL string still hits");
    }

    // -------------------------------------------------------------------------
    // P0-2: Macro-internal `ifndef does not cause PP-FRONTEND-DIRECTIVE; top-module fail doesn't leak RTL-*
    // -------------------------------------------------------------------------
    {
        const auto tmp = std::filesystem::temp_directory_path() / "fpga_v330_p02_test";
        std::filesystem::remove_all(tmp);
        std::filesystem::create_directories(tmp);
        {
            std::ofstream inc(tmp / "regs.svh");
            inc << "`define FF_CLR(__q, __d, __clk, __rst_n) \\\n"
                << "  `ifndef NO_SYN \\\n"
                << "  always_ff @(posedge __clk or negedge __rst_n) begin \\\n"
                << "    if (!__rst_n) __q <= 1'b0; else __q <= __d; \\\n"
                << "  end \\\n"
                << "  `endif\n";
        }
        const fpga::core::SourceFile sv(
            tmp / "use_macro.sv", fpga::core::HdlLanguage::SystemVerilog,
            "`include \"regs.svh\"\n"
            "module use_macro(input logic clk, input logic rst_n, input logic d, output logic q);\n"
            "  `FF_CLR(q, d, clk, rst_n)\n"
            "endmodule\n");
        const auto res = runGjb10157({sv}, "use_macro", {tmp});
        check(res.errors.empty(), "P0-2a: macro-internal `ifndef produces zero operational errors");
        check(countRule(res, "PP-FRONTEND-DIRECTIVE") == 0,
              "P0-2a: macro-internal `ifndef does not emit PP-FRONTEND-DIRECTIVE");
        std::filesystem::remove_all(tmp);

        // P0-2b: failed preprocessing + topModule does not leak non-standard internal rule IDs
        const fpga::core::SourceFile badOrder(
            "bad_order.v", fpga::core::HdlLanguage::Verilog,
            "`error \"wrong order\"\n"
            "module bad_order(input a, output reg y); always @(a) y <= a; endmodule\n");
        const auto resBad = runGjb10157({badOrder}, "bad_order");
        check(!resBad.errors.empty(), "P0-2b: failed preprocess topModule reports error");
        const bool leakedInternal = std::any_of(resBad.violations.begin(), resBad.violations.end(),
            [](const auto& v) {
                return !v.ruleId.starts_with("PP-") && !v.ruleId.starts_with("SYNTAX-");
            });
        check(!leakedInternal, "P0-2b: GJB10157 top-module abort does not leak internal RTL/VL/STYLE rule IDs");
    }

    // -------------------------------------------------------------------------
    // P1-1: R-10-5 default assignment + nested conditional override silent; true duplicates still hit
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile defOverride(
            "r105_default.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module r105_default(input logic clk, rst_n, en, input logic [1:0] sel, output logic y, output logic z);\n"
            "  always_comb begin\n"
            "    y = 1'b0;\n"
            "    case (sel)\n"
            "      2'b01: y = 1'b1;\n"
            "      default: y = 1'b0;\n"
            "    endcase\n"
            "  end\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) begin\n"
            "      z <= 1'b0;\n"
            "    end else begin\n"
            "      z <= 1'b0;\n"
            "      if (en) z <= 1'b1;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({defOverride}), "GJB10157.9.1.5") == 0,
              "P1-1: default-then-conditional-override in always_comb and always_ff produces 0 R-10-5");

        const fpga::core::SourceFile trueDup(
            "r105_true_dup.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module r105_true_dup(input logic en, a, b, output logic y, output logic z);\n"
            "  always_comb begin\n"
            "    y = 1'b0;\n"
            "    if (en) begin\n"
            "      y = a;\n"
            "      y = b;\n"
            "    end\n"
            "    if (en) z = a; else z = b;\n"
            "    z = 1'b0;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({trueDup}), "GJB10157.9.1.5") == 2,
              "P1-1 positive: same-branch duplicate and post-if/else unconditional overwrite both still hit R-10-5");
    }

    // -------------------------------------------------------------------------
    // P1-2: SV module header `import pkg::*;` + ANSI scalar port after wide port does not leak width (R-10-2)
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile svPort(
            "sv_ansi_import.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package demo_pkg;\n"
            "  typedef enum logic [1:0] { E0 = 2'b00, E1 = 2'b01 } exp_e;\n"
            "endpackage\n"
            "module sv_ansi_import import demo_pkg::*; #(\n"
            "  parameter bit EN = 1'b1\n"
            ") (\n"
            "  input  logic [31:0] instr_i,\n"
            "  output logic [31:0] instr_o,\n"
            "  output demo_pkg::exp_e exp_o,\n"
            "  output logic        illegal_instr_o\n"
            ");\n"
            "  always_comb begin\n"
            "    instr_o = instr_i;\n"
            "    exp_o = demo_pkg::E0;\n"
            "    illegal_instr_o = 1'b0;\n"
            "  end\n"
            "endmodule\n");
        const auto res = runGjb10157({svPort}, "sv_ansi_import");
        check(countRule(res, "GJB10157.9.1.2") == 0,
              "P1-2: 1-bit output logic after 32-bit port in `module ... import pkg::*;` produces 0 R-10-2");
    }

    // -------------------------------------------------------------------------
    // P1-3: SV functions, $error, and (* async *) .port(...) must not trigger R-2-9
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile svInst(
            "sv_r29_clean.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module sub(input logic a, output logic y); assign y = a; endmodule\n"
            "module top #(parameter int STAGES = 2) (input logic a, output logic y);\n"
            "  function automatic void log_msg(int fh); endfunction\n"
            "  function automatic string fmt_addr(input logic [4:0] addr); return \"x\"; endfunction\n"
            "  if (STAGES < 2) begin : gen_err\n"
            "    $error(\"need at least 2 stages\");\n"
            "  end\n"
            "  sub u_sub (\n"
            "    (* async *) .a(a),\n"
            "    (* async *) .y(y)\n"
            "  );\n"
            "endmodule\n");
        check(countRule(runGjb10157({svInst}, "top"), "GJB10157.5.2.9") == 0,
              "P1-3: SV function decls, $error, and (* async *) named ports produce 0 R-2-9");

        const fpga::core::SourceFile posBad(
            "sv_r29_bad.v", fpga::core::HdlLanguage::Verilog,
            "module sub(input a, output y); assign y = a; endmodule\n"
            "module top(input a, output y); sub u0(a, y); endmodule\n");
        check(countRule(runGjb10157({posBad}, "top"), "GJB10157.5.2.9") >= 1,
              "P1-3 positive: genuine positional instantiation still hits R-2-9");
    }

    // -------------------------------------------------------------------------
    // P1-4: VHDL R-6-1 (`is`, bit-slice driver), R-6-7 (record-after-index & pkg constants),
    //       R-3-1 (record fields & 'length), R-2-2 ('range), R-6-4 ('length), R-6-5 ('left)
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile pkg(
            "demo_pkg.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "package demo_pkg is\n"
            "  constant IDX_A : natural := 0;\n"
            "  constant IDX_B : natural := 1;\n"
            "  type req_t is record\n"
            "    stb : std_ulogic;\n"
            "    dat : std_ulogic;\n"
            "  end record;\n"
            "end package;\n");
        const fpga::core::SourceFile sub(
            "child_cnt.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity child_cnt is\n"
            "  port (we_i : in std_ulogic_vector(1 downto 0); q_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of child_cnt is\n"
            "begin\n"
            "  q_o <= we_i(0) or we_i(1);\n"
            "end architecture;\n");
        const fpga::core::SourceFile top(
            "vhdl_p14_clean.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use ieee.numeric_std.all;\n"
            "use work.demo_pkg.all;\n"
            "entity vhdl_p14_clean is\n"
            "  port (\n"
            "    clk : in std_ulogic;\n"
            "    rst : in std_ulogic;\n"
            "    a_in : in unsigned(7 downto 0);\n"
            "    req_i : in req_t;\n"
            "    csum_o : out std_ulogic_vector(7 downto 0);\n"
            "    q_o : out std_ulogic\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of vhdl_p14_clean is\n"
            "  constant WIDTH_C : positive := a_in'length;\n"
            "  signal we_s : std_ulogic_vector(1 downto 0);\n"
            "  signal ev_s : std_ulogic_vector(1 downto 0);\n"
            "  type rsv_arr_t is array (0 to 1) of req_t;\n"
            "  signal rsv_s : rsv_arr_t;\n"
            "  signal stb : std_ulogic;\n"
            "begin\n"
            "  u_cnt: entity work.child_cnt port map (we_i => we_s, q_o => q_o);\n"
            "  we_s(0) <= req_i.stb;\n"
            "  we_s(1) <= req_i.dat;\n"
            "  ev_s(IDX_A) <= req_i.stb;\n"
            "  ev_s(IDX_B) <= req_i.dat;\n"
            "  rsv_s(1).stb <= '0';\n"
            "  rsv_s(1).dat <= '1';\n"
            "  comb_p: process(req_i, a_in) is\n"
            "    variable cnt : unsigned(csum_o'length-1 downto 0);\n"
            "    variable pos : integer;\n"
            "  begin\n"
            "    pos := a_in'left;\n"
            "    cnt := (others => '0');\n"
            "    stb <= req_i.stb;\n"
            "    csum_o <= (csum_o'range => '0');\n"
            "  end process;\n"
            "end architecture;\n");
        const auto res = runGjb9765({pkg, sub, top});
        check(countRule(res, "GJB9765.4.6.a") == 0, "P1-4: VHDL R-6-1 (`is` & sliced driver `we_s(0)/(1)`) = 0");
        check(countRule(res, "GJB9765.4.6.f") == 0, "P1-4: VHDL R-6-7 (pkg-const disjoint idx & `rsv_s(1).stb/.dat`) = 0");
        check(countRule(res, "GJB9765.4.3") == 0, "P1-4: VHDL R-3-1 (record field & `csum_o'length` in decl) = 0");
        check(countRule(res, "GJB9765.4.2.b") == 0, "P1-4: VHDL R-2-2 (`csum_o'range`) = 0");
        check(countRule(res, "GJB9765.4.6.c") == 0, "P1-4: VHDL R-6-4 (`a_in'length`) = 0");
        check(countRule(res, "GJB9765.4.6.d") == 0, "P1-4: VHDL R-6-5 (`a_in'left` -> integer) = 0");
    }

    // -------------------------------------------------------------------------
    // P1-5: SSA comb-loop (R-7-1/R-13-7), struct member collision, SV [N] array (R-13-8), SV enum reset (R-6-2)
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile svClean(
            "sv_p15_clean.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module sv_p15_clean(\n"
            "  input  logic clk, rst_n, sel,\n"
            "  input  logic [31:0] in_val,\n"
            "  output logic [31:0] out_val,\n"
            "  output logic [5:0]  partial_out,\n"
            "  output logic        parity,\n"
            "  output logic [1:0]  state_q\n"
            ");\n"
            "  typedef struct packed { logic parity; logic [7:0] word; } pkt_t;\n"
            "  pkt_t data_i;\n"
            "  assign data_i = in_val[8:0];\n"
            "  assign parity = data_i.parity ^ (^data_i.word);\n"
            "\n"
            "  logic [31:0] shift_res, shift_rev;\n"
            "  always_comb begin\n"
            "    shift_res = in_val;\n"
            "    for (int i = 0; i < 32; i = i + 1) shift_rev[i] = shift_res[31 - i];\n"
            "    shift_res = sel ? shift_rev : shift_res;\n"
            "  end\n"
            "  assign out_val = shift_res;\n"
            "\n"
            "  logic [5:0] bitcnt_partial [32];\n"
            "  assign partial_out = bitcnt_partial[31];\n"
            "\n"
            "  typedef enum logic [1:0] { StIdle = 2'b00, StRun = 2'b01 } st_e;\n"
            "  st_e st_q;\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) st_q <= StIdle;\n"
            "    else st_q <= sel ? StRun : StIdle;\n"
            "  end\n"
            "  assign state_q = st_q;\n"
            "endmodule\n");
        const auto res = runGjb10157({svClean}, "sv_p15_clean");
        check(countRule(res, "GJB10157.7.2.1") == 0 && countRule(res, "GJB10157.9.4.7") == 0,
              "P1-5a: struct member `data_i.parity` & SSA blocking updates produce 0 comb-loop R-7-1/R-13-7");
        check(countRule(res, "GJB10157.9.4.8") == 0,
              "P1-5b: SV C-style `logic [5:0] bitcnt_partial [32]` and `[31]` access produce 0 R-13-8");
        check(countRule(res, "GJB10157.7.1.2") == 0,
              "P1-5c: SV enum async reset `st_q <= StIdle` produces 0 R-6-2");

        // Positive controls: real comb loop & real SV [32] out-of-bounds [32] still hit!
        const fpga::core::SourceFile svBad(
            "sv_p15_bad.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module sv_p15_bad(input logic en, output logic a, output logic b, output logic [5:0] o);\n"
            "  always_comb begin\n"
            "    a = b & en;\n"
            "    b = a;\n"
            "  end\n"
            "  logic [5:0] arr [32];\n"
            "  assign o = arr[32];\n"
            "endmodule\n");
        const auto resBad = runGjb10157({svBad}, "sv_p15_bad");
        check(countRule(resBad, "GJB10157.7.2.1") >= 1 && countRule(resBad, "GJB10157.9.4.7") >= 1,
              "P1-5a positive: real 2-signal combinational loop still hits R-7-1 & R-13-7");
        check(countRule(resBad, "GJB10157.9.4.8") >= 1,
              "P1-5b positive: out-of-bounds index `arr[32]` on `[32]` (0..31) still hits R-13-8");
    }

    // -------------------------------------------------------------------------
    // Codex P1 Item 1: R-7-1 / R-13-7 CFG reaching-definitions for conditional comb writes
    // -------------------------------------------------------------------------
    {
        // Positive 1a: conditional write before read-then-write still leaves unassigned feedback path
        const fpga::core::SourceFile condIf(
            "codex_p1_1_if.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_if(input logic en, input logic in_a, output logic a, output logic b);\n"
            "  always_comb begin\n"
            "    if (en) a = in_a;\n"
            "    b = a;\n"
            "    a = b;\n"
            "  end\n"
            "endmodule\n");
        const auto resIf = runGjb10157({condIf}, "codex_p1_1_if");
        check(countRule(resIf, "GJB10157.7.2.1") >= 1 && countRule(resIf, "GJB10157.9.4.7") >= 1,
              "Codex P1-1a: conditional `if (en) a = in_a; b = a; a = b;` hits R-7-1 & R-13-7");

        // Positive 1b: if/else where else does not assign `a`
        const fpga::core::SourceFile condIfElse(
            "codex_p1_1_ifelse.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_ifelse(input logic en, input logic in_a, output logic a, output logic b, output logic c);\n"
            "  always_comb begin\n"
            "    c = 1'b0;\n"
            "    if (en) a = in_a;\n"
            "    else c = in_a;\n"
            "    b = a;\n"
            "    a = b;\n"
            "  end\n"
            "endmodule\n");
        const auto resIfElse = runGjb10157({condIfElse}, "codex_p1_1_ifelse");
        check(countRule(resIfElse, "GJB10157.7.2.1") >= 1 && countRule(resIfElse, "GJB10157.9.4.7") >= 1,
              "Codex P1-1b: partial if/else missing `a` in else hits R-7-1 & R-13-7");

        // Positive 1c: case without default leaves bypass path for `a`
        const fpga::core::SourceFile condCase(
            "codex_p1_1_case.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_case(input logic [1:0] sel, input logic in_a, in_b, output logic a, output logic b);\n"
            "  always_comb begin\n"
            "    case (sel)\n"
            "      2'b00: a = in_a;\n"
            "      2'b01: a = in_b;\n"
            "    endcase\n"
            "    b = a;\n"
            "    a = b;\n"
            "  end\n"
            "endmodule\n");
        const auto resCase = runGjb10157({condCase}, "codex_p1_1_case");
        check(countRule(resCase, "GJB10157.7.2.1") >= 1 && countRule(resCase, "GJB10157.9.4.7") >= 1,
              "Codex P1-1c: case without default leaves feedback path and hits R-7-1 & R-13-7");

        // Positive 1d: uninitialized loop-carried feedback
        const fpga::core::SourceFile condLoop(
            "codex_p1_1_loop.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_loop(input logic in_a, output logic a, output logic b);\n"
            "  always_comb begin\n"
            "    for (int i = 0; i < 4; i = i + 1) begin\n"
            "      b = a;\n"
            "      a = b ^ in_a;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        const auto resLoop = runGjb10157({condLoop}, "codex_p1_1_loop");
        check(countRule(resLoop, "GJB10157.7.2.1") >= 1 && countRule(resLoop, "GJB10157.9.4.7") >= 1,
              "Codex P1-1d: uninitialized for-loop feedback hits R-7-1 & R-13-7");

        // Negative 1e: complete if/else + case with default initialize every path before use
        const fpga::core::SourceFile completePaths(
            "codex_p1_1_complete.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_complete(input logic en, input logic [1:0] sel, input logic in_a, in_b,\n"
            "                           output logic a, output logic b, output logic x, output logic y);\n"
            "  always_comb begin\n"
            "    if (en) a = in_a;\n"
            "    else a = in_b;\n"
            "    b = a;\n"
            "    a = b ^ 1'b1;\n"
            "\n"
            "    case (sel)\n"
            "      2'b00: x = in_a;\n"
            "      default: x = in_b;\n"
            "    endcase\n"
            "    y = x;\n"
            "    x = y & en;\n"
            "  end\n"
            "endmodule\n");
        const auto resComplete = runGjb10157({completePaths}, "codex_p1_1_complete");
        check(countRule(resComplete, "GJB10157.7.2.1") == 0 && countRule(resComplete, "GJB10157.9.4.7") == 0,
              "Codex P1-1e: complete if/else and case+default produce 0 R-7-1 & R-13-7");

        // Negative 1f: indexed memory/array LHS writes must NOT mark write-address or loop counter as self-loop
        const fpga::core::SourceFile indexedMemClean(
            "codex_p1_1_mem_idx.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_mem_idx #(\n"
            "  parameter int DEPTH = 8,\n"
            "  parameter int WIDTH = 8\n"
            ") (\n"
            "  input  logic [2:0] widx_i,\n"
            "  input  logic [WIDTH-1:0] wdata_i,\n"
            "  input  logic [DEPTH-1:0][WIDTH-1:0] mem_q,\n"
            "  output logic [DEPTH-1:0][WIDTH-1:0] mem_d,\n"
            "  output logic [WIDTH-1:0] vec_o\n"
            ");\n"
            "  logic [WIDTH-1:0] mem_arr [DEPTH];\n"
            "  always_comb begin\n"
            "    mem_d = mem_q;\n"
            "    mem_d[widx_i] = wdata_i;\n"
            "    for (int unsigned i = 0; i < WIDTH; i++) begin\n"
            "      mem_arr[widx_i][i] = wdata_i[i];\n"
            "    end\n"
            "    vec_o = wdata_i;\n"
            "    vec_o <<= 1;\n"
            "  end\n"
            "  for (genvar i = 0; i < DEPTH; i++) begin : g_dummy\n"
            "  end\n"
            "endmodule\n");
        const auto resMemIdx = runGjb10157({indexedMemClean}, "codex_p1_1_mem_idx");
        check(countRule(resMemIdx, "GJB10157.7.2.1") == 0 && countRule(resMemIdx, "GJB10157.9.4.7") == 0,
              "Codex P1-1f: indexed memory/array LHS & initialized <<= produce 0 false self-loops");

        // Positive 1g: real feedback through dynamic LHS index (`vec[idx] = val; idx = vec[0];`) and uninit <<=
        const fpga::core::SourceFile realIdxLoop(
            "codex_p1_1_real_idx_loop.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_real_idx_loop(input logic val, output logic [3:0] vec, output logic [1:0] idx);\n"
            "  always_comb begin\n"
            "    vec = 4'b0;\n"
            "    vec[idx] = val;\n"
            "    idx = {1'b0, vec[0]};\n"
            "  end\n"
            "endmodule\n");
        const auto resIdxLoop = runGjb10157({realIdxLoop}, "codex_p1_1_real_idx_loop");
        check(countRule(resIdxLoop, "GJB10157.7.2.1") >= 1 && countRule(resIdxLoop, "GJB10157.9.4.7") >= 1,
              "Codex P1-1g1: real combinational feedback through dynamic index hits R-7-1 & R-13-7");

        const fpga::core::SourceFile uninitShiftCompound(
            "codex_p1_1_uninit_shl.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_1_uninit_shl(input logic en, input logic [3:0] d, output logic [3:0] y);\n"
            "  always_comb begin\n"
            "    if (en) y = d;\n"
            "    y <<= 1;\n"
            "  end\n"
            "endmodule\n");
        const auto resShl = runGjb10157({uninitShiftCompound}, "codex_p1_1_uninit_shl");
        check(countRule(resShl, "GJB10157.7.2.1") >= 1 && countRule(resShl, "GJB10157.9.4.7") >= 1,
              "Codex P1-1g2: conditionally-initialized compound `<<=` hits R-7-1 & R-13-7");
    }

    // -------------------------------------------------------------------------
    // Codex P1 Item 2: VHDL R-6-1 bit-interval & record-field driver coverage
    // -------------------------------------------------------------------------
    {
        const fpga::core::SourceFile pkg(
            "codex_p1_2_pkg.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "package codex_p1_2_pkg is\n"
            "  type pair_t is record\n"
            "    stb : std_ulogic;\n"
            "    dat : std_ulogic;\n"
            "  end record;\n"
            "end package;\n");
        const fpga::core::SourceFile vecSink(
            "codex_p1_2_vecsink.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity vec_sink is\n"
            "  port (we_i : in std_ulogic_vector(1 downto 0); q_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of vec_sink is\n"
            "begin\n"
            "  q_o <= we_i(0) or we_i(1);\n"
            "end architecture;\n");
        const fpga::core::SourceFile bitSink(
            "codex_p1_2_bitsink.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity bit_sink is\n"
            "  port (b_i : in std_ulogic; q_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of bit_sink is\n"
            "begin\n"
            "  q_o <= b_i;\n"
            "end architecture;\n");
        const fpga::core::SourceFile bitSrc(
            "codex_p1_2_bitsrc.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity bit_src is\n"
            "  port (a_i : in std_ulogic; b_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of bit_src is\n"
            "begin\n"
            "  b_o <= a_i;\n"
            "end architecture;\n");

        // Positive 2a: partial bit driven locally, whole vector read locally
        const fpga::core::SourceFile partialLocalWhole(
            "codex_p1_2_part_local_whole.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity part_local_whole is\n"
            "  port (a_i : in std_ulogic; y_o : out std_ulogic_vector(1 downto 0));\n"
            "end entity;\n"
            "architecture rtl of part_local_whole is\n"
            "  signal w_s : std_ulogic_vector(1 downto 0);\n"
            "begin\n"
            "  w_s(0) <= a_i;\n"
            "  y_o <= w_s;\n"
            "end architecture;\n");
        check(countRule(runGjb9765({partialLocalWhole}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2a: partial-bit local drive `w_s(0)` + whole local read `y_o <= w_s` hits R-6-1");

        // Positive 2b: partial bit driven locally, undriven bit read locally
        const fpga::core::SourceFile partialLocalBit(
            "codex_p1_2_part_local_bit.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity part_local_bit is\n"
            "  port (a_i : in std_ulogic; y_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of part_local_bit is\n"
            "  signal w_s : std_ulogic_vector(1 downto 0);\n"
            "begin\n"
            "  w_s(0) <= a_i;\n"
            "  y_o <= w_s(1);\n"
            "end architecture;\n");
        check(countRule(runGjb9765({partialLocalBit}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2b: partial-bit local drive `w_s(0)` + undriven bit read `w_s(1)` hits R-6-1");

        // Positive 2c: partial bit driven locally, whole vector fed to instance input port
        const fpga::core::SourceFile partialInstIn(
            "codex_p1_2_part_inst_in.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity part_inst_in is\n"
            "  port (a_i : in std_ulogic; q_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of part_inst_in is\n"
            "  signal w_s : std_ulogic_vector(1 downto 0);\n"
            "begin\n"
            "  w_s(0) <= a_i;\n"
            "  u_sink: entity work.vec_sink port map (we_i => w_s, q_o => q_o);\n"
            "end architecture;\n");
        check(countRule(runGjb9765({vecSink, partialInstIn}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2c: partial-bit local drive `w_s(0)` + instance whole-port read `we_i => w_s` hits R-6-1");

        // Positive 2d: partial bit driven by instance output port, whole vector read locally
        const fpga::core::SourceFile partialInstOut(
            "codex_p1_2_part_inst_out.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity part_inst_out is\n"
            "  port (a_i : in std_ulogic; y_o : out std_ulogic_vector(1 downto 0));\n"
            "end entity;\n"
            "architecture rtl of part_inst_out is\n"
            "  signal w_s : std_ulogic_vector(1 downto 0);\n"
            "begin\n"
            "  u_src: entity work.bit_src port map (a_i => a_i, b_o => w_s(0));\n"
            "  y_o <= w_s;\n"
            "end architecture;\n");
        check(countRule(runGjb9765({bitSrc, partialInstOut}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2d: instance partial-bit output `b_o => w_s(0)` + whole local read `y_o <= w_s` hits R-6-1");

        // Positive 2e: partial record field driven, whole record or missing field read
        const fpga::core::SourceFile partialRecWhole(
            "codex_p1_2_part_rec_whole.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use work.codex_p1_2_pkg.all;\n"
            "entity part_rec_whole is\n"
            "  port (a_i : in std_ulogic; r_o : out pair_t);\n"
            "end entity;\n"
            "architecture rtl of part_rec_whole is\n"
            "  signal r_s : pair_t;\n"
            "begin\n"
            "  r_s.stb <= a_i;\n"
            "  r_o <= r_s;\n"
            "end architecture;\n");
        check(countRule(runGjb9765({pkg, partialRecWhole}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2e1: partial record field `r_s.stb` + whole record read `r_o <= r_s` hits R-6-1");

        const fpga::core::SourceFile partialRecField(
            "codex_p1_2_part_rec_field.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use work.codex_p1_2_pkg.all;\n"
            "entity part_rec_field is\n"
            "  port (a_i : in std_ulogic; y_o : out std_ulogic);\n"
            "end entity;\n"
            "architecture rtl of part_rec_field is\n"
            "  signal r_s : pair_t;\n"
            "begin\n"
            "  r_s.stb <= a_i;\n"
            "  y_o <= r_s.dat;\n"
            "end architecture;\n");
        check(countRule(runGjb9765({pkg, partialRecField}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2e2: partial record field `r_s.stb` + undriven field read `r_s.dat` hits R-6-1");

        // Negative 2f: piecewise complete + read-only-driven-part + complete record
        const fpga::core::SourceFile completeAndPartialRead(
            "codex_p1_2_clean.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use work.codex_p1_2_pkg.all;\n"
            "entity cov_clean is\n"
            "  port (\n"
            "    a_i : in std_ulogic;\n"
            "    b_i : in std_ulogic;\n"
            "    q1_o : out std_ulogic;\n"
            "    q2_o : out std_ulogic;\n"
            "    y_vec_o : out std_ulogic_vector(1 downto 0);\n"
            "    y_bit_o : out std_ulogic;\n"
            "    r_full_o : out pair_t;\n"
            "    r_part_o : out std_ulogic\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of cov_clean is\n"
            "  signal w_full : std_ulogic_vector(1 downto 0);\n"
            "  signal w_part : std_ulogic_vector(1 downto 0);\n"
            "  signal r_full : pair_t;\n"
            "  signal r_part : pair_t;\n"
            "begin\n"
            "  u_src: entity work.bit_src port map (a_i => a_i, b_o => w_full(0));\n"
            "  w_full(1) <= b_i;\n"
            "  y_vec_o <= w_full;\n"
            "  u_vsink: entity work.vec_sink port map (we_i => w_full, q_o => q1_o);\n"
            "\n"
            "  w_part(0) <= a_i;\n"
            "  y_bit_o <= w_part(0);\n"
            "  u_bsink: entity work.bit_sink port map (b_i => w_part(0), q_o => q2_o);\n"
            "\n"
            "  r_full.stb <= a_i;\n"
            "  r_full.dat <= b_i;\n"
            "  r_full_o <= r_full;\n"
            "\n"
            "  r_part.stb <= a_i;\n"
            "  r_part_o <= r_part.stb;\n"
            "end architecture;\n");
        check(countRule(runGjb9765({pkg, vecSink, bitSink, bitSrc, completeAndPartialRead}), "GJB9765.4.6.a") == 0,
              "Codex P1-2f: piecewise-complete, read-only-driven-part, and full record coverage produce 0 R-6-1");

        // Negative 2g: custom constrained array (outer range vs element width) fully covered + dynamic read
        const fpga::core::SourceFile customArrayFull(
            "codex_p1_2_arr_full.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use ieee.numeric_std.all;\n"
            "entity arr_full is\n"
            "  port (\n"
            "    sel_i : in unsigned(1 downto 0);\n"
            "    d_i   : in std_ulogic_vector(31 downto 0);\n"
            "    y_o   : out std_ulogic_vector(31 downto 0)\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of arr_full is\n"
            "  type progbuf_t is array (3 downto 0) of std_ulogic_vector(31 downto 0);\n"
            "  signal buf : progbuf_t;\n"
            "begin\n"
            "  buf(0) <= d_i;\n"
            "  buf(1) <= d_i;\n"
            "  buf(2) <= d_i;\n"
            "  buf(3) <= d_i;\n"
            "  y_o <= buf(to_integer(sel_i));\n"
            "end architecture;\n");
        check(countRule(runGjb9765({customArrayFull}), "GJB9765.4.6.a") == 0,
              "Codex P1-2g: custom array (3 downto 0) of slv(31 downto 0) fully covered + dynamic read = 0 R-6-1");

        // Positive 2h: custom constrained array missing outer element 3 + dynamic read hits R-6-1
        const fpga::core::SourceFile customArrayMissingElem(
            "codex_p1_2_arr_missing.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use ieee.numeric_std.all;\n"
            "entity arr_missing is\n"
            "  port (\n"
            "    sel_i : in unsigned(1 downto 0);\n"
            "    d_i   : in std_ulogic_vector(31 downto 0);\n"
            "    y_o   : out std_ulogic_vector(31 downto 0)\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of arr_missing is\n"
            "  type progbuf_t is array (3 downto 0) of std_ulogic_vector(31 downto 0);\n"
            "  signal buf : progbuf_t;\n"
            "begin\n"
            "  buf(0) <= d_i;\n"
            "  buf(1) <= d_i;\n"
            "  buf(2) <= d_i;\n"
            "  y_o <= buf(to_integer(sel_i));\n"
            "end architecture;\n");
        check(countRule(runGjb9765({customArrayMissingElem}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2h: custom array missing element 3 + dynamic read hits R-6-1");

        // Positive 2i: custom array partial element slice `buf(0)(15 downto 0)` leaves upper 16 bits undriven
        const fpga::core::SourceFile customArrayPartialElem(
            "codex_p1_2_arr_part_elem.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use ieee.numeric_std.all;\n"
            "entity arr_part_elem is\n"
            "  port (\n"
            "    sel_i : in unsigned(1 downto 0);\n"
            "    d_i   : in std_ulogic_vector(31 downto 0);\n"
            "    y_o   : out std_ulogic_vector(31 downto 0)\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of arr_part_elem is\n"
            "  type progbuf_t is array (3 downto 0) of std_ulogic_vector(31 downto 0);\n"
            "  signal buf : progbuf_t;\n"
            "begin\n"
            "  buf(0)(15 downto 0) <= d_i(15 downto 0);\n"
            "  buf(1) <= d_i;\n"
            "  buf(2) <= d_i;\n"
            "  buf(3) <= d_i;\n"
            "  y_o <= buf(to_integer(sel_i));\n"
            "end architecture;\n");
        check(countRule(runGjb9765({customArrayPartialElem}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2i: custom array with only `buf(0)(15 downto 0)` driven + dynamic read hits R-6-1");

        // Negative 2j: custom array piecewise-complete element slices + read-only-driven inner slice = 0
        const fpga::core::SourceFile customArrayElemClean(
            "codex_p1_2_arr_elem_clean.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "use ieee.numeric_std.all;\n"
            "entity arr_elem_clean is\n"
            "  port (\n"
            "    sel_i : in unsigned(1 downto 0);\n"
            "    d_i   : in std_ulogic_vector(31 downto 0);\n"
            "    y_o   : out std_ulogic_vector(31 downto 0);\n"
            "    lo_o  : out std_ulogic_vector(15 downto 0)\n"
            "  );\n"
            "end entity;\n"
            "architecture rtl of arr_elem_clean is\n"
            "  type progbuf_t is array (3 downto 0) of std_ulogic_vector(31 downto 0);\n"
            "  signal buf_full : progbuf_t;\n"
            "  signal buf_part : progbuf_t;\n"
            "begin\n"
            "  buf_full(0)(15 downto 0) <= d_i(15 downto 0);\n"
            "  buf_full(0)(31 downto 16) <= d_i(31 downto 16);\n"
            "  buf_full(1) <= d_i;\n"
            "  buf_full(2) <= d_i;\n"
            "  buf_full(3) <= d_i;\n"
            "  y_o <= buf_full(to_integer(sel_i));\n"
            "\n"
            "  buf_part(0)(15 downto 0) <= d_i(15 downto 0);\n"
            "  lo_o <= buf_part(0)(15 downto 0);\n"
            "end architecture;\n");
        check(countRule(runGjb9765({customArrayElemClean}), "GJB9765.4.6.a") == 0,
              "Codex P1-2j: custom array piecewise-complete element & read-only-driven inner slice = 0 R-6-1");

        // Negative 2k vs Positive 2l: loop-indexed `arr(i)(bit)` covering all element bits vs missing a bit
        const fpga::core::SourceFile loopElemFull(
            "codex_p1_2_loop_elem_full.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity loop_elem_full is\n"
            "  port (a_i, b_i : in std_ulogic; y_o : out std_ulogic_vector(1 downto 0));\n"
            "end entity;\n"
            "architecture rtl of loop_elem_full is\n"
            "  type cls_t is array (1 downto 0) of std_ulogic_vector(1 downto 0);\n"
            "  signal cls : cls_t;\n"
            "begin\n"
            "  p_cls: process(a_i, b_i) begin\n"
            "    for i in 0 to 1 loop\n"
            "      cls(i)(0) <= a_i;\n"
            "      cls(i)(1) <= b_i;\n"
            "    end loop;\n"
            "  end process;\n"
            "  y_o <= cls(0);\n"
            "end architecture;\n");
        check(countRule(runGjb9765({loopElemFull}), "GJB9765.4.6.a") == 0,
              "Codex P1-2k: loop-indexed `cls(i)(0..1)` covering all element bits + `cls(0)` read = 0 R-6-1");

        const fpga::core::SourceFile loopElemPartial(
            "codex_p1_2_loop_elem_part.vhd", fpga::core::HdlLanguage::Vhdl,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity loop_elem_part is\n"
            "  port (a_i : in std_ulogic; y_o : out std_ulogic_vector(1 downto 0));\n"
            "end entity;\n"
            "architecture rtl of loop_elem_part is\n"
            "  type cls_t is array (1 downto 0) of std_ulogic_vector(1 downto 0);\n"
            "  signal cls : cls_t;\n"
            "begin\n"
            "  p_cls: process(a_i) begin\n"
            "    for i in 0 to 1 loop\n"
            "      cls(i)(0) <= a_i;\n"
            "    end loop;\n"
            "  end process;\n"
            "  y_o <= cls(0);\n"
            "end architecture;\n");
        check(countRule(runGjb9765({loopElemPartial}), "GJB9765.4.6.a") >= 1,
              "Codex P1-2l: loop-indexed `cls(i)(0)` missing bit 1 + `cls(0)` read hits R-6-1");
    }

    // -------------------------------------------------------------------------
    // Codex P1 Item 3: R-10-5 condition-preserving override/duplicate analysis
    // -------------------------------------------------------------------------
    {
        // Positive 3a: tautological if (1'b1) in always_comb and always_ff
        const fpga::core::SourceFile tautIf(
            "codex_p1_3_taut_if.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_3_taut_if(input logic clk, rst_n, a, output logic y, output logic q);\n"
            "  always_comb begin\n"
            "    y = 1'b0;\n"
            "    if (1'b1) y = a;\n"
            "  end\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= 1'b0;\n"
            "    else begin\n"
            "      q <= 1'b0;\n"
            "      if (1'b1) q <= a;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({tautIf}), "GJB10157.9.1.5") == 2,
              "Codex P1-3a: tautological `if (1'b1)` override in always_comb and always_ff hits R-10-5 twice");

        // Positive 3b: equivalent/implied nested conditions
        const fpga::core::SourceFile equivNest(
            "codex_p1_3_equiv.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_3_equiv(input logic clk, rst_n, en, a, b, input logic [1:0] sel,\n"
            "                        output logic q, output logic y);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= 1'b0;\n"
            "    else if (en) begin\n"
            "      q <= a;\n"
            "      if (en) q <= b;\n"
            "    end\n"
            "  end\n"
            "  always_comb begin\n"
            "    y = 1'b0;\n"
            "    if (sel == 2'd1) begin\n"
            "      y = a;\n"
            "      if (sel != 2'd2) y = b;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({equivNest}), "GJB10157.9.1.5") == 2,
              "Codex P1-3b: equivalent `if (en)` and implied `if (sel!=2)` nested writes hit R-10-5 twice");

        // Positive 3c vs Negative 3d: combinational blocking SSA vs sequential NBA
        const fpga::core::SourceFile ssaVsNba(
            "codex_p1_3_ssa_nba.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_3_ssa_nba(input logic clk, rst_n, a, b, output logic y, output logic q);\n"
            "  logic x_comb, x_seq;\n"
            "  always_comb begin\n"
            "    x_comb = 1'b1;\n"
            "    y = a;\n"
            "    if (x_comb == 1'b1) y = b;\n"
            "  end\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) begin\n"
            "      x_seq <= 1'b0;\n"
            "      q <= 1'b0;\n"
            "    end else begin\n"
            "      x_seq <= 1'b1;\n"
            "      q <= a;\n"
            "      if (x_seq == 1'b1) q <= b;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({ssaVsNba}), "GJB10157.9.1.5") == 1,
              "Codex P1-3c/d: comb blocking SSA tautology hits R-10-5 (1) while seq NBA override stays clean (0)");

        // Positive 3e: tautological/equivalent case arms
        const fpga::core::SourceFile tautCase(
            "codex_p1_3_taut_case.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_3_taut_case(input logic [1:0] sel, input logic a, b,\n"
            "                            output logic y1, output logic y2, output logic y3);\n"
            "  always_comb begin\n"
            "    y1 = a;\n"
            "    case (sel)\n"
            "      default: y1 = b;\n"
            "    endcase\n"
            "    y2 = a;\n"
            "    case (2'b00)\n"
            "      2'b00: y2 = b;\n"
            "      default: ;\n"
            "    endcase\n"
            "    y3 = 1'b0;\n"
            "    if (sel == 2'd0) begin\n"
            "      y3 = a;\n"
            "      case (sel)\n"
            "        2'd0: y3 = b;\n"
            "        default: ;\n"
            "      endcase\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({tautCase}), "GJB10157.9.1.5") == 3,
              "Codex P1-3e: single-arm default case, constant case, and equivalent guarded case hit R-10-5 (3)");

        // Negative 3f: mutually exclusive branches do NOT trigger R-10-5
        const fpga::core::SourceFile mutexBranches(
            "codex_p1_3_mutex.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module codex_p1_3_mutex(input logic clk, rst_n, en, a, b, input logic [1:0] sel,\n"
            "                        output logic q, output logic y);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= 1'b0;\n"
            "    else if (en) begin\n"
            "      q <= a;\n"
            "      if (!en) q <= b;\n"
            "    end\n"
            "  end\n"
            "  always_comb begin\n"
            "    y = 1'b0;\n"
            "    if (sel == 2'd0) begin\n"
            "      y = a;\n"
            "      case (sel)\n"
            "        2'd1: y = b;\n"
            "        default: ;\n"
            "      endcase\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({mutexBranches}), "GJB10157.9.1.5") == 0,
              "Codex P1-3f: mutually exclusive nested branches produce 0 R-10-5");
    }

    // -------------------------------------------------------------------------
    // Codex P1 Item 4: R-6-2 lexical scope, declaration kind, imports, shadowing
    // -------------------------------------------------------------------------
    {
        // Positive 4a: unrelated module's enum must NOT leak into another module's reset check
        const fpga::core::SourceFile unrelatedEnum(
            "codex_p1_4_unrelated.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module other(output logic x);\n"
            "  typedef enum logic { Foo = 1'b0, Bar = 1'b1 } e_t;\n"
            "  assign x = Foo;\n"
            "endmodule\n"
            "module dut(input logic clk, rst_n, Foo, d, output logic q);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= Foo;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({unrelatedEnum}, "dut"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4a: unrelated module enum `Foo` does not suppress R-6-2 on `dut`'s `Foo` port");

        // Positive 4b: package variable `p::var_sig` must NOT be treated as constant
        const fpga::core::SourceFile pkgVar(
            "codex_p1_4_pkg_var.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package p_var;\n"
            "  logic var_sig;\n"
            "  typedef enum logic { ST_IDLE = 1'b0, ST_RUN = 1'b1 } st_e;\n"
            "  localparam logic RST_C = 1'b0;\n"
            "endpackage\n"
            "module dut(input logic clk, rst_n, d, output logic q);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= p_var::var_sig;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({pkgVar}, "dut"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4b: package variable `p_var::var_sig` in async reset hits R-6-2");

        // Positive 4c: unimported package enum cannot mask a local non-constant
        const fpga::core::SourceFile unimportedPkg(
            "codex_p1_4_unimported.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package p_unimp;\n"
            "  typedef enum logic { ST_IDLE = 1'b0, ST_RUN = 1'b1 } st_e;\n"
            "endpackage\n"
            "module dut(input logic clk, rst_n, ST_IDLE, d, output logic q);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= ST_IDLE;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({unimportedPkg}, "dut"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4c: unimported package enum `ST_IDLE` does not mask port `ST_IDLE` (hits R-6-2)");

        // Positive 4d: local declaration shadowing `import p::*;` hits R-6-2
        const fpga::core::SourceFile shadowedImport(
            "codex_p1_4_shadow.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package p_sh;\n"
            "  typedef enum logic { ST_IDLE = 1'b0, ST_RUN = 1'b1 } st_e;\n"
            "endpackage\n"
            "module dut import p_sh::*; (input logic clk, rst_n, ST_IDLE, d, output logic q);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= ST_IDLE;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({shadowedImport}, "dut"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4d: local port `ST_IDLE` shadowing `import p_sh::*;` hits R-6-2");

        // Positive 4e: mixed constant and dynamic expression hits R-6-2
        const fpga::core::SourceFile mixedExpr(
            "codex_p1_4_mixed.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package p_mix;\n"
            "  localparam logic C0 = 1'b0;\n"
            "endpackage\n"
            "module dut(input logic clk, rst_n, dyn_sig, d, output logic q);\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= p_mix::C0 | dyn_sig;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({mixedExpr}, "dut"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4e: mixed `p_mix::C0 | dyn_sig` in async reset hits R-6-2");

        // Negative 4f: valid multi-file package imports (wildcard, explicit, qualified) + local enum
        const fpga::core::SourceFile multiPkg(
            "codex_p1_4_multi_pkg.sv", fpga::core::HdlLanguage::SystemVerilog,
            "package p_ok;\n"
            "  typedef enum logic [1:0] { ST_IDLE = 2'd0, ST_RUN = 2'd1 } st_e;\n"
            "  localparam logic [1:0] RST_VAL = 2'd0;\n"
            "  logic pkg_var;\n"
            "endpackage\n");
        const fpga::core::SourceFile multiDutClean(
            "codex_p1_4_multi_dut.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module dut_ok import p_ok::RST_VAL; (\n"
            "  input logic clk, rst_n, input logic [1:0] d,\n"
            "  output logic [1:0] q1, q2, q3, q4\n"
            ");\n"
            "  import p_ok::*;\n"
            "  typedef enum logic [1:0] { LocIdle = 2'd0, LocRun = 2'd1 } loc_e;\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) begin\n"
            "      q1 <= ST_IDLE;\n"
            "      q2 <= RST_VAL;\n"
            "      q3 <= p_ok::ST_IDLE;\n"
            "      q4 <= LocIdle;\n"
            "    end else begin\n"
            "      q1 <= d; q2 <= d; q3 <= d; q4 <= d;\n"
            "    end\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({multiPkg, multiDutClean}, "dut_ok"), "GJB10157.7.1.2") == 0,
              "Codex P1-4f: multi-file wildcard/explicit/qualified package constants & local enum produce 0 R-6-2");

        // Positive 4g: multi-file package variable still hits R-6-2
        const fpga::core::SourceFile multiDutBad(
            "codex_p1_4_multi_bad.sv", fpga::core::HdlLanguage::SystemVerilog,
            "module dut_bad import p_ok::*; (\n"
            "  input logic clk, rst_n, d, output logic q\n"
            ");\n"
            "  always_ff @(posedge clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= pkg_var;\n"
            "    else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(countRule(runGjb10157({multiPkg, multiDutBad}, "dut_bad"), "GJB10157.7.1.2") >= 1,
              "Codex P1-4g: multi-file imported package variable `pkg_var` hits R-6-2");
    }

    std::cout << "v330_p0_p1_optimization_tests: " << gChecks << " checks, "
              << gFailures << " failures.\n";
    return gFailures == 0 ? 0 : 1;
}
