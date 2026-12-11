#include "analysis/analyzer.h"
#include "analysis/rtl_ir.h"
#include "analysis/standard_profiles.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace fpga;

int gFailures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++gFailures;
    }
}

analysis::AnalysisResult runVerilog(std::string code, std::string path = "dut.v") {
    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    return analysis::Analyzer(opts).analyzeSource(
        {std::move(path), core::HdlLanguage::Verilog, std::move(code)});
}

analysis::AnalysisResult runVhdl(std::string code, std::string path = "dut.vhd") {
    analysis::AnalysisOptions opts;
    opts.standardId = "GJB9765-2020";
    return analysis::Analyzer(opts).analyzeSource(
        {std::move(path), core::HdlLanguage::Vhdl, std::move(code)});
}

bool hasRule(const analysis::AnalysisResult& result, std::string_view clauseOrPublicId) {
    return std::ranges::any_of(result.violations, [&](const auto& v) {
        return v.ruleId == clauseOrPublicId ||
               analysis::standardRuleDisplayId(v.ruleId) == clauseOrPublicId;
    });
}

void testConstantEvaluator() {
    const core::SourceFile src{"const_test.v", core::HdlLanguage::Verilog,
        "localparam A = $clog2(16); localparam B = $clog2(17); localparam C = (2 ** 4) - 1;"};
    const auto tokens = parser::tokenize(src);
    std::map<std::string, std::int64_t> env{{"WIDTH", 8}};
    // Find tokens inside expressions
    auto evalStr = [&](std::string expr) {
        const core::SourceFile s{"e.v", core::HdlLanguage::Verilog, std::move(expr)};
        const auto t = parser::tokenize(s);
        return analysis::ir::evaluateConstExpr(t, 0, t.size(), env, false);
    };
    check(evalStr("$clog2(16)") == 4, "$clog2(16) == 4");
    check(evalStr("$clog2(17)") == 5, "$clog2(17) == 5");
    check(evalStr("(2 ** 4) - 1") == 15, "(2 ** 4) - 1 == 15");
    check(evalStr("(WIDTH * 2) - 1") == 15, "(WIDTH * 2) - 1 == 15");
    check(evalStr("WIDTH > 4 ? 16 : 8") == 16, "ternary constant expression");
    static_cast<void>(tokens);
}

