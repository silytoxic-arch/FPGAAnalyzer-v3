#include "analysis/analyzer.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool cond, const char* label) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

fpga::analysis::AnalysisResult runVerilog(const std::string& code,
                                          fpga::analysis::AnalysisOptions opts = {}) {
    if (opts.standardId.empty()) opts.standardId = "GJB10157-2021";
    return fpga::analysis::Analyzer(opts).analyzeSource(
        {"probe.v", fpga::core::HdlLanguage::Verilog, code});
}

fpga::analysis::AnalysisResult runSystemVerilog(const std::string& code,
                                                fpga::analysis::AnalysisOptions opts = {}) {
    if (opts.standardId.empty()) opts.standardId = "GJB10157-2021";
    return fpga::analysis::Analyzer(opts).analyzeSource(
        {"probe.sv", fpga::core::HdlLanguage::SystemVerilog, code});
}

fpga::analysis::AnalysisResult runVhdl(const std::string& code,
                                       fpga::analysis::AnalysisOptions opts = {}) {
    if (opts.standardId.empty()) opts.standardId = "GJB9765-2020";
    return fpga::analysis::Analyzer(opts).analyzeSource(
        {"probe.vhd", fpga::core::HdlLanguage::Vhdl, code});
}

std::size_t countRule(const fpga::analysis::AnalysisResult& r, std::string_view id) {
    return static_cast<std::size_t>(std::ranges::count_if(
        r.violations, [&](const auto& v) { return v.ruleId == id; }));
}

bool hasRuleOnLine(const fpga::analysis::AnalysisResult& r, std::string_view id, std::size_t line) {
    return std::ranges::any_of(r.violations, [&](const auto& v) {
        return v.ruleId == id && v.line == line;
    });
}

} // namespace

