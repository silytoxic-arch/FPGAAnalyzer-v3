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

    std::cout << "v330_p0_p1_optimization_tests: " << gChecks << " checks, "
              << gFailures << " failures.\n";
    return gFailures == 0 ? 0 : 1;
}