void testVerilogGjb10157Rules() {
    // 1. R-2-10: Top-level floating input port (official GJB 10157-2021 PDF example)
    {
        const auto bad = runVerilog(
            "module adder_violate(input [3:0] addera, input [3:0] adderb, output reg [4:0] sum);\n"
            "  always @(addera) sum = {1'b0, addera};\n"
            "endmodule\n", "adder_violate.v");
        check(hasRule(bad, "R-2-10"), "R-2-10 catches floating top-level input port adderb");

        const auto ok = runVerilog(
            "module adder_ok(input [3:0] addera, input [3:0] adderb, output reg [4:0] sum);\n"
            "  always @(addera or adderb) sum = {1'b0, addera} + {1'b0, adderb};\n"
            "endmodule\n", "adder_ok.v");
        check(!hasRule(ok, "R-2-10"), "R-2-10 clean when all top-level inputs are used");
    }

    // 2. R-5-4: Internal clock/reset without dedicated BUFG/CLKINT
    {
        const auto bad = runVerilog(
            "module div_bad(input clk_50m, input rst_n, input d, output reg q);\n"
            "  reg div_clk;\n"
            "  always @(posedge clk_50m or negedge rst_n) begin\n"
            "    if (!rst_n) div_clk <= 1'b0; else div_clk <= ~div_clk;\n"
            "  end\n"
            "  always @(posedge div_clk or negedge rst_n) begin\n"
            "    if (!rst_n) q <= 1'b0; else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(hasRule(bad, "R-5-4"), "R-5-4 catches internal clock used without BUFG/CLKINT");

        const auto ok = runVerilog(
            "module div_ok(input clk_50m, input rst_n, input d, output reg q);\n"
            "  reg div_clk;\n"
            "  wire clk_buf;\n"
            "  always @(posedge clk_50m or negedge rst_n) begin\n"
            "    if (!rst_n) div_clk <= 1'b0; else div_clk <= ~div_clk;\n"
            "  end\n"
            "  BUFG u_bufg(.I(div_clk), .O(clk_buf));\n"
            "  always @(posedge clk_buf or negedge rst_n) begin\n"
            "    if (!rst_n) q <= 1'b0; else q <= d;\n"
            "  end\n"
            "endmodule\n");
        check(!hasRule(ok, "R-5-4"), "R-5-4 accepts internal clock buffered by BUFG");
    }

    // 3. A-4-2 & A-5-1: Clock-gen / Reset-gen mixed with business datapath
    {
        const auto bad = runVerilog(
            "module datapath_mix(input clk_50m, input rst_n, input d, output reg q3);\n"
            "  wire pll_clk;\n"
            "  reg q1, q2, int_rst;\n"
            "  PLL_BASE u_pll(.CLKIN(clk_50m), .CLKOUT0(pll_clk));\n"
            "  always @(posedge pll_clk or negedge rst_n) begin\n"
            "    if (!rst_n) int_rst <= 1'b0; else int_rst <= 1'b1;\n"
            "  end\n"
            "  always @(posedge pll_clk or negedge int_rst) begin\n"
            "    if (!int_rst) begin q1 <= 1'b0; q2 <= 1'b0; q3 <= 1'b0; end\n"
            "    else begin q1 <= d; q2 <= q1; q3 <= q2; end\n"
            "  end\n"
            "endmodule\n");
        check(hasRule(bad, "A-4-2"), "A-4-2 catches PLL mixed with datapath in non-clock module");
        check(hasRule(bad, "A-5-1"), "A-5-1 catches reset generator mixed with datapath");

        const auto dedicatedClk = runVerilog(
            "module clk_gen_mod(input clk_50m, output pll_clk);\n"
            "  PLL_BASE u_pll(.CLKIN(clk_50m), .CLKOUT0(pll_clk));\n"
            "endmodule\n");
        check(!hasRule(dedicatedClk, "A-4-2"), "A-4-2 clean for dedicated clock-gen module");
    }

    // 4. R-8-1, R-8-2, A-8-1: Always-block tristate enable, internal tristate, direct inout assign
    {
        const auto badR81 = runVerilog(
            "module tri_en(input en1, input en2, input din, output reg dout);\n"
            "  always @(en1 or en2 or din) begin\n"
            "    if (en1 & en2) dout = din; else dout = 1'bz;\n"
            "  end\n"
            "endmodule\n");
        check(hasRule(badR81, "R-8-1"), "R-8-1 catches always-block combinational tristate enable");

        const auto okR81 = runVerilog(
            "module tri_en_ok(input en, input din, output reg dout);\n"
            "  always @(en or din) begin\n"
            "    if (en) dout = din; else dout = 1'bz;\n"
            "  end\n"
            "endmodule\n");
        check(!hasRule(okR81, "R-8-1"), "R-8-1 clean for direct input tristate enable");

        const auto badR82 = runVerilog(
            "module tri_int(input en, input din, output reg dout);\n"
            "  reg mid;\n"
            "  always @(en or din) begin if (en) mid = din; else mid = 1'bz; end\n"
            "  always @(mid) dout = mid;\n"
            "endmodule\n");
        check(hasRule(badR82, "R-8-2"), "R-8-2 catches internal signal driven to Z in always block");

        const auto badA81 = runVerilog(
            "module inout_dir(input din, output dout, inout data);\n"
            "  assign data = din;\n"
            "  assign dout = din;\n"
            "endmodule\n");
        check(hasRule(badA81, "A-8-1"), "A-8-1 catches direct assign from input to inout port");
    }

    // 5. R-10-2: Parameterized assignment width mismatch
    {
        const auto badW = runVerilog(
            "module param_w #(parameter WIDTH = 8) (input [WIDTH-1:0] din, output reg [WIDTH-3:0] dout);\n"
            "  always @(din) dout = din;\n"
            "endmodule\n");
        check(hasRule(badW, "R-10-2"), "R-10-2 catches parameterized width mismatch (8 vs 6)");

        const auto okW = runVerilog(
            "module param_ok #(parameter WIDTH = 8) (input [WIDTH-1:0] din, output reg [WIDTH-1:0] dout);\n"
            "  always @(din) dout = din;\n"
            "endmodule\n");
        check(!hasRule(okW, "R-10-2"), "R-10-2 clean when parameterized widths match");
    }

    // 6. A-14-2: FSM transition bit changes (binary vs Gray / One-Hot)
    {
        const auto badFsm = runVerilog(
            "module fsm_bin(input clk_50m, input rst_n, input go, output reg done);\n"
            "  parameter S0 = 3'b000, S1 = 3'b001, S2 = 3'b010, S3 = 3'b011;\n"
            "  reg [2:0] state, next_state;\n"
            "  always @(posedge clk_50m or negedge rst_n) if (!rst_n) state <= S0; else state <= next_state;\n"
            "  always @(state or go) case (state)\n"
            "    S0: next_state = go ? S1 : S0;\n"
            "    S1: next_state = S2;\n"
            "    S2: next_state = S3;\n"
            "    S3: next_state = S0;\n"
            "    default: next_state = S0;\n"
            "  endcase\n"
            "  always @(posedge clk_50m or negedge rst_n) if (!rst_n) done <= 1'b0; else done <= (state == S3);\n"
            "endmodule\n");
        check(hasRule(badFsm, "A-14-2"), "A-14-2 catches multi-bit transitions in binary-encoded FSM");

        const auto grayFsm = runVerilog(
            "module fsm_gray(input clk_50m, input rst_n, input go, output reg done);\n"
            "  parameter S0 = 3'b000, S1 = 3'b001, S2 = 3'b011, S3 = 3'b010;\n"
            "  reg [2:0] state, next_state;\n"
            "  always @(posedge clk_50m or negedge rst_n) if (!rst_n) state <= S0; else state <= next_state;\n"
            "  always @(state or go) case (state)\n"
            "    S0: next_state = go ? S1 : S0;\n"
            "    S1: next_state = S2;\n"
            "    S2: next_state = S3;\n"
            "    S3: next_state = S0;\n"
            "    default: next_state = S0;\n"
            "  endcase\n"
            "  always @(posedge clk_50m or negedge rst_n) if (!rst_n) done <= 1'b0; else done <= (state == S3);\n"
            "endmodule\n");
        check(!hasRule(grayFsm, "A-14-2"), "A-14-2 accepts single-bit-change Gray-encoded FSM");
    }

    // 7. R-15-1, R-15-2, R-15-3: Chapter 11 Asynchronous Logic / CDC
    {
        const auto badCdc = runVerilog(
            "module cdc_bad(input clk_a, input clk_b, input rst_n, input d1, input d2, output reg q_out);\n"
            "  reg src1, src2, sync1, sync2;\n"
            "  wire comb_cdc;\n"
            "  always @(posedge clk_a or negedge rst_n) begin\n"
            "    if (!rst_n) begin src1 <= 1'b0; src2 <= 1'b0; end\n"
            "    else begin src1 <= d1; src2 <= d2; end\n"
            "  end\n"
            "  assign comb_cdc = src1 & src2;\n"
            "  always @(posedge clk_b or negedge rst_n) begin\n"
            "    if (!rst_n) begin sync1 <= 1'b0; sync2 <= 1'b0; q_out <= 1'b0; end\n"
            "    else begin sync1 <= comb_cdc; sync2 <= sync1 ^ d1; q_out <= sync2; end\n"
            "  end\n"
            "endmodule\n");
        check(hasRule(badCdc, "R-15-1"), "R-15-1 catches combinational logic before stage-1 sync FF");
        check(hasRule(badCdc, "R-15-2"), "R-15-2 catches combinational logic between stage-1 and stage-2 sync FFs");

        const auto badFb = runVerilog(
            "module cdc_fb(input clk_a, input clk_b, input rst_n, input en, input d1, output reg q_out);\n"
            "  reg src1, sync1, sync2;\n"
            "  always @(posedge clk_a or negedge rst_n) if (!rst_n) src1 <= 1'b0; else src1 <= d1;\n"
            "  always @(posedge clk_b or negedge rst_n) begin\n"
            "    if (!rst_n) begin sync1 <= 1'b0; sync2 <= 1'b0; q_out <= 1'b0; end\n"
            "    else begin if (en) sync1 <= src1; sync2 <= sync1; q_out <= sync2; end\n"
            "  end\n"
            "endmodule\n");
        check(hasRule(badFb, "R-15-3"), "R-15-3 catches enable feedback mux on stage-1 sync FF");

        const auto okCdc = runVerilog(
            "module cdc_clean(input clk_a, input clk_b, input rst_n, input d1, input en, output reg q_out);\n"
            "  reg src1, sync1, sync2;\n"
            "  always @(posedge clk_a or negedge rst_n) if (!rst_n) src1 <= 1'b0; else src1 <= d1;\n"
            "  always @(posedge clk_b or negedge rst_n) begin\n"
            "    if (!rst_n) begin sync1 <= 1'b0; sync2 <= 1'b0; q_out <= 1'b0; end\n"
            "    else begin sync1 <= src1; sync2 <= sync1; q_out <= sync2 & en; end\n"
            "  end\n"
            "endmodule\n");
        check(!hasRule(okCdc, "R-15-1"), "R-15-1 clean on direct 2-FF CDC synchronizer");
        check(!hasRule(okCdc, "R-15-2"), "R-15-2 clean on direct 2-FF CDC synchronizer");
        check(!hasRule(okCdc, "R-15-3"), "R-15-3 clean on unconditional 2-FF CDC synchronizer");
    }
}

void testVhdlGjb9765Rules() {
    // 1. 4.2.f (A-2-3): Concurrent conditional signal assignment latch (exact GJB 9765 PDF example)
    {
        const auto bad = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity cond_latch is port (en_in, data_in : in std_logic; data_out : out std_logic); end entity;\n"
            "architecture rtl_arc of cond_latch is signal data_reg : std_logic; begin\n"
            "  data_reg <= data_in when en_in = '1' else data_reg;\n"
            "  data_out <= data_reg;\n"
            "end architecture;\n");
        check(hasRule(bad, "GJB9765.4.2.f"), "4.2.f catches concurrent self-hold conditional latch");

        const auto ok = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity cond_ok is port (en_in, data_in : in std_logic; data_out : out std_logic); end entity;\n"
            "architecture rtl_arc of cond_ok is signal data_reg : std_logic; begin\n"
            "  data_reg <= data_in when en_in = '1' else '0';\n"
            "  data_out <= data_reg;\n"
            "end architecture;\n");
        check(!hasRule(ok, "GJB9765.4.2.f"), "4.2.f clean when concurrent conditional else assigns constant");
    }

    // 2. 4.9.d.1 (R-9-5): VHDL CDC synchronization check
    {
        const auto bad = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity vhdl_cdc is port (clk_a, clk_b, d_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of vhdl_cdc is signal r_a : std_logic; begin\n"
            "  p1_proc : process(clk_a) begin if rising_edge(clk_a) then r_a <= d_in; end if; end process;\n"
            "  p2_proc : process(clk_b) begin if rising_edge(clk_b) then q_out <= r_a; end if; end process;\n"
            "end architecture;\n");
        check(hasRule(bad, "GJB9765.4.9.d.1"), "4.9.d.1 catches unsynchronized VHDL CDC transfer");

        const auto ok = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity vhdl_cdc_ok is port (clk_a, clk_b, d_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of vhdl_cdc_ok is signal r_a, sync1, sync2 : std_logic; begin\n"
            "  p1_proc : process(clk_a) begin if rising_edge(clk_a) then r_a <= d_in; end if; end process;\n"
            "  p2_proc : process(clk_b) begin if rising_edge(clk_b) then sync1 <= r_a; sync2 <= sync1; q_out <= sync2; end if; end process;\n"
            "end architecture;\n");
        check(!hasRule(ok, "GJB9765.4.9.d.1"), "4.9.d.1 clean when VHDL 2-FF synchronizer is present");
    }

    // 3. 4.11.b (R-11-2): VHDL FSM safe synthesis attribute
    {
        const auto bad = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity fsm_unsafe is port (clk_a, rst_n, go_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of fsm_unsafe is\n"
            "  type T_state is (S_IDLE, S_RUN, S_DONE);\n"
            "  signal state : T_state;\n"
            "begin\n"
            "  p1_proc : process(clk_a, rst_n) begin\n"
            "    if rst_n = '0' then state <= S_IDLE; q_out <= '0';\n"
            "    elsif rising_edge(clk_a) then\n"
            "      case state is\n"
            "        when S_IDLE => if go_in = '1' then state <= S_RUN; end if;\n"
            "        when S_RUN  => state <= S_DONE; q_out <= '1';\n"
            "        when S_DONE => state <= S_IDLE; q_out <= '0';\n"
            "        when others => state <= S_IDLE; q_out <= '0';\n"
            "      end case;\n"
            "    end if;\n"
            "  end process;\n"
            "end architecture;\n");
        check(hasRule(bad, "GJB9765.4.11.b"), "4.11.b catches VHDL enum FSM missing syn_encoding safe attribute");

        const auto ok = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity fsm_safe is port (clk_a, rst_n, go_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of fsm_safe is\n"
            "  type T_state is (S_IDLE, S_RUN, S_DONE);\n"
            "  attribute syn_encoding : string;\n"
            "  attribute syn_encoding of T_state : type is \"safe, onehot\";\n"
            "  signal state : T_state;\n"
            "begin\n"
            "  p1_proc : process(clk_a, rst_n) begin\n"
            "    if rst_n = '0' then state <= S_IDLE; q_out <= '0';\n"
            "    elsif rising_edge(clk_a) then\n"
            "      case state is\n"
            "        when S_IDLE => if go_in = '1' then state <= S_RUN; end if;\n"
            "        when S_RUN  => state <= S_DONE; q_out <= '1';\n"
            "        when S_DONE => state <= S_IDLE; q_out <= '0';\n"
            "        when others => state <= S_IDLE; q_out <= '0';\n"
            "      end case;\n"
            "    end if;\n"
            "  end process;\n"
            "end architecture;\n");
        check(!hasRule(ok, "GJB9765.4.11.b"), "4.11.b clean when syn_encoding safe attribute is present");
    }

    // 4. 4.9.f (A-9-2): Internal generated VHDL clock without BUFG vs with BUFG
    {
        const auto bad = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity clk_nobuf is port (clk_a, en_in, d_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of clk_nobuf is signal gclk : std_logic; begin\n"
            "  gclk <= clk_a and en_in;\n"
            "  p1_proc : process(gclk) begin if rising_edge(gclk) then q_out <= d_in; end if; end process;\n"
            "end architecture;\n");
        check(hasRule(bad, "GJB9765.4.9.f"), "4.9.f catches internal generated VHDL clock without BUFG");

        const auto ok = runVhdl(
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity clk_withbuf is port (clk_a, en_in, d_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of clk_withbuf is signal gclk, clk_buf : std_logic; begin\n"
            "  gclk <= clk_a and en_in;\n"
            "  u_buf : BUFG port map (I => gclk, O => clk_buf);\n"
            "  p1_proc : process(clk_buf) begin if rising_edge(clk_buf) then q_out <= d_in; end if; end process;\n"
            "end architecture;\n");
        check(!hasRule(ok, "GJB9765.4.9.f"), "4.9.f clean when internal VHDL clock passes through BUFG");
    }
}