int main() {
    // I01: 10157 R-10-3 (GJB10157.9.1.3) - combinational concat/nested/indexed nonblocking
    check(countRule(runVerilog("module m(input a,b,output reg [1:0] q); always @* {q[1],q[0]} <= {a,b}; endmodule\n"), "GJB10157.9.1.3") == 1,
          "I01: comb concat nonblocking hits");
    check(countRule(runVerilog("module m(input a,b,output reg [1:0] q); always @* {q[1],q[0]} = {a,b}; endmodule\n"), "GJB10157.9.1.3") == 0,
          "I01: comb concat blocking silent");
    check(countRule(runVerilog("module m(input a,b,output reg [3:0] q); always @* {{q[3],q[2]},q[1:0]} <= {a,b,a,b}; endmodule\n"), "GJB10157.9.1.3") == 1,
          "I01: nested concat nonblocking hits");
    check(countRule(runVerilog("module m(input [1:0] a,b,output reg q); always @* q = (a <= b); endmodule\n"), "GJB10157.9.1.3") == 0,
          "I01: relational <= inside comb expression silent");
    check(countRule(runVerilog("module m(input a,b,output reg [1:0] q); always @* q = {a,b}; endmodule\n"), "GJB10157.9.1.3") == 0,
          "I01: RHS concat blocking silent");

    // I02: 10157 R-10-4 (GJB10157.9.1.4) - sequential concat/nested/indexed blocking
    check(countRule(runVerilog("module m(input clk,a,b,output reg [1:0] q); always @(posedge clk) {q[1],q[0]} = {a,b}; endmodule\n"), "GJB10157.9.1.4") == 1,
          "I02: seq concat blocking hits");
    check(countRule(runVerilog("module m(input clk,a,b,output reg [1:0] q); always @(posedge clk) {q[1],q[0]} <= {a,b}; endmodule\n"), "GJB10157.9.1.4") == 0,
          "I02: seq concat nonblocking silent");
    check(countRule(runVerilog("module m(input clk,a,b,output reg [3:0] q); always @(posedge clk) {{q[3],q[2]},q[1:0]} = {a,b,a,b}; endmodule\n"), "GJB10157.9.1.4") == 1,
          "I02: seq nested concat blocking hits");

    // I03: 10157 R-10-5 (GJB10157.9.1.5) - duplicate override across case/for/always_comb/concat/part-select
    check(countRule(runSystemVerilog("module m(input s,a,b,output logic [3:0] q); always_comb begin case(s) 1'b0: begin q[1:0]=2'b01; q[1:0]=2'b10; end default: q=4'b0; endcase end endmodule\n"), "GJB10157.9.1.5") >= 1,
          "I03: always_comb case-arm duplicate part-select hits");
    check(countRule(runSystemVerilog("module m(input a,b,output logic [3:0] q); always_comb begin q[3:2]={a,b}; q[1:0]={b,a}; end endmodule\n"), "GJB10157.9.1.5") == 0,
          "I03: disjoint slices silent");
    check(countRule(runSystemVerilog("module m(input a,b,output logic [3:0] q); always_comb begin {q[2],q[1]}={a,b}; q[1:0]={b,a}; end endmodule\n"), "GJB10157.9.1.5") >= 1,
          "I03: overlapping concat and part-select hits");
    check(countRule(runSystemVerilog("module m(input [1:0] i,j,input a,b,output logic [3:0] q); always_comb begin q[i]=a; q[j]=b; end endmodule\n"), "GJB10157.9.1.5") == 0,
          "I03: unresolved dynamic indices stay conservative");
    check(countRule(runSystemVerilog("module m(input clk,a,b,output logic q); always_ff @(posedge clk) begin for(int k=0;k<1;k=k+1) begin q<=a; q<=b; end end endmodule\n"), "GJB10157.9.1.5") >= 1,
          "I03: always_ff for-body override hits");

    // I04: 10157 R-7-1 (GJB10157.7.2.1 / RTL-LATCH-INFERRED) - combinational latch with concat & bit-level coverage
    check(countRule(runVerilog("module m(input en,a,b,output reg [1:0] q); always @* if(en) {q[1],q[0]} = {a,b}; endmodule\n"), "GJB10157.7.2.1") >= 1,
          "I04: missing else on concat infers latch");
    check(countRule(runVerilog("module m(input en,a,b,output reg [1:0] q); always @* if(en) {q[1],q[0]} = {a,b}; else {q[1],q[0]} = 2'b00; endmodule\n"), "GJB10157.7.2.1") == 0,
          "I04: complete concat if/else silent");
    check(countRule(runVerilog("module m(input en,a,b,output reg [1:0] q); always @* if(en) {q[1],q[0]} = {a,b}; else q[0] = b; endmodule\n"), "GJB10157.7.2.1") >= 1,
          "I04: partial-bit else branch leaves q[1] latched");
    check(countRule(runSystemVerilog("module m(input logic a,output logic [7:0] q); always_comb begin q[3:0] = {4{a}}; end endmodule\n"), "GJB10157.7.2.1") == 0,
          "I04: unconditional static slice assignment is not a latch");

    // I05: 10157 R-6-2 (GJB10157.7.1.2) - concat reset, partial-bit missing bit, dynamic index
    check(countRule(runVerilog("module m(input clk,a,b,output reg [1:0] q); always @(posedge clk) {q[1],q[0]} <= {a,b}; endmodule\n"), "GJB10157.7.1.2") >= 1,
          "I05: unreset concat flip-flop hits");
    check(countRule(runVerilog("module m(input clk,rst_n,a,b,output reg [1:0] q); always @(posedge clk or negedge rst_n) if(!rst_n) {q[1],q[0]} <= 2'b0; else {q[1],q[0]} <= {a,b}; endmodule\n"), "GJB10157.7.1.2") == 0,
          "I05: full concat reset silent");
    check(countRule(runVerilog("module m(input clk,rst_n,input [2:0] d,output reg [2:0] q); always @(posedge clk or negedge rst_n) if(!rst_n) begin q[2] <= 0; q[0] <= 0; end else q <= d; endmodule\n"), "GJB10157.7.1.2") >= 1,
          "I05: partial-bit reset missing middle bit q[1] hits");
    check(countRule(runVerilog("module m(input clk,rst_n,input [2:0] d,output reg [2:0] q); always @(posedge clk or negedge rst_n) if(!rst_n) begin q[2:1] <= 0; q[1:0] <= 0; end else q <= d; endmodule\n"), "GJB10157.7.1.2") == 0,
          "I05: overlapping slices covering full width [2:0] silent");
    check(countRule(runVerilog("module m(input clk,rst_n,input [1:0] idx,input [3:0] d,output reg [3:0] q); always @(posedge clk or negedge rst_n) if(!rst_n) q[idx] <= 0; else q <= d; endmodule\n"), "GJB10157.7.1.2") >= 1,
          "I05: dynamic index reset does not count as full coverage");

    // I06, I07, I08: 9765 A-14-13 / A-14-12 / A-14-4 physical lines, strings, interface lists
    {
        const std::string longComment(600, 'c');
        const std::string vhdl =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "-- " + longComment + "\n"
            "entity e is port (a : in std_logic; b : out std_logic); end entity;\n"
            "architecture r of e is\n"
            "  function f(x : integer; y : integer) return integer is\n"
            "  begin\n"
            "    return x + y;\n"
            "  end function;\n"
            "begin\n"
            "  b <= a; b <= a;\n"
            "  b <= a; \n"
            "end architecture;\n";
        const auto res = runVhdl(vhdl);
        check(hasRuleOnLine(res, "GJB9765.4.14.d.2", 11) && !hasRuleOnLine(res, "GJB9765.4.14.d.2", 6),
              "I06: multi-stmt hits exact physical line 11 after >511B line, interface ';' on line 6 silent");
        check(hasRuleOnLine(res, "GJB9765.4.14.b.2", 12),
              "I08: trailing space hits exact physical line 12 after >511B line");
    }
    {
        const std::string vhdl =
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity e is end entity;\n"
            "architecture r of e is\n"
            "  constant s : string := \"aaaaaaaaaa--bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\";\n"
            "begin\n"
            "end architecture;\n";
        check(hasRuleOnLine(runVhdl(vhdl), "GJB9765.4.14.d.1", 5),
              "I07: -- inside string does not truncate line length measurement");
    }

    // II01: 10157 R-2-7 (GJB10157.5.2.7) - POSIX/Windows/UNC absolute vs relative & colon
    check(countRule(runVerilog("`include \"/opt/rtl/defs.vh\"\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 1,
          "II01: POSIX absolute include hits");
    check(countRule(runVerilog("`include \"C:/rtl/defs.vh\"\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 1,
          "II01: Windows drive absolute include hits");
    check(countRule(runVerilog("`include \"\\\\srv\\share\\defs.vh\"\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 1,
          "II01: Windows UNC include hits");
    check(countRule(runVerilog("`include \"defs:local.vh\"\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 0,
          "II01: POSIX relative filename with colon silent");
    check(countRule(runVerilog("`include \"C:rel.vh\"\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 0,
          "II01: drive-relative path without root slash silent");
    check(countRule(runVerilog("`ifdef UNDEF_M\n`include \"/opt/rtl/defs.vh\"\n`endif\nmodule m; endmodule\n"), "GJB10157.5.2.7") == 0,
          "II01: inactive ifdef branch silent");

    // II02: 10157 R-16-1 (GJB10157.12.1) - producer pragma vs prose/commented-out code
    check(countRule(runVerilog("module m(input clk,rst,d,output reg q);\n// synopsys sync_set_reset rst\nalways @(posedge clk) q<=d; endmodule\n"), "GJB10157.12.1") == 1,
          "II02: real synopsys pragma hits");
    check(countRule(runVerilog("module m(input clk,rst,d,output reg q);\n// This note mentions sync_set_reset directives.\nalways @(posedge clk) q<=d; endmodule\n"), "GJB10157.12.1") == 0,
          "II02: prose comment silent");
    check(countRule(runVerilog("module m(input clk,rst,d,output reg q);\n// (* sync_set_reset = \"rst\" *)\nalways @(posedge clk) q<=d; endmodule\n"), "GJB10157.12.1") == 0,
          "II02: commented-out attribute silent");

    // II03: 9765 R-2-3 (GJB9765.4.2.c) - all result arms of conditional/unconditional Z
    {
        const std::string bad =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(a,b : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is signal s : std_logic; begin\n"
            "  s <= 'Z' when a = '1' else b;\n"
            "  q <= s;\n"
            "end architecture;\n";
        check(countRule(runVhdl(bad), "GJB9765.4.2.c") >= 1,
              "II03: leading 'Z' arm before when hits");
    }

    // II04: 10157 R-4-2 (GJB10157.6.1.2) - clock used inside RHS expression
    check(countRule(runVerilog("module m(input clk,en,d,output reg q,output y); always @(posedge clk) q<=d; assign y = clk & en; endmodule\n"), "GJB10157.6.1.2") >= 1,
          "II04: clock in continuous expr hits");
    check(countRule(runVerilog("module m(input clk,d,output reg q,output y); always @(posedge clk) q<=d; assign y = d; endmodule\n"), "GJB10157.6.1.2") == 0,
          "II04: clean clock silent");

    // II05 & II27: 10157 R-5-3 (6.2.3) & A-5-2 (6.2.7) - net declaration comb async reset
    // R-5-3 requires complementary/reconvergent glitch hazard; A-5-2 fires on any combinational async reset driver.
    check(countRule(runVerilog("module m(input clk,a,b,c,d,output reg q); wire rst_int = (a & b) | (~a & c); always @(posedge clk or negedge rst_int) if(!rst_int) q<=0; else q<=d; endmodule\n"), "GJB10157.6.2.3") >= 1,
          "II05: net declaration reconvergent comb async reset hits R-5-3");
    check(countRule(runVerilog("module m(input clk,a,b,d,output reg q); wire rst_int = a & b; always @(posedge clk or negedge rst_int) if(!rst_int) q<=0; else q<=d; endmodule\n"), "GJB10157.6.2.7") >= 1,
          "II27: net declaration comb async reset hits A-5-2");

    // II06: 10157 R-5-5 (6.2.5) - initial non-constant RHS rejected
    {
        fpga::analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.powerOnPolicy.technology = fpga::analysis::FpgaTechnology::NonSram;
        opts.powerOnPolicy.acceptInitialBlocks = true;
        check(countRule(runVerilog("module m(input clk,a,output reg q); initial q = a; always @(posedge clk) q<=a; endmodule\n", opts), "GJB10157.6.2.5") >= 1,
              "II06: initial from runtime input hits");
        check(countRule(runVerilog("module m(input clk,a,output reg q); localparam INIT=1'b0; initial q = INIT; always @(posedge clk) q<=a; endmodule\n", opts), "GJB10157.6.2.5") == 0,
              "II06: initial from localparam constant silent");
    }

    // II07: 10157 R-6-1 (7.1.1) - same-line if/else mixed reset/non-reset
    check(countRule(runVerilog("module m(input clk,rst_n,a,b,output reg q1,q2); always @(posedge clk or negedge rst_n) if(!rst_n) q1<=0; else begin q1<=a; q2<=b; end endmodule\n"), "GJB10157.7.1.1") >= 1,
          "II07: single-line mixed reset hits");

    // II08: 10157 R-8-1 (7.3.2) - net declaration internal tristate
    check(countRule(runVerilog("module m(input en,a,output y); wire w = en ? a : 1'bz; assign y = w; endmodule\n"), "GJB10157.7.3.2") >= 1,
          "II08: net decl internal tristate hits");

    // II09: 10157 R-9-4 (8.4) - parameter chain & bit-slice X/Z propagation
    check(countRule(runVerilog("module m(input [3:0] a,output y); localparam [3:0] P=4'b1x01; localparam [3:0] Q=P; assign y = a < Q; endmodule\n"), "GJB10157.8.4") >= 1,
          "II09: chained X localparam hits");
    check(countRule(runVerilog("module m(input [1:0] a,output y); localparam [3:0] P=4'b1x01; assign y = a < P[3:2]; endmodule\n"), "GJB10157.8.4") >= 1,
          "II09: slice containing X hits");
    check(countRule(runVerilog("module m(input [1:0] a,output y); localparam [3:0] P=4'b1x01; assign y = a < P[1:0]; endmodule\n"), "GJB10157.8.4") == 0,
          "II09: slice excluding X silent");

    // II10: 10157 R-11-5 (9.2.5) - bitwise &, ^, | in sensitivity list
    check(countRule(runVerilog("module m(input a,b,output reg q); always @(a & b) q = a & b; endmodule\n"), "GJB10157.9.2.5") == 1,
          "II10: sensitivity & hits");
    check(countRule(runVerilog("module m(input a,b,output reg q); always @(a ^ b) q = a ^ b; endmodule\n"), "GJB10157.9.2.5") == 1,
          "II10: sensitivity ^ hits");
    check(countRule(runVerilog("module m(input a,b,output reg q); always @(a or b) q = a & b; endmodule\n"), "GJB10157.9.2.5") == 0,
          "II10: sensitivity or silent");

    // II11: 10157 R-12-3 (9.3.3) - sync reset branch inside for loop
    check(countRule(runVerilog("module m(input clk,rst_n,input [1:0] a,output reg [1:0] q); integer i; always @(posedge clk) for(i=0;i<2;i=i+1) if(!rst_n) q[i]<=0; else q[i]<=a[i]; endmodule\n"), "GJB10157.9.3.3") >= 1,
          "II11: sync reset inside for hits");

    // II12: 10157 R-13-1 (9.4.1) - @ and wait inside task, silent outside task
    check(countRule(runVerilog("module m(input clk,a,output reg q); task t; input x; output y; begin @(posedge clk); y=x; end endtask endmodule\n"), "GJB10157.9.4.1") >= 1,
          "II12: event control inside task hits");
    check(countRule(runVerilog("module m(input clk,a,output reg q); task t; input x; output y; begin wait(x); y=x; end endtask endmodule\n"), "GJB10157.9.4.1") >= 1,
          "II12: wait inside task hits");
    check(countRule(runVerilog("module m(input clk,a,output reg q); always @(posedge clk) q<=a; endmodule\n"), "GJB10157.9.4.1") == 0,
          "II12: event control outside task silent");

    // II13: 10157 R-13-5 (9.4.5) - ANSI & parameterized function widths
    check(countRule(runVerilog("module m(input [7:0] a,output [3:0] q); localparam W=8; function [W/2-1:0] f(input [W-1:0] x); begin f=x; end endfunction assign q=f(a); endmodule\n"), "GJB10157.9.4.5") == 1,
          "II13: ANSI parameterized width mismatch hits");
    check(countRule(runVerilog("module m(input [7:0] a,output [7:0] q); localparam W=8; function [W-1:0] f(input [W-1:0] x); begin f=x; end endfunction assign q=f(a); endmodule\n"), "GJB10157.9.4.5") == 0,
          "II13: ANSI parameterized matching width silent");

    // II21: 9765 A-11-1 (4.11.d) - 3-stage FSM with if-based output decoder vs unrelated process
    {
        const std::string good3 =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(clk,rst_n : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is type t_s is (S0,S1,S2); signal st,nst : t_s; begin\n"
            "  process(clk,rst_n) begin if rst_n='0' then st<=S0; elsif rising_edge(clk) then st<=nst; end if; end process;\n"
            "  process(st) begin case st is when S0=>nst<=S1; when S1=>nst<=S2; when others=>nst<=S0; end case; end process;\n"
            "  process(st) begin if st=S0 then q<='0'; else q<='1'; end if; end process;\n"
            "end architecture;\n";
        check(countRule(runVhdl(good3), "GJB9765.4.11.d") == 0,
              "II21: 3-stage FSM with if output decoder silent");
    }

    // II22: 9765 R-6-6 (4.6.e) - explicit signed/unsigned cast silent, mixed raw hits
    {
        const std::string good =
            "library ieee; use ieee.std_logic_1164.all; use ieee.numeric_std.all;\n"
            "entity e is port(u : in unsigned(3 downto 0); s : in signed(3 downto 0); q : out signed(3 downto 0)); end entity;\n"
            "architecture r of e is begin q <= signed(u) + s; end architecture;\n";
        const std::string bad =
            "library ieee; use ieee.std_logic_1164.all; use ieee.numeric_std.all;\n"
            "entity e is port(u : in unsigned(3 downto 0); s : in signed(3 downto 0); q : out signed(3 downto 0)); end entity;\n"
            "architecture r of e is begin q <= u + s; end architecture;\n";
        check(countRule(runVhdl(good), "GJB9765.4.6.e") == 0, "II22: explicit signed(u)+s silent");
        check(countRule(runVhdl(bad), "GJB9765.4.6.e") >= 1, "II22: uncast u+s hits");
    }

    // II23: 9765 A-14-15 (4.14.d.4) - file decl & FILE_OPEN POSIX/Windows/UNC
    {
        const std::string badDecl =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is end entity;\n"
            "architecture r of e is type ft is file of integer;\n"
            "  file df : ft open read_mode is \"/tmp/data.dat\";\n"
            "begin end architecture;\n";
        const std::string goodMsg =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is end entity;\n"
            "architecture r of e is constant note : string := \"/tmp/not_a_file\";\n"
            "begin end architecture;\n";
        check(countRule(runVhdl(badDecl), "GJB9765.4.14.d.4") == 1, "II23: file decl POSIX path hits");
        check(countRule(runVhdl(goodMsg), "GJB9765.4.14.d.4") == 0, "II23: ordinary string constant silent");
    }

    // II24: 9765 R-8-1 (4.8.a) - qualified static char & qualified enum vs dynamic
    {
        const std::string badChar =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(a,b : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is begin process(a,b) begin\n"
            "  case std_logic'('0') is when '0'=>q<=a; when others=>q<=b; end case;\n"
            "end process; end architecture;\n";
        const std::string badEnum =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(a,b : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is type tm is (M0, M1); begin process(a,b) begin\n"
            "  case tm'(M0) is when M0=>q<=a; when others=>q<=b; end case;\n"
            "end process; end architecture;\n";
        const std::string goodDyn =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(a,b : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is begin process(a,b) begin\n"
            "  case std_logic'(a) is when '0'=>q<=a; when others=>q<=b; end case;\n"
            "end process; end architecture;\n";
        check(countRule(runVhdl(badChar), "GJB9765.4.8.a") == 1, "II24: qualified static char hits");
        check(countRule(runVhdl(badEnum), "GJB9765.4.8.a") == 1, "II24: qualified enum literal hits");
        check(countRule(runVhdl(goodDyn), "GJB9765.4.8.a") == 0, "II24: qualified dynamic signal silent");
    }

    // II25: 9765 R-9-4 (4.9.d) - single-process dual clock (with and without reset) vs separate processes
    {
        const std::string badResetDual =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(clk_a,clk_b,rst_n,a : in std_logic; q : out std_logic); end entity;\n"
            "architecture r of e is begin process(clk_a,clk_b,rst_n) begin\n"
            "  if rst_n='0' then q<='0'; elsif rising_edge(clk_a) then q<=a; elsif rising_edge(clk_b) then q<=not a; end if;\n"
            "end process; end architecture;\n";
        const std::string goodSep =
            "library ieee; use ieee.std_logic_1164.all;\n"
            "entity e is port(clk_a,clk_b,a : in std_logic; q1,q2 : out std_logic); end entity;\n"
            "architecture r of e is begin\n"
            "  process(clk_a) begin if rising_edge(clk_a) then q1<=a; end if; end process;\n"
            "  process(clk_b) begin if rising_edge(clk_b) then q2<=a; end if; end process;\n"
            "end architecture;\n";
        check(countRule(runVhdl(badResetDual), "GJB9765.4.9.d") >= 1, "II25: single-process reset+dual clock hits");
        check(countRule(runVhdl(goodSep), "GJB9765.4.9.d") == 0, "II25: separate clock processes silent");
    }

    // II26: 10157 A-3-2 (5.3.4) - intermediate module same-line continuous assign vs pure inst
    check(countRule(runVerilog(
        "module leaf(input di,output do_o); assign do_o=di; endmodule\n"
        "module middle(input a,b,output q); wire z; assign z=a&b; leaf u0(.di(z),.do_o(q)); endmodule\n"
        "module top(input a,b,output q); middle u0(.a(a),.b(b),.q(q)); endmodule\n"), "GJB10157.5.3.4") == 1,
        "II26: intermediate module comb logic hits once (not leaf)");
    check(countRule(runVerilog(
        "module leaf(input di,output do_o); assign do_o=di; endmodule\n"
        "module middle(input a,b,output q); leaf u0(.di(a),.do_o(q)); endmodule\n"
        "module top(input a,b,output q); middle u0(.a(a),.b(b),.q(q)); endmodule\n"), "GJB10157.5.3.4") == 0,
        "II26: pure instantiation intermediate module silent");

    // II28: 10157 A-5-5 (6.2.10) - dual async reset without begin/end hits; async set+reset stays pending
    check(countRule(runVerilog("module m(input clk,r1,r2,a,output reg q); always @(posedge clk or negedge r1 or negedge r2) if(!r1) q<=0; else if(!r2) q<=0; else q<=a; endmodule\n"), "GJB10157.6.2.10") == 1,
          "II28: blockless dual async reset hits");
    check(countRule(runVerilog("module m(input clk,r1,set1,a,output reg q); always @(posedge clk or negedge r1 or posedge set1) if(!r1) q<=0; else if(set1) q<=1; else q<=a; endmodule\n"), "GJB10157.6.2.10") == 0,
          "II28: async reset+set pair not conflated with two resets");

    // II29: 10157 R-4-3 (6.1.3) - net declaration comb clock
    check(countRule(runVerilog("module m(input clk,en,d,output reg q); wire gclk = clk & en; always @(posedge gclk) q<=d; endmodule\n"), "GJB10157.6.1.3") >= 1,
          "II29: net decl combinational clock hits");

    std::cout << "rtl_acc_01_r1_tests: " << g_checks << " checks, " << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