void testParallelDeterminism() {
    std::vector<core::SourceFile> verilogFiles;
    for (int i = 0; i < 12; ++i) {
        verilogFiles.emplace_back(
            "m_" + std::to_string(i) + ".v", core::HdlLanguage::Verilog,
            "module m_" + std::to_string(i) + "(input clk_50m, input rst_n, input d, input unused_p, output reg q);\n"
            "  always @(posedge clk_50m or negedge rst_n) if (!rst_n) q <= 1'b0; else q <= d;\n"
            "endmodule\n");
    }
    analysis::AnalysisOptions vOpts;
    vOpts.standardId = "GJB10157-2021";
    const auto r1 = analysis::Analyzer(vOpts).analyzeSources(verilogFiles);
    const auto r2 = analysis::Analyzer(vOpts).analyzeSources(verilogFiles);
    check(r1.violations.size() == r2.violations.size() && !r1.violations.empty(),
          "parallel Verilog multi-file analysis produces identical violation count");
    bool exactMatch = (r1.violations.size() == r2.violations.size());
    for (std::size_t i = 0; exactMatch && i < r1.violations.size(); ++i) {
        if (r1.violations[i].file != r2.violations[i].file ||
            r1.violations[i].line != r2.violations[i].line ||
            r1.violations[i].ruleId != r2.violations[i].ruleId ||
            r1.violations[i].message != r2.violations[i].message) {
            exactMatch = false;
        }
    }
    check(exactMatch, "parallel Verilog multi-file analysis is 100% deterministic");

    std::vector<core::SourceFile> vhdlFiles;
    for (int i = 0; i < 12; ++i) {
        vhdlFiles.emplace_back(
            "u_" + std::to_string(i) + ".vhd", core::HdlLanguage::Vhdl,
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity u_" + std::to_string(i) + " is port (clk_a, en_in, d_in : in std_logic; q_out : out std_logic); end entity;\n"
            "architecture rtl_arc of u_" + std::to_string(i) + " is signal r : std_logic; begin\n"
            "  r <= d_in when en_in = '1' else r;\n"
            "  q_out <= r;\n"
            "end architecture;\n");
    }
    analysis::AnalysisOptions hOpts;
    hOpts.standardId = "GJB9765-2020";
    const auto h1 = analysis::Analyzer(hOpts).analyzeSources(vhdlFiles);
    const auto h2 = analysis::Analyzer(hOpts).analyzeSources(vhdlFiles);
    check(h1.violations.size() == h2.violations.size() && !h1.violations.empty(),
          "parallel VHDL multi-file analysis produces identical violation count");
}

} // namespace

int main() {
    testConstantEvaluator();
    testVerilogGjb10157Rules();
    testVhdlGjb9765Rules();
    testParallelDeterminism();
    return gFailures == 0 ? 0 : 1;
}
